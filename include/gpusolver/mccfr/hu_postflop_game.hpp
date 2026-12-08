// The exact heads-up postflop game of the HU engine as an MCCFR Game (MC15a, docs/design/mc15a.md): the
// ActionTree instantiated on every board of a TreeLayout, so external-sampling MCCFR (trainer.hpp) trains the
// same game as the full-width solver, without abstraction.
//
// * Public tree: one node per (template node, board) instance reachable from the root: decision nodes
//   (actor = TreeNode::player, actions in the template's order, num_classes = the actor's hand count, SWA
//   averaging: exact heads-up), chance nodes with one child per dealt card (the layout's child boards, in its
//   order) and terminals. node_ref(i) maps a public node back to the engine's NodeRef.
// * Class at a decision node = the actor's hand index in the solver's hand order (full card information:
//   the board is the public node, the hand the class).
// * Deal: a hand pair drawn with probability proportional to w0(h0) w1(h1) over non-conflicting pairs
//   (independent draws by the cumulative weights, restarted on a conflict: exact), then the turn and river
//   cards that the root street has not dealt, uniformly from the cards left. That is the engine's chance
//   model (pfs: 1 / 45 per turn card, 1 / 44 per river card).
// * Utilities in chips relative to having put in half the starting pot (ActionTree::payoff), with the
//   engine's rake (SpotData): fold = +-(half pot + the folder's commit) unraked; raked, the winner gets
//   half_pot - rake; showdown win half_pot - rake, tie -rake / 2, lose -half_pot (half_pot = (starting pot +
//   2 x matched) / 2). The engine's best_response_values / current_values are the expectations of these.
// * Enumerable (for_each_deal) for exact checks on small spots: every pair, then every turn / river card.
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/mccfr/game.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs::mccfr {

class HuPostflopGame {
 public:
  struct Deal {
    std::array<uint16_t, 2> hand{};        // index into hands(p)
    Card turn = kNoCard, river = kNoCard;  // cards dealt below the root street (kNoCard: not dealt there)
    int8_t result = 2;  // showdown: +1 player 0 wins, -1 player 1 wins, 0 tie; 2 = not yet ranked
  };

  // Instantiates `solver`'s tree on its layout's boards with its hands and initial weights (copied; the
  // solver is not referenced afterwards). Throws std::invalid_argument for a layout with isomorphic chance
  // outcomes.
  explicit HuPostflopGame(const Solver& solver);

  int num_players() const { return 2; }
  const PublicTree& tree() const { return tree_; }
  void deal(RngStream& rng, Deal& d) const;
  uint32_t infoset_class(uint32_t node, Deal& d) const { return d.hand[tree_.nodes[node].actor]; }
  uint32_t chance_child(uint32_t node, Deal& d) const {
    const PublicNode& n = tree_.nodes[node];
    return chance_index_[size_t(n.aux) * kNumCards +
                         (n.reserved ? d.river : d.turn)];  // reserved: deals the river
  }
  double utility(uint32_t node, int player, Deal& d) const;

  template <class F>
  void for_each_deal(F&& f) const;

  // ---- Mapping to the engine ----
  NodeRef node_ref(uint32_t node) const { return refs_[node]; }
  const std::vector<uint32_t>& decision_nodes() const { return decisions_; }  // public ids, ascending
  // Infoset-actions (sum over decision nodes of actions x classes): the size of the MCCFR tables / 12 bytes.
  uint64_t infoset_actions() const { return infoset_actions_; }
  int num_hands(int p) const { return int(hands_[p].size()); }
  const std::vector<Hole>& hands(int p) const { return hands_[p]; }

 private:
  struct Terminal {
    bool fold = false;
    uint8_t folder = 0;
    double win = 0, tie = 0, lose = 0;  // from the winner's / loser's side (showdown); fold: win / lose
  };
  int8_t showdown(Deal& d) const;

  PublicTree tree_;
  std::vector<NodeRef> refs_;
  std::vector<uint32_t> decisions_;
  std::vector<uint8_t> chance_index_;  // [chance record][card] -> child index (0xFF: not a child)
  std::vector<Terminal> terminals_;    // [template node]
  std::array<std::vector<Hole>, 2> hands_;
  std::array<std::vector<double>, 2> cum_;  // cumulative initial weights
  std::array<std::vector<float>, 2> weights_;
  std::vector<Card> root_board_;
  CardMask root_mask_ = 0;
  bool deal_turn_ = false, deal_river_ = false;
  double num_combinations_ = 0;
  uint64_t infoset_actions_ = 0;
};

// Writes `trainer`'s average strategy into `solver` (Solver::set_average_strategy at every decision
// instance), so the engine's exact best response measures it. `game` must have been built from `solver`.
template <class Trainer>
void export_average_strategy(const HuPostflopGame& game, const Trainer& trainer, Solver& solver) {
  std::vector<float> buf;
  double sigma[kMaxActions];
  for (const uint32_t node : game.decision_nodes()) {
    const PublicNode& n = game.tree().node(node);
    const uint32_t k = n.num_children, nh = n.num_classes;
    buf.assign(size_t(k) * nh, 0.f);
    for (uint32_t c = 0; c < nh; ++c) {
      trainer.average_strategy(node, c, sigma);
      for (uint32_t a = 0; a < k; ++a) buf[size_t(a) * nh + c] = float(sigma[a]);
    }
    solver.set_average_strategy(game.node_ref(node), buf.data());
  }
}

template <class F>
void HuPostflopGame::for_each_deal(F&& f) const {
  Deal d;
  for (int i = 0; i < num_hands(0); ++i)
    for (int j = 0; j < num_hands(1); ++j) {
      const CardMask m0 = hands_[0][size_t(i)].mask(), m1 = hands_[1][size_t(j)].mask();
      if (m0 & m1) continue;
      const double pw = double(weights_[0][size_t(i)]) * double(weights_[1][size_t(j)]) / num_combinations_;
      d.hand = {uint16_t(i), uint16_t(j)};
      const CardMask used = root_mask_ | m0 | m1;
      const int left = kNumCards - std::popcount(used);
      auto rivers = [&](CardMask u, double p) {
        if (!deal_river_) {
          d.river = kNoCard;
          d.result = 2;
          f(d, p);
          return;
        }
        const int n = kNumCards - std::popcount(u);
        for (int r = 0; r < kNumCards; ++r) {
          if (u >> r & 1) continue;
          d.river = Card(r);
          d.result = 2;
          f(d, p / n);
        }
      };
      if (!deal_turn_) {
        d.turn = kNoCard;
        rivers(used, pw);
        continue;
      }
      for (int t = 0; t < kNumCards; ++t) {
        if (used >> t & 1) continue;
        d.turn = Card(t);
        rivers(used | CardMask(1) << t, pw / left);
      }
    }
}

}  // namespace gs::mccfr
