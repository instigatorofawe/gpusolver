// Independent Omaha oracle for the PL1 tests and bench/plo_eval_bench --check (docs/design/pl1.md §4).
//
// Shares no code with the library's evaluators: a five-card evaluator written from the poker rules (no
// OMPEval, no tables), and the must-use-two rule spelt out as "every two of the hole cards with every three
// of the board". Its keys order hands like OMPEval's ranks but are different numbers, so a RankTranslator,
// built once over all 2,598,960 five-card hands and checked there to be a strictly increasing bijection,
// turns a key into the OMPEval rank it must equal. (max commutes with a strictly increasing map, so the
// translated best key is the best rank.)
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"

namespace gs::test {

// Key of a five-card hand: category (1 high card .. 9 straight flush, as RankCategory) << 20, then the
// tie-break ranks 4 bits each from bit 16 down: group ranks by (count desc, rank desc); for straights only
// the top card (five-high wheel = 3). Larger key = better hand, equal = tie.
inline uint32_t oracle_eval5(Card c0, Card c1, Card c2, Card c3, Card c4) {
  const Card cs[5] = {c0, c1, c2, c3, c4};
  std::array<uint8_t, 13> cnt{};
  uint32_t bits = 0;
  bool flush = true;
  for (Card c : cs) {
    ++cnt[size_t(rank_of(c))];
    bits |= 1u << rank_of(c);
    flush = flush && suit_of(c) == suit_of(c0);
  }
  int straight_top = -1;
  if (std::popcount(bits) == 5) {
    const int low = std::countr_zero(bits);
    if ((bits >> low) == 0x1Fu) straight_top = low + 4;
    else if (bits == 0x100Fu) straight_top = 3;  // A-2-3-4-5
  }
  // Tie-break ranks: four of a kind first, then threes, pairs, singles, each by rank descending.
  uint32_t tie = 0;
  int shift = 16, max_count = 0, pairs = 0;
  for (int n = 4; n >= 1; --n)
    for (int r = 12; r >= 0; --r)
      if (cnt[size_t(r)] == n) {
        tie |= uint32_t(r) << shift;
        shift -= 4;
        max_count = std::max(max_count, n);
        pairs += n == 2;
      }
  int cat;
  if (straight_top >= 0 && flush) cat = 9;
  else if (max_count == 4) cat = 8;
  else if (max_count == 3 && pairs == 1) cat = 7;
  else if (flush) cat = 6;
  else if (straight_top >= 0) cat = 5;
  else if (max_count == 3) cat = 4;
  else if (pairs == 2) cat = 3;
  else if (pairs == 1) cat = 2;
  else cat = 1;
  if (cat == 9 || cat == 5) tie = uint32_t(straight_top) << 16;
  return uint32_t(cat) << 20 | tie;
}

// Best key of `hole` (any number of cards >= 2) with `board` (3 to 5 cards): every hole pair with every board
// triple, nothing shared.
inline uint32_t oracle_omaha_key(std::span<const Card> hole, std::span<const Card> board) {
  uint32_t best = 0;
  const size_t k = hole.size(), n = board.size();
  for (size_t a = 0; a < k; ++a)
    for (size_t b = a + 1; b < k; ++b)
      for (size_t i = 0; i < n; ++i)
        for (size_t j = i + 1; j < n; ++j)
          for (size_t l = j + 1; l < n; ++l)
            best = std::max(best, oracle_eval5(hole[a], hole[b], board[i], board[j], board[l]));
  return best;
}

// Oracle key -> OMPEval rank. build() walks all five-card hands; ok() says whether the two evaluators order
// them identically (same ties, same order), which every other oracle check relies on.
class RankTranslator {
 public:
  RankTranslator() {
    std::vector<std::pair<uint32_t, HandRank>> seen;
    seen.reserve(2598960);
    for (int a = 0; a < 52; ++a)
      for (int b = a + 1; b < 52; ++b)
        for (int c = b + 1; c < 52; ++c)
          for (int d = c + 1; d < 52; ++d)
            for (int e = d + 1; e < 52; ++e) {
              const std::array<Card, 5> h{Card(a), Card(b), Card(c), Card(d), Card(e)};
              seen.push_back({oracle_eval5(h[0], h[1], h[2], h[3], h[4]), evaluate_hand(std::span<const Card>(h))});
            }
    std::sort(seen.begin(), seen.end());
    seen.erase(std::unique(seen.begin(), seen.end()), seen.end());
    // Strictly increasing bijection: after sorting by key, keys and ranks both strictly increase.
    ok_ = !seen.empty();
    for (size_t i = 1; i < seen.size(); ++i)
      ok_ = ok_ && seen[i].first > seen[i - 1].first && seen[i].second > seen[i - 1].second;
    keys_.reserve(seen.size());
    ranks_.reserve(seen.size());
    for (const auto& [k, r] : seen) {
      keys_.push_back(k);
      ranks_.push_back(r);
    }
  }
  bool ok() const { return ok_; }
  size_t classes() const { return keys_.size(); }  // 7,462
  // kNoHandRank for a key no five-card hand has (never for oracle_omaha_key's output).
  HandRank rank(uint32_t key) const {
    const auto it = std::lower_bound(keys_.begin(), keys_.end(), key);
    return it != keys_.end() && *it == key ? ranks_[size_t(it - keys_.begin())] : kNoHandRank;
  }

 private:
  std::vector<uint32_t> keys_;
  std::vector<HandRank> ranks_;
  bool ok_ = false;
};

}  // namespace gs::test
