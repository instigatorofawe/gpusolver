// Card and hole-card primitives.
//
// Card index = 4 * rank + suit, rank 0..12 = 2..A, suit 0..3 = c, d, h, s.
// This matches OMPEval's card indexing (and postflop-solver's), so ranks can be
// computed with omp::HandEvaluator directly.
#pragma once

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gs {

using Card = uint8_t;
inline constexpr int kNumCards = 52;
inline constexpr int kNumCombos = 1326;
inline constexpr Card kNoCard = 0xFF;

constexpr int rank_of(Card c) { return c >> 2; }
constexpr int suit_of(Card c) { return c & 3; }
constexpr Card make_card(int rank, int suit) { return Card(4 * rank + suit); }

inline std::optional<Card> parse_card(std::string_view s) {
  static constexpr std::string_view kRanks = "23456789TJQKA";
  static constexpr std::string_view kSuits = "cdhs";
  if (s.size() != 2) return std::nullopt;
  const auto r = kRanks.find(char(std::toupper(static_cast<unsigned char>(s[0]))));
  const auto u = kSuits.find(char(std::tolower(static_cast<unsigned char>(s[1]))));
  if (r == std::string_view::npos || u == std::string_view::npos) return std::nullopt;
  return make_card(int(r), int(u));
}

inline std::string card_string(Card c) {
  static constexpr char kRanks[] = "23456789TJQKA";
  static constexpr char kSuits[] = "cdhs";
  return {kRanks[rank_of(c)], kSuits[suit_of(c)]};
}

// Parses concatenated cards, e.g. "QsJh2h" -> {Qs, Jh, 2h}.
inline std::optional<std::vector<Card>> parse_cards(std::string_view s) {
  if (s.size() % 2) return std::nullopt;
  std::vector<Card> out;
  for (size_t i = 0; i < s.size(); i += 2) {
    auto c = parse_card(s.substr(i, 2));
    if (!c) return std::nullopt;
    out.push_back(*c);
  }
  return out;
}

// A two-card holding. Invariant: c1 != c2 (order not significant).
struct Hole {
  Card c1 = kNoCard, c2 = kNoCard;
  constexpr uint64_t mask() const { return (uint64_t{1} << c1) | (uint64_t{1} << c2); }
  constexpr bool operator==(const Hole&) const = default;
};

using CardMask = uint64_t;
constexpr CardMask card_bit(Card c) { return CardMask{1} << c; }

inline CardMask mask_of(const std::vector<Card>& cards) {
  CardMask m = 0;
  for (Card c : cards) m |= card_bit(c);
  return m;
}

}  // namespace gs
