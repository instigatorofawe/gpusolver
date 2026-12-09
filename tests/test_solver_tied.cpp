// Bucket-tied vector CFR (T0, gpusolver/solver_tied.hpp; docs/design/mc11b.md) on the CPU engine:
//   * identity buckets (every board and hand its own bucket): the exact solver, bit for bit on the first
//     iteration (regrets and cumulative strategy), within rounding after (exploitability, strategies);
//   * buckets tied across suit-isomorphic boards only (the canonical hand index per street): lossless, the
//     engine with suit isomorphism within rounding, converging to the exact equilibrium;
//   * lossy buckets tied across boards (hand-strength classes): converges (the average strategy settles and
//     the real game's exploitability falls from the uniform profile's);
//   * thread-count independence, flop sampling (one flop = full width bitwise; unbiased draws by weight;
//     convergence), engines released and rebuilt (resident cap) change nothing, refusals.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>

#include "gpusolver/hand_eval.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_tied.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

namespace {

TreeConfig tied_turn_config() {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  return c;
}
constexpr const char* kTurnOop = "AA,KK,AK,KQs,T9s,A5s,87s,65s:0.5";
constexpr const char* kTurnIp = "QQ-99,AQ,KJs,76s,A5s,JTs";

CpuSolverOptions cpu_opts(int threads = 0) {
  CpuSolverOptions o;
  o.use_isomorphism = false;
  o.num_threads = threads;
  return o;
}

// One spot's engine factory over `tree` (which must outlive the trainer).
TiedTrainer::Factory cpu_factory(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                                 int threads = 0) {
  return [&tree, board, hands, threads](int) {
    return std::make_unique<CpuSolver>(tree, board, hands, cpu_opts(threads));
  };
}

// The suit-isomorphism class of each (hole, board history) of a solver, with perfect recall (the flop as a
// set, then the turn card, then the river card, in order), renumbered densely: buckets tied across
// isomorphic boards only, which is lossless. (The blueprint's [2,5] river index takes the five board cards as
// a set, so it also ties runouts T-then-R with R-then-T: imperfect recall of the card order, an abstraction.)
TiedBuckets canonical_buckets(const Solver& s, std::array<uint32_t, kNumStreets>& nb) {
  using Key = std::array<uint8_t, 7>;
  std::array<std::map<Key, uint32_t>, kNumStreets> dense;
  auto key_of = [](std::span<const Card> board, Hole h) {
    Key best{};
    best.fill(0xFF);
    std::array<uint8_t, 4> pi{0, 1, 2, 3};
    do {
      Key k{};
      k.fill(0xFE);
      std::array<Card, 3> flop{permute_suit(board[0], pi), permute_suit(board[1], pi), permute_suit(board[2], pi)};
      std::sort(flop.begin(), flop.end());
      for (int i = 0; i < 3; ++i) k[size_t(i)] = flop[size_t(i)];
      for (size_t i = 3; i < board.size(); ++i) k[i] = permute_suit(board[i], pi);
      const Card a = permute_suit(h.c1, pi), b = permute_suit(h.c2, pi);
      k[5] = std::min(a, b);
      k[6] = std::max(a, b);
      best = std::min(best, k);
    } while (std::next_permutation(pi.begin(), pi.end()));
    return best;
  };
  const TreeLayout& L = s.layout();
  for (int si = 0; si < kNumStreets; ++si)
    for (int b = 0; b < L.num_boards(Street(si)); ++b) {
      const BoardInstance& bi = L.board(Street(si), b);
      const CardMask bm = mask_of(std::vector<Card>(bi.cards.begin(), bi.cards.begin() + bi.num_cards));
      for (int p = 0; p < 2; ++p)
        for (const Hole h : s.hands(p))
          if (!(h.mask() & bm))
            dense[size_t(si)].emplace(key_of({bi.cards.data(), bi.num_cards}, h), uint32_t(dense[size_t(si)].size()));
    }
  for (int si = 0; si < kNumStreets; ++si) nb[size_t(si)] = std::max<uint32_t>(1, uint32_t(dense[size_t(si)].size()));
  return make_tied_buckets(s, nb, [&](Street st, std::span<const Card> board, std::span<const Hole> hands, uint32_t* out) {
    const CardMask bm = mask_of(std::vector<Card>(board.begin(), board.end()));
    for (size_t i = 0; i < hands.size(); ++i)
      out[i] = (hands[i].mask() & bm) ? kNoTiedBucket : dense[size_t(street_index(st))].at(key_of(board, hands[i]));
  });
}

// Lossy buckets tied across boards: the made-hand rank class (OMPEval rank / 64) of hole + board, the same
// for every board of a street. kStrengthBuckets per street.
constexpr uint32_t kStrengthBuckets = 1024;
void strength_buckets(Street, std::span<const Card> board, std::span<const Hole> hands, uint32_t* out) {
  for (size_t i = 0; i < hands.size(); ++i) {
    std::array<Card, 7> c{};
    c[0] = hands[i].c1;
    c[1] = hands[i].c2;
    bool blocked = false;
    for (size_t j = 0; j < board.size(); ++j) {
      c[2 + j] = board[j];
      blocked |= board[j] == hands[i].c1 || board[j] == hands[i].c2;
    }
    out[i] = blocked ? kNoTiedBucket : uint32_t(evaluate_hand(std::span<const Card>(c.data(), 2 + board.size())) >> 6);
  }
}

// Max |a - b| over the strategy rows of every decision instance (hands the board blocks excluded).
double max_strategy_diff(const Solver& a, const Solver& b) {
  double m = 0;
  for (const NodeRef r : a.decision_instances()) {
    const int pl = a.tree().node(r.node).player, k = a.tree().node(r.node).num_children, n = a.num_hands(pl);
    const std::vector<float> x = a.average_strategy(r), y = b.average_strategy(r);
    const CardMask bm = [&] {
      const BoardInstance& bi = a.layout().board(a.tree().node(r.node).street, r.board);
      return mask_of(std::vector<Card>(bi.cards.begin(), bi.cards.begin() + bi.num_cards));
    }();
    for (int h = 0; h < n; ++h) {
      if (a.hands(pl)[size_t(h)].mask() & bm) continue;
      for (int i = 0; i < k; ++i) m = std::max(m, std::fabs(double(x[size_t(i) * n + h]) - y[size_t(i) * n + h]));
    }
  }
  return m;
}

// L1 distance between two snapshots of the normalized average strategy tables (summed over node x bucket).
double table_drift(const TiedTables& t, const std::vector<double>& c0, const std::vector<double>& c1) {
  double d = 0;
  for (uint32_t n = 0; n < t.actions.size(); ++n) {
    const int K = t.actions[n];
    for (uint32_t k = 0; K && k < t.buckets[n]; ++k) {
      double s0 = 0, s1 = 0;
      for (int a = 0; a < K; ++a) {
        s0 += c0[t.entry(n, k, a)];
        s1 += c1[t.entry(n, k, a)];
      }
      if (s0 <= 0 || s1 <= 0) continue;
      for (int a = 0; a < K; ++a) d += std::fabs(c0[t.entry(n, k, a)] / s0 - c1[t.entry(n, k, a)] / s1);
    }
  }
  return d;
}

}  // namespace

