// Bet-tree configuration: pot, stacks, per-street per-player bet/raise sizes and all-in rules.
//
// Size strings use postflop-solver's documented compact syntax (comma-separated, whitespace ignored):
//   "N%"     pot-relative: N% of the pot after the bettor calls (for a first bet: of the current pot)
//   "Nx"     previous-bet-relative (raises only): raise to N times the opponent's bet on this street
//   "Nc"     constant: bet N chips, or raise by N chips over the call (N integer)
//   "NcMr"   constant raise with per-size raise cap (raises only): offered while < M raises on the street
//   "e"      geometric: equal pot fraction on every remaining street so the last one is all-in
//   "Ne"     geometric over N streets (N >= 1); "NeM%" / "eM%" also caps the size at M% of the pot
//            For raises, N is reduced by the number of raises already made on the street.
//   "a"      all-in
// Example: BetSizeOptions::parse("33%, 75%, a", "3x").
//
// Amounts are integer chips. All semantics (rounding, min-raise, all-in add/force, merging, donk bets)
// are documented in docs/design/m2.md together with the black-box cross-check against postflop-solver.
#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gs {

enum class Street : uint8_t { kFlop = 0, kTurn = 1, kRiver = 2 };
inline constexpr int kNumStreets = 3;
constexpr int street_index(Street s) { return int(s); }
const char* street_name(Street s);

struct BetSize {
  enum class Kind : uint8_t { kPotRelative, kPrevBetRelative, kConstant, kGeometric, kAllIn };
  Kind kind = Kind::kPotRelative;
  // kPotRelative: pot fraction (0.75 = 75%). kPrevBetRelative: multiplier. kConstant: chips.
  // kGeometric: maximum pot fraction (infinity = uncapped).
  double value = 0;
  // kGeometric: number of streets (0 = street default: flop 3, turn 2, river 1).
  // kConstant: per-size raise cap (0 = none).
  int count = 0;

  static BetSize pot(double fraction) { return {Kind::kPotRelative, fraction, 0}; }
  static BetSize prev(double multiple) { return {Kind::kPrevBetRelative, multiple, 0}; }
  static BetSize constant(int chips, int raise_cap = 0) {
    return {Kind::kConstant, double(chips), raise_cap};
  }
  static BetSize geometric(int streets = 0, double max_pot = std::numeric_limits<double>::infinity()) {
    return {Kind::kGeometric, max_pot, streets};
  }
  static BetSize all_in() { return {Kind::kAllIn, 0, 0}; }
  bool operator==(const BetSize&) const = default;
};

// Parses a comma-separated size list. `for_raise` enables "x" and "r" forms. Empty / all-whitespace input
// gives an empty list. Throws std::invalid_argument with a message naming the offending element.
std::vector<BetSize> parse_bet_sizes(std::string_view s, bool for_raise);
std::string to_string(const BetSize& b);

struct BetSizeOptions {
  std::vector<BetSize> bet;    // first bet on a street
  std::vector<BetSize> raise;  // raises
  static BetSizeOptions parse(std::string_view bet, std::string_view raise);
  bool operator==(const BetSizeOptions&) const = default;
};

struct TreeConfig {
  Street initial_street = Street::kFlop;
  int32_t starting_pot = 0;     // chips in the pot before the first postflop action (> 0)
  int32_t effective_stack = 0;  // chips each player has behind (> 0)
  // sizes[street][player], player 0 = OOP (acts first on every street), 1 = IP.
  std::array<std::array<BetSizeOptions, 2>, kNumStreets> sizes{};
  // OOP's opening bet sizes on the turn / river when OOP called a bet to end the previous street
  // ("donk" bets). nullopt = use OOP's regular bet sizes. Index 0 (flop) is ignored.
  std::array<std::optional<std::vector<BetSize>>, kNumStreets> donk_sizes{};
  // Add an all-in action when (stack behind after calling) / (pot after calling) <= this (0 = off).
  double add_allin_threshold = 1.5;
  // Turn a bet or raise into all-in when the SPR after the opponent calls it is <= this (0 = off).
  double force_allin_threshold = 0.15;
  // PioSOLVER-style merging of near-duplicate sizes (0 = off); see docs/design/m2.md.
  double merging_threshold = 0.1;
  // Extension (not in postflop-solver): maximum number of raises per street (after the opening bet);
  // -1 = unlimited. When reached, a player facing a bet can only fold or call.
  std::array<int, kNumStreets> max_raises{-1, -1, -1};

  // Convenience: same sizes for both players on one street.
  void set_sizes(Street s, const BetSizeOptions& o) { sizes[street_index(s)] = {o, o}; }

  // Throws std::invalid_argument describing the first problem found.
  void validate() const;
};

}  // namespace gs
