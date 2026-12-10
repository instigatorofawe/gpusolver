// K-card private hands and their colex numbering (gs_poker; PLO package PL1, plo_scope.md §3.1 and §4.3,
// contracts in docs/design/plo.md §3).
//
// A hand of K cards (K = 2..6: hold'em, PLO4, PLO5, PLO6; 3 is allowed and unused) is a set; it is held as
// its cards in ascending card order plus the count (HoleCards). Every K-card set has one index, its colex
// rank (Knuth, TAOCP 4A §7.2.1.3):
//
//   cards c_1 < c_2 < ... < c_K   ->   index = C(c_1, 1) + C(c_2, 2) + ... + C(c_K, K)
//
// a bijection onto [0, C(52, K)) (PLO4 270,725, PLO5 2,598,960, PLO6 20,358,520: always a u32). Increasing
// index is lexicographic order on (c_K, c_(K-1), ..., c_1), so nested loops with the highest card outermost
// visit hands in index order, which the pair-table evaluator uses (omaha_eval.hpp rank_all).
//
// This is not the hold'em combo order of combos.hpp (lexicographic on (lo, hi)); the 1,326-combo engines keep
// theirs. For K = 2 the two numberings convert through colex2_to_combo / combo_to_colex2 (the PV1 regression
// compares a K-generic engine at K = 2 against the hold'em one through that permutation).
//
// Every function is thread-safe. The index, unrank and enumeration functions (colex_index, colex_hand,
// make_hole_cards, HandSpace::index / index_of / hand / mask / live_count, for_each_live) do not allocate. These
// do: live_hands (the vector), parse_hole_cards (parse_cards' vector), hole_cards_string (the string) and the
// HandSpace constructor when it throws. Keep the allocating ones off hot paths (an ES deal per iteration).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/variant.hpp"

namespace gs {

inline constexpr int kMaxHandCards = 6;
using HandIndex = uint32_t;

namespace detail {
constexpr std::array<std::array<uint32_t, kMaxHandCards + 1>, kNumCards + 1> make_binom52() {
  std::array<std::array<uint32_t, kMaxHandCards + 1>, kNumCards + 1> t{};
  for (int n = 0; n <= kNumCards; ++n) {
    t[size_t(n)][0] = 1;
    for (int k = 1; k <= kMaxHandCards; ++k)
      t[size_t(n)][size_t(k)] = n == 0 ? 0 : t[size_t(n - 1)][size_t(k - 1)] + t[size_t(n - 1)][size_t(k)];
  }
  return t;
}
inline constexpr auto kBinom52 = make_binom52();
}  // namespace detail

// C(n, k) for 0 <= n <= 52 and 0 <= k <= 6 (0 when k > n). C(52, 6) = 20,358,520 fits a u32.
constexpr uint32_t binom52(int n, int k) { return detail::kBinom52[size_t(n)][size_t(k)]; }

// A K-card hand: cards ascending (c[0] < ... < c[k-1]); entries past k are kNoCard.
struct HoleCards {
  std::array<Card, kMaxHandCards> c{kNoCard, kNoCard, kNoCard, kNoCard, kNoCard, kNoCard};
  uint8_t k = 0;

