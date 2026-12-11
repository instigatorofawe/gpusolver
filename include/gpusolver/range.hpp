// Ranges (a weight in [0, 1] per combo) and per-board private-hand lists.
//
// Text syntax (comma separated, whitespace tolerant, ranks case-insensitive):
//   AA            a pair (6 combos)
//   AKs AKo AK    suited (4) / offsuit (12) / both (16)
//   AhKh          one specific combo
//   22+           pairs 22..AA
//   A2s+ KTo+ K9+ kicker ascends up to just below the top card (A2s..AKs)
//   T9s-76s       same gap, top card descending (T9s, 98s, 87s, 76s)
//   A5s-A2s       same top card, kicker range
//   99-66         pair range
//   Dash ranges are accepted in either order. Any token may carry a weight: "AKs:0.5".
//   Later tokens override earlier ones for the combos they cover ("AA,AsAh:0" = AA minus AsAh).
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"

namespace gs {

// Thrown by Range::parse; what() names the offending token.
class RangeParseError : public std::invalid_argument {
 public:
  using std::invalid_argument::invalid_argument;
};

class Range {
 public:
  Range() { weights_.fill(0.f); }

  static Range parse(std::string_view text);  // throws RangeParseError
  static Range full();                        // every combo at weight 1

  float weight(int combo) const { return weights_[combo]; }
  float weight(Hole h) const { return weights_[combo_index(h)]; }
  void set_weight(int combo, float w) { weights_[combo] = w; }
  void set_weight(Hole h, float w) { weights_[combo_index(h)] = w; }
  const std::array<float, kNumCombos>& weights() const { return weights_; }

  int num_combos() const;  // combos with weight > 0
  bool empty() const { return num_combos() == 0; }

  // Compact text form; Range::parse(r.to_string()) == r exactly (weights printed shortest round-trip).
  std::string to_string() const;

  bool operator==(const Range&) const = default;

 private:
  std::array<float, kNumCombos> weights_;
};

// The private hands of one player on a board: every combo with weight > 0 that does not share a
// card with the board, in ascending combo index (see combos.hpp; c1 > c2 in each Hole), with its
// range weight as the initial reach. The list is fixed for a whole solve (built from the root board).
struct PrivateHands {
  std::vector<Hole> hands;
  std::vector<float> weights;
  int size() const { return int(hands.size()); }
};
PrivateHands private_hands(const Range& range, CardMask board);

// combo index -> position in `hands`, or -1 when absent.
using HandIndexMap = std::array<int16_t, kNumCombos>;
HandIndexMap hand_index_map(const std::vector<Hole>& hands);

// Whether one hand per range can be dealt from one deck (no two hands share a card): true card removal
// between N seats (the MCCFR preflop engines deal every seat, mccfr.md §2.2). An exact backtracking search
// over the combos with weight > 0, the smallest range first, stopped after `budget` combos tried (kUnknown).
// Full or wide ranges answer kYes at once; ranges that cannot be dealt together ("AA" for three seats) kNo.
enum class Dealable : uint8_t { kYes, kNo, kUnknown };
inline constexpr uint64_t kDealableBudget = uint64_t(1) << 20;
Dealable ranges_dealable(std::span<const std::array<float, kNumCombos>> weights,
                         uint64_t budget = kDealableBudget);
// PL8: the same search over any hand size (Omaha's K-card hands): per seat the card masks of the hands with
// weight > 0 (a full K-card range need not be listed: it always deals when the seats fit the deck). An empty list is
// kNo. A counting bound answers kNo first when the seats' hands need more of one card, rank or suit than the deck
// has (three seats of "AA**"), which the search could not exhaust within its budget.
Dealable hands_dealable(std::span<const std::vector<CardMask>> support, uint64_t budget = kDealableBudget);

}  // namespace gs
