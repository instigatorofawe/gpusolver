// PL6w (docs/design/pl6.md §10.3-§10.4, gates W2 and W3): OmahaSolver::node_values and node_equity below the
// root against an independent brute-force evaluation of the average profile (pairwise, naive ranks), raked
// and unraked, at decision, chance and terminal nodes of river, turn and flop roots; the root against
// root_values(); equity against omaha_query_data (river) and a pairwise oracle over every river (turn);
// thread-count independence.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_query.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

std::vector<Card> cards_of(const char* s) { return *parse_cards(s); }

CardMask mask_of_cards(const std::vector<Card>& b) {
  CardMask m = 0;
  for (Card c : b) m |= card_bit(c);
  return m;
}

HandSet random_set(int k, CardMask dead, int n, std::mt19937_64& rng) {
  const HandSpace space(k);
  std::vector<HoleCards> all;
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  std::shuffle(all.begin(), all.end(), rng);
  all.resize(std::min(all.size(), size_t(n)));
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::vector<float> w(all.size());
  for (float& x : w) x = u(rng);
  return make_hand_set(k, all, w);
}

TreeConfig pl_config(Street st, int pot, int stack, const char* bet, const char* raise) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.limit = BetLimit::kPotLimit;
  for (int s = street_index(st); s < kNumStreets; ++s)
    c.set_sizes(Street(s), BetSizeOptions::parse(bet, raise));
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

void randomize_profile(OmahaSolver& s, uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_real_distribution<float> u(0.01f, 1.f);
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    std::vector<float> row(size_t(n.num_children) * size_t(s.num_hands(n.player)));
    for (float& x : row) x = u(rng);
    s.set_average_strategy(r, row.data());
  }
}

// Both seats' reach at node instance `at` (any kind): initial weights x own average strategy along the path,
// 0 for hands touching the node's board.
std::array<std::vector<float>, 2> reach_at(const OmahaSolver& s, NodeRef at) {
  const ActionTree& t = s.tree();
  const Street st = t.node(at.node).street;
  std::array<int, kNumStreets> bidx{};
  bidx.fill(-1);
  for (int si = street_index(st), b = at.board; si >= 0 && b >= 0; --si) {
    bidx[size_t(si)] = b;
    b = s.board(Street(si), b).parent;
  }
  const BoardInstance& bi = s.board(st, at.board);
  CardMask bm = 0;
  for (int c = 0; c < bi.num_cards; ++c) bm |= card_bit(bi.cards[size_t(c)]);
  std::array<std::vector<float>, 2> r;
  for (int p = 0; p < 2; ++p) {
    r[size_t(p)] = s.hands(p).weights;
    for (int i = 0; i < s.num_hands(p); ++i)
      if (s.hands(p).masks[size_t(i)] & bm) r[size_t(p)][size_t(i)] = 0;
  }
  for (uint32_t cur = at.node; t.node(cur).parent >= 0;) {
    const uint32_t par = uint32_t(t.node(cur).parent);
    const TreeNode& pn = t.node(par);
    if (pn.kind == NodeKind::kDecision) {
      const auto ch = t.children(par);
      const size_t a = size_t(std::find(ch.begin(), ch.end(), cur) - ch.begin());
      const std::vector<float> strat =
          s.average_strategy(NodeRef{par, bidx[size_t(street_index(pn.street))]});
      auto& rp = r[size_t(pn.player)];
      for (size_t i = 0; i < rp.size(); ++i) rp[i] *= strat[a * rp.size() + i];
    }
    cur = par;
  }
  return r;
}

// Independent evaluation of the average profile below a node for one hand of seat p (payoffs / N, raked as
// the engine's formulas), and the pairwise equity over every river below a board.
struct Brute {
  const OmahaSolver& s;
  bool exactly_two;
  int k;
  double n_comb = 0;
  std::vector<std::vector<float>> avg;
  std::vector<std::vector<int>> inst;

  explicit Brute(const OmahaSolver& solver) : s(solver) {
    exactly_two = variant_info(s.variant()).exactly_two;
    k = s.hands(0).k;
    for (int i = 0; i < s.num_hands(0); ++i)
      for (int j = 0; j < s.num_hands(1); ++j)
        if (!(s.hands(0).masks[size_t(i)] & s.hands(1).masks[size_t(j)]))
          n_comb += double(s.hands(0).weights[size_t(i)]) * s.hands(1).weights[size_t(j)];
    inst.assign(s.tree().size(), {});
    for (const NodeRef r : s.decision_instances()) {
      auto& v = inst[r.node];
      if (v.size() <= size_t(r.board)) v.resize(size_t(r.board) + 1, -1);
      v[size_t(r.board)] = int(avg.size());
      avg.push_back(s.average_strategy(r));
    }
  }

