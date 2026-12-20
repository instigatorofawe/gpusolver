// Bucket-tied vector CFR (T0, gpusolver/solver_tied.hpp; docs/design/mc11b.md) on the CPU engine:
//   * identity buckets (every board and hand its own bucket): the exact solver, bit for bit on the first
//     iteration (regrets and cumulative strategy), within rounding on the second, converging like it after
//     (DCFR amplifies last-bit differences: the engine does the same against itself);
//   * buckets tied across suit-isomorphic boards only (perfect-recall canonical classes): lossless, converging
//     like the engine with suit isomorphism;
//   * lossy buckets tied across boards (hand-strength classes): converges (the average strategy settles and
//     the real game's exploitability falls from the uniform profile's);
//   * thread-count independence (engines and the trainer's pool), flop sampling (one flop = full width bitwise;
//     a draw's count/m weights = full width with those weights, bitwise; unbiased draws by weight; convergence),
//     engines released and rebuilt (resident cap) change nothing, evaluation under a cap leaves training alone,
//     the stats' units, bucket maps (blocked hands), refusals.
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
#include "gpusolver/thread_pool.hpp"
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

namespace {

// Compares T0's tables with an engine's regret (and cumulative strategy) rows, instance by instance, through
// the identity map: the number of entries, how many differ in f32, and the largest relative regret difference
// |x - y| / (1e-3 + |y|).
struct RowCompare {
  int64_t rows = 0, differ = 0;
  double worst = 0;
};
RowCompare compare_rows(const CpuSolver& exact, const TiedTrainer& t0, const TiedBuckets& ids) {
  const TiedTables& T = t0.tables();
  const TreeLayout& L = exact.layout();
  RowCompare c;
  for (const NodeRef r : exact.decision_instances()) {
    const TreeNode& N = exact.tree().node(r.node);
    const int pl = N.player, n = exact.num_hands(pl), st = L.strategy_stride(pl);
    const float* reg = exact.arena().at<float>(L.offset(ArrayKind::kRegret, r.node, r.board));
    const float* cum = exact.arena().at<float>(L.offset(ArrayKind::kCumStrategy, r.node, r.board));
    const uint32_t* id = ids.row(pl, N.street, r.board, n);
    for (int h = 0; h < n; ++h) {
      if (id[h] == kNoTiedBucket) continue;
      for (int a = 0; a < N.num_children; ++a) {
        ++c.rows;
        const size_t e = T.entry(r.node, id[h], a);
        const double x = t0.regrets()[e], y = reg[size_t(a) * st + h];
        c.differ += float(x) != float(y) || float(t0.cumulative()[e]) != cum[size_t(a) * st + h];
        c.worst = std::max(c.worst, std::fabs(x - y) / (1e-3 + std::fabs(y)));
      }
    }
  }
  return c;
}

}  // namespace

TEST(tied_identity_matches_the_engine) {
  // Identity buckets (every (board, hand) its own bucket) on a turn spot and a flop spot.
  //  * Iteration 1 from zero regrets: every bucket plays uniform, a bucket's whole update is one f32
  //    instantaneous regret cfv_a - cfv (summed in f64: exact) and the cumulative strategy is sigma, so R and C
  //    are the engine's rows bit for bit.
  //  * Iteration 2: equal up to rounding (the engine forms (r * alpha + cfv_a) - cfv in f32, T0 r * alpha +
  //    (cfv_a - cfv) in f64).
  //  * After that DCFR itself amplifies last-bit differences (a regret that rounds to 0 in one and stays
  //    +-1e-9 in the other switches a hand between uniform and pure): the engine against itself with every
  //    regret moved by one ulp after iteration 1 differs by up to 100% per regret from iteration 3 and
  //    reaches 0.40 vs 0.46% pot (turn spot) / 0.20 vs 0.33% pot (flop spot) at 60 iterations. So from there
  //    T0 is held to the engine's convergence, not its trajectory.
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
  };
  const Spot spots[] = {{tied_turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp},
                        {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    CpuSolver exact(tree, board, hands, cpu_opts());
    std::array<uint32_t, kNumStreets> nb{};
    CpuSolver probe(tree, board, hands, cpu_opts());
    const TiedBuckets ids = identity_tied_buckets(probe, nb);  // fills nb first
    TiedTrainer t0(tree, {1.0}, cpu_factory(tree, board, hands), nb, std::vector<TiedBuckets>{ids});
    exact.iterate(1);
    t0.iterate(1);
    const RowCompare c1 = compare_rows(exact, t0, ids);
    exact.iterate(1);
    t0.iterate(1);
    const RowCompare c2 = compare_rows(exact, t0, ids);
    std::printf("    %s: iteration 1: %lld of %lld entries differ; iteration 2: worst relative regret difference %.3g\n",
                sp.board, (long long)c1.differ, (long long)c1.rows, c2.worst);
    CHECK(c1.rows > 1000);
    CHECK_EQ(c1.differ, int64_t(0));
    CHECK(c2.worst < 1e-5);
    exact.iterate(58);
    t0.iterate(58);
    const double pot = sp.cfg.starting_pot;
    const double e_exact = 100 * exact.exploitability() / pot, e_tied = 100 * t0.exploitability() / pot;
    std::printf("    %s: 60 iterations: engine %.6f%% pot, T0 identity %.6f%% pot\n", sp.board, e_exact, e_tied);
    CHECK(e_tied < 2 * e_exact);
    CHECK(e_exact < 2 * e_tied);
    CHECK(e_tied < 1.0);
  }
}

