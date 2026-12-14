// C3' app core, S2 U3: the setup fields of Tab 1, "Tree building & calculation" (gui.md §2.3). A gs.spot/2
// spot (contract C2, schemas/gs.spot.v2.json, docs/design/spot_v2.md) seen as the text fields, toggles and choices of the tab:
// ranges, board, pot, stacks, rake, the bet-size grid (street x player x kind), the Pio tree options and
// the calculation fields (engine block and targets of the .ispot).
//
// Every field has a string id ("range.oop", "size.turn.ip.raise", "opt.merging") and a fixed index in
// setup_fields(); the index is the row of the Slint `fields` model (ui/tree/*.slint refers to rows by
// number; test_app_tree_fields_order pins them). Seats are in display order: 0 = OOP, 1 = IP, which is the
// order of the spot's seats[] (postflop action order).
//
// Validation is live and engine-backed: ranges through gs::api::parse_range, sizes through
// gs::api::parse_sizes (Pio or engine syntax, tree.syntax), the whole spot through gs::api::check_spot,
// whose diagnostics (schemas/diagnostics.md) are mapped back to fields by JSON pointer. Edits return a new
// spot text and never drop members the tab does not show. Toolkit-free; any thread (pure functions).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/cards.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

enum class FieldKind : uint8_t {
  kRange,       // range text (Pio / postflop-solver syntax with :w weights)
  kBoard,       // 3-5 cards, "QsJh2h" (spaces and commas allowed)
  kChips,       // an amount > 0: pot, stacks, big blind
  kOptChips,    // an amount >= 0, or empty = none: rake cap (null = no cap), min bet
  kPercent,     // 0..100: rake %
  kOptPercent,  // 0..100, or empty = off: all-in threshold (% of the starting stack)
  kOptNumber,   // >= 0, or empty = no limit: add all-in only below this % of the pot
  kNumber,      // >= 0, empty = 0: merging, the engine's SPR thresholds
  kCount,       // integer >= 0, or empty / "-" = unlimited: raise caps
  kBetSizes,    // size list (bet)
  kRaiseSizes,  // size list (raise)
  kDonkSizes,   // size list (OOP's leading bet); empty = OOP's bet sizes, "none" = no donk bet
  kThreads,     // integer 0..kMaxThreads (0 = the profile's default)
  kAccuracy,    // >= 0, % of the starting pot (0 = no accuracy stop)
  kIterations,  // integer 0..kMaxIterations (0 = no limit)
  kBets,        // integer >= 1, or empty = unlimited: Pio's betting cap shown as a bets count (raise cap + 1)
  kSeconds,     // >= 0, or empty = no limit: stop after this many seconds of solving
};

struct FieldSpec {
  std::string_view id;
  std::string_view label;  // "OOP range" (undo labels: "Edit OOP range")
  FieldKind kind;
};
inline constexpr int kNumSetupFields = 43;
// Upper bounds of the calculation fields (the engine block's int32 threads, Targets' uint32 iterations).
inline constexpr int kMaxThreads = 1024;
inline constexpr uint32_t kMaxIterations = 4294967295u;
const std::array<FieldSpec, kNumSetupFields>& setup_fields();
int field_index(std::string_view id);  // -1 for an unknown id
const FieldSpec* find_field(std::string_view id);
bool is_calc_field(std::string_view id);  // "calc.*": the .ispot's engine block / targets, not the spot

enum class FieldState : uint8_t { kOk = 0, kEmpty = 1, kWarning = 2, kError = 3, kInfo = 4 };
struct FieldCheck {
  FieldState state = FieldState::kOk;
  std::string message;  // error or warning, engine wording where the engine parsed it
  std::string summary;  // shown with the field: "412.0 combos (31.1%)", "✓", "= 0.17 chips"
  std::string tip;      // tooltip: the engine form of sizes, notes on the syntax
  int32_t error_pos = -1, error_len = 0;  // the offending element: a byte span of the text
  bool ok() const { return state != FieldState::kError; }
  bool operator==(const FieldCheck&) const = default;
};