  HandRank rank(const HoleCards& h, const std::array<Card, 5>& b) const {
    return evaluate_omaha(h.cards(), std::span<const Card>(b.data(), 5));
  }

  // Terminal payoff of seat p (win / lose / tie) per unit of joint reach, before / N.
  double pay(uint32_t node, int p, int outcome) const {  // outcome: 1 win, -1 lose, 0 tie (showdown)
    const ActionTree& t = s.tree();
    const TreeNode& n = t.node(node);
    const TreeConfig& c = t.config();
    const int matched = n.kind == NodeKind::kFold ? n.commit[n.player] : n.commit[0];
    const double pot = double(c.starting_pot + 2 * matched), half = 0.5 * pot;
    const double rake = c.raked() ? c.rake_of(pot) : 0.0;
    if (outcome > 0) return half - rake;
    if (outcome < 0) return -half;
    return -0.5 * rake;
  }

  double value(int p, int i, uint32_t node, int board, std::vector<double> reach) const {
    const ActionTree& t = s.tree();
    const TreeNode& n = t.node(node);
    const HandSet& me = s.hands(p);
    const HandSet& op = s.hands(1 - p);
    if (n.kind == NodeKind::kDecision) {
      const auto& row = avg[size_t(inst[node][size_t(board)])];
      double sum = 0;
      for (int a = 0; a < n.num_children; ++a) {
        if (n.player == p) {
          sum += double(row[size_t(a) * me.size() + size_t(i)]) *
                 value(p, i, t.children(node)[size_t(a)], board, reach);
        } else {
          std::vector<double> r2(reach.size());
          for (size_t j = 0; j < reach.size(); ++j) r2[j] = reach[j] * row[size_t(a) * op.size() + j];
          sum += value(p, i, t.children(node)[size_t(a)], board, r2);
        }
      }
      return sum;
    }
    const BoardInstance& bi = s.board(n.street, board);
    CardMask bm = 0;
    for (int c = 0; c < bi.num_cards; ++c) bm |= card_bit(bi.cards[size_t(c)]);
    if (n.kind == NodeKind::kChance) {
      const uint32_t child = t.children(node)[0];
      const double prob = 1.0 / double(kNumCards - bi.num_cards - 2 * k);
      const auto [b0, b1] = s.child_boards(n.street, board);
      double sum = 0;
      for (int cb = b0; cb < b1; ++cb) {
        const BoardInstance& ci = s.board(t.node(child).street, cb);
        const Card c = ci.cards[size_t(ci.num_cards - 1)];
        if (me.masks[size_t(i)] & card_bit(c)) continue;
        std::vector<double> r2(reach.size());
        for (size_t j = 0; j < reach.size(); ++j) r2[j] = (op.masks[j] & card_bit(c)) ? 0.0 : reach[j] * prob;
        sum += value(p, i, child, cb, r2);
      }
      return sum;
    }
    double acc = 0;
    if (n.kind == NodeKind::kFold) {
      const double v = pay(node, p, n.player == p ? -1 : 1);
      for (size_t j = 0; j < reach.size(); ++j)
        if (!(op.masks[j] & (bm | me.masks[size_t(i)]))) acc += reach[j] * v;
      return acc / n_comb;
    }
    const std::array<Card, 5> b5 = bi.cards;
    const HandRank ri = rank(me.cards[size_t(i)], b5);
    for (size_t j = 0; j < reach.size(); ++j) {
      if (op.masks[j] & (bm | me.masks[size_t(i)])) continue;
      const HandRank rj = rank(op.cards[j], b5);
      acc += reach[j] * pay(node, p, ri > rj ? 1 : ri < rj ? -1 : 0);
    }
    return acc / n_comb;
  }

