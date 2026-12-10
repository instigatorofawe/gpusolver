// E2 / contract C5 numbers: ValueEvaluator (include/gpusolver/node_values.hpp) against an independent
// brute-force evaluator over hand pairs, at every flop / turn node instance and at river instances of small
// river, turn and flop spots; root values against Solver::root_values(); capture (CpuSolver / HybridSolver
// average_cfv) against the generic evaluator; the EV identities of docs/design/nodeview.md §5.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../solver_test_util.hpp"
#include "../test_data.hpp"
#include "../test_framework.hpp"
#include "gpusolver/node_values.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_ref.hpp"
#include "gpusolver/solver_hybrid.hpp"  // GPUSOLVER_HAS_GPU_DEVICE

namespace gs::test {
namespace {

// Brute force over hand pairs: for hand i of seat s at a node instance, the opponent's hands j (compatible
// with i and the board) weighted by their reach along the path, and per pair the exact recursive value of
// the subtree (strategies from the solver, every runout card dealt with probability 1 / (cards left given
// both hands)). Built only from Solver::path / find / average_strategy, the tree and the layout's boards.
class PairBruteForce {
 public:
  explicit PairBruteForce(Solver& s) : s_(s), tree_(s.tree()), L_(s.layout()) {}

  struct Out {
    std::vector<double> ev, equity, matchups;
    std::vector<double> action_ev;  // actor only
    std::vector<double> reach;
  };

  Out evaluate(NodeRef at, int seat) {
    Out out;
    const int o = 1 - seat;
    const std::vector<NodeRef> chain = path_chain(at);
    std::array<std::vector<double>, 2> reach;
    for (int p = 0; p < 2; ++p) {
      reach[p].assign(s_.initial_weights(p).begin(), s_.initial_weights(p).end());
      for (size_t k = 0; k + 1 < chain.size(); ++k) {
        const TreeNode& N = tree_.node(chain[k].node);
        if (N.kind != NodeKind::kDecision || N.player != p) continue;
        const auto kids = tree_.children(chain[k].node);
        int a = 0;
        while (kids[size_t(a)] != chain[k + 1].node) ++a;
        const auto& st = strat(chain[k]);
        for (size_t i = 0; i < reach[p].size(); ++i) reach[p][i] *= st[size_t(a) * reach[p].size() + i];
      }
    }
    const CardMask bm = board_mask(at);
    const auto& H = s_.hands(seat);
    const auto& O = s_.hands(o);
    const TreeNode& N = tree_.node(at.node);
    const bool actor = N.kind == NodeKind::kDecision && N.player == seat;
    const double base = 0.5 * tree_.config().starting_pot + N.commit[seat];
    out.ev.assign(H.size(), 0.0);
    out.equity.assign(H.size(), 0.0);
    out.matchups.assign(H.size(), 0.0);
    out.reach = reach[seat];
    if (actor) out.action_ev.assign(size_t(N.num_children) * H.size(), 0.0);
    for (size_t i = 0; i < H.size(); ++i) {
      if (H[i].mask() & bm) {
        out.reach[i] = 0;
        continue;
      }
      double num = 0, den = 0, eq = 0;
      std::vector<double> act(N.num_children, 0.0);
      for (size_t j = 0; j < O.size(); ++j) {
        if ((O[j].mask() & bm) || (O[j].mask() & H[i].mask()) || reach[o][j] == 0) continue;
        const double r = reach[o][j];
        den += r;
        num += r * value(at.node, at.board, bm, seat, int(i), int(j));
        eq += r * equity(bm, seat, int(i), int(j));
        if (actor)
          for (int a = 0; a < N.num_children; ++a)
            act[size_t(a)] += r * value(tree_.children(at.node)[size_t(a)], at.board, bm, seat, int(i), int(j));
      }
      out.matchups[i] = den;
      if (den > 0) {
        out.ev[i] = num / den + base;
        out.equity[i] = eq / den;
        if (actor)
          for (int a = 0; a < N.num_children; ++a) out.action_ev[size_t(a) * H.size() + i] = act[size_t(a)] / den + base;
      }
    }
    return out;
  }