// Board text: "QsJh2h", "Qs Jh 2h", "qs,jh,2h" -> cards; 0 or 3-5 distinct cards. nullopt with `error`.
std::optional<std::vector<int32_t>> parse_board_text(std::string_view text, std::string* error = nullptr);
std::string format_board(std::span<const int32_t> cards);  // "QsJh2h"
// The span of a range parse error's token in `text` (gs::api::parse_range's message names it:
// "invalid range token 'AKx': ..."). {-1, 0} when the message names no token found in the text.
std::pair<int32_t, int32_t> range_error_span(std::string_view text, std::string_view message);
// PL7a (plo_ui.md §6.2): normalizes pasted suit symbols (♠♥♦♣ / ♤♡♢♧) to ASCII s h d c.
std::string normalize_suit_symbols(std::string_view text, bool* converted = nullptr);
// PL7a: defensive UTF-8 byte offset -> character (codepoint) offset.
size_t byte_to_char_offset(std::string_view utf8, size_t byte_offset);
// PL7a: cuts `text` into {prefix, span} at byte range [error_pos, error_pos + error_len) (UTF-8 safe),
// so Slint can draw an underline by measuring hidden Text elements without byte arithmetic.
std::pair<std::string, std::string> error_span_strings(std::string_view text, int32_t error_pos, int32_t error_len);
// A number field's text: "975", "27.5", "" (null). Shortest round-trip form.
std::string format_number(double v);
// Parses a number field ("1.5", " 2 ", "-" / "" = empty). nullopt when malformed; `empty` set for "".
std::optional<double> parse_number(std::string_view text, bool* empty = nullptr);

// A street of the game's tree, in order (the tab builds one size box per street and seat from these).
struct SetupStreet {
  std::string_view id;     // "flop": the street part of the field ids (size.<id>.<seat>.bet, opt.bets.<id>)
  std::string_view title;  // "Flop"
};

class SpotSetup {
 public:
  // ---- The game's structure, for the tab's generated rows (L3). The HU postflop setup: three streets
  // (flop, turn, river) and two seats; a preflop or multiway setup answers with its own.
  static std::span<const SetupStreet> streets();
  // nullopt (with `error`) unless `spot_json` is a JSON object with two seats.
  static std::optional<SpotSetup> parse(const std::string& spot_json, std::string* error = nullptr);
  std::string json() const;

  // ---- Seats in display order (0 = OOP, 1 = IP).
  const std::string& seat_id(int seat) const;  // "BB"
  std::string seat_label(int seat) const;      // "OOP (BB)"
  std::string seat_role(int seat) const;       // the seat's position name: "OOP", "IP"
  static std::string seat_key(int seat);       // the seat part of its field ids: "oop" (range.oop, size.flop.oop.bet)
  // Which of a street box's controls the seat has: a donk bet (OOP leading on turn and river), Don't 3-bet
  // (the last seat to act).
  bool has_donk(int seat, int street) const { return seat == 0 && street > 0; }
  bool has_dont_3bet(int seat) const { return seat == seat_count() - 1; }
  std::vector<int32_t> board() const;
  CardMask board_mask() const;
  double pot() const;
  double stack(int seat) const;
  double spr() const;  // effective stack / pot (0 when unknown)
  double big_blind() const;
  std::string variant() const;  // PL7a: game.variant ("nlhe", "plo4", "plo5", "plo6"), default "nlhe"
  bool is_omaha() const;        // PL7a: true for plo4 / plo5 / plo6
  std::string limit() const;    // PL7a: game.limit ("nl" or "pl"), default "pl" for Omaha, "nl" for NLHE
  bool is_pot_limit() const;    // PL7a: limit() == "pl"
  bool engine_syntax() const;  // tree.syntax == "engine"
  std::string range(int seat) const;
  int seat_count() const { return 2; }  // the HU engine's; the tab builds its rows from this
  // The first street the tree has: 0 flop, 1 turn, 2 river (from the board; flop when it has none).
  int start_street() const;
  bool stacks_differ() const;

