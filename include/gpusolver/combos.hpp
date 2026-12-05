// Two-card combo indexing and card-mask helpers.
//
// Every unordered pair of distinct cards {a, b} has a canonical combo index in [0, 1326):
//   lo = min(a, b), hi = max(a, b),  combo_index = lo * (101 - lo) / 2 + hi - 1
// i.e. combos are numbered in lexicographic (lo, hi) order: {2c,2d}=0, {2c,2h}=1, ..., {Ah,As}=1325.
// This is the order postflop-solver uses for its private-hand lists, which makes per-hand
// cross-checks against it trivial.
//
// The canonical Hole for a combo stores the higher card first (c1 > c2), so it prints as "AhKh".
// All functions here are constexpr; the lookup tables are built at compile time.
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <string>

#include "gpusolver/cards.hpp"

namespace gs {

// Combo index from two distinct cards (either order). Pure arithmetic, no table.
constexpr int combo_index(Card a, Card b) {
  const int lo = a < b ? a : b, hi = a < b ? b : a;
  return lo * (101 - lo) / 2 + hi - 1;
}
constexpr int combo_index(Hole h) { return combo_index(h.c1, h.c2); }

namespace detail {
constexpr std::array<Hole, kNumCombos> make_combo_table() {
  std::array<Hole, kNumCombos> t{};
  int i = 0;
  for (int lo = 0; lo < kNumCards; ++lo)
    for (int hi = lo + 1; hi < kNumCards; ++hi) t[i++] = Hole{Card(hi), Card(lo)};
  return t;
}
constexpr std::array<CardMask, kNumCombos> make_combo_mask_table() {
  std::array<CardMask, kNumCombos> t{};
  const auto holes = make_combo_table();
  for (int i = 0; i < kNumCombos; ++i) t[i] = holes[i].mask();
  return t;
}
}  // namespace detail

inline constexpr std::array<Hole, kNumCombos> kComboHoles = detail::make_combo_table();
inline constexpr std::array<CardMask, kNumCombos> kComboMasks = detail::make_combo_mask_table();

// Canonical Hole (c1 > c2) for a combo index.
constexpr Hole combo_hole(int idx) { return kComboHoles[idx]; }
constexpr CardMask combo_mask(int idx) { return kComboMasks[idx]; }

// Hole with the higher card first.
constexpr Hole canonical_hole(Hole h) { return h.c1 > h.c2 ? h : Hole{h.c2, h.c1}; }

constexpr bool overlaps(CardMask a, CardMask b) { return (a & b) != 0; }
constexpr bool conflicts(Hole h, CardMask board) { return overlaps(h.mask(), board); }
constexpr int popcount(CardMask m) { return std::popcount(m); }
constexpr bool has_card(CardMask m, Card c) { return (m >> c) & 1; }

// Applies a suit permutation (perm[s] = image of suit s) to a card / hole / mask.
constexpr Card permute_suit(Card c, const std::array<uint8_t, 4>& perm) {
  return make_card(rank_of(c), perm[suit_of(c)]);
}
constexpr Hole permute_suit(Hole h, const std::array<uint8_t, 4>& perm) {
  return canonical_hole(Hole{permute_suit(h.c1, perm), permute_suit(h.c2, perm)});
}
constexpr CardMask permute_suit(CardMask m, const std::array<uint8_t, 4>& perm) {
  // Each suit is a 13-bit stripe at bit positions suit, suit+4, ...; move stripes as a whole.
  constexpr CardMask kSuitStripe = 0x1111111111111ull;  // bits 0, 4, ..., 48
  CardMask out = 0;
  for (int s = 0; s < 4; ++s) out |= ((m >> s) & kSuitStripe) << perm[s];
  return out;
}
// The transposition of suits a and b as a permutation.
constexpr std::array<uint8_t, 4> suit_swap(int a, int b) {
  std::array<uint8_t, 4> p{0, 1, 2, 3};
  p[a] = uint8_t(b);
  p[b] = uint8_t(a);
  return p;
}

// "AhKh" (higher card first).
inline std::string hole_string(Hole h) {
  const Hole c = canonical_hole(h);
  return card_string(c.c1) + card_string(c.c2);
}

}  // namespace gs
