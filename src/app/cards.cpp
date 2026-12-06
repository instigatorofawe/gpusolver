#include "app/cards.hpp"

#include <cctype>

namespace gs::app {

namespace {
constexpr std::string_view kRanks = "23456789TJQKA";
constexpr std::string_view kSuits = "cdhs";
}  // namespace

char rank_char(int rank) { return rank >= 0 && rank < 13 ? kRanks[rank] : '?'; }
char suit_char(int suit) { return suit >= 0 && suit < 4 ? kSuits[suit] : '?'; }

std::string card_name(int card) {
  if (card < 0 || card >= kNumCards) return "??";
  return {rank_char(card_rank(card)), suit_char(card_suit(card))};
}

std::optional<int> parse_card(std::string_view s) {
  char rc = 0, sc = 0;
  if (s.size() == 2) {
    rc = s[0];
    sc = s[1];
  } else if (s.size() == 3 && s[0] == '1' && s[1] == '0') {  // "10d"
    rc = 'T';
    sc = s[2];
  } else {
    return std::nullopt;
  }
  const char r = static_cast<char>(std::toupper(static_cast<unsigned char>(rc)));
  const char su = static_cast<char>(std::tolower(static_cast<unsigned char>(sc)));
  const auto rp = kRanks.find(r), sp = kSuits.find(su);
  if (rp == std::string_view::npos || sp == std::string_view::npos) return std::nullopt;
  return make_card(static_cast<int>(rp), static_cast<int>(sp));
}

const std::array<ComboCards, kNumCombos>& combo_table() {
  static const auto table = [] {
    std::array<ComboCards, kNumCombos> t{};
    for (int lo = 0; lo < kNumCards; ++lo)
      for (int hi = lo + 1; hi < kNumCards; ++hi) t[combo_index(lo, hi)] = {uint8_t(lo), uint8_t(hi)};
    return t;
  }();
  return table;
}

std::string combo_name(int combo) {
  if (combo < 0 || combo >= kNumCombos) return "????";
  const ComboCards c = combo_table()[combo];
  return card_name(c.hi) + card_name(c.lo);
}

CardMask board_mask(std::span<const int32_t> board) {
  CardMask m = 0;
  for (const int32_t c : board)
    if (c >= 0 && c < kNumCards) m |= CardMask{1} << c;
  return m;
}

const std::array<HandClassInfo, kNumClasses>& class_table() {
  static const auto table = [] {
    std::array<HandClassInfo, kNumClasses> t{};
    for (int row = 0; row < kGridSize; ++row)
      for (int col = 0; col < kGridSize; ++col) {
        HandClassInfo& k = t[class_at(row, col)];
        k.row = row;
        k.col = col;
        const int r1 = 12 - row, r2 = 12 - col;  // grid 0 = A = rank 12
        const int hi = r1 > r2 ? r1 : r2, lo = r1 > r2 ? r2 : r1;
        k.name = {rank_char(hi), rank_char(lo)};
        if (row == col) {
          k.kind = ClassKind::kPair;
          for (int s1 = 0; s1 < 4; ++s1)
            for (int s2 = s1 + 1; s2 < 4; ++s2)
              k.combos[k.count++] = int16_t(combo_index(make_card(hi, s1), make_card(hi, s2)));
        } else if (row < col) {
          k.kind = ClassKind::kSuited;
          k.name += 's';
          for (int s = 0; s < 4; ++s)
            k.combos[k.count++] = int16_t(combo_index(make_card(hi, s), make_card(lo, s)));
        } else {
          k.kind = ClassKind::kOffsuit;
          k.name += 'o';
          for (int s1 = 0; s1 < 4; ++s1)
            for (int s2 = 0; s2 < 4; ++s2)
              if (s1 != s2) k.combos[k.count++] = int16_t(combo_index(make_card(hi, s1), make_card(lo, s2)));
        }
      }
    return t;
  }();
  return table;
}

const std::array<uint8_t, kNumCombos>& class_of_combo() {
  static const auto table = [] {
    std::array<uint8_t, kNumCombos> t{};
    const auto& classes = class_table();
    for (int k = 0; k < kNumClasses; ++k)
      for (int i = 0; i < classes[k].count; ++i) t[classes[k].combos[i]] = uint8_t(k);
    return t;
  }();
  return table;
}

}  // namespace gs::app
