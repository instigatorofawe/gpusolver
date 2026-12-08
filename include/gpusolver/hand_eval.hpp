// Hand evaluation for any number of players (gs_poker; docs/design/mc2.md §2, preflop_scope.md §7.1).
//
// A thin wrapper over OMPEval, the evaluator the heads-up engine already uses for its river ranks
// (terminal_eval.cpp): the same tables and the same rank values, so a rank computed here equals the HU
// engine's. OMPEval stays out of this header (gs_poker headers include no third-party code); the board state
// of BoardEval is kept as opaque bytes.
//
// Ranks: a HandRank is OMPEval's 16-bit value, higher is better, equal ranks tie. The category is
// rank >> 12 (RankCategory); within a category the value orders hands the usual way (kickers included, best
// five cards out of the given ones). 0 is never a valid rank (the weakest 5-card hand, 7-5-4-3-2, is 4143),
// so callers may use 0 for "no hand" (a hole pair that collides with the board, a folded seat).
//
// Thread safety: every function here is safe to call concurrently; the lookup tables are built once, on
// first use (a function-local static).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "gpusolver/cards.hpp"

namespace gs {

using HandRank = uint16_t;
inline constexpr HandRank kNoHandRank = 0;

// OMPEval's categories (rank >> 12). Named RankCategory because gs::HandCategory (hand_categories.hpp, the
// UI's made-hand / draw classification) already exists.
enum class RankCategory : uint8_t {
  kHighCard = 1,
  kPair = 2,
  kTwoPair = 3,
  kTrips = 4,
  kStraight = 5,
  kFlush = 6,
  kFullHouse = 7,
  kQuads = 8,
  kStraightFlush = 9,
};
constexpr RankCategory rank_category(HandRank r) { return RankCategory(r >> 12); }

// Rank of 5 to 7 distinct cards (each < 52). The caller guarantees the preconditions (checked by assert in
// debug builds only; this is a hot path).
HandRank evaluate_hand(std::span<const Card> cards);
HandRank evaluate_hand(CardMask cards);

// Evaluator prepared for one board (3 to 5 cards): ranks of hole pairs on it without re-adding the board.
// About the cost of one table lookup per call; use it when several seats or combos share a board.
class BoardEval {
 public:
  // An empty board: a valid OMPEval hand with no cards, so it can be held in arrays and assigned later. It
  // ranks nothing; rank and rank_all need a board of 3 to 5 cards (assert, as below).
  BoardEval();
  explicit BoardEval(std::span<const Card> board);

  CardMask board_mask() const { return mask_; }
  int board_size() const { return size_; }

  // Rank of board + {a, b}; a, b distinct and not on the board, board of 3 to 5 cards (debug asserts only,
  // as evaluate_hand).
  HandRank rank(Card a, Card b) const;
  HandRank rank(Hole h) const { return rank(h.c1, h.c2); }
  // kNoHandRank if the hole collides with the board, else rank(h).
  HandRank rank_or_none(Hole h) const { return (h.mask() & mask_) ? kNoHandRank : rank(h); }
  // out[i] = rank_or_none(holes[i]); out.size() >= holes.size(), board of 3 to 5 cards.
  void rank_all(std::span<const Hole> holes, std::span<HandRank> out) const;

 private:
  alignas(16) unsigned char hand_[16];  // omp::Hand of the board (layout checked in hand_eval.cpp)
  CardMask mask_ = 0;
  int size_ = 0;
};

}  // namespace gs
