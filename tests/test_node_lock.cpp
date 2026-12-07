// Node locking (E10, docs/design/v02_e10.md): the regret fix-up on RefSolver and CpuSolver, best responses in
// the constrained game against brute force (the opponent's exploit of a fixed strategy on S1 / S2 included),
// hand-computed best responses at a locked river root, the fixed-point property and the argument checks. The
// hybrid backends run the same checks through tests/hybrid_suite.hpp (host models here and in
// test_hybrid_host.cpp, Metal in test_solver_hybrid.mm, CUDA in tests/cuda/test_cuda_hybrid.cpp).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/hand_categories.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_ref.hpp"
#include "lock_test_util.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

namespace {

CpuSolverOptions lk_cpu(bool iso, int threads = 4) {
  CpuSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  return o;
}
RefSolverOptions lk_ref(bool iso) {
  RefSolverOptions o;
  o.use_isomorphism = iso;
  return o;
}

// The flop spot's lock set: the root (OOP, every hand), IP's first flop decision (every other hand), every
// instance of the first OOP turn decision (every other hand) and every instance of the first IP river decision
// (every hand, a third of them pure).
std::vector<Solver::NodeLock> flop_locks(const Solver& s, uint64_t seed) {
  const ActionTree& t = s.tree();
  uint32_t ip_flop = UINT32_MAX, oop_turn = UINT32_MAX, ip_river = UINT32_MAX;
  for (uint32_t n = 0; n < t.size(); ++n) {
    const TreeNode& N = t.node(n);
    if (N.kind != NodeKind::kDecision) continue;
    if (N.street == Street::kFlop && N.player == 1 && ip_flop == UINT32_MAX) ip_flop = n;
    if (N.street == Street::kTurn && N.player == 0 && oop_turn == UINT32_MAX) oop_turn = n;
    if (N.street == Street::kRiver && N.player == 1 && ip_river == UINT32_MAX) ip_river = n;
  }
  CHECK(ip_flop != UINT32_MAX && oop_turn != UINT32_MAX && ip_river != UINT32_MAX);
  std::vector<Solver::NodeLock> all;
  auto add = [&](std::vector<Solver::NodeLock> v) { all.insert(all.end(), v.begin(), v.end()); };
  add(make_locks(s, [](uint32_t n) { return n == 0; }, nullptr, seed));
  add(make_locks(s, [&](uint32_t n) { return n == ip_flop; }, alternate_hands, seed + 1));
  add(make_locks(s, [&](uint32_t n) { return n == oop_turn; }, alternate_hands, seed + 2));
  add(make_locks(s, [&](uint32_t n) { return n == ip_river; }, nullptr, seed + 3));
  return all;
}

// Locked rows read right after set_locks, then after `iters` more iterations: bitwise the same, and the input
// renormalized. Returns the solver's exploitability at the end.
double check_exact(Solver& s, const std::vector<Solver::NodeLock>& locks, int iters, const char* label) {
  s.set_locks(locks);
  CHECK(s.locked_rows() > 0);
  const LockedView v0 = locked_view(s, locks);
  CHECK(same_floats(v0.avg, v0.cur));  // regrets and cumulative strategy hold the same rows
  const double in0 = lock_input_diff(s, locks);
  s.iterate(iters);
  const LockedView v1 = locked_view(s, locks);
  const double e = s.exploitability();
  std::printf("    %s: %zu locked rows, |lock - input| %.1e, after %d it bitwise %d / %d, expl %.5f\n", label,
              s.locked_rows(), in0, iters, int(same_floats(v0.avg, v1.avg)), int(same_floats(v0.cur, v1.cur)), e);
  CHECK(in0 < 1e-6);
  CHECK(same_floats(v0.avg, v1.avg));
  CHECK(same_floats(v0.cur, v1.cur));
  return e;
}

}  // namespace

