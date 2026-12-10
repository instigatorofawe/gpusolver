// K-card hands and colex numbering (gs_poker; docs/design/pl1.md §2).
#include "gpusolver/hand_space.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <stdexcept>
#include <string>

namespace gs {

std::optional<HoleCards> make_hole_cards(std::span<const Card> cards) {
  if (cards.empty() || cards.size() > size_t(kMaxHandCards)) return std::nullopt;
  HoleCards h;
  CardMask seen = 0;
  for (Card c : cards) {
    if (c >= kNumCards || ((seen >> c) & 1)) return std::nullopt;
    seen |= CardMask{1} << c;
    h.c[h.k++] = c;
  }
  std::sort(h.c.begin(), h.c.begin() + h.k);
  return h;
}

std::optional<HoleCards> parse_hole_cards(std::string_view text) {
  const auto cards = parse_cards(text);
  if (!cards) return std::nullopt;
  return make_hole_cards(*cards);
}

std::string hole_cards_string(const HoleCards& h) {
  std::string s;
  for (int i = h.k - 1; i >= 0; --i) s += card_string(h.c[size_t(i)]);
  return s;
}

HoleCards colex_hand(HandIndex index, int k) {
  assert(k >= 1 && k <= kMaxHandCards && index < binom52(kNumCards, k));
  HoleCards h;
  h.k = uint8_t(k);
  // Greedy from the top: card i (1-based) is the largest c with C(c, i) <= the remainder. Each card is below
  // the previous one (the remainder is below C(c, i - 1)), so one downward scan serves every position.
  uint32_t rem = index;
  int c = kNumCards - 1;
  for (int i = k; i >= 1; --i) {
    while (binom52(c, i) > rem) --c;
    h.c[size_t(i - 1)] = Card(c);
    rem -= binom52(c, i);
    --c;
  }
  return h;
}

HandSpace::HandSpace(int cards) : k_(cards), size_(0) {
  if (cards < 2 || cards > kMaxHandCards)
    throw std::invalid_argument("HandSpace: hands of " + std::to_string(cards) + " cards (need 2 to 6)");
  size_ = binom52(kNumCards, cards);
}

HandIndex HandSpace::index(const HoleCards& h) const {
  assert(h.k == k_);
  return colex_index(h);
}

std::optional<HandIndex> HandSpace::index_of(std::span<const Card> cards) const {
  if (int(cards.size()) != k_) return std::nullopt;
  const auto h = make_hole_cards(cards);
  if (!h) return std::nullopt;
  return colex_index(*h);
}

HandIndex HandSpace::live_count(CardMask dead) const {
  constexpr CardMask kDeck = (CardMask{1} << kNumCards) - 1;
  return binom52(kNumCards - std::popcount(dead & kDeck), k_);
}

std::vector<HandIndex> HandSpace::live_hands(CardMask dead) const {
  std::vector<HandIndex> out;
  out.reserve(live_count(dead));
  for_each_live(dead, [&](HandIndex i, const HoleCards&) { out.push_back(i); });
  return out;
}

}  // namespace gs
