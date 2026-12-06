// C3' app core: cards, combos and the 169 hand classes (docs/design/gui.md §5.1, R3.2).
//
// The numbering is C1's (include/gpusolver/api/types.hpp, tests/fixtures/api/README.md), so per-hand arrays
// from gs::api index straight into these tables:
//   card   = 4 x rank + suit, rank 0 = '2' .. 12 = 'A', suit 0 = c, 1 = d, 2 = h, 3 = s ("2c" = 0, "As" = 51)
//   combo  = 0..1325, lo = min card, hi = max card, index = lo x (101 - lo) / 2 + hi - 1 ({2c,2d} = 0)
//   class  = 0..168, the 13 x 13 grid row-major over ranks A..2: row == col pairs, row < col suited
//            (above the diagonal), row > col offsuit; class 1 = "AKs", 13 = "AKo", 168 = "22"
// tests/app/test_app_cards.cpp checks these tables against gs::api::class_of_combo() / class_names().
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace gs::app {

inline constexpr int kNumCards = 52;
inline constexpr int kNumCombos = 1326;
inline constexpr int kNumClasses = 169;
inline constexpr int kGridSize = 13;

using CardMask = uint64_t;  // bit c = card c

constexpr int card_rank(int card) { return card >> 2; }
constexpr int card_suit(int card) { return card & 3; }
constexpr int make_card(int rank, int suit) { return 4 * rank + suit; }

std::string card_name(int card);                    // "As"; "??" when out of range
std::optional<int> parse_card(std::string_view s);  // "As", "aS", "Td", "10d"; nullopt if malformed
char rank_char(int rank);                           // 0 -> '2' .. 12 -> 'A'
char suit_char(int suit);                           // 0 -> 'c' .. 3 -> 's'

struct ComboCards {
  uint8_t lo = 0, hi = 0;  // lo < hi
};
const std::array<ComboCards, kNumCombos>& combo_table();
constexpr int combo_index(int a, int b) {
  const int lo = a < b ? a : b, hi = a < b ? b : a;
  return lo * (101 - lo) / 2 + hi - 1;
}
inline CardMask combo_mask(int combo) {
  const ComboCards c = combo_table()[combo];
  return (CardMask{1} << c.lo) | (CardMask{1} << c.hi);
}
std::string combo_name(int combo);  // high card first: "AsKs", "QhQd"
CardMask board_mask(std::span<const int32_t> board);

// Hand classes in grid order.
enum class ClassKind : uint8_t { kPair, kSuited, kOffsuit };
struct HandClassInfo {
  std::string name;  // "AKs"
  ClassKind kind = ClassKind::kPair;
  int row = 0, col = 0;              // grid position (0 = A)
  std::array<int16_t, 12> combos{};  // combo indices; `count` are valid (6 pair, 4 suited, 12 offsuit)
  int count = 0;
};
const std::array<HandClassInfo, kNumClasses>& class_table();
const std::array<uint8_t, kNumCombos>& class_of_combo();  // combo -> class
constexpr int class_at(int row, int col) { return row * kGridSize + col; }

}  // namespace gs::app
