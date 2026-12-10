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
//   "a"      all-in (under pot-limit: the largest legal amount, see TreeConfig::limit)
//   "pot"    alias of "100%"; "max" alias of "a" (the largest legal amount: all-in under no-limit, the
//            pot-limit maximum under pot-limit; docs/design/plo.md §5.2)
// Example: BetSizeOptions::parse("33%, 75%, a", "3x").
//
// Amounts are integer chips. All semantics (rounding, min-raise, all-in add/force, merging, donk bets)
// are documented in docs/design/m2.md together with the black-box cross-check against postflop-solver;
// pot-limit (TreeConfig::limit) in docs/design/pl3.md.
#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/variant.hpp"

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
  // Original size expression text as entered (e.g. "52", "e", "3x", "2.8x", "50%", "120c") for bet-size
  // provenance (E8b). Empty when constructed in code; ignored by semantic equality below.
  std::string text;

  static BetSize pot(double fraction) { return {Kind::kPotRelative, fraction, 0, {}}; }
  static BetSize prev(double multiple) { return {Kind::kPrevBetRelative, multiple, 0, {}}; }
  static BetSize constant(int chips, int raise_cap = 0) {
    return {Kind::kConstant, double(chips), raise_cap, {}};
  }
  static BetSize geometric(int streets = 0, double max_pot = std::numeric_limits<double>::infinity()) {
    return {Kind::kGeometric, max_pot, streets, {}};
  }
  static BetSize all_in() { return {Kind::kAllIn, 0, 0, {}}; }
  bool operator==(const BetSize& o) const { return kind == o.kind && value == o.value && count == o.count; }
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

// PioSOLVER's global tree-building options (E4b; docs/design/spot_adapter.md §5). Every default is "off" and
// leaves the tree exactly as built without them. Amounts are integer chips, like the rest of TreeConfig.
struct PioTreeOptions {
  // "All-in threshold": a bet or raise after which the bettor would have put more than this fraction of the
  // starting effective stack into the pot (since the root) becomes all-in. nullopt = off. Range [0, 1]
  // (0: every bet is all-in; 1: never).
  std::optional<double> allin_threshold;
  // "Add all-in" per [street][player]: add an all-in where the player already has at least one bet / raise
  // size at the node, and only if the all-in, as an increment over the call, is less than
  // add_allin_max_pot x the pot after the call (infinity = no limit).
  std::array<std::array<bool, 2>, kNumStreets> add_allin{};
  double add_allin_max_pot = std::numeric_limits<double>::infinity();
  // Betting-cap mode for TreeConfig::max_raises: false = limit mode (after the last allowed raise only fold /
  // call follow; the pre-E4b behaviour), true = NL / max mode (the last allowed bet, i.e. raise number
  // max_raises[s], or the opening bet when max_raises[s] == 0, is the maximum legal amount only: all-in under
  // no-limit, the pot-limit maximum under pot-limit, gs.spot/2 cap_mode "nl" / "max"; plo.md §5.2).
  bool cap_allin = false;
  // "Don't 3-bet" per street: after OOP check, IP bet, OOP raise, IP has no raise option.
  std::array<bool, kNumStreets> dont_3bet{};
  // "Force flop actions" (only when the tree starts on the flop): kOopBet removes OOP's check at the root;
  // kOopCheckIpBet removes OOP's bets at the root and IP's check behind.
  enum class ForceFlop : uint8_t { kNone, kOopBet, kOopCheckIpBet };
  ForceFlop force_flop = ForceFlop::kNone;
  // "Minimum bet" in chips: bet and raise increments below it are raised to it (0 = off).
  int32_t min_bet = 0;
  // "Use only one bet / raise size if there was a raise before": once any raise was made since the root,
  // these lists replace the player's regular bet (or donk) / raise lists wherever the regular list is
  // non-empty. nullopt = off.
  std::optional<BetSizeOptions> after_raise;
};

// Per-node / per-subtree tree edit applied in order during ActionTree construction (E8; contract C2
// schemas/gs.spot.v1.json $defs/tree_edit, docs/design/gui_contracts.md §4.7).
//
// `at` is a canonical template path (node_paths.md §4: "-" for the root, "/" between steps, "D*" for chance
// steps). An optional engine-player prefix ("0:" = OOP, "1:" = IP) on an action step is checked against the
// acting player at that decision node.
struct TreeEdit {
  enum class Op : uint8_t { kAddSize, kRemoveAction, kReplaceSizes, kRaiseCap };
  enum class Scope : uint8_t { kSubtree, kNode };

  Op op = Op::kAddSize;
  std::string at;  // canonical template path, e.g. "-", "X/B18", "X/B18/C/D*"

  // kAddSize: one bet or raise size to add at decision node `at`.
  BetSize size;

  // kRemoveAction: canonical action token ("B18", "R54", "A975") to remove at decision node `at`.
  std::string action;

  // kReplaceSizes: replacement bet / raise size lists at `at` (kNode) or `at` and below (kSubtree).
  std::optional<std::vector<BetSize>> bet;
  std::optional<std::vector<BetSize>> raise;
  int player = -1;  // -1 = both players, 0 = OOP, 1 = IP
  std::array<bool, kNumStreets> streets{true, true, true};
  Scope scope = Scope::kSubtree;