TEST(node_lock_rows_stay_exact_cpu_ref) {
  // Flop, turn and river locks with and without isomorphism, whole nodes and hand subsets, pure and mixed rows,
  // across a DCFR restart of the average (iteration 4) and the cumulative strategy's power-of-4 resets.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  for (const bool iso : {false, true}) {
    CpuSolver cpu(tree, board, hands, lk_cpu(iso));
    RefSolver ref(tree, board, hands, lk_ref(iso));
    const auto locks = flop_locks(cpu, 5);
    const double ec = check_exact(cpu, locks, 9, iso ? "cpu iso" : "cpu");
    const double er = check_exact(ref, locks, 9, iso ? "ref iso" : "ref");
    // cpu and ref run the same node arithmetic; terminal sums round differently, and regrets that are 0 in exact
    // arithmetic can take either sign (tests/hybrid_suite.hpp: cpu vs ref ~2e-3 on this flop spot).
    CHECK_NEAR(ec, er, 1e-2 * std::max(er, 1e-3 * tree.config().starting_pot));
    // Unlocked rows still train: the root's IP response is not uniform any more.
    const NodeRef ipr{tree.children(0)[0], 0};
    const std::vector<float> a = cpu.average_strategy(ipr);
    bool moved = false;
    for (float x : a) moved = moved || std::fabs(x - 1.0f / float(tree.node(ipr.node).num_children)) > 1e-3f;
    CHECK(moved);
    // Clearing keeps the rows as a starting point and trains them again.
    cpu.clear_locks();
    CHECK_EQ(cpu.locked_rows(), size_t(0));
    cpu.iterate(3);
    CHECK(!same_floats(locked_view(cpu, locks).avg, locked_view(ref, locks).avg));
  }
}

TEST(node_lock_merge_and_blocked_hands) {
  // Two locks on one instance: the later one wins where both lock; hands blocked by a river board are ignored.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(brute_turn_config());
  const auto hands = hands_for(kBruteOop, kBruteIp, board);
  CpuSolver s(tree, board, hands, lk_cpu(false));
  const NodeRef root{0, 0};
  const int k = tree.node(0).num_children, nh = s.num_hands(0);
  Solver::NodeLock a{root, lock_strategy(k, nh, 1), {}};
  Solver::NodeLock b{root, lock_strategy(k, nh, 2), alternate_hands(0, nh)};
  s.set_locks({a, b});
  CHECK_EQ(s.locked_rows(), size_t(nh));
  const std::vector<float> got = s.average_strategy(root);
  double worst = 0;
  for (int i = 0; i < nh; ++i) {
    const Solver::NodeLock& w = b.hands[size_t(i)] ? b : a;
    double sum = 0;
    for (int x = 0; x < k; ++x) sum += w.strategy[size_t(x) * nh + i];
    for (int x = 0; x < k; ++x)
      worst = std::max(worst, std::fabs(double(got[size_t(x) * nh + i]) - w.strategy[size_t(x) * nh + i] / sum));
  }
  CHECK(worst < 1e-6);
  // A river instance whose card blocks some hands: blocked hands are not locked rows.
  bool seen = false;
  for (const NodeRef r : s.decision_instances()) {
    if (tree.node(r.node).street != Street::kRiver) continue;
    const TreeNode& n = tree.node(r.node);
    const int m = s.num_hands(n.player);
    s.set_locks({{r, lock_strategy(n.num_children, m, 3), {}}});
    const BoardInstance& bi = s.layout().board(Street::kRiver, r.board);
    CardMask bm = 0;
    for (int j = 0; j < bi.num_cards; ++j) bm |= card_bit(bi.cards[j]);
    size_t live = 0;
    for (int i = 0; i < m; ++i) live += (s.hands(n.player)[size_t(i)].mask() & bm) == 0;
    CHECK_EQ(s.locked_rows(), live);
    if (live < size_t(m)) {
      seen = true;
      break;
    }
  }
  CHECK(seen);
}