 private:
  std::vector<NodeRef> path_chain(NodeRef at) const {
    std::vector<NodeRef> chain;
    const std::string p = s_.path(at);
    chain.push_back({0, 0});
    if (p == "-") return chain;
    size_t pos = 0;
    while (pos <= p.size()) {
      const size_t end = std::min(p.find('/', pos), p.size());
      chain.push_back(*s_.find(p.substr(0, end)));
      pos = end + 1;
    }
    CHECK(chain.back() == at);
    return chain;
  }
  CardMask board_mask(NodeRef at) const {
    const BoardInstance& bi = L_.board(tree_.node(at.node).street, at.board);
    CardMask m = 0;
    for (int k = 0; k < bi.num_cards; ++k) m |= card_bit(bi.cards[k]);
    return m;
  }
  const std::vector<float>& strat(NodeRef at) {
    auto it = strat_.find({at.node, at.board});
    if (it == strat_.end()) it = strat_.emplace(std::make_pair(at.node, at.board), s_.average_strategy(at)).first;
    return it->second;
  }
  int child_board(Street s, int b, Card c) const {
    const auto [b0, b1] = L_.child_boards(s, b);
    for (int cb = b0; cb < b1; ++cb) {
      const BoardInstance& bi = L_.board(Street(int(s) + 1), cb);
      if (bi.cards[bi.num_cards - 1] == c) return cb;
    }
    return -1;
  }
  int rank(CardMask board, int seat, int h) {
    auto it = ranks_.find(board);
    if (it == ranks_.end()) {
      std::array<Card, 5> b{};
      int k = 0;
      for (int c = 0; c < kNumCards; ++c)
        if (board & card_bit(Card(c))) b[size_t(k++)] = Card(c);
      it = ranks_.emplace(board, std::make_unique<RiverTerminalIndex>(s_.hands(0), s_.hands(1),
                                                                      std::vector<std::array<Card, 5>>{b}))
               .first;
    }
    return seat == 0 ? it->second->trav_rank(0, h) : it->second->opp_rank(0, h);
  }
  // Value for seat (hand i) against the opponent's hand j below (node, board instance), chips relative to
  // half the starting pot.
  double value(uint32_t node, int inst, CardMask board, int seat, int i, int j) {
    const TreeNode& N = tree_.node(node);
    const int o = 1 - seat;
    switch (N.kind) {
      case NodeKind::kFold:
        return tree_.payoff(node, seat);
      case NodeKind::kShowdown: {
        const int ri = rank(board, seat, i), rj = rank(board, o, j);
        return tree_.payoff(node, seat) * (ri > rj ? 1.0 : ri < rj ? -1.0 : 0.0);
      }
      case NodeKind::kChance: {
        const CardMask used = board | s_.hands(seat)[size_t(i)].mask() | s_.hands(o)[size_t(j)].mask();
        double sum = 0;
        int n = 0;
        for (int c = 0; c < kNumCards; ++c) {
          if (used & card_bit(Card(c))) continue;
          const int cb = child_board(N.street, inst, Card(c));
          CHECK(cb >= 0);
          sum += value(tree_.children(node)[0], cb, board | card_bit(Card(c)), seat, i, j);
          ++n;
        }
        CHECK_EQ(n, kNumCards - std::popcount(board) - 4);
        return sum / n;
      }
      case NodeKind::kDecision: {
        const int actor = N.player;
        const int h = actor == seat ? i : j;
        const auto& st = strat({node, inst});
        const size_t na = s_.hands(actor).size();
        double v = 0;
        for (int a = 0; a < N.num_children; ++a)
          v += st[size_t(a) * na + size_t(h)] * value(tree_.children(node)[size_t(a)], inst, board, seat, i, j);
        return v;
      }
    }
    return 0;
  }
  // Showdown share of hand i against j over every runout of `board`.
  double equity(CardMask board, int seat, int i, int j) {
    const int o = 1 - seat;
    if (std::popcount(board) == 5) {
      const int ri = rank(board, seat, i), rj = rank(board, o, j);
      return ri > rj ? 1.0 : ri < rj ? 0.0 : 0.5;
    }
    const CardMask used = board | s_.hands(seat)[size_t(i)].mask() | s_.hands(o)[size_t(j)].mask();
    double sum = 0;
    int n = 0;
    for (int c = 0; c < kNumCards; ++c) {
      if (used & card_bit(Card(c))) continue;
      sum += equity(board | card_bit(Card(c)), seat, i, j);
      ++n;
    }
    return sum / n;
  }

