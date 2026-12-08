// Public chance sampling in the CPU engine (CpuSolverOptions::sampling; docs/design/mc15a.md): with every
// outcome drawn it is the full-width engine bit for bit; the draw is a function of (seed, iteration) only
// (thread-count independent); the first iteration's regrets are unbiased; a small flop spot converges.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "alloc_counter.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

namespace {

TreeConfig pcs_turn_config() {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  return c;
}
constexpr const char* kOop = "AA,KK,AK,KQs,T9s,A5s,87s,65s:0.5";
constexpr const char* kIp = "QQ-99,AQ,KJs,76s,A5s,JTs";

CpuSolverOptions opts(int threads, int segments, int turn_cards, int river_cards, uint64_t seed = 7) {
  CpuSolverOptions o;
  o.use_isomorphism = false;
  o.num_threads = threads;
  o.river_segments = segments;
  o.sampling.turn_cards = turn_cards;
  o.sampling.river_cards = river_cards;
  o.sampling.seed = seed;
  return o;
}

// Regrets and cumulative strategies (the training state) of two solvers on the same layout.
bool same_state(const CpuSolver& a, const CpuSolver& b) {
  const TreeLayout& L = a.layout();
  if (a.arena_bytes() != b.arena_bytes()) return false;
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy}) {
    const size_t off = L.region_offset(k), n = L.region_bytes(k);
    if (std::memcmp(a.arena().at<std::byte>(off), b.arena().at<std::byte>(off), n) != 0) return false;
  }
  return true;
}

struct Spot {
  const char* name;
  TreeConfig cfg;
  const char* board;
  const char* oop;
  const char* ip;
};

}  // namespace

TEST(solver_pcs_every_outcome_drawn_equals_full_width) {
  // With k >= n at every chance node the PCS path (drawn-board items and tasks, n / k = 1, the catch-up
  // discount with nothing missed) must reproduce the full-width iterates bit for bit. One river segment on
  // both sides: PCS sums a turn's rivers in one task, the full-width default splits them into segments whose
  // f64 partial sums associate differently.
  const Spot spots[] = {
      {"turn", pcs_turn_config(), "Ks7s2s5h", kOop, kIp},
      {"flop", brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp},
      {"flop2", brute_flop_config(), "QsJh2d", kBruteFlopOop, kBruteFlopIp},
  };
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    for (const auto [tc, rc] : {std::pair{60, 60}, std::pair{0, 48}, std::pair{49, 0}}) {
      CpuSolver pcs(tree, board, hands, opts(3, 1, tc, rc));
      CpuSolver ref(tree, board, hands, opts(3, 1, 0, 0));
      for (int k = 0; k < 3; ++k) {
        ref.iterate(7);
        pcs.iterate(7);
        CHECK(same_state(ref, pcs));
      }
      const auto a = ref.best_response_values(), b = pcs.best_response_values();
      CHECK(a[0] == b[0] && a[1] == b[1]);
      std::printf("    %s turn_cards %d river_cards %d: 21 iterations identical, exploitability %.6f\n",
                  sp.name, tc, rc, pcs.exploitability());
    }
  }
}

TEST(solver_pcs_full_width_default_unchanged) {
  // sampling left at its default: the solver is the full-width engine (same bits as river_segments = 0
  // before).
  const auto board = cards("QsJh2d");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  CpuSolverOptions o;
  o.num_threads = 2;
  CpuSolver a(tree, board, hands, o);
  ChanceSampling off;
  off.seed = 99;  // the seed alone does not enable sampling
  o.sampling = off;
  CpuSolver b(tree, board, hands, o);
  a.iterate(10);
  b.iterate(10);
  CHECK(std::memcmp(a.arena().at<std::byte>(0), b.arena().at<std::byte>(0), a.arena_bytes()) == 0);
}

TEST(solver_pcs_independent_of_thread_count_and_reproducible) {
  const auto board = cards("QsJh2d");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  CpuSolver one(tree, board, hands, opts(1, 0, 3, 2, 11));
  CpuSolver many(tree, board, hands, opts(6, 0, 3, 2, 11));
  CpuSolver other(tree, board, hands, opts(6, 0, 3, 2, 12));
  one.iterate(25);
  many.iterate(25);
  other.iterate(25);
  CHECK(same_state(one, many));
  CHECK(!same_state(one, other));  // another seed draws other boards
}