TEST(tied_identity_first_iteration_is_the_engine_bitwise) {
  // Identity buckets, one iteration from zero regrets: every bucket plays uniform, the instantaneous regret
  // cfv_a - cfv of each (board, hand) is its bucket's whole update (one f32 value summed in f64: exact), and
  // the cumulative strategy is sigma. So R and C equal the engine's regrets and cumulative strategy bit for bit.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(tied_turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  CpuSolver exact(tree, board, hands, cpu_opts());
  exact.iterate(1);
  std::array<uint32_t, kNumStreets> nb{};
  CpuSolver probe(tree, board, hands, cpu_opts());
  std::vector<TiedBuckets> ids{identity_tied_buckets(probe, nb)};
  TiedTrainer t0(tree, {1.0}, cpu_factory(tree, board, hands), nb, ids);
  t0.iterate(1);
  const TiedTables& T = t0.tables();
  const TreeLayout& L = exact.layout();
  int64_t rows = 0, bad = 0;
  for (const NodeRef r : exact.decision_instances()) {
    const TreeNode& N = tree.node(r.node);
    const int pl = N.player, n = exact.num_hands(pl), st = L.strategy_stride(pl);
    const float* reg = exact.arena().at<float>(L.offset(ArrayKind::kRegret, r.node, r.board));
    const float* cum = exact.arena().at<float>(L.offset(ArrayKind::kCumStrategy, r.node, r.board));
    const uint32_t* id = ids[0].row(pl, N.street, r.board, n);
    for (int h = 0; h < n; ++h) {
      if (id[h] == kNoTiedBucket) continue;
      for (int a = 0; a < N.num_children; ++a) {
        ++rows;
        const size_t e = T.entry(r.node, id[h], a);
        bad += float(t0.regrets()[e]) != reg[size_t(a) * st + h] || float(t0.cumulative()[e]) != cum[size_t(a) * st + h];
      }
    }
  }
  CHECK(rows > 1000);
  CHECK_EQ(bad, int64_t(0));
}

