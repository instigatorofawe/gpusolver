// K-card standalone postflop gs::mccfr Game (lossless EnumerableGame or bucketed) and blueprint postflop policy
// lifters for PL10c (PV5-PV7 harness).
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/mccfr/game.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/omaha_streaming_br.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/variant.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/kcard_buckets.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/variant_game.hpp"

namespace gs::mccfr::variant {

class OmahaPostflopGame {
 public:
  struct Deal {
    std::array<uint32_t, 2> hand{};  // index into hands(p)
    std::array<Card, 5> board{};
    int8_t result = 2;  // +1 p0 wins, -1 p1 wins, 0 tie, 2 uncomputed
    uint32_t bucketed = 0;
    uint8_t prepared = 0;
    std::array<std::array<uint32_t, 3>, 2> bucket{};
    std::array<CardBucketing::BoardState, 3> bstate{};
  };

  // buckets == nullptr: lossless per-(node, board) public tree, infoset_class = hand index.
  // buckets != nullptr: template ActionTree (1-child chance nodes), infoset_class = bucket(street, hole, board).
  OmahaPostflopGame(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands, Variant variant,
                    std::shared_ptr<const CardBucketing> buckets = nullptr);

  int num_players() const { return 2; }
  const PublicTree& tree() const { return pub_; }
  void deal(RngStream& rng, Deal& d) const;
  uint32_t infoset_class(uint32_t node, Deal& d) const;
  uint32_t chance_child(uint32_t node, Deal& d) const;
  double utility(uint32_t node, int player, Deal& d) const;

  template <class F>
  void for_each_deal(F&& f) const;

  bool is_lossless() const { return buckets_ == nullptr; }
  Variant variant() const { return variant_; }
  const HandSet& hands(int p) const { return hands_[size_t(p)]; }
  int num_hands(int p) const { return hands_[size_t(p)].size(); }
  double num_combinations() const { return num_combinations_; }
  const std::vector<Card>& root_board() const { return root_board_; }
  const std::vector<uint32_t>& decision_nodes() const { return decisions_; }
  NodeRef node_ref(uint32_t pub_node) const { return refs_[pub_node]; }
  uint64_t infoset_actions() const { return infoset_actions_; }

  // Strategy extraction into OmahaStreamingBr (lossless or bucketed):
  using StrategyFn = std::function<void(uint32_t pub_node, uint32_t cls, double* out)>;
  OmahaStrategyProvider make_strategy_provider_from(const StrategyFn& fn) const;
  void export_to_solver_from(const StrategyFn& fn, OmahaSolver& solver) const;

  template <class Tr>
  OmahaStrategyProvider make_strategy_provider(const Tr& trainer) const {
    return make_strategy_provider_from(
        [&trainer](uint32_t pid, uint32_t cls, double* out) { trainer.average_strategy(pid, cls, out); });
  }
  template <class Tr>
  void export_to_solver(const Tr& trainer, OmahaSolver& solver) const {
    export_to_solver_from(
        [&trainer](uint32_t pid, uint32_t cls, double* out) { trainer.average_strategy(pid, cls, out); }, solver);
  }

 private:
  struct Terminal {
    bool fold = false;
    uint8_t folder = 0;
    double win = 0.0, tie = 0.0, lose = 0.0;
  };
  int8_t showdown(Deal& d) const;

  Variant variant_ = Variant::kPlo4;
  bool exactly_two_ = true;
  std::shared_ptr<const CardBucketing> buckets_;
  PublicTree pub_;
  std::vector<NodeRef> refs_;       // [pub_node] -> (template node, board)
  std::vector<uint32_t> decisions_; // ascending public decision node ids
  std::vector<uint8_t> chance_index_;
  std::vector<Terminal> terminals_;  // [template node]
  std::array<HandSet, 2> hands_;
  std::array<std::vector<double>, 2> cum_;
  std::vector<Card> root_board_;
  CardMask root_mask_ = 0;
  int root_cards_ = 5;
  bool deal_turn_ = false, deal_river_ = false;
  double num_combinations_ = 0.0;
  uint64_t infoset_actions_ = 0;
  // River-root fast path: precomputed hand ranks on the fixed 5-card river board.
  std::array<std::vector<HandRank>, 2> river_ranks_;
  // Lossless board lookup for make_strategy_provider: [street][packed_board_key] -> board_idx.
  std::array<std::vector<BoardInstance>, kNumStreets> boards_;
  std::vector<uint32_t> tmpl_node_count_;  // tree_.size()
  // Map (template node, board) -> public node id (lossless) or template node -> public node id (bucketed).
  std::vector<uint32_t> pub_of_tmpl_;
};

template <class F>
void OmahaPostflopGame::for_each_deal(F&& f) const {
  Deal d;
  for (int i = 0; i < root_cards_; ++i) d.board[size_t(i)] = root_board_[size_t(i)];
  for (int i = 0; i < num_hands(0); ++i) {
    const CardMask m0 = hands_[0].masks[size_t(i)];
    for (int j = 0; j < num_hands(1); ++j) {
      const CardMask m1 = hands_[1].masks[size_t(j)];
      if (m0 & m1) continue;
      const double pw = double(hands_[0].weights[size_t(i)]) * double(hands_[1].weights[size_t(j)]) / num_combinations_;
      d.hand = {uint32_t(i), uint32_t(j)};
      const CardMask used = root_mask_ | m0 | m1;
      auto rivers = [&](CardMask u, double p) {
        if (!deal_river_) {
          d.result = 2;
          d.bucketed = 0;
          d.prepared = 0;
          f(d, p);
          return;
        }
        const int n = kNumCards - std::popcount(u);
        for (int r = 0; r < kNumCards; ++r) {
          if (u & card_bit(Card(r))) continue;
          d.board[4] = Card(r);
          d.result = 2;
          d.bucketed = 0;
          d.prepared = 0;
          f(d, p / double(n));
        }
      };
      if (!deal_turn_) {
        rivers(used, pw);
        continue;
      }
      const int left = kNumCards - std::popcount(used);
      for (int t = 0; t < kNumCards; ++t) {
        if (used & card_bit(Card(t))) continue;
        d.board[3] = Card(t);
        rivers(used | card_bit(Card(t)), pw / double(left));
      }
    }
  }
}

// Lifts a blueprint's PostflopPolicy for a given Blueprint root `root_idx` into an OmahaStrategyProvider
// for OmahaStreamingBr (with per-thread 1-board-per-street bucket caching over CardBucketing).
OmahaStrategyProvider make_blueprint_strategy_provider(const nlhe::Blueprint& bp, int root_idx,
                                                       const nlhe::PostflopPolicy& policy,
                                                       std::shared_ptr<const CardBucketing> buckets,
                                                       const std::array<HandSet, 2>& hands);

// Computes each seat's preflop class reach probabilities to heads-up Blueprint root `root_idx` from a preflop
// `profile` and builds live HandSets on `board` (optionally intersected with base per-postflop-player dense weights
// indexed by postflop player p in {0=OOP, 1=IP}, or capped at `max_hands` via deterministic sampling when
// `max_hands > 0`).
std::array<HandSet, 2> extract_blueprint_root_ranges(const VariantGame& game, std::span<const double> profile,
                                                     int root_idx, std::span<const Card> board,
                                                     const std::array<std::vector<float>, 2>& base_weights = {},
                                                     int max_hands = 0, uint64_t seed = 1);

}  // namespace gs::mccfr::variant
