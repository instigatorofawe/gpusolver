// Omaha hand evaluation: the best five-card hand made of exactly two hole cards and exactly three board cards
// (gs_poker; PLO package PL1, plo_scope.md §3.2, rules in docs/design/plo.md §3.5).
//
// Ranks are hand_eval.hpp's HandRank (OMPEval's 16-bit value of the chosen five cards; higher wins, equal ties,
// 0 = no hand), so Omaha and hold'em ranks share one scale and RankCategory. Two paths, chosen by how many
// hands share a board (plo_scope.md §3.2):
//
// * evaluate_omaha: from scratch, C(K, 2) x C(n, 3) five-card evaluations (PLO4 on a river: 60). For a few
//   hands per board, as an ES-MCCFR deal.
// * OmahaBoardEval: the pair table of one board, the best rank of every two-card hole pair with three of the
//   board's cards (river: 1,081 live pairs x 10 triples). A K-card hand's rank is the largest of its C(K, 2)
//   pair entries. rank_all ranks a whole HandSpace in colex order, reusing partial maxima of the higher cards
//   (K - 1 lookups per hand). For whole-range work (exact engine, features, views).
//
// The rule, normatively: a hand uses exactly two of its hole cards and exactly three board cards. So a board
// four-flush with one suited hole card is no flush, five board cards never play, board quads give at most
// trips (or a full house with a hole pair), and a hand of four suited cards is a flush only with three of that
// suit on the board. Boards have 3 to 5 cards (on a flop the three board cards are forced).
//
// Thread safety: every function is safe to call concurrently; OmahaBoardEval is immutable after construction.
#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_space.hpp"

namespace gs {

// Best rank of `hole` (2 to 6 distinct cards) on `board` (3 to 5 distinct cards) under the Omaha rule. The
// cards must be disjoint (debug asserts only; this is a hot path).
HandRank evaluate_omaha(std::span<const Card> hole, std::span<const Card> board);

class OmahaBoardEval {
 public:
  // board: 3 to 5 distinct cards (< 52). Throws std::invalid_argument otherwise. Build cost on a river: 18.4 µs
  // measured on the box at load average 77 (pl1.md §5; the plan's Mac figure is 5.1-5.4 µs); a quiet-box
  // figure is pending.
  explicit OmahaBoardEval(std::span<const Card> board);

  CardMask board_mask() const { return mask_; }
  int board_size() const { return size_; }

  // Pair-table entry: the best rank of hole cards {a, b} with three board cards; kNoHandRank if a == b or
  // either card is on the board.
  HandRank pair_rank(Card a, Card b) const { return table_[a][b]; }

  // Rank of a hand of 2 to 6 cards: the largest of its pair entries; kNoHandRank if a card is on the board.
  HandRank rank(const HoleCards& h) const;
  HandRank rank(std::span<const Card> hole) const;

  // out[i] = rank of hand i of `space` (kNoHandRank for hands touching the board), for every i < space.size();
  // out.size() >= space.size(). PLO4 on a river: about 0.8 ns per slot (plo_scope.md §3.2 method C).
  void rank_all(const HandSpace& space, std::span<HandRank> out) const;
  // out[j] = rank(hands[j]) for a hand list in any order (plo_scope.md §3.2 method B: C(K, 2) lookups per
  // hand); out.size() >= hands.size().
  void rank_list(std::span<const HoleCards> hands, std::span<HandRank> out) const;

 private:
  // Symmetric 52 x 52 pair table (5.4 KB): rows are contiguous, so rank_all's innermost loop reads K - 1
  // rows at consecutive low cards. Diagonal and board rows / columns are kNoHandRank.
  alignas(64) std::array<std::array<HandRank, kNumCards>, kNumCards> table_{};
  // live_[c] = 0xFFFF if card c is not on the board, else 0 (masks dead hands to kNoHandRank, branch-free).
  alignas(64) std::array<HandRank, kNumCards> live_{};
  CardMask mask_ = 0;
  int size_ = 0;
};

}  // namespace gs