TEST(tied_identity_matches_the_exact_solver) {
  // Identity buckets on a turn spot and a flop spot: T0 is the engine's DCFR up to rounding (the engine adds
  // the discounted f32 regret and the instantaneous one in f32, T0 in f64). Exploitability and the average
  // strategies (mapped back to every instance) stay within rounding of the exact solver's.
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    int iters;
  };
  const Spot spots[] = {{tied_turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, 60},
                        {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp, 30}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    CpuSolver exact(tree, board, hands, cpu_opts());
    exact.iterate(sp.iters);
    std::array<uint32_t, kNumStreets> nb{};
    CpuSolver probe(tree, board, hands, cpu_opts());
    std::vector<TiedBuckets> ids{identity_tied_buckets(probe, nb)};  // fills nb first
    TiedTrainer t0(tree, {1.0}, cpu_factory(tree, board, hands), nb, std::move(ids));
    t0.iterate(sp.iters);
    const double pot = sp.cfg.starting_pot;
    const double e_exact = exact.exploitability(), e_tied = t0.exploitability();
    std::printf("    %s: exact %.6f%% pot, T0 identity %.6f%% pot\n", sp.board, 100 * e_exact / pot, 100 * e_tied / pot);
    CHECK_NEAR(e_tied / pot, e_exact / pot, 2e-5);
    // The trainer wrote its average into the member's cumulative rows (exploitability above).
    const double d = max_strategy_diff(t0.solver(0), exact);
    std::printf("    %s: max strategy difference %.3g\n", sp.board, d);
    CHECK(d < 2e-3);
  }
}

TEST(tied_isomorphic_buckets_are_lossless) {
  // A monotone flop: hearts, diamonds and clubs are interchangeable, so turn and river boards (and hands on
  // them) that differ by such a swap are tied by the perfect-recall canonical class. That is lossless: the tied regret is
  // the sum of identical regrets, so T0 follows the engine with suit isomorphism (which merges the same
  // boards) within rounding, and converges to the exact equilibrium.
  const auto board = cards("Ks7s2s");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  CpuSolverOptions iso = cpu_opts();
  iso.use_isomorphism = true;
  CpuSolver exact(tree, board, hands, iso);
  std::array<uint32_t, kNumStreets> nb{};
  CpuSolver probe(tree, board, hands, cpu_opts());
  const TiedBuckets ids = canonical_buckets(probe, nb);
  // Fewer buckets than (board, hand) pairs on the turn and the river: boards are tied.
  CHECK(nb[1] < uint32_t(probe.layout().num_boards(Street::kTurn) * probe.num_hands(0)));
  TiedTrainer t0(tree, {1.0}, cpu_factory(tree, board, hands), nb, {ids});
  const double pot = 100;
  for (const int n : {10, 40, 120}) {
    exact.iterate(n - int(exact.iterations()));
    t0.iterate(n - int(t0.iterations()));
    const double a = 100 * exact.exploitability() / pot, b = t0.exploitability_pct();
    std::printf("    %d iterations: engine (isomorphism) %.6f%% pot, T0 canonical %.6f%% pot\n", n, a, b);
    CHECK_NEAR(b, a, 2e-3 + 0.01 * a);
  }
  CHECK(t0.exploitability_pct() < 0.2);
}

