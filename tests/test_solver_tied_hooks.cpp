// MC11c's coupling hooks of T0 (gpusolver/solver_tied.hpp; docs/design/mc11c.md §10.2, §10.11 U2 gate 3) on the CPU
// engine:
//   * the split iteration (begin_iteration, train_player(0), train_player(1), end_iteration) with empty hooks, and
//     with hooks that only read, is iterate() bit for bit, at full width and with flop sampling;
//   * set_root_reach with each member's initial weights changes nothing (bit for bit);
//   * root_cfv after a traversal is root_values()' per-hand EV in the engine's units (cfv x N / compatible weight
//     + half the pot) for the same profile (the current strategy of arbitrary tied regrets, written as the average);
//   * root_cfv against a root reach w equals, in the constructed normalization, the root cfv of an engine built with
//     w as its initial weights;
//   * evaluate_player leaves the tables alone; refusals (bad weights, calls outside an iteration).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_tied.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

namespace {

CpuSolverOptions hook_opts(int threads = 0) {
  CpuSolverOptions o;
  o.use_isomorphism = false;
  o.num_threads = threads;
  return o;
}

// Lossy buckets tied across boards: the made-hand rank class (rank / 256), the same map for every board of a street.
constexpr uint32_t kHookBuckets = 256;
void hook_buckets(Street, std::span<const Card> board, std::span<const Hole> hands, uint32_t* out) {
  for (size_t i = 0; i < hands.size(); ++i) {
    std::array<Card, 7> c{};
    c[0] = hands[i].c1;
    c[1] = hands[i].c2;
    bool blocked = false;
    for (size_t j = 0; j < board.size(); ++j) {
      c[2 + j] = board[j];
      blocked |= board[j] == hands[i].c1 || board[j] == hands[i].c2;
    }
    out[i] = blocked ? kNoTiedBucket : uint32_t(evaluate_hand(std::span<const Card>(c.data(), 2 + board.size())) >> 8);
  }
}
constexpr std::array<uint32_t, kNumStreets> kHookNb{kHookBuckets, kHookBuckets, kHookBuckets};

struct HookFlops {
  ActionTree tree{brute_flop_config()};
  std::vector<std::vector<Card>> boards{cards("QsJh2h"), cards("Ks7d3c"), cards("9h8h7h")};
  std::vector<std::array<PrivateHands, 2>> hands;
  HookFlops() {
    for (const auto& b : boards) hands.push_back(hands_for(kBruteFlopOop, kBruteFlopIp, b));
  }
  std::unique_ptr<TiedTrainer> trainer(int per_iteration, uint64_t seed = 3, int resident = 0) {
    TiedOptions o;
    o.flops_per_iteration = per_iteration;
    o.seed = seed;
    o.resident = resident;
    return std::make_unique<TiedTrainer>(
        tree, std::vector<double>{1.0, 2.0, 1.5},
        [this](int f) { return std::make_unique<CpuSolver>(tree, boards[size_t(f)], hands[size_t(f)], hook_opts()); },
        kHookNb, hook_buckets, o);
  }
};

bool same_tables(const TiedTrainer& a, const TiedTrainer& b) {
  return a.regrets() == b.regrets() && a.cumulative() == b.cumulative();
}

// Deterministic pseudo-random tied regrets in [-scale, scale] (some exactly 0: uniform rows).
std::vector<double> some_regrets(const TiedTables& t, uint64_t seed, double scale) {
  std::vector<double> R(t.size);
  uint64_t s = seed;
  for (double& x : R) {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    const uint64_t r = s >> 33;
    x = (r % 7 == 0) ? 0.0 : scale * (double(r % 20001) / 10000.0 - 1.0);
  }
  return R;
}

}  // namespace

TEST(tied_hooks_split_iteration_is_iterate) {
  HookFlops g;
  for (const int per : {0, 2}) {
    auto a = g.trainer(per);
    auto b = g.trainer(per);
    auto c = g.trainer(per);
    a->iterate(6);
    const TiedTrainer::Hooks none;
    // Hooks that only look: before returns true, after reads the root values.
    int reads = 0;
    TiedTrainer::Hooks look;
    look.before = [](int, TiedAccess&) { return true; };
    look.after = [&reads](int, double wt, TiedAccess& acc) {
      CHECK(wt > 0);
      CHECK(!acc.root_cfv(0).empty() || !acc.root_cfv(1).empty());
      ++reads;
    };
    for (int i = 0; i < 6; ++i) {
      b->begin_iteration();
      b->train_player(0, none);
      b->train_player(1, none);
      b->end_iteration();
      c->begin_iteration();
      c->train_player(0, look);
      c->train_player(1, look);
      c->end_iteration();
    }
    std::printf("    %s: %d hook reads\n", per ? "2 flops drawn per iteration" : "full width", reads);
    CHECK(same_tables(*a, *b));
    CHECK(same_tables(*a, *c));
    CHECK_EQ(b->iterations(), uint32_t(6));
    CHECK(reads > 0);
    CHECK_EQ(a->stats().flop_traversals, c->stats().flop_traversals);
  }
}