  constexpr std::span<const Card> cards() const { return {c.data(), size_t(k)}; }
  constexpr CardMask mask() const {
    CardMask m = 0;
    for (int i = 0; i < k; ++i) m |= CardMask{1} << c[size_t(i)];
    return m;
  }
  constexpr bool operator==(const HoleCards&) const = default;
};

// 1 to 6 distinct cards (< 52) in any order -> the hand; nullopt otherwise.
std::optional<HoleCards> make_hole_cards(std::span<const Card> cards);
// Concatenated card text in any order ("AsKsQhJh", case as parse_card), 1 to 6 distinct cards; nullopt on a
// parse error or duplicates.
std::optional<HoleCards> parse_hole_cards(std::string_view text);
// Canonical text: descending card order, so rank first, then suit s > h > d > c ("AsAhKsKh"). plo.md §3.2.
std::string hole_cards_string(const HoleCards& h);

// Colex index of the hand (any k in 1..6): sum over i of C(c[i], i + 1).
constexpr HandIndex colex_index(const HoleCards& h) {
  HandIndex r = 0;
  for (int i = 0; i < h.k; ++i) r += binom52(h.c[size_t(i)], i + 1);
  return r;
}
// Inverse of colex_index for hands of k cards; index < C(52, k) (asserted in debug builds).
HoleCards colex_hand(HandIndex index, int k);

// K = 2: colex index <-> combo_index (combos.hpp). Both are bijections on [0, 1326).
constexpr int colex2_to_combo(HandIndex i) {
  int hi = 1;
  while (binom52(hi + 1, 2) <= i) ++hi;
  const int lo = int(i) - int(binom52(hi, 2));
  return lo * (101 - lo) / 2 + hi - 1;
}
constexpr HandIndex combo_to_colex2(int combo) {
  // The combos with low card l start at combo_index(l, l + 1) = l * (103 - l) / 2.
  int lo = 0;
  while (lo < kNumCards - 2 && (lo + 1) * (103 - (lo + 1)) / 2 <= combo) ++lo;
  const int hi = combo - lo * (101 - lo) / 2 + 1;
  return HandIndex(lo) + binom52(hi, 2);
}

// The space of K-card hands, K = 2..6, numbered by colex index. Small (no tables): K-card hand lists for a
// board are produced on demand (live_hands, for_each_live).
class HandSpace {
 public:
  // Throws std::invalid_argument unless 2 <= cards <= 6.
  explicit HandSpace(int cards);
  // The space of a variant's hands. Hold'em gives K = 2 numbered in colex order like every K, not in the
  // combos.hpp order the hold'em engines use.
  static HandSpace of(Variant v) { return HandSpace(hole_cards(v)); }

  int cards() const { return k_; }
  HandIndex size() const { return size_; }  // C(52, K)
  // The name of this numbering, "colex", for every K including K = 2 / Variant::kNlhe. plo.md §3.3's `order`
  // field describes a solution's per-hand arrays, not this class: "colex" when they are indexed through
  // HandSpace, "combo" when an engine keeps the combos.hpp order (the hold'em engines). Take `order` from the
  // engine that wrote the arrays, never from HandSpace::of(variant).
  static constexpr std::string_view numbering() { return "colex"; }

  // h.k must equal cards() (asserted in debug builds).
  HandIndex index(const HoleCards& h) const;
  // Validating form: K distinct cards in any order; nullopt otherwise.
  std::optional<HandIndex> index_of(std::span<const Card> cards) const;
  HoleCards hand(HandIndex i) const { return colex_hand(i, k_); }
  CardMask mask(HandIndex i) const { return hand(i).mask(); }

  // Number of hands disjoint from `dead`: C(52 - |dead|, K).
  HandIndex live_count(CardMask dead) const;
  // Hands disjoint from `dead` in ascending index order.
  std::vector<HandIndex> live_hands(CardMask dead) const;

  // f(HandIndex, const HoleCards&) for every hand disjoint from `dead`, in ascending index order, without
  // allocating. Enumerates K-subsets of the live cards in colex order (the successor of positions p_0 < ... <
  // p_(K-1): raise the lowest p_i that can move, reset the ones below it).
  template <class F>
  void for_each_live(CardMask dead, F&& f) const {
    std::array<Card, kNumCards> live{};
    int m = 0;
    for (int c = 0; c < kNumCards; ++c)
      if (!((dead >> c) & 1)) live[size_t(m++)] = Card(c);
    if (m < k_) return;
    std::array<int, kMaxHandCards + 1> p{};
    for (int i = 0; i < k_; ++i) p[size_t(i)] = i;
    p[size_t(k_)] = m;  // sentinel
    HoleCards h;
    h.k = uint8_t(k_);
    for (;;) {
      for (int i = 0; i < k_; ++i) h.c[size_t(i)] = live[size_t(p[size_t(i)])];
      f(colex_index(h), static_cast<const HoleCards&>(h));
      int i = 0;
      while (i < k_ && p[size_t(i)] + 1 == p[size_t(i + 1)]) ++i;
      if (i == k_) return;
      ++p[size_t(i)];
      for (int j = 0; j < i; ++j) p[size_t(j)] = j;
    }
  }

 private:
  int k_;
  HandIndex size_;
};

}  // namespace gs