  Solver& s_;
  const ActionTree& tree_;
  const TreeLayout& L_;
  std::map<std::pair<uint32_t, int>, std::vector<float>> strat_;
  std::map<CardMask, std::unique_ptr<RiverTerminalIndex>> ranks_;
};

struct Spot {
  std::unique_ptr<ActionTree> tree;
  std::vector<Card> board;
  std::array<PrivateHands, 2> hands;
};

Spot river_spot() {
  Spot s;
  s.board = cards("QsJh2h8d3c");
  TreeConfig c = river_config(100, 200, "50%,100%", "2x");
  s.tree = std::make_unique<ActionTree>(c);
  s.hands = hands_for("QQ,JJ,AQs,KQs,T9s,76s", "AA,KK,AJs,QJs,A5s", s.board);
  return s;
}

Spot turn_spot() {
  Spot s;
  s.board = cards("QsJh2h8d");
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 60;
  c.effective_stack = 100;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("50%", "2x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", ""));
  s.tree = std::make_unique<ActionTree>(c);
  s.hands = hands_for("AA,QQ,AQs,JTs,T9s", "KK,JJ,AJs,KQs,98s", s.board);
  return s;
}

Spot flop_spot() {
  Spot s;
  s.board = cards("QsJh2h");
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 40;
  c.effective_stack = 60;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse("50%", ""));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("a", ""));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("a", ""));
  s.tree = std::make_unique<ActionTree>(c);
  s.hands = hands_for("AhAd,KsQs,JcTc", "QhQd,AsKs,9h8h", s.board);
  return s;
}

// Checks every requested instance of `s` against the brute force; returns the number of instances checked.
int check_against_brute_force(Solver& s, ValueEvaluator& ev, const std::vector<NodeRef>& instances, double tol) {
  PairBruteForce bf(s);
  int checked = 0;
  for (const NodeRef at : instances) {
    const TreeNode& N = s.tree().node(at.node);
    std::array<double, 2> seat_ev{};
    for (int p = 0; p < 2; ++p) {
      const NodeValues v = ev.node_values(at, p, ValueEvaluator::kValues | ValueEvaluator::kActionValues |
                                                     ValueEvaluator::kEquity);
      const PairBruteForce::Out b = bf.evaluate(at, p);
      const int n = s.num_hands(p);
      for (int i = 0; i < n; ++i) {
        CHECK_NEAR(v.reach[size_t(i)], b.reach[size_t(i)], 1e-6);
        CHECK_NEAR(v.matchups[size_t(i)], b.matchups[size_t(i)], 1e-5);
        if (b.matchups[size_t(i)] <= 0) continue;
        CHECK_NEAR(v.ev[size_t(i)], b.ev[size_t(i)], tol);
        CHECK_NEAR(v.equity[size_t(i)], b.equity[size_t(i)], 1e-5);
      }
      if (!b.action_ev.empty()) {
        CHECK_EQ(v.action_ev.size(), b.action_ev.size());
        const std::vector<float> st = s.average_strategy(at);
        for (int i = 0; i < n; ++i) {
          if (b.matchups[size_t(i)] <= 0) continue;
          double mix = 0;
          for (int a = 0; a < N.num_children; ++a) {
            const size_t k = size_t(a) * size_t(n) + size_t(i);
            CHECK_NEAR(v.action_ev[k], b.action_ev[k], tol);
            mix += st[k] * v.action_ev[k];
          }
          CHECK_NEAR(mix, v.ev[size_t(i)], tol);  // sum_a strategy x action_ev = ev
        }
      } else {
        CHECK(v.action_ev.empty());
      }
      const RangeValues rv = range_values(v);
      seat_ev[size_t(p)] = rv.ev;
    }
    // Both seats' weights describe the same pairs: the seat EVs sum to the pot at the node (no rake).
    const double pot = s.tree().pot(at.node);
    if (seat_ev[0] != 0 || seat_ev[1] != 0) CHECK_NEAR(seat_ev[0] + seat_ev[1], pot, 1e-3 * pot);
    ++checked;
  }
  return checked;
}

std::vector<NodeRef> all_instances(const Solver& s, bool rivers, int max_river_boards) {
  std::vector<NodeRef> out;
  for (uint32_t n = 0; n < s.tree().size(); ++n) {
    const Street st = s.tree().node(n).street;
    const bool river = st == Street::kRiver;
    if (river && !rivers) continue;
    const int nb = s.layout().num_boards(st);
    const int lim = river && s.tree().config().initial_street != Street::kRiver ? std::min(nb, max_river_boards) : nb;
    for (int b = 0; b < lim; ++b) out.push_back({n, b});
  }
  return out;
}