  // EV (nodeview.md §5) of hand i of seat p at `at` with both seats' reach there; `child` >= 0: the EV of
  // taking that action (the actor). NaN where no compatible opponent reach.
  double ev(int p, int i, NodeRef at, const std::array<std::vector<float>, 2>& r, int child = -1) const {
    const ActionTree& t = s.tree();
    const TreeNode& n = t.node(at.node);
    const BoardInstance& bi = s.board(n.street, at.board);
    CardMask bm = 0;
    for (int c = 0; c < bi.num_cards; ++c) bm |= card_bit(bi.cards[size_t(c)]);
    const HandSet& me = s.hands(p);
    const HandSet& op = s.hands(1 - p);
    std::vector<double> reach(size_t(op.size()));
    double m = 0;
    for (int j = 0; j < op.size(); ++j) {
      const bool ok = !(op.masks[size_t(j)] & (me.masks[size_t(i)] | bm));
      reach[size_t(j)] = ok ? r[size_t(1 - p)][size_t(j)] : 0.0;
      m += reach[size_t(j)];
    }
    if (!(m > 0)) return std::nan("");
    const uint32_t node = child >= 0 ? t.children(at.node)[size_t(child)] : at.node;
    return value(p, i, node, at.board, reach) * n_comb / m + 0.5 * t.config().starting_pot + n.commit[p];
  }

  // Equity of hand i of seat p over every river below the node's board.
  double equity(int p, int i, NodeRef at, const std::vector<float>& opp) const {
    const TreeNode& n = s.tree().node(at.node);
    const BoardInstance& bi = s.board(n.street, at.board);
    const HandSet& me = s.hands(p);
    const HandSet& op = s.hands(1 - p);
    std::vector<Card> base(bi.cards.begin(), bi.cards.begin() + bi.num_cards);
    std::vector<std::array<Card, 5>> rivers;
    const CardMask used = mask_of_cards(base);
    if (base.size() == 5) {
      rivers.push_back({base[0], base[1], base[2], base[3], base[4]});
    } else {
      for (Card c = 0; c < kNumCards; ++c)
        if (!(used & card_bit(c))) rivers.push_back({base[0], base[1], base[2], base[3], c});
    }
    double num = 0, den = 0;
    for (const auto& b5 : rivers) {
      CardMask bm = 0;
      for (Card c : b5) bm |= card_bit(c);
      if (me.masks[size_t(i)] & bm) continue;
      const HandRank ri = rank(me.cards[size_t(i)], b5);
      for (int j = 0; j < op.size(); ++j) {
        if (op.masks[size_t(j)] & (bm | me.masks[size_t(i)])) continue;
        const double w = opp[size_t(j)];
        const HandRank rj = rank(op.cards[size_t(j)], b5);
        num += w * (ri > rj ? 1.0 : ri < rj ? 0.0 : 0.5);
        den += w;
      }
    }
    return den > 0 ? num / den : 0.0;
  }
};

// Every value of node_values at `at` against the brute force (present hands: reach > 0, matchups > 0), the
// actor's action EVs, Σ_a σ_a action_ev = ev, and (unraked) the range EVs summing to the pot. Returns the
// worst relative error.
double check_node(OmahaSolver& s, const Brute& b, NodeRef at, const char* what) {
  const ActionTree& t = s.tree();
  const TreeNode& n = t.node(at.node);
  const auto r = reach_at(s, at);
  const OmahaNodeValues v = s.node_values(at, r, true);
  const double pot = double(t.pot(at.node)), scale = std::max(1.0, pot);
  double worst = 0;
  std::array<double, 2> num{}, den{};
  std::vector<float> strat;
  if (n.kind == NodeKind::kDecision) strat = s.average_strategy(at);
  for (int p = 0; p < 2; ++p) {
    const int nh = s.num_hands(p);
    CHECK_EQ(int(v.ev[size_t(p)].size()), nh);
    for (int i = 0; i < nh; ++i) {
      if (!(r[size_t(p)][size_t(i)] > 0) || !(v.matchups[size_t(p)][size_t(i)] > 0)) continue;
      const double e = b.ev(p, i, at, r);
      const double err = std::fabs(double(v.ev[size_t(p)][size_t(i)]) - e) / scale;
      worst = std::max(worst, err);
      if (err > 1e-5) {
        CHECK(err <= 1e-5);
        std::fprintf(stderr, "  %s p%d i%d: ev %.9g vs brute %.9g\n", what, p, i, v.ev[size_t(p)][size_t(i)],
                     e);
        return worst;
      }
      const double w = double(r[size_t(p)][size_t(i)]) * v.matchups[size_t(p)][size_t(i)];
      num[size_t(p)] += w * v.ev[size_t(p)][size_t(i)];
      den[size_t(p)] += w;
      if (n.kind == NodeKind::kDecision && n.player == p) {
        double mix = 0;
        for (int a = 0; a < n.num_children; ++a) {
          const double ae = v.action_ev[size_t(a) * size_t(nh) + size_t(i)];
          const double be = b.ev(p, i, at, r, a);
          const double aerr = std::fabs(ae - be) / scale;
          worst = std::max(worst, aerr);
          if (aerr > 1e-5) {
            CHECK(aerr <= 1e-5);
            std::fprintf(stderr, "  %s p%d i%d a%d: action ev %.9g vs brute %.9g\n", what, p, i, a, ae, be);
            return worst;
          }
          mix += double(strat[size_t(a) * size_t(nh) + size_t(i)]) * ae;
        }
        CHECK(std::fabs(mix - v.ev[size_t(p)][size_t(i)]) <= 1e-5 * scale);
      }
    }
  }
  if (!t.config().raked() && den[0] > 0 && den[1] > 0) {
    const double sum = num[0] / den[0] + num[1] / den[1];
    CHECK(std::fabs(sum - pot) <= 1e-5 * pot);
  }
  std::printf("  %s (node %u, board %d, %s): worst |ev - brute| / pot %.2e\n", what, at.node, at.board,
              n.kind == NodeKind::kDecision ? "decision"
              : n.kind == NodeKind::kChance ? "chance"
                                            : "terminal",
              worst);
  return worst;
}

