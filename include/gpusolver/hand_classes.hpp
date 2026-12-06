// The 169 starting-hand classes of the 13x13 strategy grid (E3: the class helpers range.cpp uses internally,
// made public for the facade, the CSV exporter and UPI). Header-only and constexpr.
//
// Grid order (gui.md §2.6, poker.hpp class_of_combo / class_names): row and column 0 = ace ... 12 = deuce;
// pairs on the diagonal, suited hands above it (row = higher rank), offsuit below (row = lower rank):
//   class_index = row * 13 + col,  "AA" = 0, "AKs" = 1, "AKo" = 13, "32o" = 168.
#pragma once

#include <array>
#include <string>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"

namespace gs {

inline constexpr int kNumHandClasses = 169;

enum class HandClassKind : uint8_t { kPair, kSuited, kOffsuit };

// Grid index of a combo (1326 order).
constexpr int hand_class_of(Hole h) {
  const int r1 = rank_of(h.c1), r2 = rank_of(h.c2);
  const int hi = r1 > r2 ? r1 : r2, lo = r1 > r2 ? r2 : r1;
  const int row = 12 - hi, col = 12 - lo;
  if (hi == lo) return row * 13 + row;
  return suit_of(h.c1) == suit_of(h.c2) ? row * 13 + col : col * 13 + row;
}
constexpr int hand_class_of_combo(int combo) { return hand_class_of(combo_hole(combo)); }

constexpr HandClassKind hand_class_kind(int cls) {
  const int row = cls / 13, col = cls % 13;
  return row == col ? HandClassKind::kPair : row < col ? HandClassKind::kSuited : HandClassKind::kOffsuit;
}
// Ranks (0 = deuce ... 12 = ace) of a class: hi >= lo.
constexpr int hand_class_hi(int cls) {
  const int row = cls / 13, col = cls % 13;
  return 12 - (row < col ? row : col);
}
constexpr int hand_class_lo(int cls) {
  const int row = cls / 13, col = cls % 13;
  return 12 - (row < col ? col : row);
}
// Combos in a class: 6 (pair), 4 (suited), 12 (offsuit).
constexpr int hand_class_size(int cls) {
  const HandClassKind k = hand_class_kind(cls);
  return k == HandClassKind::kPair ? 6 : k == HandClassKind::kSuited ? 4 : 12;
}

// "AA", "AKs", "AKo", ..., "32o".
inline std::string hand_class_name(int cls) {
  static constexpr char kRanks[] = "23456789TJQKA";
  std::string s{kRanks[hand_class_hi(cls)], kRanks[hand_class_lo(cls)]};
  const HandClassKind k = hand_class_kind(cls);
  if (k == HandClassKind::kSuited) s += 's';
  if (k == HandClassKind::kOffsuit) s += 'o';
  return s;
}

namespace detail {
constexpr std::array<int16_t, kNumCombos> make_class_table() {
  std::array<int16_t, kNumCombos> t{};
  for (int c = 0; c < kNumCombos; ++c) t[c] = int16_t(hand_class_of_combo(c));
  return t;
}
}  // namespace detail
// combo index -> class index.
inline constexpr std::array<int16_t, kNumCombos> kComboClass = detail::make_class_table();

// Combo indices of a class in ascending combo order; returns the count.
constexpr int hand_class_combos(int cls, std::array<int, 12>& out) {
  int n = 0;
  for (int c = 0; c < kNumCombos; ++c)
    if (kComboClass[c] == cls) out[n++] = c;
  return n;
}

}  // namespace gs