TEST(tied_isomorphic_buckets_are_lossless) {
  // A monotone flop: hearts, diamonds and clubs are interchangeable, so turn and river boards (and hands on
  // them) that differ by such a swap are tied by the perfect-recall canonical class. That is lossless (a tied
  // regret is the sum of regrets equal by symmetry): T0 converges like the engine with suit isomorphism
  // (which merges the same boards; the trajectories differ by rounding, see tied_identity_matches_the_engine).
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
  CHECK(nb[2] < uint32_t(probe.layout().num_boards(Street::kRiver) * probe.num_hands(0)));
  TiedTrainer t0(tree, {1.0}, cpu_factory(tree, board, hands), nb, std::vector<TiedBuckets>{ids});
  const double pot = 100;
  for (const int n : {10, 40, 120}) {
    exact.iterate(n - int(exact.iterations()));
    t0.iterate(n - int(t0.iterations()));
    const double a = 100 * exact.exploitability() / pot, b = t0.exploitability_pct();
    std::printf("    %d iterations: engine (isomorphism) %.6f%% pot, T0 canonical %.6f%% pot\n", n, a, b);
    CHECK(b < 2 * a + 1e-3);
    CHECK(a < 2 * b + 1e-3);
  }
  CHECK(t0.exploitability_pct() < 0.1);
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
  // The contraction's chunks and the apply step do not depend on the pool sizes: engines and trainer pool with
  // 1 and with 5 threads give the same tables bit for bit. TiedOptions::num_threads sizes the trainer's pool.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const std::array<uint32_t, kNumStreets> nb{kStrengthBuckets, kStrengthBuckets, kStrengthBuckets};
  TiedOptions one, five;
  one.num_threads = 1;
  five.num_threads = 5;
  TiedTrainer a(tree, {1.0}, cpu_factory(tree, board, hands, 1), nb, strength_buckets, one);
  TiedTrainer b(tree, {1.0}, cpu_factory(tree, board, hands, 5), nb, strength_buckets, five);
  CHECK_EQ(a.num_threads(), 1);
  CHECK_EQ(b.num_threads(), 5);
  CHECK_EQ(TiedTrainer(tree, {1.0}, cpu_factory(tree, board, hands, 1), nb, strength_buckets).num_threads(),
           default_thread_count());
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
  // The engines of `members` (flop indices; all three when empty) with these weights, full width.
  std::unique_ptr<TiedTrainer> subset(std::vector<int> members, std::vector<double> w) {
    return std::make_unique<TiedTrainer>(
        tree, std::move(w),
        [this, members](int i) {
          const size_t f = size_t(members[size_t(i)]);
          return std::make_unique<CpuSolver>(tree, boards[f], hands[f], cpu_opts());
        },
        std::array<uint32_t, kNumStreets>{kStrengthBuckets, kStrengthBuckets, kStrengthBuckets}, strength_buckets);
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
  // Several flops drawn: a flop drawn c of m times enters the update with weight c / m. The first iteration of
  // a draw of 4 from the three flops with at least two distinct flops (weights 1/4, 2/4 or 3/4, exact in f64)
  // equals, bit for bit, a full-width iteration over the drawn flops with those weights; a weight of c instead
  // of c / m (or c / m not renormalized) would scale the update.
  {
    int found = 0;
    for (uint64_t seed = 1; seed <= 64 && found < 2; ++seed) {
      auto s = g.trainer(4, 0, seed);
      s->iterate(1);
      std::vector<int> count(3, 0);
      for (const int f : s->last_draw()) ++count[size_t(f)];
      std::vector<int> members;
      std::vector<double> w;
      for (int f = 0; f < 3; ++f)
        if (count[size_t(f)]) {
          members.push_back(f);
          w.push_back(count[size_t(f)] / 4.0);
        }
      if (members.size() < 2) continue;
      ++found;
      std::printf("    seed %llu: draw counts %d %d %d of 4\n", (unsigned long long)seed, count[0], count[1], count[2]);
      auto ref = g.subset(members, w);
      for (size_t i = 0; i < w.size(); ++i) CHECK_EQ(ref->weight(int(i)), w[i]);
      ref->iterate(1);
      CHECK(s->regrets() == ref->regrets());
      CHECK(s->cumulative() == ref->cumulative());
      // One flop-iteration per distinct flop trained.
      CHECK_EQ(s->stats().flop_traversals, uint64_t(members.size()));
    }
    CHECK_EQ(found, 2);
  }
  // Draws follow the weights and the seed. The draw is the trainer's (weights and seed), whatever its members: here
  // one river board per flop (the flop with a turn and a river) on a river tree, the three flops' weights; a river
  // member iterates many times faster than a flop game, and the draws are those of the flop games.
  {
    TreeConfig rc;
    rc.initial_street = Street::kRiver;
    rc.starting_pot = 100;
    rc.effective_stack = 400;
    rc.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
    const ActionTree river_tree(rc);
    std::vector<std::vector<Card>> rivers;
    std::vector<std::array<PrivateHands, 2>> river_hands;
    for (const char* b : {"QsJh2h5c3d", "Ks7d3c5h2s", "9h8h7h2s4c"}) {
      rivers.push_back(cards(b));
      river_hands.push_back(hands_for(kBruteFlopOop, kBruteFlopIp, rivers.back()));
    }
    auto trainer = [&](uint64_t seed) {
      TiedOptions o;
      o.flops_per_iteration = 1;
      o.seed = seed;
      return std::make_unique<TiedTrainer>(
          river_tree, g.weights,
          [&](int f) { return std::make_unique<CpuSolver>(river_tree, rivers[size_t(f)], river_hands[size_t(f)], cpu_opts()); },
          std::array<uint32_t, kNumStreets>{kStrengthBuckets, kStrengthBuckets, kStrengthBuckets}, strength_buckets, o);
    };
    auto s = trainer(3);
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
    auto again = trainer(3);
    again->iterate(600);
    CHECK(again->regrets() == s->regrets());
    auto other = trainer(4);
    other->iterate(600);
    CHECK(other->regrets() != s->regrets());
  }
  // Full width over the three flops and one flop per iteration (3x the iterations for the same flop work)
  // both converge on the coupled game (to about a third of iteration 1's exploitability by 20 iterations / 60
  // draws; no lower by 100 / 300).
  {
    auto fw = g.trainer(0);
    auto fs = g.trainer(1);
    fw->iterate(1);
    const double e1 = fw->exploitability_pct();
    fw->iterate(19);
    fs->iterate(60);
    const double efw = fw->exploitability_pct(), efs = fs->exploitability_pct();
    std::printf("    coupled 3-flop game: 1 it %.4f%%, full width 20 it %.4f%%, sampled 60 draws %.4f%% pot\n",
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

TEST(tied_evaluation_leaves_training_alone) {
  // Under a resident cap, exploitability() builds the flops that are not resident in a borrowed slot and puts
  // the borrowed engine back: training's builds, its resident set and its tables are those of a run that never
  // evaluates; the evaluation's builds are counted apart. The stats count flop-iterations (an exact engine's
  // unit): K per full-width iteration.
  ThreeFlops g;
  for (const int per : {0, 2}) {
    auto quiet = g.trainer(per, 1);
    auto eval = g.trainer(per, 1);
    double e = 0;
    for (int i = 0; i < 4; ++i) {
      quiet->iterate(2);
      eval->iterate(2);
      const size_t bytes = eval->memory_bytes();
      e = eval->exploitability();
      CHECK_EQ(eval->memory_bytes(), bytes);  // the same engines resident, the same bucket maps kept
    }
    CHECK(quiet->regrets() == eval->regrets());
    CHECK(quiet->cumulative() == eval->cumulative());
    CHECK_EQ(eval->stats().builds, quiet->stats().builds);
    CHECK_EQ(quiet->stats().eval_builds, uint64_t(0));
    CHECK_EQ(eval->stats().eval_builds, uint64_t(4 * 3));  // per evaluation: 2 cold flops + the lent engine
    CHECK(eval->stats().eval_build_s > 0);
    CHECK_EQ(e, quiet->exploitability());
    if (per == 0) CHECK_EQ(quiet->stats().flop_traversals, uint64_t(8 * 3));
  }
  // All resident: evaluation builds nothing.
  auto all = g.trainer(0);
  all->iterate(1);
  all->exploitability();
  CHECK_EQ(all->stats().builds, uint64_t(3));
  CHECK_EQ(all->stats().eval_builds, uint64_t(0));
  CHECK_EQ(all->stats().flop_traversals, uint64_t(3));
}

TEST(tied_bucket_map_blocked_hands) {
  // make_tied_buckets: a hand its board blocks gets kNoTiedBucket whatever the function returns; an unblocked
  // hand with an id outside the street's count (kNoTiedBucket included) is refused.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(tied_turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const CpuSolver s(tree, board, hands, cpu_opts());
  const std::array<uint32_t, kNumStreets> nb{8, 8, 8};
  const TiedBuckets ids = make_tied_buckets(s, nb, [](Street, std::span<const Card>, std::span<const Hole> hs,
                                                      uint32_t* out) { std::fill(out, out + hs.size(), 5u); });
  const TreeLayout& L = s.layout();
  int64_t blocked = 0, open = 0;
  for (const Street st : {Street::kTurn, Street::kRiver})
    for (int b = 0; b < L.num_boards(st); ++b) {
      const BoardInstance& bi = L.board(st, b);
      const CardMask bm = mask_of(std::vector<Card>(bi.cards.begin(), bi.cards.begin() + bi.num_cards));
      for (int p = 0; p < 2; ++p) {
        const uint32_t* row = ids.row(p, st, b, s.num_hands(p));
        for (int h = 0; h < s.num_hands(p); ++h) {
          const bool blk = (s.hands(p)[size_t(h)].mask() & bm) != 0;
          CHECK_EQ(row[h], blk ? kNoTiedBucket : 5u);
          (blk ? blocked : open) += 1;
        }
      }
    }
  CHECK(blocked > 0);
  CHECK(open > 0);
  for (const uint32_t bad : {8u, kNoTiedBucket}) {
    bool threw = false;
    try {
      make_tied_buckets(s, nb, [bad](Street, std::span<const Card>, std::span<const Hole> hs, uint32_t* out) {
        std::fill(out, out + hs.size(), bad);
      });
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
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

TEST(tied_averaging_modes_converge_and_deterministic) {
  // Non-restarted averaging modes (kLinear, kDcfrWeighted, kReachWeighted) avoid the power-of-4 restart spike
  // at t = 64 (visible right after iteration 64 -> 65), beat kLegacyUnweighted at t = 65, and are bitwise
  // deterministic across thread counts.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const std::array<uint32_t, kNumStreets> nb{kStrengthBuckets, kStrengthBuckets, kStrengthBuckets};

  auto run_mode = [&](TiedAverageMode mode, double gamma, bool reset_p4, int threads) {
    TiedOptions o;
    o.average_mode = mode;
    o.dcfr.gamma = gamma;
    o.dcfr.reset_at_powers_of_4 = reset_p4;
    o.num_threads = threads;
    return std::make_unique<TiedTrainer>(tree, std::vector<double>{1.0}, cpu_factory(tree, board, hands, threads), nb,
                                         strength_buckets, o);
  };

  auto legacy = run_mode(TiedAverageMode::kLegacyUnweighted, 3.0, true, 4);
  auto linear = run_mode(TiedAverageMode::kLinear, 2.0, false, 4);
  auto dcfr = run_mode(TiedAverageMode::kDcfrWeighted, 2.0, false, 4);
  auto reach = run_mode(TiedAverageMode::kReachWeighted, 2.0, false, 4);

  legacy->iterate(64);
  linear->iterate(64);
  dcfr->iterate(64);
  reach->iterate(64);
  const double leg64 = legacy->exploitability_pct();
  const double lin64 = linear->exploitability_pct();
  const double dcfr64 = dcfr->exploitability_pct();
  const double rch64 = reach->exploitability_pct();

  // Iteration 65 (t = 64): legacy restarts its cumulative strategy to the single iterate sigma_64.
  legacy->iterate(1);
  linear->iterate(1);
  dcfr->iterate(1);
  reach->iterate(1);
  const double leg65 = legacy->exploitability_pct();
  const double lin65 = linear->exploitability_pct();
  const double dcfr65 = dcfr->exploitability_pct();
  const double rch65 = reach->exploitability_pct();

  std::printf("    t=64 -> 65 (%% pot): legacy %.4f -> %.4f, linear %.4f -> %.4f, dcfr %.4f -> %.4f, reach %.4f -> %.4f\n",
              leg64, leg65, lin64, lin65, dcfr64, dcfr65, rch64, rch65);
  CHECK(lin65 < leg65);
  CHECK(dcfr65 < leg65);
  CHECK(rch65 < leg65);
  // Non-restarted modes do not jump across the power-of-4 boundary.
  CHECK(lin65 <= lin64 * 1.05 + 1e-3);
  CHECK(dcfr65 <= dcfr64 * 1.05 + 1e-3);
  CHECK(rch65 <= rch64 * 1.05 + 1e-3);

  // Thread-count determinism (1 vs 5 threads) for all three new modes.
  for (const TiedAverageMode mode :
       {TiedAverageMode::kLinear, TiedAverageMode::kDcfrWeighted, TiedAverageMode::kReachWeighted}) {
    auto t1 = run_mode(mode, 2.0, false, 1);
    auto t5 = run_mode(mode, 2.0, false, 5);
    t1->iterate(12);
    t5->iterate(12);
    CHECK(t1->regrets() == t5->regrets());
    CHECK(t1->cumulative() == t5->cumulative());
    CHECK_EQ(t1->exploitability(), t5->exploitability());
  }

  // Hooks::own_root_reach: passing the solver's own initial weights matches default bitwise; custom weights differ.
  {
    auto def = run_mode(TiedAverageMode::kReachWeighted, 2.0, false, 2);
    auto same = run_mode(TiedAverageMode::kReachWeighted, 2.0, false, 2);
    auto custom = run_mode(TiedAverageMode::kReachWeighted, 2.0, false, 2);
    std::array<std::vector<float>, 2> skewed;
    for (int p = 0; p < 2; ++p) {
      skewed[size_t(p)].resize(hands[size_t(p)].weights.size());
      for (size_t i = 0; i < skewed[size_t(p)].size(); ++i)
        skewed[size_t(p)][i] = (i % 3 == 0) ? 0.0f : float(1 + (i % 5));
    }
    def->iterate(6);
    for (int it = 0; it < 6; ++it) {
      same->begin_iteration();
      custom->begin_iteration();
      for (int p = 0; p < 2; ++p) {
        TiedTrainer::Hooks hs;
        hs.own_root_reach = [&hands](int, int pl) -> std::span<const float> { return hands[size_t(pl)].weights; };
        same->train_player(p, hs);
        TiedTrainer::Hooks hc;
        hc.own_root_reach = [&skewed](int, int pl) -> std::span<const float> { return skewed[size_t(pl)]; };
        custom->train_player(p, hc);
      }
      same->end_iteration();
      custom->end_iteration();
    }
    CHECK(def->regrets() == same->regrets());
    CHECK(def->cumulative() == same->cumulative());
    CHECK(def->regrets() == custom->regrets());      // own_root_reach only affects average weights, not regrets
    CHECK(def->cumulative() != custom->cumulative());
  }
}