  // kRaiseCap: raises still allowed on `at`'s street from `at` onward (>= 0).
  int cap = 0;

  static TreeEdit add_size(std::string at, BetSize size);
  static TreeEdit remove_action(std::string at, std::string action);
  static TreeEdit replace_sizes(std::string at, std::optional<std::vector<BetSize>> bet,
                                std::optional<std::vector<BetSize>> raise, int player = -1,
                                std::array<bool, kNumStreets> streets = {true, true, true},
                                Scope scope = Scope::kSubtree);
  static TreeEdit raise_cap(std::string at, int cap);

  bool operator==(const TreeEdit&) const = default;
};

// Thrown by TreeConfig::validate / ActionTree / count_tree_nodes when an edit at `index` is invalid.
// Inherits std::invalid_argument so callers catching std::invalid_argument still catch it, while spot::check
// maps (index, field) to a JSON pointer (/tree/edits/<i>/<field>).
struct TreeEditError : std::invalid_argument {
  enum class Field : uint8_t { kEdit, kAt, kSize, kAction, kBet, kRaise, kCap };
  size_t index = 0;
  Field field = Field::kEdit;
  TreeEditError(size_t idx, Field f, const std::string& msg)
      : std::invalid_argument(msg), index(idx), field(f) {}
};

// True iff `s` is a canonical bet / raise / all-in action token ("B18", "R54", "A975").
bool is_removable_action_token(std::string_view s);

// The largest legal street bet-to (PL3; plo_scope.md §2.3, plo.md §5.1) for a player with `stack` chips
// behind at the street's start, facing the opponent's street bet-to `prev` (0 when opening), on a street that
// started with `pot_start` in the pot. No-limit: the stack. Pot-limit: the pot after calling, added to the
// call, prev + (pot_start + 2 prev) = pot_start + 3 prev, capped at the stack. Integer bets give an integer
// maximum, so no rounding is involved. (Heads-up form; the N-seat builder passes its own base pot,
// multiway_tree.hpp.)
constexpr int32_t max_bet_to(BetLimit limit, int64_t pot_start, int32_t stack, int32_t prev) {
  if (limit == BetLimit::kNoLimit) return stack;
  const int64_t pl = pot_start + 3 * int64_t(prev);
  return pl < int64_t(stack) ? int32_t(pl) : stack;
}

struct TreeConfig {
  Street initial_street = Street::kFlop;
  int32_t starting_pot = 0;     // chips in the pot before the first postflop action (> 0)
  int32_t effective_stack = 0;  // chips each player has behind (> 0)
  // Betting limit (PL3, docs/design/pl3.md). kNoLimit builds every tree exactly as before. kPotLimit clamps
  // every computed size (N%, Nx, Nc, e, a) to max_bet_to(); "a" then means the maximum (path label A only
  // when that is the whole stack, B / R otherwise). The all-in rules are "conservative" (plo.md §5.2):
  // add_allin_threshold, pio.add_allin, force_allin_threshold and pio.allin_threshold add or force the all-in
  // only where it is legal (stack <= the pot-limit maximum); pio.cap_allin makes the last allowed bet the
  // maximum.
  BetLimit limit = BetLimit::kNoLimit;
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
  // Rake (postflop-solver's TreeConfig rake_rate / rake_cap; docs/design/rake.md). At a terminal whose pot is
  // P = starting_pot + 2 x (the amount both players matched since the root; an uncalled bet is returned
  // first), the winner gets P / 2 - min(P x rake_rate, rake_cap) back relative to its half of the pot, and
  // a split pot costs each player half the rake. rake_rate in [0, 1]; rake_cap >= 0 chips, +infinity = no
  // cap (gs.spot/2 `game.rake {pct, cap}`: rate = pct / 100, cap null = infinity). The tree itself does not
  // depend on rake; only terminal values and the exploitability definition do (see raked()).
  double rake_rate = 0;
  double rake_cap = std::numeric_limits<double>::infinity();
  // pfs is_raked(): rake_rate > 0 and rake_cap > 0. Then every terminal is raked (P > 0) and exploitability
  // is ((mes_0 - ev_0) + (mes_1 - ev_1)) / 2 instead of (mes_0 + mes_1) / 2 (the game is not zero-sum).
  bool raked() const { return rake_rate > 0 && rake_cap > 0; }
  // Rake taken from a pot of `pot` chips (pfs evaluate_internal: min(pot * rate, cap), in f64).
  double rake_of(double pot) const {
    const double r = pot * rake_rate;
    return r < rake_cap ? r : rake_cap;
  }

  // Convenience: same sizes for both players on one street.
  void set_sizes(Street s, const BetSizeOptions& o) { sizes[street_index(s)] = {o, o}; }

  // PioSOLVER global options (E4b); defaults leave the tree unchanged. (Placed apart from max_raises so
  // that the parallel rake fields of E15, inserted after max_raises, merge without a conflict.)
  PioTreeOptions pio;

  // Per-node / per-subtree tree edits applied in order (E8). An empty list reproduces unedited trees bit for
  // bit.
  std::vector<TreeEdit> edits;

  // Throws std::invalid_argument (or TreeEditError for edit errors) describing the first problem found.
  void validate() const;
};

}  // namespace gs