TEST(tied_lossy_buckets_converge) {
  // Hand-strength classes tied across every board of a street (a lossy, imperfect-recall abstraction): the
  // average strategy settles (its change between T and 2T shrinks) and the abstract profile's exploitability in
  // the real game falls far below the uniform profile's.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const std::array<uint32_t, kNumStreets> nb{kStrengthBuckets, kStrengthBuckets, kStrengthBuckets};
  TiedTrainer t0(tree, {1.0}, cpu_factory(tree, board, hands), nb, strength_buckets);
  t0.iterate(1);
  const double e1 = t0.exploitability_pct();
  std::vector<double> drift;
  std::vector<double> prev;
  for (const int n : {25, 50, 100, 200, 400}) {
    t0.iterate(n - int(t0.iterations()));
    if (!prev.empty()) drift.push_back(table_drift(t0.tables(), prev, t0.cumulative()));
    prev = t0.cumulative();
    std::printf("    %d iterations: %.4f%% pot%s\n", n, t0.exploitability_pct(),
                drift.empty() ? "" : (" drift " + std::to_string(drift.back())).c_str());
  }
  const double e_end = t0.exploitability_pct();
  CHECK(e_end < 0.5 * e1);
  CHECK(drift.back() < 0.5 * drift.front());
  for (const double x : t0.regrets()) CHECK(std::isfinite(x));
}

TEST(tied_thread_count_independent) {
  // The contraction's chunks and the apply step do not depend on the pool size: 1 and 5 threads give the same
  // tables bit for bit.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const std::array<uint32_t, kNumStreets> nb{kStrengthBuckets, kStrengthBuckets, kStrengthBuckets};
  TiedTrainer a(tree, {1.0}, cpu_factory(tree, board, hands, 1), nb, strength_buckets);
  TiedTrainer b(tree, {1.0}, cpu_factory(tree, board, hands, 5), nb, strength_buckets);
  a.iterate(12);
  b.iterate(12);
  CHECK(a.regrets() == b.regrets());
  CHECK(a.cumulative() == b.cumulative());
  CHECK_EQ(a.exploitability(), b.exploitability());
}

namespace {

// A three-flop game with one tree and strength buckets tied across the flops.
struct ThreeFlops {
  ActionTree tree{brute_flop_config()};
  std::vector<std::vector<Card>> boards{cards("QsJh2h"), cards("Ks7d3c"), cards("9h8h7h")};
  std::vector<std::array<PrivateHands, 2>> hands;
  std::vector<double> weights;
  ThreeFlops() {
    for (const auto& b : boards) {
      hands.push_back(hands_for(kBruteFlopOop, kBruteFlopIp, b));
      weights.push_back(CpuSolver(tree, b, hands.back(), cpu_opts()).num_combinations());
    }
  }
  TiedTrainer::Factory factory() {
    return [this](int f) { return std::make_unique<CpuSolver>(tree, boards[size_t(f)], hands[size_t(f)], cpu_opts()); };
  }
  std::unique_ptr<TiedTrainer> trainer(int per_iteration, int resident = 0, uint64_t seed = 3) {
    TiedOptions o;
    o.flops_per_iteration = per_iteration;
    o.resident = resident;
    o.seed = seed;
    return std::make_unique<TiedTrainer>(tree, weights, factory(),
                                         std::array<uint32_t, kNumStreets>{kStrengthBuckets, kStrengthBuckets,
                                                                           kStrengthBuckets},
                                         strength_buckets, o);
  }
};

}  // namespace

