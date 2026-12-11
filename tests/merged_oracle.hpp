// Independent references for the PL1m merged index (docs/design/pl1m.md §5), shared by tests/test_plo_merged.cpp
// and bench/plo_merged_bench.cpp. Nothing here calls merged_index.hpp: the live rule is restated from
// plo_scope.md §5.1, the stabilizer is found by trying all 24 suit permutations, and the counts come from a
// Burnside / Polya closed form. Only the board classes come from board_indexer (E14's tested indexer).
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"

namespace gs::test {

inline std::vector<std::array<uint8_t, 4>> all_perms() {
  std::vector<std::array<uint8_t, 4>> out;
  std::array<uint8_t, 4> p{0, 1, 2, 3};
  do out.push_back(p);
  while (std::next_permutation(p.begin(), p.end()));
  return out;
}

inline Card permute(Card c, const std::array<uint8_t, 4>& p) { return make_card(rank_of(c), p[size_t(suit_of(c))]); }

// The naive key (pl1m.md §5 derivation 3): live suits by the plo_scope.md §5.1 rule (board count plus cards
// to come >= 3), dead hole cards as rank counts, live hole cards as per-suit rank masks, minimized over the suit
// permutations that fix the board as a set.
struct NaiveBoard {
  std::array<bool, 4> live{};
  std::vector<std::array<uint8_t, 4>> stab;

  explicit NaiveBoard(const std::vector<Card>& board) {
    std::array<int, 4> cnt{};
    for (Card c : board) ++cnt[size_t(suit_of(c))];
    for (int s = 0; s < 4; ++s) live[size_t(s)] = cnt[size_t(s)] + (5 - int(board.size())) >= 3;
    const CardMask bm = mask_of(board);
    for (const auto& p : all_perms()) {
      CardMask pm = 0;
      for (Card c : board) pm |= card_bit(permute(c, p));
      if (pm == bm) stab.push_back(p);
    }
  }

  std::pair<uint64_t, uint64_t> key(const HoleCards& h) const {
    std::pair<uint64_t, uint64_t> best{~0ull, ~0ull};
    for (const auto& p : stab) {
      uint64_t dead = 0, lv = 0;
      for (int i = 0; i < h.k; ++i) {
        const Card c = permute(h.c[size_t(i)], p);
        if (live[size_t(suit_of(c))]) lv |= uint64_t(1) << (13 * suit_of(c) + rank_of(c));
        else dead += uint64_t(1) << (3 * rank_of(c));
      }
      best = std::min(best, std::make_pair(dead, lv));
    }
    return best;
  }
};

// pl1m.md §5 derivation 2: per canonical board, sum_d M(d) L(K - d) with Polya polynomials per block.
inline uint64_t burnside_total(int K, int n) {
  const RoundIndexer& bi = board_indexer(n);
  auto C = [](int a, int b) -> int64_t {
    if (b < 0 || b > a) return 0;
    int64_t r = 1;
    for (int i = 1; i <= b; ++i) r = r * (a - b + i) / i;
    return r;
  };
  uint64_t total = 0;
  for (uint64_t b = 0; b < bi.total_classes(); ++b) {
    const auto board = bi.unindex(b).canonical;
    std::array<int, 4> cnt{};
    std::array<unsigned, 4> mask{};
    for (Card c : board) {
      ++cnt[size_t(suit_of(c))];
      mask[size_t(suit_of(c))] |= 1u << rank_of(c);
    }
    int ndead = 0;
    std::array<int, 13> bdead{};
    std::map<unsigned, int> blocks;
    for (int s = 0; s < 4; ++s) {
      if (cnt[size_t(s)] + 5 - n >= 3) {
        ++blocks[mask[size_t(s)]];
      } else {
        ++ndead;
        for (int r = 0; r < 13; ++r) bdead[size_t(r)] += int((mask[size_t(s)] >> r) & 1u);
      }
    }
    std::vector<int64_t> M(size_t(K + 1), 0);
    M[0] = 1;
    for (int r = 0; r < 13; ++r) {
      std::vector<int64_t> nx(size_t(K + 1), 0);
      for (int j = 0; j <= K; ++j)
        for (int x = 0; x <= ndead - bdead[size_t(r)] && j + x <= K; ++x) nx[size_t(j + x)] += M[size_t(j)];
      M = nx;
    }
    auto mul = [&](const std::vector<int64_t>& a, const std::vector<int64_t>& c) {
      std::vector<int64_t> o(size_t(K + 1), 0);
      for (int i = 0; i <= K; ++i)
        for (int j = 0; i + j <= K; ++j) o[size_t(i + j)] += a[size_t(i)] * c[size_t(j)];
      return o;
    };
    std::vector<int64_t> L(size_t(K + 1), 0);
    L[0] = 1;
    for (const auto& [m, b_len] : blocks) {
      const int f = 13 - std::popcount(m);
      auto P = [&](int step) {
        std::vector<int64_t> p(size_t(K + 1), 0);
        for (int k = 0; k * step <= K; ++k) p[size_t(k * step)] = C(f, k);
        return p;
      };
      std::vector<int64_t> g(size_t(K + 1), 0);
      if (b_len == 1) {
        g = P(1);
      } else if (b_len == 2) {
        const auto a = mul(P(1), P(1)), c = P(2);
        for (int i = 0; i <= K; ++i) g[size_t(i)] = (a[size_t(i)] + c[size_t(i)]) / 2;
      } else {  // three live suits with one board mask: a flop like AsAhAd (four cannot be live)
        const auto a = mul(mul(P(1), P(1)), P(1)), c = mul(P(2), P(1)), d = P(3);
        for (int i = 0; i <= K; ++i) g[size_t(i)] = (a[size_t(i)] + 3 * c[size_t(i)] + 2 * d[size_t(i)]) / 6;
      }
      L = mul(L, g);
    }
    for (int d = 0; d <= K; ++d) total += uint64_t(M[size_t(d)] * L[size_t(K - d)]);
  }
  return total;
}

}  // namespace gs::test