// Two evaluations of the same profile (engine f32 capture vs the generic evaluator): weights within f32 noise of
// the node's largest weight, EVs within 2e-4 chips + 1e-4 relative where the hand meets at least 1% of the
// largest matchup mass. An EV divides by its matchups, so float noise grows where the opponent barely reaches
// the node: below 10% of the largest mass the bound grows as 1 / mass (P4b: a CUDA hybrid profile had a hand at
// 4.3% of the mass 6.1e-4 chips apart, over the flat bound of 4.4e-4; CpuSolver's own worst on that spot is
// 6.1e-4, at a larger EV). Returns the largest EV difference over the compared hands.
double check_close(const NodeValues& a, const NodeValues& b, double pot) {
  (void)pot;
  double max_m = 0, max_w = 0, worst = 0;
  for (double m : a.matchups) max_m = std::max(max_m, m);
  for (float w : a.weight) max_w = std::max(max_w, double(w));
  auto tol = [&](size_t h, double ev) {
    return (2e-4 + 1e-4 * std::fabs(ev)) * std::max(1.0, 0.1 * max_m / a.matchups[h]);
  };
  for (size_t i = 0; i < a.ev.size(); ++i) {
    CHECK_NEAR(a.weight[i], b.weight[i], 1e-5 * max_w);
    if (a.matchups[i] >= 0.01 * max_m) {
      CHECK_NEAR(a.ev[i], b.ev[i], tol(i, b.ev[i]));
      worst = std::max(worst, std::fabs(double(a.ev[i]) - b.ev[i]));
    }
  }
  for (size_t i = 0; i < a.action_ev.size(); ++i) {
    const size_t h = i % a.matchups.size();
    if (a.matchups[h] >= 0.01 * max_m) {
      CHECK_NEAR(a.action_ev[i], b.action_ev[i], tol(h, b.action_ev[i]));
      worst = std::max(worst, std::fabs(double(a.action_ev[i]) - b.action_ev[i]));
    }
  }
  return worst;
}

void check_root(Solver& s, ValueEvaluator& ev, double tol) {
  const RootValues rv = s.root_values();
  for (int p = 0; p < 2; ++p) {
    const NodeValues v = ev.node_values({0, 0}, p, ValueEvaluator::kValues | ValueEvaluator::kEquity);
    for (int i = 0; i < s.num_hands(p); ++i) {
      CHECK_NEAR(v.ev[size_t(i)], rv.ev[p][size_t(i)], tol);
      CHECK_NEAR(v.equity[size_t(i)], rv.equity[p][size_t(i)], 2e-6);
    }
    CHECK_NEAR(range_values(v).ev, rv.game_value[p], 1e-5 * s.tree().config().starting_pot);
  }
}

}  // namespace

TEST(api_values_river_brute_force) {
  Spot sp = river_spot();
  RefSolver s(*sp.tree, sp.board, sp.hands);
  s.iterate(40);
  ValueEvaluator ev(s);
  ev.value_pass();
  CHECK_EQ(ev.values_iteration(), 40u);
  CHECK_EQ(check_against_brute_force(s, ev, all_instances(s, true, 0), 2e-4), int(s.tree().size()));
  check_root(s, ev, 2e-4);
}

TEST(api_values_turn_brute_force) {
  Spot sp = turn_spot();
  RefSolver ref(*sp.tree, sp.board, sp.hands);
  ref.iterate(30);
  ValueEvaluator gen(ref);  // RefSolver: generic value pass
  gen.value_pass();
  CHECK(check_against_brute_force(ref, gen, all_instances(ref, true, 3), 5e-4) > 0);
  check_root(ref, gen, 2e-4);

  CpuSolverOptions o;
  o.num_threads = 3;
  CpuSolver cpu(*sp.tree, sp.board, sp.hands, o);
  cpu.iterate(30);
  ValueEvaluator cap(cpu);  // CpuSolver: engine capture
  cap.value_pass();
  CHECK(check_against_brute_force(cpu, cap, all_instances(cpu, true, 2), 5e-4) > 0);
  check_root(cpu, cap, 2e-4);
}