TEST(solver_pcs_first_iteration_unbiased) {
  // From zero regrets every strategy is uniform, so after one iteration the root regrets (player 0's first
  // traversal) are a linear function of the chance nodes' sampled values: their mean over draws must be the
  // full-width regrets. Mean over seeds, within 5 standard errors per entry.
  const auto board = cards("QsJh2d");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const NodeRef root{0, 0};
  const int k = tree.node(0).num_children, nh = int(hands[0].hands.size());
  CpuSolver full(tree, board, hands, opts(2, 0, 0, 0));
  full.iterate(1);
  const TreeLayout& L = full.layout();
  const size_t st = size_t(L.strategy_stride(0));
  const float* want = full.arena().at<float>(L.offset(ArrayKind::kRegret, root.node, root.board));
  const int seeds = 400;
  std::vector<double> sum(size_t(k) * nh, 0.0), sq(size_t(k) * nh, 0.0);
  for (int s = 0; s < seeds; ++s) {
    CpuSolver x(tree, board, hands, opts(2, 0, 2, 3, uint64_t(1000 + s)));
    x.iterate(1);
    const float* r = x.arena().at<float>(x.layout().offset(ArrayKind::kRegret, root.node, root.board));
    for (int a = 0; a < k; ++a)
      for (int i = 0; i < nh; ++i) {
        const double v = r[a * st + size_t(i)];
        sum[size_t(a) * nh + i] += v;
        sq[size_t(a) * nh + i] += v * v;
      }
  }
  int bad = 0, entries = 0;
  double worst = 0;
  for (int a = 0; a < k; ++a)
    for (int i = 0; i < nh; ++i) {
      const size_t j = size_t(a) * nh + i;
      const double mean = sum[j] / seeds, var = std::max(sq[j] / seeds - mean * mean, 0.0);
      const double se = std::sqrt(var / seeds) + 1e-9 * std::fabs(double(want[a * st + size_t(i)])) + 1e-12;
      const double z = std::fabs(mean - double(want[a * st + size_t(i)])) / se;
      worst = std::max(worst, z);
      bad += z > 5;
      ++entries;
    }
  std::printf("    %d root regrets, %d seeds: largest |mean - full width| = %.2f standard errors\n", entries,
              seeds, worst);
  CHECK_EQ(bad, 0);
}

TEST(solver_pcs_converges_on_small_spots) {
  // PCS approaches the equilibrium the full-width solver finds. Budgets in equal river-board work: an
  // iteration that draws k of n rivers below k' of n' turns does k k' / (n n') of a full-width iteration's
  // river work. Thresholds in % of the pot, from one run per configuration (the printed numbers).
  struct Case {
    const char* name;
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    int turn_cards, river_cards, full_iters, pcs_iters;
    double full_max, pcs_max;
  };
  const Case cases[] = {
      {"turn, 4 of 48 rivers", pcs_turn_config(), "Ks7s2s5h", kOop, kIp, 0, 4, 200, 2400, 0.06, 0.6},
      {"flop, 7 x 8 boards", brute_flop_config(), "QsJh2d", kBruteFlopOop, kBruteFlopIp, 7, 8, 100, 12600,
       0.1, 0.5},
  };
  for (const Case& c : cases) {
    const auto board = cards(c.board);
    const ActionTree tree(c.cfg);
    const auto hands = hands_for(c.oop, c.ip, board);
    CpuSolver full(tree, board, hands, opts(4, 0, 0, 0));
    full.iterate(c.full_iters);
    CpuSolver pcs(tree, board, hands, opts(4, 0, c.turn_cards, c.river_cards, 3));
    pcs.iterate(c.pcs_iters);
    const double ef = full.exploitability_pct(), ep = pcs.exploitability_pct();
    const auto vf = full.root_values().game_value, vp = pcs.root_values().game_value;
    std::printf("    %s: full width %d it %.4f%% pot | PCS %d it %.4f%% pot, root value %.4f vs %.4f\n",
                c.name, c.full_iters, ef, c.pcs_iters, ep, vp[0], vf[0]);
    CHECK(ef < c.full_max);
    CHECK(ep < c.pcs_max);
    CHECK_NEAR(vp[0], vf[0], 0.01 * tree.config().starting_pot);
  }
}

TEST(solver_pcs_river_root_is_full_width_and_iso_refused) {
  TreeConfig river = pcs_turn_config();
  river.initial_street = Street::kRiver;
  const auto rb = cards("Ks7s2s5h9d");
  const ActionTree rt(river);
  const auto rh = hands_for(kOop, kIp, rb);
  CpuSolver a(rt, rb, rh, opts(2, 0, 0, 0));
  CpuSolver b(rt, rb, rh, opts(2, 0, 1, 1));
  a.iterate(5);
  b.iterate(5);
  CHECK(same_state(a, b));

  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(pcs_turn_config());
  CpuSolverOptions o = opts(2, 0, 0, 4);
  o.use_isomorphism = true;
  bool threw = false;
  try {
    CpuSolver s(tree, board, hands_for(kOop, kIp, board), o);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  o.use_isomorphism = false;
  o.sampling.river_cards = -1;
  threw = false;
  try {
    CpuSolver s(tree, board, hands_for(kOop, kIp, board), o);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(solver_pcs_iterate_does_not_allocate) {
  const ActionTree flop(brute_flop_config()), turn(pcs_turn_config());
  const auto fb = cards("QsJh2h"), tb = cards("Ks7s2s5h");
  CpuSolver f(flop, fb, hands_for(kBruteFlopOop, kBruteFlopIp, fb), opts(4, 0, 2, 3));
  CpuSolver t(turn, tb, hands_for(kOop, kIp, tb), opts(4, 0, 0, 5));
  for (CpuSolver* x : {&f, &t}) {
    x->iterate(64);  // warm-up: draw buffers and the discount tables grow
    g_allocs = 0;
    g_count_allocs = true;
    x->iterate(3);
    g_count_allocs = false;
    CHECK_EQ(g_allocs.load(), 0L);  // the discount tables hold 4096 iterations before they grow
  }
}
