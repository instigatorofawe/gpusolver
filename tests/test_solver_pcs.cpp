// Public chance sampling in the CPU engine (CpuSolverOptions::sampling; docs/design/mc15a.md): with every
// outcome drawn it is the full-width engine bit for bit; the draw is a function of (seed, iteration) only
// (thread-count independent); the first iteration's regrets are unbiased; the catch-up discount is the
// product of the missed iterations' factors; a small flop spot converges.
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
  // With k >= n at every chance node nothing is sampled: the solver is the full-width engine. Forced onto the
  // sampling path (exhaustive_path), the drawn-board items and tasks, the river segments and their reduction,
  // n / k = 1 and the catch-up discount with nothing missed must reproduce the full-width iterates bit for
  // bit, with one river segment per turn and with the default segmentation (the same as the full-width
  // plan's).
  const Spot spots[] = {
      {"turn", pcs_turn_config(), "Ks7s2s5h", kOop, kIp},
      {"flop", brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp},
      {"flop2", brute_flop_config(), "QsJh2d", kBruteFlopOop, kBruteFlopIp},
  };
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    for (const int segments : {1, 0})
      for (const auto [tc, rc] : {std::pair{60, 60}, std::pair{0, 48}, std::pair{49, 0}}) {
        CpuSolverOptions forced = opts(3, segments, tc, rc);
        forced.sampling.exhaustive_path = true;
        CpuSolver pcs(tree, board, hands, forced);
        CpuSolver off(tree, board, hands, opts(3, segments, tc, rc));  // nothing sampled: full width
        CpuSolver ref(tree, board, hands, opts(3, segments, 0, 0));
        CHECK_EQ(off.memory_bytes(), ref.memory_bytes());  // no sampling state
        CHECK(pcs.memory_bytes() > ref.memory_bytes());
        for (int k = 0; k < 3; ++k) {
          ref.iterate(7);
          pcs.iterate(7);
          off.iterate(7);
          CHECK(same_state(ref, pcs));
          CHECK(same_state(ref, off));
        }
        const auto a = ref.best_response_values(), b = pcs.best_response_values();
        CHECK(a[0] == b[0] && a[1] == b[1]);
        std::printf(
            "    %s segments %d turn_cards %d river_cards %d: 21 iterations identical, exploitability %.6f\n",
            sp.name, ref.river_segments(), tc, rc, pcs.exploitability());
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

namespace {

// The rows (regrets and cumulative strategy, every action, the actor's hands) of every river decision
// instance on river board rb.
std::vector<float> river_rows(const CpuSolver& s, int rb) {
  const ActionTree& t = s.tree();
  const TreeLayout& L = s.layout();
  std::vector<float> out;
  for (uint32_t n = 0; n < t.size(); ++n) {
    const TreeNode& N = t.node(n);
    if (N.kind != NodeKind::kDecision || N.street != Street::kRiver) continue;
    const size_t st = size_t(L.strategy_stride(N.player));
    for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy}) {
      const float* r = s.arena().at<float>(L.offset(k, n, rb));
      for (int a = 0; a < N.num_children; ++a)
        for (int i = 0; i < s.num_hands(N.player); ++i) out.push_back(r[size_t(a) * st + size_t(i)]);
    }
  }
  return out;
}

bool cum_nonzero(const CpuSolver& s, int rb) {
  const ActionTree& t = s.tree();
  const TreeLayout& L = s.layout();
  for (uint32_t n = 0; n < t.size(); ++n) {
    const TreeNode& N = t.node(n);
    if (N.kind != NodeKind::kDecision || N.street != Street::kRiver) continue;
    const size_t st = size_t(L.strategy_stride(N.player));
    const float* c = s.arena().at<float>(L.offset(ArrayKind::kCumStrategy, n, rb));
    for (int a = 0; a < N.num_children; ++a)
      for (int i = 0; i < s.num_hands(N.player); ++i)
        if (c[size_t(a) * st + size_t(i)] != 0.f) return true;
  }
  return false;
}