TEST(api_values_flop_brute_force) {
  Spot sp = flop_spot();
  CpuSolverOptions o;
  o.num_threads = 4;
  CpuSolver cpu(*sp.tree, sp.board, sp.hands, o);
  cpu.iterate(20);
  ValueEvaluator cap(cpu);
  cap.value_pass();
  // Flop nodes and the turn nodes of a few turn cards (the brute force enumerates 45 x 44 runouts per pair).
  std::vector<NodeRef> inst;
  for (const NodeRef r : all_instances(cpu, true, 2))
    if (cpu.tree().node(r.node).street != Street::kTurn || r.board < 3) inst.push_back(r);
  CHECK(check_against_brute_force(cpu, cap, inst, 5e-4) > 0);
  check_root(cpu, cap, 2e-4);
}

// Capture (average_cfv) and the generic evaluator agree at every flop / turn instance, with isomorphism.
TEST(api_values_capture_matches_generic_iso) {
  Spot sp = turn_spot();
  sp.hands = hands_for("AA,KK,QQ,AQs,JTs,T9s,65s", "KK,JJ,AJs,KQs,98s,A5s,22", sp.board);
  CpuSolverOptions o;
  o.use_isomorphism = true;
  o.num_threads = 4;
  CpuSolver cpu(*sp.tree, sp.board, sp.hands, o);
  cpu.iterate(25);
  ValueEvaluator cap(cpu, true), gen(cpu, false);
  cap.value_pass();
  gen.value_pass();
  for (const NodeRef at : all_instances(cpu, false, 0))
    for (int p = 0; p < 2; ++p) {
      const NodeValues a = cap.node_values(at, p, ValueEvaluator::kValues | ValueEvaluator::kActionValues);
      const NodeValues b = gen.node_values(at, p, ValueEvaluator::kValues | ValueEvaluator::kActionValues);
      check_close(a, b, cpu.tree().config().starting_pot);
    }
  check_root(cpu, cap, 2e-4);
  // Turn-root spots have river children of the root's chance nodes only; the flop iso path is covered by
  // the S-size flop check in api_values_flop_iso_root.
}

TEST(api_values_flop_iso_root) {
  Spot sp = flop_spot();
  sp.hands = hands_for("AA,KK,KQs,JTs,T9s", "QQ,JJ,AKs,98s,A5s", sp.board);
  CpuSolverOptions o;
  o.use_isomorphism = true;
  o.num_threads = 4;
  CpuSolver cpu(*sp.tree, sp.board, sp.hands, o);
  cpu.iterate(15);
  ValueEvaluator cap(cpu, true), gen(cpu, false);
  cap.value_pass();
  gen.value_pass();
  check_root(cpu, cap, 2e-4);
  check_root(cpu, gen, 2e-4);
  for (const NodeRef at : all_instances(cpu, true, 4))
    for (int p = 0; p < 2; ++p) {
      const NodeValues a = cap.node_values(at, p, ValueEvaluator::kValues);
      const NodeValues b = gen.node_values(at, p, ValueEvaluator::kValues);
      check_close(a, b, cpu.tree().config().starting_pot);
    }
}

#if GPUSOLVER_HAS_GPU_DEVICE
TEST(api_values_hybrid_capture) {
  Spot sp = flop_spot();
  sp.hands = hands_for("AA,KK,KQs,JTs,T9s", "QQ,JJ,AKs,98s,A5s", sp.board);
  HybridSolverOptions o;
  o.use_isomorphism = true;
  o.num_threads = 4;
  std::unique_ptr<HybridSolver> h;
  try {
    h = std::make_unique<HybridSolver>(*sp.tree, sp.board, sp.hands, o);
  } catch (const std::exception& e) {
    std::printf("  (skipped: %s)\n", e.what());
    return;
  }
  h->iterate(10);
  ValueEvaluator cap(*h), gen(*h, false);
  cap.value_pass();
  gen.value_pass();
  check_root(*h, cap, 2e-4);
  // Inner nodes: the hybrid's capture (GPU river subtrees under the CPU's flop / turn) against the generic
  // evaluator at every flop / turn instance, with per-action EVs.
  int n = 0;
  double worst = 0;
  for (const NodeRef at : all_instances(*h, false, 0))
    for (int p = 0; p < 2; ++p) {
      const NodeValues a = cap.node_values(at, p, ValueEvaluator::kValues | ValueEvaluator::kActionValues);
      const NodeValues b = gen.node_values(at, p, ValueEvaluator::kValues | ValueEvaluator::kActionValues);
      worst = std::max(worst, check_close(a, b, h->tree().config().starting_pot));
      ++n;
    }
  CHECK(n > 100);
  std::printf("  (hybrid capture: %d instance x seat reads, max |ev diff| %.2g)\n", n, worst);
}
#endif

