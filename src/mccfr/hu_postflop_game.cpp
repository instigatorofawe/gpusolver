#include "gpusolver/mccfr/hu_postflop_game.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>

#include "gpusolver/hand_eval.hpp"

namespace gs::mccfr {

HuPostflopGame::HuPostflopGame(const Solver& solver) {
  const ActionTree& at = solver.tree();
  const TreeLayout& L = solver.layout();
  const TreeConfig& cfg = at.config();
  for (int p = 0; p < 2; ++p) {
    hands_[p] = solver.hands(p);
    weights_[p] = solver.initial_weights(p);
    cum_[p].resize(hands_[p].size());
    double s = 0;
    for (size_t i = 0; i < hands_[p].size(); ++i) cum_[p][i] = s += double(weights_[p][i]);
  }
  num_combinations_ = solver.num_combinations();
  const Street s0 = cfg.initial_street;
  root_board_.assign(L.board(s0, 0).cards.begin(), L.board(s0, 0).cards.begin() + L.board(s0, 0).num_cards);
  for (const Card c : root_board_) root_mask_ |= card_bit(c);
  deal_turn_ = s0 == Street::kFlop;
  deal_river_ = s0 != Street::kRiver;

  // Terminal payoffs per template node (SpotData's rake formula, in chips).
  terminals_.assign(at.size(), {});
  for (uint32_t i = 0; i < at.size(); ++i) {
    const TreeNode& n = at.node(i);
    if (!at.is_terminal(i)) continue;
    Terminal& t = terminals_[i];
    t.fold = n.kind == gs::NodeKind::kFold;
    t.folder = n.player;
    const int matched = t.fold ? n.commit[n.player] : n.commit[0];
    const double pot = double(cfg.starting_pot + 2 * matched), half = 0.5 * pot;
    const double rake = cfg.raked() ? cfg.rake_of(pot) : 0.0;
    t.win = half - rake;
    t.lose = -half;
    t.tie = -0.5 * rake;
  }

  // Instances reachable from (root, board 0), depth first, children in order.
  struct Item {
    uint32_t tmpl;
    int32_t board;
    uint32_t parent;  // public id (UINT32_MAX for the root)
    uint32_t slot;
  };
  std::vector<Item> stack{{0u, 0, UINT32_MAX, 0u}};
  while (!stack.empty()) {
    const Item it = stack.back();
    stack.pop_back();
    const TreeNode& n = at.node(it.tmpl);
    PublicNode pn;
    const auto kids = at.children(it.tmpl);
    switch (n.kind) {
      case gs::NodeKind::kDecision:
        pn.kind = mccfr::NodeKind::kDecision;
        pn.average = AverageKind::kSwa;
        pn.actor = n.player;
        pn.num_children = uint32_t(kids.size());
        pn.num_classes = uint32_t(hands_[n.player].size());
        break;
      case gs::NodeKind::kChance: {
        if (!L.outcomes(n.street, it.board).iso.empty())
          throw std::invalid_argument("HuPostflopGame: the layout has isomorphic chance outcomes");
        const auto [c0, c1] = L.child_boards(n.street, it.board);
        pn.kind = mccfr::NodeKind::kChance;
        pn.num_children = uint32_t(c1 - c0);
        pn.reserved = n.street == Street::kTurn ? 1 : 0;
        pn.aux = uint32_t(chance_index_.size() / kNumCards);
        chance_index_.resize(chance_index_.size() + kNumCards, 0xFF);
        break;
      }
      default:
        pn.kind = mccfr::NodeKind::kTerminal;
        pn.aux = it.tmpl;
        break;
    }
    const uint32_t id = tree_.add(pn);
    refs_.push_back({it.tmpl, it.board});
    if (it.parent != UINT32_MAX) tree_.set_child(it.parent, it.slot, id);
    if (n.kind == gs::NodeKind::kDecision) {
      decisions_.push_back(id);
      infoset_actions_ += uint64_t(pn.num_children) * pn.num_classes;
      for (size_t a = kids.size(); a-- > 0;) stack.push_back({kids[a], it.board, id, uint32_t(a)});
    } else if (n.kind == gs::NodeKind::kChance) {
      const Street next = Street(street_index(n.street) + 1);
      const auto [c0, c1] = L.child_boards(n.street, it.board);
      uint8_t* idx = chance_index_.data() + size_t(pn.aux) * kNumCards;
      for (int cb = c0; cb < c1; ++cb) {
        const BoardInstance& bi = L.board(next, cb);
        idx[bi.cards[bi.num_cards - 1]] = uint8_t(cb - c0);
      }
      for (int cb = c1; cb-- > c0;) stack.push_back({kids[0], cb, id, uint32_t(cb - c0)});
    }
  }
  std::sort(decisions_.begin(), decisions_.end());
  tree_.validate(2);
}

void HuPostflopGame::deal(RngStream& rng, Deal& d) const {
  for (;;) {
    for (int p = 0; p < 2; ++p) {
      const auto& c = cum_[p];
      const double u = rng.uniform() * c.back();
      d.hand[p] = uint16_t(
          std::min<size_t>(size_t(std::upper_bound(c.begin(), c.end(), u) - c.begin()), c.size() - 1));
    }
    if (!(hands_[0][d.hand[0]].mask() & hands_[1][d.hand[1]].mask())) break;
  }
  CardMask used = root_mask_ | hands_[0][d.hand[0]].mask() | hands_[1][d.hand[1]].mask();
  auto draw = [&] {
    for (;;) {
      const Card c = Card(rng.below(kNumCards));
      if (!(used & card_bit(c))) {
        used |= card_bit(c);
        return c;
      }
    }
  };
  d.turn = deal_turn_ ? draw() : kNoCard;
  d.river = deal_river_ ? draw() : kNoCard;
  d.result = 2;
}

int8_t HuPostflopGame::showdown(Deal& d) const {
  if (d.result != 2) return d.result;
  std::array<Card, 5> b{};
  size_t n = 0;
  for (const Card c : root_board_) b[n++] = c;
  if (d.turn != kNoCard) b[n++] = d.turn;
  if (d.river != kNoCard) b[n++] = d.river;
  const BoardEval ev(std::span<const Card>(b.data(), n));
  const HandRank r0 = ev.rank(hands_[0][d.hand[0]]), r1 = ev.rank(hands_[1][d.hand[1]]);
  d.result = int8_t(r0 > r1 ? 1 : r0 < r1 ? -1 : 0);
  return d.result;
}

double HuPostflopGame::utility(uint32_t node, int player, Deal& d) const {
  const Terminal& t = terminals_[tree_.nodes[node].aux];
  if (t.fold) return player == t.folder ? t.lose : t.win;
  const int8_t r = showdown(d);
  if (r == 0) return t.tie;
  return (r > 0) == (player == 0) ? t.win : t.lose;
}

}  // namespace gs::mccfr
