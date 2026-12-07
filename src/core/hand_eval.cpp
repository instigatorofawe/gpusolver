// gs_poker hand evaluation over OMPEval (docs/design/mc2.md §2). OMPEval is a PRIVATE dependency of gs_poker:
// only this file includes it (mc1.md decision 4).
#include "gpusolver/hand_eval.hpp"

#include "gpusolver/combos.hpp"

#include <omp/HandEvaluator.h>

#include <bit>
#include <cassert>
#include <cstring>
#include <new>
#include <type_traits>

namespace gs {

namespace {

// BoardEval stores an omp::Hand as 16 opaque bytes.
static_assert(sizeof(omp::Hand) == 16, "BoardEval::hand_ assumes a 16-byte omp::Hand");
static_assert(alignof(omp::Hand) <= 16, "BoardEval::hand_ assumes omp::Hand alignment <= 16");
// omp::Hand declares its own copy constructor (so it is not formally trivially copyable), but its only data
// member is an __m128i or two uint64_t; copying the bytes is what that constructor does.
static_assert(std::is_standard_layout_v<omp::Hand>, "omp::Hand is copied as bytes");

// Thread-safe one-time table initialization (C++11 statics). Constructing it also initializes OMPEval's
// per-card constants, which omp::Hand(card) reads, so every path below calls this first.
const omp::HandEvaluator& evaluator() {
  static const omp::HandEvaluator eval;
  return eval;
}

inline omp::Hand load(const unsigned char* bytes) {
  omp::Hand h;
  std::memcpy(static_cast<void*>(&h), bytes, sizeof h);
  return h;
}

}  // namespace

HandRank evaluate_hand(std::span<const Card> cards) {
  assert(cards.size() >= 5 && cards.size() <= 7);
  const omp::HandEvaluator& eval = evaluator();
  omp::Hand h = omp::Hand::empty();
  for (Card c : cards) {
    assert(c < kNumCards);
    h += omp::Hand(unsigned(c));
  }
  return eval.evaluate(h);
}

HandRank evaluate_hand(CardMask cards) {
  assert(std::popcount(cards) >= 5 && std::popcount(cards) <= 7 && (cards >> kNumCards) == 0);
  const omp::HandEvaluator& eval = evaluator();
  omp::Hand h = omp::Hand::empty();
  for (CardMask m = cards; m; m &= m - 1) h += omp::Hand(unsigned(std::countr_zero(m)));
  return eval.evaluate(h);
}

BoardEval::BoardEval() {
  evaluator();
  const omp::Hand h = omp::Hand::empty();  // not all-zero bytes: OMPEval starts the suit counters at 3
  std::memcpy(hand_, static_cast<const void*>(&h), sizeof h);
}

BoardEval::BoardEval(std::span<const Card> board) {
  assert(board.size() >= 3 && board.size() <= 5);
  evaluator();
  omp::Hand h = omp::Hand::empty();
  for (Card c : board) {
    assert(c < kNumCards && !has_card(mask_, c));
    h += omp::Hand(unsigned(c));
    mask_ |= card_bit(c);
  }
  size_ = int(board.size());
  std::memcpy(hand_, static_cast<const void*>(&h), sizeof h);
}

HandRank BoardEval::rank(Card a, Card b) const {
  assert(size_ >= 3 && a != b && a < kNumCards && b < kNumCards && !has_card(mask_, a) && !has_card(mask_, b));
  return evaluator().evaluate(load(hand_) + omp::Hand(unsigned(a)) + omp::Hand(unsigned(b)));
}

void BoardEval::rank_all(std::span<const Hole> holes, std::span<HandRank> out) const {
  assert(size_ >= 3 && out.size() >= holes.size());
  const omp::HandEvaluator& eval = evaluator();
  const omp::Hand board = load(hand_);
  for (size_t i = 0; i < holes.size(); ++i) {
    const Hole h = holes[i];
    out[i] = (h.mask() & mask_) ? kNoHandRank
                                : HandRank(eval.evaluate(board + omp::Hand(unsigned(h.c1)) +
                                                         omp::Hand(unsigned(h.c2))));
  }
}

}  // namespace gs