// The first node of `kind` on `street` whose parent is a decision of player `parent_player` (-1: any).
uint32_t find_node(const ActionTree& t, NodeKind kind, Street street, int skip = 0) {
  for (uint32_t i = 0; i < t.size(); ++i)
    if (t.node(i).kind == kind && t.node(i).street == street && skip-- == 0) return i;
  return UINT32_MAX;
}

// A board instance of `street` for node `node` reachable in this solver (the first child chain from the
// root).
int some_board(const OmahaSolver& s, Street street, int pick) {
  return std::min(pick, s.num_boards(street) - 1);
}

}  // namespace

// W2 on a PLO4 river root (random profile, then a trained one): the root equals root_values(); decisions
// deeper in the tree, a fold and a showdown terminal against the brute force; equity equals
// omaha_query_data's bit for bit.
TEST(plo_node_values_river) {
  const ActionTree tree(pl_config(Street::kRiver, 100, 500, "50%,pot", "pot"));
  const auto board = cards_of("Kh9h4c2d7h");
  std::mt19937_64 rng(3);
  const CardMask bm = mask_of_cards(board);
  std::array<HandSet, 2> hs = {random_set(4, bm, 70, rng), random_set(4, bm, 60, rng)};
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  for (int round = 0; round < 2; ++round) {
    if (round == 0)
      randomize_profile(s, 9);
    else
      s.iterate(30);
    const Brute b(s);
    // The root equals root_values().
    const OmahaRootValues rv = s.root_values();
    const OmahaNodeValues v0 = s.node_values({0, 0}, {s.hands(0).weights, s.hands(1).weights});
    for (int p = 0; p < 2; ++p)
      for (int i = 0; i < s.num_hands(p); ++i)
        CHECK(std::fabs(v0.ev[size_t(p)][size_t(i)] - rv.ev[size_t(p)][size_t(i)]) <=
              1e-5 * std::max(1.0f, std::fabs(rv.ev[size_t(p)][size_t(i)])));
    check_node(s, b, {0, 0}, "river root");
    for (int skip = 0; skip < 3; ++skip) {
      const uint32_t d = find_node(tree, NodeKind::kDecision, Street::kRiver, 1 + skip * 2);
      if (d != UINT32_MAX) check_node(s, b, {d, 0}, "river decision");
    }
    check_node(s, b, {find_node(tree, NodeKind::kFold, Street::kRiver, 1), 0}, "river fold");
    check_node(s, b, {find_node(tree, NodeKind::kShowdown, Street::kRiver, 2), 0}, "river showdown");
    // Equity at a river node: omaha_query_data's, bit for bit.
    const uint32_t x = find_node(tree, NodeKind::kDecision, Street::kRiver, 1);
    OmahaQueryOptions qo;
    qo.root_ev = false;
    const OmahaQueryData qd = omaha_query_data(s, {x, 0}, qo);
    const auto r = reach_at(s, {x, 0});
    for (int p = 0; p < 2; ++p) {
      const std::vector<float> e = s.node_equity({x, 0}, p, r[size_t(1 - p)]);
      CHECK_EQ(e.size(), qd.equity[p].size());
      bool same = e.size() == qd.equity[p].size();
      for (size_t i = 0; same && i < e.size(); ++i)
        same =
            r[size_t(p)][i] <= 0 || std::bit_cast<uint32_t>(e[i]) == std::bit_cast<uint32_t>(qd.equity[p][i]);
      CHECK(same);
    }
  }
}