TEST(node_lock_rejects_bad_locks) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(brute_turn_config());
  const auto hands = hands_for(kBruteOop, kBruteIp, board);
  CpuSolver s(tree, board, hands, lk_cpu(false));
  const int k = tree.node(0).num_children, nh = s.num_hands(0);
  auto throws = [&](std::vector<Solver::NodeLock> l) {
    try {
      s.set_locks(l);
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  std::vector<float> ok = lock_strategy(k, nh, 1);
  CHECK(throws({{{0, 1}, ok, {}}}));                                              // not an instance
  CHECK(throws({{{0, 0}, std::vector<float>(ok.begin(), ok.end() - 1), {}}}));    // wrong size
  CHECK(throws({{{0, 0}, ok, std::vector<uint8_t>(size_t(nh) - 1, 1)}}));         // wrong mask size
  std::vector<float> zero = ok;
  for (int x = 0; x < k; ++x) zero[size_t(x) * nh + 3] = 0.f;
  CHECK(throws({{{0, 0}, zero, {}}}));  // a locked hand without frequency
  std::vector<float> neg = ok;
  neg[5] = -0.5f;
  CHECK(throws({{{0, 0}, neg, {}}}));
  std::vector<float> nan = ok;
  nan[7] = std::nanf("");
  CHECK(throws({{{0, 0}, nan, {}}}));
  uint32_t term = 0;
  while (tree.node(term).kind == NodeKind::kDecision) term = tree.children(term)[0];
  CHECK(throws({{{term, 0}, ok, {}}}));  // not a decision node
  CHECK_EQ(s.locked_rows(), size_t(0));  // a refused set changes nothing
  // zero is fine where the zero row is not locked
  std::vector<uint8_t> mask(size_t(nh), 1);
  mask[3] = 0;
  CHECK(!throws({{{0, 0}, zero, mask}}));
  // Browse-only solvers cannot lock.
  CpuSolverOptions bo = lk_cpu(false);
  bo.browse_only = true;
  CpuSolver b(tree, board, hands, bo);
  bool refused = false;
  try {
    b.set_locks({{{0, 0}, ok, {}}});
  } catch (const std::logic_error&) {
    refused = true;
  }
  CHECK(refused);
}

TEST(node_lock_best_response_matches_brute_force) {
  // The constrained best response (locked rows play the lock) of both players, after training with OOP and IP
  // locks on every street, equals the brute-force evaluator's with the same rows locked, on cpu and ref; the
  // unconstrained brute force is at least as large.
  {
    const auto board = cards("Ks7s2s5h");
    const ActionTree tree(brute_turn_config());
    const auto hands = hands_for(kBruteOop, kBruteIp, board);
    const double pot = tree.config().starting_pot;
    for (const bool use_ref : {false, true}) {
      BruteForce bf(tree, board, hands);
      std::unique_ptr<Solver> s;
      if (use_ref) s = std::make_unique<RefSolver>(tree, board, hands, lk_ref(false));
      else s = std::make_unique<CpuSolver>(tree, board, hands, lk_cpu(false));
      // OOP: the root (alternate hands) and every river decision of OOP; IP: its first turn decision.
      uint32_t ip_turn = UINT32_MAX;
      for (uint32_t n = 0; n < tree.size(); ++n)
        if (tree.node(n).kind == NodeKind::kDecision && tree.node(n).player == 1 && ip_turn == UINT32_MAX) ip_turn = n;
      std::vector<Solver::NodeLock> locks = make_locks(*s, [](uint32_t n) { return n == 0; }, alternate_hands, 21);
      for (auto& l : make_locks(*s, [&](uint32_t n) { return n == ip_turn; }, nullptr, 22)) locks.push_back(l);
      for (auto& l : make_locks(
               *s,
               [&](uint32_t n) { return tree.node(n).street == Street::kRiver && tree.node(n).player == 0; },
               alternate_hands, 23))
        locks.push_back(l);
      s->set_locks(locks);
      s->iterate(25);
      bf.use_profile_of(*s);
      const BruteForce::Result free = bf.evaluate();
      for (const auto& l : locks) {
        std::vector<uint8_t> h = l.hands;
        if (h.empty()) h.assign(size_t(s->num_hands(tree.node(l.at.node).player)), 1);
        bf.lock_rows(l.at, h);
      }
      const BruteForce::Result want = bf.evaluate();
      const auto br = s->best_response_values();
      std::printf("    %s turn: constrained br %.6f / %.6f vs brute force %.6f / %.6f (unconstrained %.6f / %.6f)\n",
                  use_ref ? "ref" : "cpu", br[0], br[1], want.br[0], want.br[1], free.br[0], free.br[1]);
      CHECK_NEAR(br[0], want.br[0], 2e-6 * pot);
      CHECK_NEAR(br[1], want.br[1], 2e-6 * pot);
      CHECK(free.br[0] >= want.br[0] - 1e-9 && free.br[1] >= want.br[1] - 1e-9);
      CHECK(free.br[0] > want.br[0] + 1e-4 * pot);  // the locks do constrain OOP here
    }
  }
}

namespace {

// Locks every instance of every OOP decision node of `s` with a pseudo-random profile (every hand), trains,
// then compares IP's best response with the brute-force exploit of exactly that fixed OOP strategy (given
// to the evaluator directly, not read back from the solver), and OOP's constrained best response with its own
// value (no freedom left).
void opponent_exploit_check(const PfsRef& ref, int iters) {
  const TreeConfig cfg = ref.tree_config();
  const ActionTree tree(cfg);
  const double pot = cfg.starting_pot;
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) hands[size_t(p)] = private_hands(Range::parse(ref.range[size_t(p)]), mask_of(ref.board));
  CpuSolver s(tree, ref.board, hands, lk_cpu(false, 8));
  const auto locks = make_locks(s, [&](uint32_t n) { return tree.node(n).player == 0; }, nullptr, 77, 4);
  s.set_locks(locks);
  s.iterate(iters);
  BruteForce bf(tree, ref.board, hands);
  bf.use_profile_of(s);  // IP's rows (and the structure); OOP's rows are replaced by the input below
  for (const auto& l : locks) {
    const int nh = s.num_hands(0), k = tree.node(l.at.node).num_children;
    std::vector<float> norm(l.strategy.size());
    for (int i = 0; i < nh; ++i) {
      double sum = 0;
      for (int a = 0; a < k; ++a) sum += l.strategy[size_t(a) * nh + i];
      for (int a = 0; a < k; ++a) norm[size_t(a) * nh + i] = float(l.strategy[size_t(a) * nh + i] / sum);
    }
    bf.set_strategy(l.at, norm);
  }
  const BruteForce::Result want = bf.evaluate();
  const auto br = s.best_response_values();
  const auto cur = s.current_values();
  std::printf("    %s: IP best response %.6f vs brute-force exploit %.6f; OOP constrained br %.6f = value %.6f; IP gain "
              "%.4f%% pot after %d it\n",
              ref.spot.c_str(), br[1], want.br[1], br[0], cur[0], 100 * (br[1] - cur[1]) / pot, iters);
  CHECK_NEAR(br[1], want.br[1], 2e-6 * pot);
  CHECK_NEAR(br[0], cur[0], 2e-6 * pot);  // every OOP row locked: OOP's best response is its value
  CHECK(br[1] - cur[1] < 0.02 * pot);     // IP has learned (most of) the exploit
}

}  // namespace