TEST(tied_hooks_initial_root_reach_changes_nothing) {
  HookFlops g;
  auto a = g.trainer(0);
  auto b = g.trainer(0);
  a->iterate(5);
  for (int i = 0; i < 5; ++i) {
    b->begin_iteration();
    for (int p = 0; p < 2; ++p) {
      TiedTrainer::Hooks h;
      h.before = [&g, p](int f, TiedAccess& acc) {
        acc.set_root_reach(1 - p, g.hands[size_t(f)][size_t(1 - p)].weights);
        acc.set_root_reach(p, g.hands[size_t(f)][size_t(p)].weights);
        return true;
      };
      b->train_player(p, h);
    }
    b->end_iteration();
  }
  CHECK(same_tables(*a, *b));
  // evaluate_player leaves the tables (and the next iterations) alone.
  std::vector<double> sum(2, 0.0);
  for (int p = 0; p < 2; ++p) {
    TiedTrainer::Hooks h;
    h.after = [&sum, p](int, double wt, TiedAccess& acc) {
      for (const float x : acc.root_cfv(p)) sum[size_t(p)] += wt * double(x);
    };
    b->evaluate_player(p, h);
  }
  std::printf("    current-profile root sums: %.6f, %.6f\n", sum[0], sum[1]);
  a->iterate(2);
  b->iterate(2);
  CHECK(same_tables(*a, *b));
  // Refusals.
  bool threw = false;
  try {
    b->train_player(0, TiedTrainer::Hooks{});
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  b->begin_iteration();
  try {
    b->evaluate_player(0, TiedTrainer::Hooks{});
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
  b->end_iteration();
  CpuSolver s(g.tree, g.boards[0], g.hands[0], hook_opts());
  TiedAccess* acc = s.tied_access();
  CHECK(acc != nullptr);
  for (const float bad : {-1.f, std::nanf("")}) {
    std::vector<float> w(size_t(s.num_hands(1)), 1.f);
    w[0] = bad;
    threw = false;
    try {
      acc->set_root_reach(1, w);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
  threw = false;
  try {
    acc->set_root_reach(1, std::vector<float>(size_t(s.num_hands(1)) + 1, 1.f));
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// Hooks::skip skips a member before its engine is acquired: the same tables as before() returning false, no
// build for it under a resident cap, and it does not count as a flop traversal.
TEST(tied_hooks_skip_builds_nothing) {
  HookFlops g;
  auto a = g.trainer(0, 3, 1);  // one engine resident: every member change is a build
  auto b = g.trainer(0, 3, 1);
  const uint64_t a0 = a->stats().builds, b0 = b->stats().builds;
  for (int i = 0; i < 3; ++i) {
    a->begin_iteration();
    b->begin_iteration();
    for (int p = 0; p < 2; ++p) {
      TiedTrainer::Hooks ha, hb;
      ha.before = [](int f, TiedAccess&) { return f != 1; };
      hb.skip = [](int f) { return f == 1; };
      a->train_player(p, ha);
      b->train_player(p, hb);
    }
    a->end_iteration();
    b->end_iteration();
  }
  CHECK(same_tables(*a, *b));
  const uint64_t ba = a->stats().builds - a0, bb = b->stats().builds - b0;
  std::printf("    builds over 3 iterations: before() = false %llu, skip() %llu\n", (unsigned long long)ba,
              (unsigned long long)bb);
  CHECK(bb < ba);
  CHECK_EQ(a->stats().flop_traversals, uint64_t(3 * 2));
  CHECK_EQ(b->stats().flop_traversals, uint64_t(3 * 2));
  // evaluate_player honours skip too.
  std::vector<int> seen;
  TiedTrainer::Hooks h;
  h.skip = [](int f) { return f == 0; };
  h.after = [&seen](int f, double, TiedAccess&) { seen.push_back(f); };
  b->evaluate_player(0, h);
  CHECK(std::find(seen.begin(), seen.end(), 0) == seen.end());
  CHECK_EQ(seen.size(), size_t(2));
}

TEST(tied_hooks_root_cfv_is_root_values) {
  // A flop spot and a turn spot with weighted ranges; arbitrary tied regrets expanded for both players: the current
  // strategy. Its root cfvs (one traversal per player) against root_values() of the same profile written as the
  // average (C = max(R, 0): the same rows after normalization).
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
  };
  const Spot spots[] = {{brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp},
                        {brute_turn_config(), "Ks7s2s5h", kBruteOop, kBruteIp}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    CpuSolver s(tree, board, hands, hook_opts());
    TiedAccess& acc = *s.tied_access();
    const TiedTables T(tree, kHookNb);
    const TiedBuckets ids = make_tied_buckets(s, kHookNb, hook_buckets);
    const std::vector<double> R = some_regrets(T, 11, 50.0);
    std::vector<double> C(R.size());
    for (size_t i = 0; i < R.size(); ++i) C[i] = std::max(float(R[i]), 0.f);
    std::array<std::vector<float>, 2> cfv;
    for (int p = 0; p < 2; ++p) {
      for (int q = 0; q < 2; ++q) acc.expand(q, T, R.data(), ids);
      acc.traverse(p);
      const auto v = acc.root_cfv(p);
      cfv[size_t(p)].assign(v.begin(), v.end());
    }
    acc.write_average(T, C.data(), ids);
    const RootValues rv = s.root_values();
    const double N = s.num_combinations(), half = 0.5 * sp.cfg.starting_pot;
    double worst = 0;
    for (int p = 0; p < 2; ++p) {
      const int o = 1 - p;
      CHECK_EQ(cfv[size_t(p)].size(), size_t(s.num_hands(p)));
      for (int i = 0; i < s.num_hands(p); ++i) {
        double cw = 0;
        for (int j = 0; j < s.num_hands(o); ++j)
          if (!(s.hands(p)[size_t(i)].mask() & s.hands(o)[size_t(j)].mask())) cw += double(hands[size_t(o)].weights[size_t(j)]);
        if (!(cw > 0)) continue;
        const double ev = double(cfv[size_t(p)][size_t(i)]) * N / cw + half;
        worst = std::max(worst, std::fabs(ev - double(rv.ev[size_t(p)][size_t(i)])) / sp.cfg.starting_pot);
      }
    }
    std::printf("    %s: root cfv vs root_values EV: worst difference %.3g pot\n", sp.board, worst);
    CHECK(worst < 2e-6);
  }
}

TEST(tied_hooks_root_reach_is_initial_weights) {
  // The root reach w of player q: p's root cfvs times the engine's N equal those of an engine built with w as q's
  // initial weights (times its own N), for the same tied strategy.
  HookFlops g;
  const auto& board = g.boards[1];
  const auto& hands = g.hands[1];
  CpuSolver a(g.tree, board, hands, hook_opts());
  const TiedTables T(g.tree, kHookNb);
  const TiedBuckets ids = make_tied_buckets(a, kHookNb, hook_buckets);
  const std::vector<double> R = some_regrets(T, 5, 20.0);
  for (int p = 0; p < 2; ++p) {
    const int q = 1 - p;
    std::vector<float> w(size_t(a.num_hands(q)));
    for (size_t i = 0; i < w.size(); ++i) w[i] = 0.05f + float((i * 37) % 19) / 19.f;
    auto hb = hands;
    hb[size_t(q)].weights = w;
    CpuSolver b(g.tree, board, hb, hook_opts());
    TiedAccess& aa = *a.tied_access();
    TiedAccess& ab = *b.tied_access();
    aa.set_root_reach(q, w);
    for (int x = 0; x < 2; ++x) {
      aa.expand(x, T, R.data(), ids);
      ab.expand(x, T, R.data(), ids);
    }
    aa.traverse(p);
    ab.traverse(p);
    const auto ca = aa.root_cfv(p), cb = ab.root_cfv(p);
    CHECK_EQ(ca.size(), cb.size());
    double worst = 0, big = 0;
    for (size_t i = 0; i < ca.size(); ++i) big = std::max(big, std::fabs(double(cb[i]) * b.num_combinations()));
    for (size_t i = 0; i < ca.size(); ++i)
      worst = std::max(worst, std::fabs(double(ca[i]) * a.num_combinations() - double(cb[i]) * b.num_combinations()));
    std::printf("    player %d: root cfv x N against a reach vs initial weights: worst %.3g (largest %.3g)\n", p, worst,
                big);
    CHECK(big > 0);
    CHECK(worst <= 1e-5 * big);
    aa.set_root_reach(q, hands[size_t(q)].weights);  // back to the construction's weights
  }
}
