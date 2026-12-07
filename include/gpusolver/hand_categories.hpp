// Hand ranks, hand categories and blocker masks (E6; contract C1 v0.2, docs/design/gui_contracts.md §4.2).
//
// hand_rank() is the engine's public hand value over OMPEval (0 to 7 cards). BoardClassifier assigns every
// combo on a 3 to 5 card board its made category (one, exclusive) and its draw flags (bits), with the ids of
// scheme "nlhe/1" (gs::api::MadeCategory, gs::api::DrawFlag; the table is category_defs()). The definitions
// are those of gui_contracts.md §4.2; tests/fixtures/categories/vectors.json is the hand-written board suite,
// and tests/test_hand_categories.cpp checks this classifier against a brute-force one written from the text.
//
// Everything here is thread-safe: the tables are built once (function-local statics) and a BoardClassifier is
// immutable after construction.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/api/types.hpp"  // MadeCategory, DrawFlag, kNoCategory (std-only header)
#include "gpusolver/cards.hpp"

namespace gs {

// ---- Hand ranks (OMPEval) ----
// 16-bit hand value of 0 to 7 distinct cards: higher is better; hands with fewer than five cards count a
// missing card as the worst kicker (K < KQJT8 < A < AK < ...). Categories: hand_class(rank).
// std::invalid_argument for more than 7 cards, a mask bit at 52 or above, or (span) a repeated card.
uint16_t hand_rank(CardMask cards);
uint16_t hand_rank(std::span<const Card> cards);
enum class HandClass : uint8_t {  // OMPEval's categories (rank / 4096); no cards rank as the lowest high card
  kHighCard = 1,
  kPair,
  kTwoPair,
  kTrips,
  kStraight,
  kFlush,
  kFullHouse,
  kQuads,
  kStraightFlush
};
constexpr HandClass hand_class(uint16_t rank) { return HandClass(rank >> 12); }

// ---- Hand categories ----
struct HandCategory {
  uint8_t made =
      api::kNoCategory;  // api::MadeCategory value; kNoCategory when the combo conflicts with the board
  uint16_t draws = 0;    // api::DrawFlag bits (0 on the river and for blocked combos)
  constexpr bool operator==(const HandCategory&) const = default;
};

class BoardClassifier {
 public:
  // 3 to 5 distinct cards (any order); std::invalid_argument otherwise.
  explicit BoardClassifier(std::span<const Card> board);
  explicit BoardClassifier(const std::vector<int32_t>& board);  // card indices (gs::api form)

  HandCategory classify(Hole h) const;
  // All 1326 combos in combo order (combos.hpp). About 10 µs on a river board, 40 µs on a flop (M4 Pro).
  void classify_all(std::span<uint8_t, kNumCombos> made, std::span<uint16_t, kNumCombos> draws) const;

  int board_size() const { return n_; }
  CardMask board_mask() const { return mask_; }

 private:
  void init(std::span<const Card> board);
  HandCategory classify_unblocked(Card a, Card b) const;
  uint8_t made_of(Card a, Card b) const;
  uint16_t draws_of(Card a, Card b, uint8_t made) const;

  int n_ = 0;
  CardMask mask_ = 0;
  std::array<Card, 5> cards_{};
  uint16_t board_value_ = 0;  // hand_rank(board)
  uint16_t rank_mask_ = 0;    // ranks on the board (bit r = rank r, 0 = deuce)
  std::array<uint8_t, 13> rank_count_{};
  std::array<uint8_t, 4> suit_count_{};
  std::array<int8_t, 5> distinct_{};  // the distinct board ranks high to low (b1, b2, ...), -1 past the end
  int num_distinct_ = 0;
  int top_kicker_ = -1;                         // the highest rank not on the board
  std::array<int8_t, 4> nut_rank_{};            // per suit: the highest rank of that suit not on the board
  std::array<uint16_t, 13> board_windows_1_{};  // straight windows of the board plus one rank
};

// One combo (kNoCategory when it conflicts with the board). Builds a BoardClassifier; for many combos on one
// board, build it once.
HandCategory classify(std::span<const Card> board, Hole h);
// All 1326 combos of a board.
void classify_all(std::span<const Card> board, std::span<uint8_t, kNumCombos> made,
                  std::span<uint16_t, kNumCombos> draws);

// The kCategories fields of a NodeView (api::NodeView::made_category / draw_flags) for a node's board
// (display suits). Leaves both empty when the board is not 3 to 5 valid distinct cards.
void classify_into(const std::vector<int32_t>& board, std::vector<uint8_t>& made,
                   std::vector<uint16_t>& draws);

// ---- Straight helpers (exposed for the tests) ----
// Bit w is set when the rank mask (bit r = rank r) holds straight window w: w = 0 is A-2-3-4-5, w = k (1..9)
// is ranks k-1 .. k+3 (w = 9: T-J-Q-K-A).
uint16_t straight_windows(uint16_t rank_mask);

// ---- Blocker masks ----
// A set of combos as 1326 bits (bit i = combo index i, combos.hpp order).
struct ComboMask {
  std::array<uint64_t, 21> words{};
  bool test(int combo) const { return (words[size_t(combo) >> 6] >> (combo & 63)) & 1; }
  void set(int combo) { words[size_t(combo) >> 6] |= uint64_t{1} << (combo & 63); }
  int count() const;
  ComboMask& operator|=(const ComboMask& o) {
    for (size_t i = 0; i < words.size(); ++i) words[i] |= o.words[i];
    return *this;
  }
  bool operator==(const ComboMask&) const = default;
};
// The 51 combos that hold card c.
const ComboMask& combos_with_card(Card c);
// The combos that hold at least one card of `cards` (board-blocked combos: combos_blocked_by(board mask)).
ComboMask combos_blocked_by(CardMask cards);
// The weight of a 1326 range (combo order) that holding `held` removes: the sum over
// combos_blocked_by(held).
double blocked_weight(std::span<const float, kNumCombos> weights, CardMask held);

}  // namespace gs
