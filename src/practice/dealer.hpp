// TR1 (docs/design/trainer.md §7.1): seeded Philox dealer with weighted ranges, card removal, and flop sets.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/api/practice.hpp"
#include "gpusolver/cards.hpp"

namespace gs::practice {

struct FlopEntry {
  std::array<Card, 3> flop{};
  double weight = 1.0;
};

struct DealResult {
  int num_seats = 0;
  std::array<uint16_t, 10> combos{};
  std::array<Card, 5> board{};
  int initial_board_cards = 0;
  int flop_index = -1;
};

class Dealer {
 public:
  Dealer() = default;

  // Configures dealing for `num_seats` (2..10).
  // `seat_weights`: either empty (full deck for all seats) or `num_seats` vectors of 1,326 weights each.
  // `fixed_board`: 0, 3, 4, or 5 cards fixed on the board (empty if `flops` is non-empty).
  // `flops`: optional flop set for postflop drills across many flops (overrides `fixed_board` when non-empty).
  bool init(int num_seats, const std::vector<std::vector<float>>& seat_weights,
            std::span<const Card> fixed_board, const std::vector<FlopEntry>& flops,
            api::FlopDrawMode draw_mode, std::string& err);

  bool dealable() const { return dealable_; }
  int num_seats() const { return num_seats_; }
  bool is_full_deck() const { return full_deck_; }

  // Deterministic deal from (session_seed, hand_index).
  DealResult deal(uint64_t session_seed, uint64_t hand_index) const;
  // Deterministic deal from a single hand_seed (e.g. replay).
  DealResult deal_with_seed(uint64_t hand_seed) const;

  // Exact marginal probability P(seat receives combo c) for c in 0..1325, accounting for card removal
  // (exact for full deck and for 2-seat weighted ranges; returns empty if exact marginal is unavailable).
  std::vector<double> seat_marginal_probs(int seat) const;

 private:
  struct AliasTable {
    std::vector<uint16_t> combos;
    std::vector<double> prob;
    std::vector<uint32_t> alias;
    double total_weight = 0.0;
  };

  DealResult deal_impl(uint64_t seed, uint64_t t) const;
  static bool build_alias(const std::vector<float>& weights, uint64_t blocked_mask, AliasTable& out);

  int num_seats_ = 0;
  bool dealable_ = false;
  bool full_deck_ = true;
  std::vector<std::vector<float>> raw_weights_;
  std::vector<Card> fixed_board_;
  std::vector<FlopEntry> flops_;
  std::vector<double> flop_cdf_;
  std::vector<AliasTable> fixed_aliases_;
};

}  // namespace gs::practice