// W2 with rake (the cap binds at larger pots): the brute force pays the raked formulas.
TEST(plo_node_values_river_raked) {
  TreeConfig c = pl_config(Street::kRiver, 100, 500, "50%,pot", "pot");
  c.rake_rate = 0.05;
  c.rake_cap = 8;
  const ActionTree tree(c);
  const auto board = cards_of("Ts9s4h4c2d");
  std::mt19937_64 rng(13);
  const CardMask bm = mask_of_cards(board);
  std::array<HandSet, 2> hs = {random_set(4, bm, 50, rng), random_set(4, bm, 55, rng)};
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  s.iterate(20);
  const Brute b(s);
  const OmahaRootValues rv = s.root_values();
  const OmahaNodeValues v0 = s.node_values({0, 0}, {s.hands(0).weights, s.hands(1).weights});
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < s.num_hands(p); ++i)
      CHECK(std::fabs(v0.ev[size_t(p)][size_t(i)] - rv.ev[size_t(p)][size_t(i)]) <=
            1e-5 * std::max(1.0f, std::fabs(rv.ev[size_t(p)][size_t(i)])));
  check_node(s, b, {0, 0}, "raked river root");
  check_node(s, b, {find_node(tree, NodeKind::kDecision, Street::kRiver, 2), 0}, "raked river decision");
  check_node(s, b, {find_node(tree, NodeKind::kShowdown, Street::kRiver, 1), 0}, "raked showdown");
  check_node(s, b, {find_node(tree, NodeKind::kFold, Street::kRiver, 0), 0}, "raked fold");
}

// W2 and W3 on a PLO4 turn root: turn decisions, the turn -> river chance node, river decisions and terminals
// under a dealt card; turn equity against the pairwise oracle over every river; 1 and 4 threads bit for bit.
TEST(plo_node_values_turn) {
  const ActionTree tree(pl_config(Street::kTurn, 60, 400, "pot", "pot"));
  const auto board = cards_of("Qd8s5s2h");
  std::mt19937_64 rng(4);
  const CardMask bm = mask_of_cards(board);
  std::array<HandSet, 2> hs = {random_set(4, bm, 30, rng), random_set(4, bm, 25, rng)};
  OmahaSolverOptions o1, o4;
  o1.num_threads = 1;
  o4.num_threads = 4;
  OmahaSolver s(tree, board, hs, Variant::kPlo4, o1);
  OmahaSolver s4(tree, board, hs, Variant::kPlo4, o4);
  s.iterate(6);
  s4.iterate(6);
  const Brute b(s);
  check_node(s, b, {0, 0}, "turn root");
  const uint32_t td = find_node(tree, NodeKind::kDecision, Street::kTurn, 1);
  check_node(s, b, {td, 0}, "turn decision");
  const uint32_t ch = find_node(tree, NodeKind::kChance, Street::kTurn, 0);
  check_node(s, b, {ch, 0}, "turn -> river deal");
  const int rb = some_board(s, Street::kRiver, 7);
  check_node(s, b, {find_node(tree, NodeKind::kDecision, Street::kRiver, 0), rb}, "river decision (dealt)");
  check_node(s, b, {find_node(tree, NodeKind::kDecision, Street::kRiver, 1), rb}, "river decision 2 (dealt)");
  check_node(s, b, {find_node(tree, NodeKind::kShowdown, Street::kRiver, 0), rb}, "river showdown (dealt)");
  check_node(s, b, {find_node(tree, NodeKind::kFold, Street::kTurn, 0), 0}, "turn fold");

  // Turn equity over the 48 rivers against the pairwise oracle; 1 and 4 threads bit for bit, values too.
  for (const NodeRef at : {NodeRef{0, 0}, NodeRef{td, 0}, NodeRef{ch, 0}}) {
    const auto r = reach_at(s, at);
    double worst = 0;
    for (int p = 0; p < 2; ++p) {
      const std::vector<float> e1 = s.node_equity(at, p, r[size_t(1 - p)]);
      const std::vector<float> e4 = s4.node_equity(at, p, r[size_t(1 - p)]);
      CHECK_EQ(e1.size(), size_t(s.num_hands(p)));
      bool same = e1.size() == e4.size();
      for (size_t i = 0; same && i < e1.size(); ++i)
        same = std::bit_cast<uint32_t>(e1[i]) == std::bit_cast<uint32_t>(e4[i]);
      CHECK(same);
      for (int i = 0; i < s.num_hands(p); ++i) {
        if (!(r[size_t(p)][size_t(i)] > 0)) continue;
        const double be = b.equity(p, i, at, r[size_t(1 - p)]);
        worst = std::max(worst, std::fabs(double(e1[size_t(i)]) - be));
        CHECK(std::fabs(double(e1[size_t(i)]) - be) <= 1e-6);
      }
    }
    std::printf("  turn equity (node %u): worst |eq - brute| %.2e over %zu rivers\n", at.node, worst,
                s.rivers_below(tree.node(at.node).street, at.board).size());
    const OmahaNodeValues a = s.node_values(at, r, true), c = s4.node_values(at, r, true);
    bool same = true;
    for (int p = 0; p < 2; ++p)
      for (size_t i = 0; same && i < a.ev[size_t(p)].size(); ++i)
        same = std::bit_cast<uint32_t>(a.ev[size_t(p)][i]) == std::bit_cast<uint32_t>(c.ev[size_t(p)][i]);
    for (size_t i = 0; same && i < a.action_ev.size(); ++i)
      same = std::bit_cast<uint32_t>(a.action_ev[i]) == std::bit_cast<uint32_t>(c.action_ev[i]);
    CHECK(same);
  }
  CHECK_EQ(s.rivers_below(Street::kTurn, 0).size(), size_t(48));
}

