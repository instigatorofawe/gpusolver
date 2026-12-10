// Omaha evaluation: exactly two hole cards and exactly three board cards (gs_poker; docs/design/pl1.md §3).
// OMPEval is a PRIVATE dependency of gs_poker; like hand_eval.cpp, only sources include it (mc1.md decision 4).
#include "gpusolver/omaha_eval.hpp"

#include <omp/HandEvaluator.h>

#include <algorithm>
#include <cassert>
#include <stdexcept>

#include "gpusolver/combos.hpp"

namespace gs {

namespace {

// The same thread-safe one-time table as hand_eval.cpp's (a second instance: hand_eval keeps its own static
// private). Constructing it also initializes OMPEval's per-card constants that omp::Hand(card) reads.
const omp::HandEvaluator& evaluator() {
  static const omp::HandEvaluator eval;
  return eval;
}

// The board's three-card subsets as OMPEval hands. Each includes omp::Hand::empty() (OMPEval's suit counters
// start at an offset that empty() carries), so triple + Hand(a) + Hand(b) is a complete five-card hand.
int board_triples(std::span<const Card> board, std::array<omp::Hand, 10>& out) {
  const int n = int(board.size());
  int t = 0;
  for (int i = 0; i < n; ++i)
    for (int j = i + 1; j < n; ++j)
      for (int l = j + 1; l < n; ++l)
        out[size_t(t++)] = omp::Hand::empty() + omp::Hand(unsigned(board[size_t(i)])) +
                           omp::Hand(unsigned(board[size_t(j)])) + omp::Hand(unsigned(board[size_t(l)]));
  return t;
}

// rank_all's nested loops (pl1.md §3.2). Level L chooses the L-th lowest card c below `hi`; the R higher cards
// are fixed and represented by their pair-table rows, and `partial` is the best pair entry among them. Writes
// the C(hi, L) hands of this subtree in colex order (cards below c are the inner loops) and returns the end.
using Row = const HandRank*;

template <int L, int R>
HandRank* nest(const std::array<std::array<HandRank, kNumCards>, kNumCards>& t, const HandRank* live,
               const std::array<Row, size_t(R)>& rows, HandRank partial, int hi, HandRank* out) {
  if constexpr (L == 1) {
    // Innermost: R lookups per hand at consecutive c (vectorizable); a board card zeroes the hand.
    for (int c = 0; c < hi; ++c) {
      HandRank r = partial;
      for (int j = 0; j < R; ++j) r = std::max(r, rows[size_t(j)][c]);
      out[c] = HandRank(r & live[c]);
    }
    return out + hi;
  } else {
    for (int c = L - 1; c < hi; ++c) {
      if (!live[c]) {  // every hand below a board card is dead
        const uint32_t n = binom52(c, L - 1);
        std::fill(out, out + n, kNoHandRank);
        out += n;
        continue;
      }
      HandRank p = partial;
      std::array<Row, size_t(R + 1)> next{};
      for (int j = 0; j < R; ++j) {
        p = std::max(p, rows[size_t(j)][c]);
        next[size_t(j)] = rows[size_t(j)];
      }
      next[size_t(R)] = t[size_t(c)].data();
      out = nest<L - 1, R + 1>(t, live, next, p, c, out);
    }
    return out;
  }
}

template <int K>
void rank_all_k(const std::array<std::array<HandRank, kNumCards>, kNumCards>& t, const HandRank* live,
                HandRank* out) {
  [[maybe_unused]] HandRank* end = nest<K, 0>(t, live, std::array<Row, 0>{}, kNoHandRank, kNumCards, out);
  assert(end == out + binom52(kNumCards, K));
}

}  // namespace

HandRank evaluate_omaha(std::span<const Card> hole, std::span<const Card> board) {
  assert(hole.size() >= 2 && hole.size() <= size_t(kMaxHandCards));
  assert(board.size() >= 3 && board.size() <= 5);
  const omp::HandEvaluator& eval = evaluator();
  std::array<omp::Hand, 10> triples;
  const int nt = board_triples(board, triples);
  HandRank best = kNoHandRank;
  const size_t k = hole.size();
  for (size_t a = 0; a < k; ++a)
    for (size_t b = a + 1; b < k; ++b) {
      assert(hole[a] != hole[b]);
      const omp::Hand pair = omp::Hand(unsigned(hole[a])) + omp::Hand(unsigned(hole[b]));
      for (int i = 0; i < nt; ++i) best = std::max(best, HandRank(eval.evaluate(triples[size_t(i)] + pair)));
    }
  return best;
}

OmahaBoardEval::OmahaBoardEval(std::span<const Card> board) {
  if (board.size() < 3 || board.size() > 5) throw std::invalid_argument("OmahaBoardEval: board of 3 to 5 cards");
  for (Card c : board) {
    if (c >= kNumCards || has_card(mask_, c)) throw std::invalid_argument("OmahaBoardEval: invalid board card");
    mask_ |= card_bit(c);
  }
  size_ = int(board.size());
  const omp::HandEvaluator& eval = evaluator();
  std::array<omp::Hand, 10> triples;
  const int nt = board_triples(board, triples);
  for (int c = 0; c < kNumCards; ++c) live_[size_t(c)] = has_card(mask_, Card(c)) ? 0 : 0xFFFF;
  for (int hi = 1; hi < kNumCards; ++hi) {
    if (!live_[size_t(hi)]) continue;
    const omp::Hand h = omp::Hand(unsigned(hi));
    for (int lo = 0; lo < hi; ++lo) {
      if (!live_[size_t(lo)]) continue;
      const omp::Hand pair = h + omp::Hand(unsigned(lo));
      HandRank best = kNoHandRank;
      for (int i = 0; i < nt; ++i) best = std::max(best, HandRank(eval.evaluate(triples[size_t(i)] + pair)));
      table_[size_t(hi)][size_t(lo)] = table_[size_t(lo)][size_t(hi)] = best;
    }
  }
}

HandRank OmahaBoardEval::rank(const HoleCards& h) const {
  assert(h.k >= 2);
  if (h.mask() & mask_) return kNoHandRank;
  HandRank best = kNoHandRank;
  for (int a = 1; a < h.k; ++a) {
    const auto& row = table_[h.c[size_t(a)]];
    for (int b = 0; b < a; ++b) best = std::max(best, row[h.c[size_t(b)]]);
  }
  return best;
}

HandRank OmahaBoardEval::rank(std::span<const Card> hole) const {
  assert(hole.size() >= 2 && hole.size() <= size_t(kMaxHandCards));
  HandRank best = kNoHandRank;
  for (size_t a = 0; a < hole.size(); ++a) {
    if (has_card(mask_, hole[a])) return kNoHandRank;
    const auto& row = table_[hole[a]];
    for (size_t b = 0; b < a; ++b) best = std::max(best, row[hole[b]]);
  }
  return best;
}

void OmahaBoardEval::rank_all(const HandSpace& space, std::span<HandRank> out) const {
  assert(out.size() >= space.size());
  switch (space.cards()) {
    case 2: rank_all_k<2>(table_, live_.data(), out.data()); break;
    case 3: rank_all_k<3>(table_, live_.data(), out.data()); break;
    case 4: rank_all_k<4>(table_, live_.data(), out.data()); break;
    case 5: rank_all_k<5>(table_, live_.data(), out.data()); break;
    case 6: rank_all_k<6>(table_, live_.data(), out.data()); break;
    default: assert(false);
  }
}

void OmahaBoardEval::rank_list(std::span<const HoleCards> hands, std::span<HandRank> out) const {
  assert(out.size() >= hands.size());
  for (size_t j = 0; j < hands.size(); ++j) out[j] = rank(hands[j]);
}

}  // namespace gs