  // ---- Text fields (setup_fields(), the spot ones; calc.* fields answer "" / an ok check).
  std::string value(std::string_view field) const;
  // Live validation of a draft (field-local; check_spot adds the cross-field checks).
  FieldCheck check(std::string_view field, const std::string& text) const;
  // Fast parse-only check (≤ 0.05 ms): on Omaha range fields, skips count_hands so the UI thread never stalls
  // while debounced off-thread counting runs (plo_ui.md §6.3).
  FieldCheck check_fast(std::string_view field, const std::string& text) const;
  // Apply `text` to `field` without running synchronous count_hands (uses check_fast on Omaha range fields).
  std::optional<std::string> apply_fast(std::string_view field, const std::string& text, bool same_sizes = false,
                                        FieldCheck* check_out = nullptr) const;
  // The spot with `text` in `field`, or nullopt when the text does not validate (`check` gets why).
  // same_sizes: a size of one seat is written to both seats ("Same sizes for both players").
  std::optional<std::string> apply(std::string_view field, const std::string& text, bool same_sizes = false,
                                   FieldCheck* check = nullptr) const;

  // ---- Toggles: "opt.add_allin" (Pio's Add all-in), "opt.dont_3bet", "opt.cap_limit" (cap mode limit), and
  // per street box (L3): "opt.add_allin.<street>.<oop|ip>" (the effective per-seat Add all-in: the street
  // entry's override over tree.add_allin) and "opt.dont_3bet.<street>" (IP's box; the entry's override over
  // tree.dont_3bet). Setting a box flag writes the canonical form the engine's normalizer writes (spot.cpp):
  // a global value plus explicit overrides only where a box differs.
  bool flag(std::string_view id) const;
  std::optional<std::string> set_flag(std::string_view id, bool on) const;
  // ---- Choices: "opt.force_flop" (none | oop_bet | oop_check_ip_bet), "tree.syntax" (pio | engine),
  // PL7a: "game.variant" (within same family: plo4 | plo5 | plo6), "game.limit" (nl | pl).
  std::string choice(std::string_view id) const;
  std::optional<std::string> set_choice(std::string_view id, std::string_view value) const;

  // ---- Actions.
  std::optional<std::string> swap_ranges() const;               // the <> button
  std::optional<std::string> copy_sizes(int from_seat) const;   // every street's bet / raise sizes
  bool sizes_equal() const;  // both seats have the same bet and raise sizes on every street
  std::optional<std::string> clear_sizes() const;              // every bet, raise and donk size emptied
  // Pio's "change only betting structure when loading": this spot with `other`'s tree block (seat ids of its
  // size entries and edits mapped by position, OOP to OOP and IP to IP); ranges, board, pot, stacks and the
  // game stay. nullopt when `other` has no tree.
  std::optional<std::string> with_tree_of(const SpotSetup& other) const;
  // The tree edits (E8) by kind: add_size, remove_action and the others (replace_sizes, raise_cap).
  struct EditCounts {
    int added = 0, removed = 0, other = 0;
  };
  EditCounts edit_counts() const;
  std::optional<std::string> with_range(int seat, const std::string& text) const;  // unchecked text

  // The field a check_spot diagnostic pointer names ("" when none: the tab lists it on its own).
  std::string field_for_pointer(std::string_view pointer) const;

 private:
  // Every box's effective Add all-in ([street][seat], flop..river, OOP / IP).
  std::array<std::array<bool, 2>, 3> add_allin_boxes() const;
  struct Impl;
  std::shared_ptr<const Impl> impl_;
};

// The undo label of an edit of `field`: "Edit OOP Range", "Edit Flop Bet Sizes", "Edit Board".
std::string edit_label(std::string_view field);

// PL7a (plo_ui.md §3.3): exact-solve block reason for an Omaha postflop spot (SRP flop refusal or > 0.8x RAM).
// Empty when allowed or for non-Omaha / preflop spots.
std::string plo_exact_solve_block_reason(const std::string& spot_json, uint64_t est_bytes = 0,
                                         uint64_t avail_bytes = 0);

}  // namespace gs::app