TEST(node_lock_opponent_exploit_matches_brute_force_S1) {
  const std::string path = find_ref("S1");
  if (path.empty()) {
    std::printf("    NOTE: S1.pfsref not found; skipped\n");
    return;
  }
  opponent_exploit_check(read_pfsref(path), 300);
}

TEST(node_lock_opponent_exploit_matches_brute_force_S2) {
  const std::string path = find_ref("S2");
  if (path.empty()) {
    std::printf("    NOTE: S2.pfsref not found (GPUSOLVER_PFS_REF_DIR); skipped\n");
    return;
  }
  opponent_exploit_check(read_pfsref(path), 60);
}

namespace {

// IP's best response to an OOP strategy that is fully determined after IP's action at the node that follows
// OOP's (locked) first action: per IP hand the best of IP's actions, each ending in a known terminal (a fold,
// or a showdown after OOP's locked call), written out from the payoffs and hand ranks (hand_rank, OMPEval),
// independent of the solver's evaluators. OOP plays `first` at the root and calls every raise.
double hand_computed_ip_br(const ActionTree& tree, const std::vector<Card>& board,
                           const std::array<PrivateHands, 2>& hands, int first) {
  const uint32_t ip_node = tree.children(0)[size_t(first)];
  CHECK(tree.node(ip_node).kind == NodeKind::kDecision && tree.node(ip_node).player == 1);
  // The terminal each IP action ends in (OOP's response: call).
  std::vector<uint32_t> term;
  for (const uint32_t c : tree.children(ip_node)) {
    uint32_t n = c;
    while (tree.node(n).kind == NodeKind::kDecision) {
      const auto kids = tree.children(n);
      uint32_t call = UINT32_MAX;
      for (int a = 0; a < tree.node(n).num_children; ++a)
        if (tree.action(n, a).kind == ActionKind::kCall) call = kids[size_t(a)];
      CHECK(call != UINT32_MAX);
      n = call;
    }
    term.push_back(n);
  }
  const CardMask bm = mask_of(board);
  auto rank = [&](const Hole& h) {
    std::vector<Card> c(board);
    c.push_back(h.c1);
    c.push_back(h.c2);
    return hand_rank(std::span<const Card>(c));
  };
  double total = 0, n_comb = 0;
  for (size_t i = 0; i < hands[1].hands.size(); ++i) {
    const Hole hi = hands[1].hands[i];
    if (hi.mask() & bm) continue;
    double W = 0, S = 0;  // compatible OOP weight, and sum of w_j * sign(rank_i - rank_j)
    const uint16_t ri = rank(hi);
    for (size_t j = 0; j < hands[0].hands.size(); ++j) {
      const Hole hj = hands[0].hands[j];
      if (hj.mask() & (hi.mask() | bm)) continue;
      const double w = hands[0].weights[j];
      W += w;
      const uint16_t rj = rank(hj);
      S += w * (ri > rj ? 1.0 : ri < rj ? -1.0 : 0.0);
    }
    double best = -1e300;
    for (const uint32_t t : term) {
      const TreeNode& T = tree.node(t);
      const double v = T.kind == NodeKind::kFold ? -std::fabs(tree.payoff(t, 1)) * W : tree.payoff(t, 1) * S;
      best = std::max(best, v);
    }
    total += hands[1].weights[i] * best;
    n_comb += hands[1].weights[i] * W;
  }
  return total / n_comb;
}

// OOP's locks for hand_computed_ip_br: the root plays action `first` with every hand, and every later OOP
// decision calls.
std::vector<Solver::NodeLock> bet_and_call_locks(const Solver& s, int first) {
  std::vector<Solver::NodeLock> locks;
  const ActionTree& t = s.tree();
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = t.node(r.node);
    if (n.player != 0) continue;
    int a = -1;
    if (r.node == 0) {
      a = first;
    } else {
      for (int x = 0; x < n.num_children; ++x)
        if (t.action(r.node, x).kind == ActionKind::kCall) a = x;
    }
    if (a < 0) continue;
    const int nh = s.num_hands(0);
    std::vector<float> st(size_t(n.num_children) * size_t(nh), 0.f);
    for (int i = 0; i < nh; ++i) st[size_t(a) * nh + i] = 1.f;
    locks.push_back({r, st, {}});
  }
  return locks;
}

}  // namespace