// A stale read (allow_stale_values: values from the last pass, read after more iterations) returns exactly the
// pass's values: EV, per-action EV and their weights at every flop / turn instance, so the seat EVs still sum to
// the pot; reach, matchups and equity follow the current profile.
TEST(api_values_stale_read_is_the_pass) {
  Spot sp = flop_spot();
  sp.hands = hands_for("AA,KK,KQs,JTs,T9s,A5s", "QQ,JJ,AKs,98s,A5s,KJs", sp.board);
  CpuSolverOptions o;
  o.use_isomorphism = true;
  o.num_threads = 4;
  CpuSolver cpu(*sp.tree, sp.board, sp.hands, o);
  cpu.iterate(3);
  ValueEvaluator ev(cpu);
  ev.value_pass();
  const unsigned what = ValueEvaluator::kValues | ValueEvaluator::kActionValues;
  const std::vector<NodeRef> inst = all_instances(cpu, false, 0);
  std::vector<NodeValues> at_pass;
  for (const NodeRef at : inst)
    for (int p = 0; p < 2; ++p) at_pass.push_back(ev.node_values(at, p, what));
  cpu.iterate(60);
  CHECK_EQ(ev.values_iteration(), 3u);
  size_t k = 0;
  int summed = 0;
  bool reach_moved = false;
  for (const NodeRef at : inst) {
    std::array<double, 2> seat{};
    std::array<double, 2> mass{};
    for (int p = 0; p < 2; ++p, ++k) {
      const NodeValues now = ev.node_values(at, p, what);
      const NodeValues& old = at_pass[k];
      CHECK(now.ev == old.ev);
      CHECK(now.weight == old.weight);
      CHECK(now.action_ev == old.action_ev);
      CHECK(now.action_weight == old.action_weight);
      reach_moved |= now.reach != old.reach;
      const RangeValues rv = range_values(now);
      seat[size_t(p)] = rv.ev;
      mass[size_t(p)] = rv.value_weight;
      // Per hand, the pass's identity holds on the stale read: sum_a weight_a x action_ev_a = weight x ev.
      if (!now.action_ev.empty()) {
        const size_t nh = now.ev.size(), na = now.action_ev.size() / nh;
        for (size_t i = 0; i < nh; ++i) {
          double mix = 0, wsum = 0;
          for (size_t a = 0; a < na; ++a) {
            mix += double(now.action_weight[a * nh + i]) * now.action_ev[a * nh + i];
            wsum += now.action_weight[a * nh + i];
          }
          CHECK_NEAR(wsum, now.weight[i], 1e-5 * (1 + now.weight[i]));
          CHECK_NEAR(mix, double(now.weight[i]) * now.ev[i], 1e-3 * (1 + now.weight[i]));
        }
      }
    }
    if (mass[0] > 0 && mass[1] > 0) {
      const double pot = cpu.tree().pot(at.node);
      CHECK_NEAR(mass[0], mass[1], 1e-4 * mass[0]);
      CHECK_NEAR(seat[0] + seat[1], pot, 1e-3 * pot);
      ++summed;
    }
  }
  CHECK(reach_moved);  // the profile did change after the pass
  CHECK(summed > 10);
}


