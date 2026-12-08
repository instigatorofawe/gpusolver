// Colex addressing of hand-class multisets (gs_equity; docs/design/mc2t.md §2, preflop_scope.md §4.2).
//
// A k-way all-in between hand classes is an unordered multiset of k classes out of 169 (two or more seats may
// hold the same class). Sorting the classes ascending, h0 <= h1 <= ... <= h(k-1), and shifting each by its
// position turns the multiset into a strictly increasing set {h0 < h1 + 1 < ... < h(k-1) + k-1}, which the
// combinatorial number system ranks densely:
//
//   colex_index(h) = sum_i C(h_i + i, i + 1),   in [0, C(169 + k - 1, k)).
//
// The same addressing as the portfolio lookups' Threeway ColexIndex / ColexTuple (ported, not copied: the
// idea and the resulting order are the same, so a table indexed here lines up slot by slot with theirs).
// k = 2 gives the 14,365 class pairs with repetition, k = 3 the 818,805 triples, and the code works for any k.
//
// The heads-up tables also use the row-major upper triangle of the 169 x 169 class matrix (the portfolio's
// heads-up flattening): pair_index(i, j) for i <= j (14,365 slots, diagonal included) and pair_index_strict
// for i < j (14,196 slots). Note pair_index != colex_index for k = 2 (different orders, same slot count).
//
// Class indices are gpusolver's 13 x 13 grid (hand_classes.hpp, "AA" = 0 ... "32o" = 168), which is the
// portfolio's infoset grid too. Header-only and constexpr.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

#include "gpusolver/hand_classes.hpp"

namespace gs::equity {

constexpr uint64_t binomial(uint64_t n, uint64_t k) {
  if (k > n) return 0;
  if (k > n - k) k = n - k;
  uint64_t r = 1;
  for (uint64_t i = 1; i <= k; ++i) r = r * (n - k + i) / i;  // exact: r * (n-k+i) is divisible by i
  return r;
}

inline constexpr int kClasses = kNumHandClasses;                                   // 169
inline constexpr uint32_t kClassPairs = uint32_t(binomial(kClasses + 1, 2));       // 14,365 (i <= j)
inline constexpr uint32_t kClassPairsStrict = uint32_t(binomial(kClasses, 2));     // 14,196 (i < j)
inline constexpr uint32_t kClassTriples = uint32_t(binomial(kClasses + 2, 3));     // 818,805
static_assert(kClassPairs == 14'365 && kClassPairsStrict == 14'196 && kClassTriples == 818'805);

// Number of class multisets of size k (seats) over 169 classes.
constexpr uint64_t num_class_multisets(int k) { return binomial(uint64_t(kClasses + k - 1), uint64_t(k)); }

// Dense colex rank of a class multiset given in any order (classes in [0, 169), any k >= 1).
template <size_t K>
constexpr uint64_t colex_index(std::array<int, K> h) {
  std::sort(h.begin(), h.end());
  uint64_t index = 0;
  for (size_t i = 0; i < K; ++i) index += binomial(uint64_t(h[i]) + i, i + 1);
  return index;
}
constexpr uint32_t colex_index(int a, int b, int c) { return uint32_t(colex_index(std::array<int, 3>{a, b, c})); }

// Inverse of colex_index: the sorted multiset (ascending) behind a slot. Greedy from the top position down.
template <size_t K>
constexpr std::array<int, K> colex_tuple(uint64_t index) {
  std::array<int, K> h{};
  uint64_t rest = index;
  for (size_t i = K; i-- > 0;) {
    uint64_t e = i;  // the term C(e, i + 1) is zero below e = i + 1
    while (binomial(e + 1, i + 1) <= rest) ++e;
    rest -= binomial(e, i + 1);
    h[i] = int(e - i);
  }
  return h;
}
constexpr std::array<int, 3> colex_triple(uint32_t index) { return colex_tuple<3>(index); }

// Distinct seat orderings of a multiset: k! / prod(multiplicity!). For k = 3: 6, 3 or 1.
template <size_t K>
constexpr uint64_t num_orderings(std::array<int, K> h) {
  std::sort(h.begin(), h.end());
  uint64_t r = 1;
  for (uint64_t i = 2; i <= K; ++i) r *= i;
  size_t run = 1;
  for (size_t i = 1; i <= K; ++i) {
    if (i < K && h[i] == h[i - 1]) {
      ++run;
    } else {
      for (uint64_t m = 2; m <= run; ++m) r /= m;
      run = 1;
    }
  }
  return r;
}

// Row-major upper triangle of the 169 x 169 class matrix.
constexpr uint32_t pair_index(int i, int j) {  // i <= j
  return uint32_t(i * kClasses - i * (i - 1) / 2 + (j - i));
}
constexpr uint32_t pair_index_strict(int i, int j) {  // i < j
  return uint32_t(i * kClasses - i * (i + 1) / 2 + (j - i - 1));
}

}  // namespace gs::equity