TEST(node_lock_river_root_hand_computed_best_response) {
  // 1. A toy river: OOP AA (a set, 3 combos) and 65s (air, 4 combos) on AhKd7c4s2h, IP KQ (12 combos), pot 100,
  //    one pot-sized bet, no raises. OOP locked to bet everything: IP calls every KQ, winning 150 against air
  //    and losing 150 against the set, so its best response is 12 x (4 - 3) x 150 / (12 x 7) = 21.4286 chips.
  {
    TreeConfig c;
    c.initial_street = Street::kRiver;
    c.starting_pot = 100;
    c.effective_stack = 1000;
    c.add_allin_threshold = 0;
    c.force_allin_threshold = 0;
    c.merging_threshold = 0;
    c.set_sizes(Street::kRiver, BetSizeOptions::parse("100%", ""));
    const ActionTree tree(c);
    const auto board = cards("AhKd7c4s2h");
    const auto hands = hands_for("AA,65s", "KQ", board);
    CHECK_EQ(hands[0].size(), 7);
    CHECK_EQ(hands[1].size(), 12);
    int bet = -1;
    for (int a = 0; a < tree.node(0).num_children; ++a)
      if (tree.action(0, a).kind == ActionKind::kBet) bet = a;
    CHECK(bet >= 0);
    for (const bool use_ref : {false, true}) {
      std::unique_ptr<Solver> s;
      if (use_ref) s = std::make_unique<RefSolver>(tree, board, hands, lk_ref(false));
      else s = std::make_unique<CpuSolver>(tree, board, hands, lk_cpu(false, 1));
      s->set_locks(bet_and_call_locks(*s, bet));
      s->iterate(200);
      const auto br = s->best_response_values();
      const auto cur = s->current_values();
      const double want = 12.0 * 150.0 / 84.0;
      std::printf("    toy river (%s): IP best response %.6f (hand-computed %.6f), IP value %.6f\n",
                  use_ref ? "ref" : "cpu", br[1], want, cur[1]);
      CHECK_NEAR(br[1], want, 1e-5);
      CHECK_NEAR(hand_computed_ip_br(tree, board, hands, bet), want, 1e-9);
      CHECK_NEAR(cur[1], want, 0.01 * want);  // IP has learned to call
      // IP's strategy facing the bet: call with every hand.
      const NodeRef facing{tree.children(0)[size_t(bet)], 0};
      const std::vector<float> st = s->average_strategy(facing);
      int call = -1;
      for (int a = 0; a < tree.node(facing.node).num_children; ++a)
        if (tree.action(facing.node, a).kind == ActionKind::kCall) call = a;
      double min_call = 1;
      for (int i = 0; i < s->num_hands(1); ++i) min_call = std::min(min_call, double(st[size_t(call) * 12 + i]));
      CHECK(min_call > 0.95);
    }
  }
  // 2. S1 (QsJh2h8d3c, pot 200, river bets 33% / 75% and 3x raises): OOP locked to bet 75% with its whole range
  //    and to call every raise. IP's best response is the best of fold, call and its raises per hand, each a
  //    closed form in its hand's showdown sums.
  {
    const std::string path = find_ref("S1");
    if (path.empty()) {
      std::printf("    NOTE: S1.pfsref not found; part 2 skipped\n");
      return;
    }
    const PfsRef ref = read_pfsref(path);
    const ActionTree tree(ref.tree_config());
    std::array<PrivateHands, 2> hands;
    for (int p = 0; p < 2; ++p) hands[size_t(p)] = private_hands(Range::parse(ref.range[size_t(p)]), mask_of(ref.board));
    int bet = -1;
    for (int a = 0; a < tree.node(0).num_children; ++a)
      if (tree.action(0, a).kind == ActionKind::kBet) bet = a;  // the larger bet (sizes ascend)
    CHECK(bet >= 0);
    CpuSolver s(tree, ref.board, hands, lk_cpu(false, 8));
    s.set_locks(bet_and_call_locks(s, bet));
    s.iterate(100);
    const auto br = s.best_response_values();
    const double want = hand_computed_ip_br(tree, ref.board, hands, bet);
    std::printf("    S1 (OOP bets %s, calls raises): IP best response %.6f, hand-computed %.6f\n",
                to_string(tree.action(0, bet)).c_str(), br[1], want);
    CHECK_NEAR(br[1], want, 2e-6 * tree.config().starting_pot);
  }
}