// memory_bytes() is read on other threads while queries build the river indexes lazily (a loaded file's
// Solution::memory_bytes on the UI thread, navigate on the query thread; health1.md, TSan finding T1): the count
// is published, never computed from the containers under construction. The TSan job checks the absence of the
// race; every build checks the count grows with the indexes and ends stable.
TEST(api_values_memory_bytes_while_querying) {
  Spot sp = turn_spot();
  CpuSolverOptions o;
  o.num_threads = 2;
  CpuSolver cpu(*sp.tree, sp.board, sp.hands, o);
  cpu.iterate(3);
  ValueEvaluator ev(cpu);
  ev.value_pass();
  const size_t rows = ev.memory_bytes();
  CHECK(rows > 0);
  const std::vector<NodeRef> rivers = all_instances(cpu, true, 4);
  std::atomic<bool> done{false};
  std::thread q([&] {
    for (const NodeRef at : rivers)
      for (int p = 0; p < 2; ++p) ev.node_values(at, p, ValueEvaluator::kValues | ValueEvaluator::kEquity);
    done.store(true);
  });
  size_t seen = ev.memory_bytes();  // at least one sample, even if the queries finish before the loop starts
  while (!done.load()) seen = std::max(seen, ev.memory_bytes());
  q.join();
  const size_t after = ev.memory_bytes();
  CHECK(seen >= rows && seen <= after);
  CHECK(after > rows);  // the river indexes are counted
}

TEST(api_values_requires_pass_and_flags) {
  Spot sp = turn_spot();
  CpuSolverOptions o;
  o.num_threads = 2;
  CpuSolver cpu(*sp.tree, sp.board, sp.hands, o);
  cpu.iterate(3);
  ValueEvaluator ev(cpu);
  CHECK(!ev.has_values());
  bool threw = false;
  try {
    ev.node_values({0, 0}, 0, ValueEvaluator::kValues);
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
  // Reach, matchups and equity need no pass.
  const NodeValues r = ev.node_values({0, 0}, 1, ValueEvaluator::kEquity);
  CHECK(r.ev.empty() && r.action_ev.empty() && !r.equity.empty());
  CHECK_EQ(r.reach.size(), size_t(cpu.num_hands(1)));
  ev.value_pass();
  CHECK(ev.has_values());
  CHECK_EQ(ev.values_iteration(), 3u);
  // Action values only for the actor.
  const NodeValues a = ev.node_values({0, 0}, 1, ValueEvaluator::kValues | ValueEvaluator::kActionValues);
  CHECK(a.action_ev.empty());
  const NodeValues b = ev.node_values({0, 0}, 0, ValueEvaluator::kActionValues);
  CHECK(!b.action_ev.empty() && b.ev.empty());
}

}  // namespace gs::test

namespace gs::test {

// The EV convention at a node facing a bet (nodeview.md §5): the bet is in the pot, and the bettor's EV
// includes getting it back when the opponent folds. With IP folding everything to OOP's bet, OOP's EV at the
// node after the bet is the whole pot there (starting pot + bet) for every hand, IP's is 0, and OOP's
// per-action EV of betting at the root is the starting pot.
TEST(api_values_uncalled_bet) {
  const std::vector<Card> board = cards("QsJh2h8d3c");
  const ActionTree tree(river_config(100, 200, "50%", ""));
  RefSolver s(tree, board, hands_for("QQ,JJ,AQs,T9s,76s", "AA,KK,AJs,QJs,A5s", board));
  s.iterate(5);
  const NodeRef bet = *s.find("B50");
  const int k = tree.node(bet.node).num_children, n1 = s.num_hands(1);
  CHECK(to_string(tree.action(bet.node, 0)) == "F");
  std::vector<float> fold_all(size_t(k) * size_t(n1), 0.f);
  for (int i = 0; i < n1; ++i) fold_all[size_t(i)] = 1.f;
  s.set_average_strategy(bet, fold_all.data());
  ValueEvaluator ev(s);
  ev.value_pass();
  const NodeValues oop = ev.node_values(bet, 0, ValueEvaluator::kValues);
  const NodeValues ip = ev.node_values(bet, 1, ValueEvaluator::kValues | ValueEvaluator::kActionValues);
  CHECK_EQ(tree.pot(bet.node), 150);
  for (size_t i = 0; i < oop.ev.size(); ++i)
    if (oop.matchups[i] > 0) CHECK_NEAR(oop.ev[i], 150.0, 1e-4);
  for (size_t i = 0; i < ip.ev.size(); ++i)
    if (ip.matchups[i] > 0) {
      CHECK_NEAR(ip.ev[i], 0.0, 1e-4);
      CHECK_NEAR(ip.action_ev[i], 0.0, 1e-4);  // fold = 0
    }
  const NodeValues root = ev.node_values({0, 0}, 0, ValueEvaluator::kActionValues);
  int a_bet = -1;
  for (int a = 0; a < tree.node(0).num_children; ++a)
    if (to_string(tree.action(0, a)) == "B50") a_bet = a;
  CHECK(a_bet >= 0);
  const int n0 = s.num_hands(0);
  for (int i = 0; i < n0; ++i)
    if (root.matchups[size_t(i)] > 0) CHECK_NEAR(root.action_ev[size_t(a_bet) * size_t(n0) + size_t(i)], 100.0, 1e-4);
}

}  // namespace gs::test