// W2 on a PLO4 flop root (tiny lists): a flop decision, a turn decision under a dealt turn and a river
// decision under a dealt turn and river; the flop -> turn deal.
TEST(plo_node_values_flop) {
  const ActionTree tree(pl_config(Street::kFlop, 60, 120, "pot", ""));
  const auto board = cards_of("Jc8d5d");
  std::mt19937_64 rng(41);
  const CardMask bm = mask_of_cards(board);
  std::array<HandSet, 2> hs = {random_set(4, bm, 6, rng), random_set(4, bm, 5, rng)};
  OmahaSolverOptions o;
  o.num_threads = 3;
  OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
  s.iterate(4);
  const Brute b(s);
  check_node(s, b, {0, 0}, "flop root");
  check_node(s, b, {find_node(tree, NodeKind::kDecision, Street::kFlop, 1), 0}, "flop decision");
  check_node(s, b, {find_node(tree, NodeKind::kChance, Street::kFlop, 0), 0}, "flop -> turn deal");
  const int tb = some_board(s, Street::kTurn, 11);
  check_node(s, b, {find_node(tree, NodeKind::kDecision, Street::kTurn, 0), tb}, "turn decision (dealt)");
  const auto [r0, r1] = s.child_boards(Street::kTurn, tb);
  (void)r1;
  check_node(s, b, {find_node(tree, NodeKind::kDecision, Street::kRiver, 0), r0 + 5},
             "river decision (dealt)");
  // A flop node's rivers: C(49 - 2 - ..., 2) distinct boards (each unordered turn-river pair once).
  CHECK_EQ(s.rivers_below(Street::kFlop, 0).size(), size_t(49 * 48 / 2));
}

// A browse-only solver refuses to walk; without rank tables equity is empty.
TEST(plo_node_values_browse_only) {
  const ActionTree tree(pl_config(Street::kRiver, 100, 300, "pot", ""));
  const auto board = cards_of("Kh9h4c2d7h");
  std::mt19937_64 rng(5);
  const CardMask bm = mask_of_cards(board);
  std::array<HandSet, 2> hs = {random_set(4, bm, 20, rng), random_set(4, bm, 20, rng)};
  OmahaSolverOptions o;
  o.browse_only = true;
  OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
  bool threw = false;
  try {
    (void)s.node_values({0, 0}, {s.hands(0).weights, s.hands(1).weights});
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
  CHECK(s.node_equity({0, 0}, 0, s.hands(1).weights).empty());
  CHECK(s.subsets().num_bins() > 1u);
}