TEST(node_lock_converged_strategy_is_a_fixed_point) {
  // Locking OOP's root at its converged strategy leaves a near-equilibrium: the constrained exploitability right
  // after the lock is at most the free one (OOP's best response only loses options), and stays small while
  // training goes on.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(brute_turn_config());
  const auto hands = hands_for(kBruteOop, kBruteIp, board);
  const double pot = tree.config().starting_pot;
  CpuSolver s(tree, board, hands, lk_cpu(false));
  s.iterate(400);
  const double e0 = s.exploitability();
  const std::vector<float> root = s.average_strategy({0, 0});
  s.set_locks({{{0, 0}, root, {}}});
  const double e1 = s.exploitability();
  s.iterate(100);
  const double e2 = s.exploitability();
  std::printf("    expl %.5f%% pot free, %.5f%% locked at the converged root, %.5f%% after 100 more it\n",
              100 * e0 / pot, 100 * e1 / pot, 100 * e2 / pot);
  CHECK(e1 <= e0 + 1e-6 * pot);
  CHECK(e2 < std::max(2 * e0, 1e-3 * pot));
}

TEST(node_lock_unlocked_sets_strategy_and_evolves) {
  // E10b: locked = false writes a strategy once (cum + CFV-scaled regrets) without holding rows locked.
  // 1. Turn spot on cpu and ref (iso = false, true): right after set_locks, average and current strategies match
  //    the set strategy bitwise, locked_rows() == 0, current_values() and unconstrained best_response_values()
  //    match brute force; after further iterations the unlocked rows evolve.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(brute_turn_config());
  const auto hands = hands_for(kBruteOop, kBruteIp, board);
  const double pot = tree.config().starting_pot;
  for (const bool iso : {false, true}) {
    for (const bool use_ref : {false, true}) {
      std::unique_ptr<Solver> s;
      if (use_ref) s = std::make_unique<RefSolver>(tree, board, hands, lk_ref(iso));
      else s = std::make_unique<CpuSolver>(tree, board, hands, lk_cpu(iso));
      s->iterate(4);  // start from non-zero state
      std::vector<Solver::NodeLock> edits = make_locks(*s, [](uint32_t n) { return n == 0; }, nullptr, 101);
      for (auto& e : make_locks(*s, [&](uint32_t n) { return tree.node(n).street == Street::kRiver && tree.node(n).player == 1; },
                                alternate_hands, 102))
        edits.push_back(std::move(e));
      for (auto& e : edits) e.locked = false;
      s->set_locks(edits);
      CHECK_EQ(s->locked_rows(), size_t(0));
      const LockedView v0 = locked_view(*s, edits);
      CHECK(same_floats(v0.avg, v0.cur));
      CHECK(lock_input_diff(*s, edits) < 1e-6);
      if (!iso) {
        BruteForce bf(tree, board, hands);
        bf.use_profile_of(*s);
        const BruteForce::Result want = bf.evaluate();
        const RootValues rv = s->root_values();
        const auto br = s->best_response_values();
        for (int p = 0; p < 2; ++p) {
          double worst_ev = 0;
          for (size_t i = 0; i < rv.ev[size_t(p)].size(); ++i)
            worst_ev = std::max(worst_ev, std::fabs(double(rv.ev[size_t(p)][i]) - want.ev[size_t(p)][i]));
          CHECK(worst_ev < 2e-5 * pot);
        }
        CHECK_NEAR(br[0], want.br[0], 2e-6 * pot);
        CHECK_NEAR(br[1], want.br[1], 2e-6 * pot);
      }
      s->iterate(12);
      const LockedView v1 = locked_view(*s, edits);
      CHECK_EQ(s->locked_rows(), size_t(0));
      CHECK(!same_floats(v0.avg, v1.avg));
      CHECK(!same_floats(v0.cur, v1.cur));
      double max_move = 0;
      for (size_t i = 0; i < v0.avg.size(); ++i) max_move = std::max(max_move, std::fabs(double(v1.avg[i]) - v0.avg[i]));
      CHECK(max_move > 1e-2);
    }
  }
  // 2. Mixed locked = true and locked = false on the same node: later entry overrides both values and lock state.
  CpuSolver s(tree, board, hands, lk_cpu(false));
  const NodeRef root{0, 0};
  const int k = tree.node(0).num_children, nh = s.num_hands(0);
  const std::vector<uint8_t> alt = alternate_hands(0, nh);
  size_t n_alt = 0;
  for (uint8_t x : alt) n_alt += x != 0;
  Solver::NodeLock a{root, lock_strategy(k, nh, 11), {}, true};
  Solver::NodeLock b{root, lock_strategy(k, nh, 12), alt, false};
  s.set_locks({a, b});
  CHECK_EQ(s.locked_rows(), size_t(nh) - n_alt);
  auto cur_strat = [&](NodeRef at) {
    std::vector<float> out(size_t(k) * size_t(nh));
    s.current_strategy(at, out.data());
    return out;
  };
  const std::vector<float> avg0 = s.average_strategy(root), cur0 = cur_strat(root);
  CHECK(same_floats(avg0, cur0));
  s.iterate(15);
  const std::vector<float> avg1 = s.average_strategy(root), cur1 = cur_strat(root);
  bool unlocked_moved = false;
  for (int i = 0; i < nh; ++i) {
    for (int x = 0; x < k; ++x) {
      const size_t idx = size_t(x) * nh + i;
      if (!alt[size_t(i)]) {
        CHECK(avg1[idx] == avg0[idx]);
        CHECK(cur1[idx] == cur0[idx]);
      } else if (std::fabs(avg1[idx] - avg0[idx]) > 1e-3f) {
        unlocked_moved = true;
      }
    }
  }
  CHECK(unlocked_moved);
  // Reverse order: locked = false first, then locked = true on alt hands.
  a.locked = false;
  b.locked = true;
  s.set_locks({a, b});
  CHECK_EQ(s.locked_rows(), n_alt);
  const std::vector<float> avg2 = s.average_strategy(root);
  s.iterate(15);
  const std::vector<float> avg3 = s.average_strategy(root);
  bool unlocked_moved2 = false;
  for (int i = 0; i < nh; ++i) {
    for (int x = 0; x < k; ++x) {
      const size_t idx = size_t(x) * nh + i;
      if (alt[size_t(i)]) {
        CHECK(avg3[idx] == avg2[idx]);
      } else if (std::fabs(avg3[idx] - avg2[idx]) > 1e-3f) {
        unlocked_moved2 = true;
      }
    }
  }
  CHECK(unlocked_moved2);
}