namespace gs::test {

// Solver::set_num_threads / set_qos between iterations (E1 performance profiles): results are bitwise those
// of an unchanged solver.
TEST(api_solver_runtime_threads_deterministic) {
  const std::vector<Card> board = cards("QsJh2h8d");
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 60;
  c.effective_stack = 100;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("50%", "2x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", ""));
  const ActionTree tree(c);
  const auto hands = hands_for(kSrpOopRange, kSrpIpRange, board);
  auto run = [&](bool change, auto make) {
    auto s = make();
    s->iterate(3);
    if (change) {
      s->set_num_threads(2);
      s->set_qos(ThreadQos::kUtility);
      CHECK_EQ(s->num_threads(), 2);
      s->iterate(2);
      s->set_num_threads(0);
      s->set_qos(ThreadQos::kUserInitiated);
      s->iterate(2);
    } else {
      s->iterate(4);
    }
    std::vector<float> all;
    for (const NodeRef r : s->decision_instances()) {
      const auto v = s->average_strategy(r);
      all.insert(all.end(), v.begin(), v.end());
    }
    all.push_back(float(s->exploitability()));
    return all;
  };
  auto make_cpu = [&] {
    CpuSolverOptions o;
    o.num_threads = 5;
    return std::make_unique<CpuSolver>(tree, board, hands, o);
  };
  CHECK(run(false, make_cpu) == run(true, make_cpu));
#if GPUSOLVER_HAS_GPU_DEVICE
  auto make_hybrid = [&]() -> std::unique_ptr<HybridSolver> {
    HybridSolverOptions o;
    o.num_threads = 5;
    try {
      return std::make_unique<HybridSolver>(tree, board, hands, o);
    } catch (const std::exception&) {
      return nullptr;
    }
  };
  if (make_hybrid()) {
    // Turn root: the river is the GPU's; same check through the hybrid's CPU pool.
    auto make = [&] { return make_hybrid(); };
    CHECK(run(false, make) == run(true, make));
  }
#endif
}

}  // namespace gs::test

namespace gs::test {

// Rake (E15) in the value evaluator: the generic evaluator's fold / showdown payoffs follow the engines' raked
// terminals. River: the generic pass at the root equals RefSolver's raked root_values(). Turn: the engine
// capture (CpuSolver's raked traversal) and the generic evaluator agree at every instance.
TEST(api_values_raked) {
  {
    Spot sp = river_spot();
    TreeConfig c = sp.tree->config();
    c.rake_rate = 0.05;
    c.rake_cap = 7;  // binds above a pot of 140
    sp.tree = std::make_unique<ActionTree>(c);
    RefSolver s(*sp.tree, sp.board, sp.hands);
    s.iterate(40);
    ValueEvaluator ev(s);
    ev.value_pass();
    check_root(s, ev, 2e-4);
    const RootValues rv = s.root_values();
    CHECK(rv.game_value[0] + rv.game_value[1] < c.starting_pot - 1e-3);  // the expected rake is gone
  }
  {
    Spot sp = turn_spot();
    TreeConfig c = sp.tree->config();
    c.rake_rate = 0.05;
    c.rake_cap = 5;
    sp.tree = std::make_unique<ActionTree>(c);
    CpuSolverOptions o;
    o.num_threads = 4;
    CpuSolver cpu(*sp.tree, sp.board, sp.hands, o);
    cpu.iterate(25);
    ValueEvaluator cap(cpu, true), gen(cpu, false);
    cap.value_pass();
    gen.value_pass();
    for (const NodeRef at : all_instances(cpu, false, 0))
      for (int p = 0; p < 2; ++p) {
        const NodeValues a = cap.node_values(at, p, ValueEvaluator::kValues | ValueEvaluator::kActionValues);
        const NodeValues b = gen.node_values(at, p, ValueEvaluator::kValues | ValueEvaluator::kActionValues);
        check_close(a, b, cpu.tree().config().starting_pot);
      }
    check_root(cpu, gen, 2e-4);
  }
}

}  // namespace gs::test