// Multiplies the river instances of board rb by the discounts of iterations [a, e]: regrets by the product of
// alpha (non-negative) or beta (negative), cumulative strategy by the product of gamma.
void discount_river_board(CpuSolver& s, int rb, const DcfrParams& p, uint32_t a, uint32_t e) {
  double pa = 1, pb = 1, pg = 1;
  for (uint32_t m = a; m <= e; ++m) {
    const DiscountFactors f = discount_factors(p, m);
    pa *= f.alpha;
    pb *= f.beta;
    pg *= f.gamma;
  }
  const ActionTree& t = s.tree();
  const TreeLayout& L = s.layout();
  Arena& ar = s.state_arena();
  for (uint32_t n = 0; n < t.size(); ++n) {
    const TreeNode& N = t.node(n);
    if (N.kind != NodeKind::kDecision || N.street != Street::kRiver) continue;
    const size_t st = size_t(L.strategy_stride(N.player));
    float* r = ar.at<float>(L.offset(ArrayKind::kRegret, n, rb));
    float* c = ar.at<float>(L.offset(ArrayKind::kCumStrategy, n, rb));
    for (int a2 = 0; a2 < N.num_children; ++a2)
      for (int i = 0; i < s.num_hands(N.player); ++i) {
        float& rv = r[size_t(a2) * st + size_t(i)];
        rv = float(double(rv) * (std::signbit(rv) ? pb : pa));
        c[size_t(a2) * st + size_t(i)] = float(double(c[size_t(a2) * st + size_t(i)]) * pg);
      }
  }
}

double max_abs_diff(const std::vector<float>& a, const std::vector<float>& b, double* scale) {
  double d = 0, m = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    d = std::max(d, std::fabs(double(a[i]) - double(b[i])));
    m = std::max(m, std::fabs(double(a[i])));
  }
  *scale = m;
  return d;
}

}  // namespace