TEST(tied_flop_sampling) {
  ThreeFlops g;
  // One flop: drawing it every iteration is full width, bit for bit.
  {
    TiedOptions o;
    o.flops_per_iteration = 2;
    TiedTrainer s(g.tree, {1.0}, [&](int) { return std::make_unique<CpuSolver>(g.tree, g.boards[0], g.hands[0], cpu_opts()); },
                  {kStrengthBuckets, kStrengthBuckets, kStrengthBuckets}, strength_buckets, o);
    TiedTrainer f(g.tree, {1.0}, [&](int) { return std::make_unique<CpuSolver>(g.tree, g.boards[0], g.hands[0], cpu_opts()); },
                  {kStrengthBuckets, kStrengthBuckets, kStrengthBuckets}, strength_buckets);
    s.iterate(8);
    f.iterate(8);
    CHECK(s.regrets() == f.regrets());
    CHECK(s.cumulative() == f.cumulative());
  }
  // Draws follow the weights and the seed.
  {
    auto s = g.trainer(1);
    std::vector<int> count(3, 0);
    for (int i = 0; i < 600; ++i) {
      s->iterate(1);
      CHECK_EQ(s->last_draw().size(), size_t(1));
      ++count[size_t(s->last_draw()[0])];
    }
    for (int f = 0; f < 3; ++f) {
      const double p = s->weight(f), se = std::sqrt(p * (1 - p) / 600);
      std::printf("    flop %d: weight %.4f, drawn %.4f\n", f, p, count[size_t(f)] / 600.0);
      CHECK(std::fabs(count[size_t(f)] / 600.0 - p) < 4 * se);
    }
    auto again = g.trainer(1);
    again->iterate(600);
    CHECK(again->regrets() == s->regrets());
    auto other = g.trainer(1, 0, 4);
    other->iterate(600);
    CHECK(other->regrets() != s->regrets());
  }
  // Full width over the three flops and one flop per iteration (3x the iterations for the same flop work)
  // both converge on the coupled game.
  {
    auto fw = g.trainer(0);
    auto fs = g.trainer(1);
    fw->iterate(1);
    const double e1 = fw->exploitability_pct();
    fw->iterate(99);
    fs->iterate(300);
    const double efw = fw->exploitability_pct(), efs = fs->exploitability_pct();
    std::printf("    coupled 3-flop game: 1 it %.4f%%, full width 100 it %.4f%%, sampled 300 draws %.4f%% pot\n",
                e1, efw, efs);
    CHECK(efw < 0.5 * e1);
    CHECK(efs < 0.5 * e1);
    const std::vector<double> per = fw->member_exploitability();
    double sum = 0;
    for (int f = 0; f < 3; ++f) sum += fw->weight(f) * per[size_t(f)];
    CHECK_NEAR(sum, fw->exploitability(), 1e-9);
  }
}

TEST(tied_resident_cap_changes_nothing) {
  // The engines' rows are scratch: with one engine resident (rebuilt whenever another flop is needed) the
  // tables are those of the run that keeps all three, full width and sampled.
  ThreeFlops g;
  for (const int per : {0, 2}) {
    auto all = g.trainer(per);
    auto one = g.trainer(per, 1);
    all->iterate(6);
    one->iterate(6);
    CHECK(all->regrets() == one->regrets());
    CHECK(all->cumulative() == one->cumulative());
    CHECK(one->stats().builds > 3);
    CHECK_EQ(all->exploitability(), one->exploitability());
  }
}

TEST(tied_refusals) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(tied_turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const std::array<uint32_t, kNumStreets> nb{kStrengthBuckets, kStrengthBuckets, kStrengthBuckets};
  auto refused = [&](CpuSolverOptions o, bool lock) {
    try {
      TiedTrainer t(tree, {1.0}, [&, o, lock](int) {
        auto s = std::make_unique<CpuSolver>(tree, board, hands, o);
        if (lock) {
          const NodeRef r = s->decision_instances().front();
          Solver::NodeLock l;
          l.at = r;
          l.strategy.assign(size_t(tree.node(r.node).num_children) * s->num_hands(tree.node(r.node).player), 1.f);
          s->set_locks({l});
        }
        return s;
      }, nb, strength_buckets);
    } catch (const std::logic_error&) {
      return true;
    }
    return false;
  };
  CpuSolverOptions iso = cpu_opts();
  iso.use_isomorphism = true;
  CHECK(refused(iso, false));
  CpuSolverOptions pcs = cpu_opts();
  pcs.sampling.river_cards = 4;
  CHECK(refused(pcs, false));
  CHECK(refused(cpu_opts(), true));
  CHECK(!refused(cpu_opts(), false));
  // Bucket ids outside the street's count, and maps of the wrong shape.
  bool threw = false;
  try {
    TiedTrainer t(tree, {1.0}, cpu_factory(tree, board, hands), {0, 4, 4}, strength_buckets);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    TiedTrainer t(tree, {1.0}, cpu_factory(tree, board, hands), nb, std::vector<TiedBuckets>{TiedBuckets{}});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    TiedTrainer t(tree, {0.0}, cpu_factory(tree, board, hands), nb, strength_buckets);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}