TEST(solver_pcs_catch_up_discount_is_the_missed_product) {
  // A turn spot drawing 1 of 48 rivers per iteration: a river board's instances are trained about every 48th
  // iteration. When a board drawn at s1 is drawn again at s2 > s1 + 1, the solver folds the discounts of the
  // missed iterations s1 + 1 .. s2 - 1 into iteration s2's. Reference: the same solver stopped before s2, its
  // board rb multiplied explicitly by the product of discount_factors over the missed iterations, stamps
  // reset (set_iterations: nothing owed), then iteration s2. Both must agree to f32 rounding (the strategy is
  // read from positively rescaled regrets), and differ clearly from no catch-up at all. Includes a gap across
  // a power-of-4 average restart (gamma = 0) and the settling after iteration 1 (alpha = 0).
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(pcs_turn_config());
  const auto hands = hands_for(kOop, kIp, board);
  const CpuSolverOptions o = opts(2, 0, 0, 1, 5);
  const int nr = 48, horizon = 300;
  // Drawn iterations per river board: the iterations that changed its rows.
  std::vector<std::vector<uint32_t>> drawn(static_cast<size_t>(nr));
  std::vector<std::vector<float>> before(static_cast<size_t>(nr));
  {
    CpuSolver x(tree, board, hands, o);
    for (int rb = 0; rb < nr; ++rb) before[size_t(rb)] = river_rows(x, rb);
    for (uint32_t it = 0; it < uint32_t(horizon); ++it) {
      x.iterate(1);
      for (int rb = 0; rb < nr; ++rb) {
        auto now = river_rows(x, rb);
        // Iteration 1 also settles the boards drawn at 0 (their cumulative strategy becomes 0); a drawn board
        // gains its current strategy.
        if (now != before[size_t(rb)] && (it != 1 || cum_nonzero(x, rb))) drawn[size_t(rb)].push_back(it);
        before[size_t(rb)] = std::move(now);
      }
    }
  }
  int total = 0;
  for (const auto& d : drawn) total += int(d.size());
  CHECK_EQ(total, horizon);  // one board per iteration

  // Settling after iteration 1 (alpha_1 = 0, gamma_1 = 0): a board drawn at 0 and not at 1 keeps no positive
  // regret and no cumulative strategy; its negative regrets are halved (beta_1 = 0.5).
  int settled = 0;
  {
    CpuSolver x(tree, board, hands, o);
    x.iterate(1);
    x.iterate(1);
    for (int rb = 0; rb < nr; ++rb) {
      const auto& d = drawn[size_t(rb)];
      if (d.empty() || d[0] != 0 || (d.size() > 1 && d[1] == 1)) continue;
      CpuSolver y(tree, board, hands, o);
      y.iterate(1);
      discount_river_board(y, rb, o.dcfr, 1, 1);
      CHECK(river_rows(x, rb) == river_rows(y, rb));
      ++settled;
    }
  }
  CHECK(settled >= 1);

  // Gaps (s1 >= 2): the first one, a long one with no restart inside, one across 64 and one across 256 (gamma
  // restarts).
  struct Gap {
    int rb;
    uint32_t s1, s2;
  };
  std::vector<Gap> gaps;
  auto find_gap = [&](auto pred) {
    for (int rb = 0; rb < nr; ++rb) {
      const auto& d = drawn[size_t(rb)];
      for (size_t j = 1; j < d.size(); ++j)
        if (d[j] > d[j - 1] + 1 && d[j - 1] >= 2 && pred(d[j - 1], d[j]))
          return gaps.push_back({rb, d[j - 1], d[j]});
    }
  };
  find_gap([](uint32_t, uint32_t) { return true; });
  find_gap([](uint32_t a, uint32_t b) { return a > 16 && b < 64 && b - a > 10; });  // no restart inside
  find_gap([](uint32_t a, uint32_t b) { return a > 16 && a < 64 && b > 64 && b < 256; });
  find_gap([](uint32_t a, uint32_t b) { return a > 64 && a < 256 && b > 256; });
  CHECK_EQ(gaps.size(), size_t(4));
  for (const Gap& g : gaps) {
    CpuSolver z(tree, board, hands, o);  // the solver itself: catch-up inside iteration s2
    z.iterate(int(g.s2) + 1);
    CpuSolver y(tree, board, hands, o);  // explicit product, then iteration s2 with nothing owed
    y.iterate(int(g.s2));
    discount_river_board(y, g.rb, o.dcfr, g.s1 + 1, g.s2 - 1);
    y.set_iterations(g.s2);
    y.iterate(1);
    CpuSolver w(tree, board, hands, o);  // no catch-up at all
    w.iterate(int(g.s2));
    w.set_iterations(g.s2);
    w.iterate(1);
    const auto rz = river_rows(z, g.rb), ry = river_rows(y, g.rb), rw = river_rows(w, g.rb);
    double scale = 0;
    const double dy = max_abs_diff(rz, ry, &scale), dw = max_abs_diff(rz, rw, &scale);
    std::printf(
        "    board %d drawn at %u and %u: |solver - explicit| = %.3g, |solver - no catch-up| = %.3g (rows "
        "up to %.3g)\n",
        g.rb, g.s1, g.s2, dy, dw, scale);
    CHECK(dy <= 1e-5 * scale);
    CHECK(dw > 1e-3 * scale);
  }
}

TEST(solver_pcs_set_iterations_rewinds_the_stamps) {
  // Rewinding a sampled solve (set_iterations below the trained count, 0 included) owes no catch-up: the
  // state stays finite and continues.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(pcs_turn_config());
  const auto hands = hands_for(kOop, kIp, board);
  for (const uint32_t t : {0u, 40u}) {
    CpuSolver x(tree, board, hands, opts(2, 0, 0, 3, 9));
    x.iterate(120);
    x.set_iterations(t);
    x.iterate(30);
    const TreeLayout& L = x.layout();
    const size_t off = L.region_offset(ArrayKind::kRegret),
                 n = L.region_bytes(ArrayKind::kRegret) / sizeof(float);
    const float* r = x.arena().at<float>(off);
    double m = 0;
    bool finite = true;
    for (size_t i = 0; i < n; ++i) {
      finite = finite && std::isfinite(r[i]);
      m = std::max(m, std::fabs(double(r[i])));
    }
    CHECK(finite);
    CHECK(m < 1e4 * tree.config().starting_pot);
    CHECK(std::isfinite(x.exploitability()));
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
