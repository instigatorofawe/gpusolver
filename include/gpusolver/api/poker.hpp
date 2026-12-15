// gs::api poker services: contract C1 v1 (docs/design/gui.md §3.3).
// Stateless, cheap, callable from any thread; never blocks on a job. Every function is noexcept.
#pragma once

#include "gpusolver/api/types.hpp"

namespace gs::api {

struct RangeParse {
  Status status;
  FloatVec weights;  // 1326, combos.hpp order
  std::string normalized;
  double combos = 0;  // weighted combo count
};
RangeParse parse_range(const std::string& text) noexcept;   // Pio / postflop-solver syntax, ":w" weights
std::string format_range(const FloatVec& weights) noexcept;  // exact round trip (range.hpp to_string)

struct SizeParse {
  Status status;
  std::string normalized;  // engine syntax (tree_config.hpp)
  int32_t error_pos = -1;  // byte offset of the offending element, -1 when ok
};
SizeParse parse_sizes(const std::string& text, bool for_raise, bool pio_syntax) noexcept;

struct Diagnostic {
  int32_t severity = 2;  // 0 info, 1 warn, 2 error
  std::string pointer;   // JSON pointer into the spot (schemas/diagnostics.md)
  std::string message;
  int32_t line = 0;      // Pio tree configuration text: 1-based line it refers to; 0 = none (E4 addition)
};
using DiagnosticVec = std::vector<Diagnostic>;
struct SpotCheck {
  Status status;
  DiagnosticVec diagnostics;
  std::string normalized_json, spot_key;
};
SpotCheck check_spot(const std::string& spot_json) noexcept;  // < 5 ms typical

// PioSOLVER tree configuration text (Tree > Copy Config / Paste Config; decision 3, E4 addition to C1).
// Format and mapping: docs/design/spot_adapter.md §6. Nothing is dropped silently: every line that cannot
// be mapped (import) and every spot field Pio cannot express (export) is a Diagnostic with its `line`.
struct PioConfigText {
  Status status;
  std::string text;
  DiagnosticVec diagnostics;
};
PioConfigText export_pio_config(const std::string& spot_json) noexcept;
struct PioConfigImport {
  Status status;
  std::string spot_json;  // gs.spot/2: `base_spot_json` with the configuration applied (a gs.spot/1 base: kFormat)
  DiagnosticVec diagnostics;
};
// tree_only: keep the base spot's ranges, board, pot and stacks (Pio's "change only betting structure").
PioConfigImport import_pio_config(const std::string& text, const std::string& base_spot_json,
                                  bool tree_only) noexcept;

I32Vec class_of_combo() noexcept;  // 1326 -> 0..168 (grid order: row-major over ranks A..2)
StringVec class_names() noexcept;  // "AA", "AKs", ..., "32o" (169, grid order)

// Path formats for convert_path (node_paths.md).
inline constexpr int32_t kPathCanonical = 0, kPathPio = 1;
std::string convert_path(const std::string& spot_json, const std::string& path, int32_t from_fmt, int32_t to_fmt,
                         Status& out) noexcept;  // canonical <-> Pio r:0:c:b30

// ---- Hand categories (v0.2; contract: docs/design/gui_contracts.md §4.2, vectors tests/fixtures/categories) ----
// The category table: stable ids, keys and labels (W1; a fixed table, implemented). Any thread, microseconds.
CategoryDefs category_defs() noexcept;
// PL6x (plo_ui.md §7.3): category definitions by scheme ("nlhe/1" or "plo/1") with kind and order populated.
// Unknown scheme: kInvalidArgument at "scheme".
CategoryDefs category_defs(const std::string& scheme) noexcept;
// The exclusive draw class of a combo's draw flags (the Range Explorer's Draws rows): the first that holds of
// combo_draw, nut_flush_draw, flush_draw, 8out_straight_draw, 4out_straight_draw, backdoor, overcards,
// no_draw. Implemented (W1). Returns a DrawClass value.
int32_t draw_class_of(uint16_t draw_flags) noexcept;

struct Categories {
  Status status;
  StringVec made_names, draw_names;  // CategoryDef keys indexed by id: made, then draw flags by bit
  U8Vec made;    // 1326: MadeCategory (kNoCategory for combos that conflict with the board)
  U16Vec draws;  // 1326: DrawFlag bits
  // v0.2 additions (W1)
  U8Vec draw_class;  // 1326: draw_class_of(draws) (kNoCategory for blocked combos)
};
// Classifies every combo on a 3-5 card board (card indices, display suits). Implemented (E6);
// kInvalidArgument for another length, a repeated card or a card outside 0-51.
Categories classify_board(const I32Vec& board) noexcept;  // v0.2

// UA1 (unified_app.md §3.2, gui_contracts.md §4.15): the two-seat view of a postflop node (or a heads-up flop
// root) of an N-seat solution, for consumers written for heads-up (hand math, runout reports, Compare Nodes). With
// exactly two live_seats [OOP, IP] the rows of present, reach, ev, equity, eqr and matchups and the entries of seat_combos, seat_ev,
// seat_equity and seat_eqr become [OOP, IP]; seats keeps those two (Seat::index stays the solution's seat
// number, so seats[r].index == live_seats[r]); header.stacks / committed keep the two seats, and header.actor and
// each action's seat become the row (0 or 1). Per-actor data (strategy, action_ev, action_* aggregates), the
// board, categories, buckets, flags and live_seats are unchanged. Any other view (a preflop decision or terminal:
// no live seats; a multiway flop root; an error; a view already in two-seat form; MC14: a node inside a three-way pot,
// NodeFlags::pot_players 3, also with two live seats after a postflop fold) is returned as it is.
NodeView live_seat_view(const NodeView& view) noexcept;

// MC11 (gui_contracts.md §4.16; unified_app.md §3.5): path translation between a blueprint and the exact solve of
// a projection. `derived_from_json` is the projection's provenance.derived_from (Projection::derived_from_json, or a
// saved solve's provenance): its `path` is the blueprint's flop decision "<prefix>/D<flop>", the projected spot's
// root "-". A blueprint path "<prefix>/D<flop>/<suffix>" translates to "<suffix>" ("-" at the flop decision) with
// every dealt card mapped by the suit map; the reverse prepends the root and maps cards back.
// `suit_map` (4 entries, map[blueprint suit] = projected suit): empty = derived_from's translation.suit_map; for a
// blueprint flop other than derived_from's board (an isomorphic flop: a cache hit, unified_app.md §3.5) the map that
// carries that flop onto the board (spot_suit_map gives it between two spots with equal keys). The preflop steps
// must equal derived_from's prefix (seat prefixes ignored). Pure string work: no navigation, so isomorphic turn
// and river cards keep their display suits (each solution's canonical_path resolves them). kInvalidArgument for a
// malformed derived_from, path or map; kNotFound for a path of another line or flop, or above the flop decision.
PathTranslation to_projected_path(const std::string& derived_from_json, const std::string& blueprint_path,
                                  const U8Vec& suit_map) noexcept;
PathTranslation to_blueprint_path(const std::string& derived_from_json, const std::string& projected_path,
                                  const U8Vec& suit_map) noexcept;
// The suit map carrying 2-seat or 3-seat postflop spot `from` onto spot `to` when both have the same spot_key
// (version 3): their boards and ranges are suit-isomorphic (map = inverse(to's suit_perm) after from's).
// kInvalidArgument when either is not a valid postflop spot or the keys differ.
SuitMap spot_suit_map(const std::string& from_spot_json, const std::string& to_spot_json) noexcept;

// v0.2 (E10; gui_contracts.md §4.13): the lock editor's slider move (types.hpp LockAdjust). kInvalidArgument for
// wrong sizes or a target that does not sum to a positive value.
LockAdjustResult adjust_lock_strategy(const LockAdjust& in) noexcept;

// ---- PLO hands, ranges and equity (PL2; contracts docs/design/plo.md §4.5, §6.4; notes docs/design/pl2.md) ----
// `variant` is a gs.spot/2 name: "plo4", "plo5", "plo6" (and "nlhe" where noted). Hands are K cards of text in any
// order ("AsAhKsKh"); boards are card indices 0..51 (as classify_board). Any thread, no job.

// A diagnostic of the PLO range syntax: byte offset and length of the offending token in the text.
struct HandRangeDiagnostic {
  int32_t severity = 2;  // 1 warning, 2 error
  int32_t offset = 0;
  int32_t length = 0;
  std::string message;
};
using HandRangeDiagnosticVec = std::vector<HandRangeDiagnostic>;

struct HandRangeParse {
  Status status;    // kParseError (location = the byte offset as decimal text) or kInvalidArgument (variant)
  HandSpace space;  // the variant's hands, order "colex"
  FloatVec weights; // plo4: dense over space.count (colex); plo5 / plo6: one per entry of `hands`
  U32Vec hands;     // plo5 / plo6: hands with weight > 0, ascending colex index; empty for plo4
  std::string normalized;
  double hands_weighted = 0;  // sum of weights
  // PL2 additions
  uint64_t hands_matched = 0;              // hands with weight > 0
  HandRangeDiagnosticVec diagnostics;      // warnings, and the error when status is not ok
};
// PLO range syntax (plo.md §4 as settled by PL2): "AA**!AAA*:$ds", "15%", "(AA,KK)@50". "nlhe" is
// kInvalidArgument: hold'em ranges use parse_range. A range with no hand above weight 0 is kParseError.
HandRangeParse parse_hand_range(const std::string& variant, const std::string& text) noexcept;

struct HandCount {
  Status status;
  uint64_t hands = 0;  // hands with weight > 0
  double weighted = 0;
  // PL2 additions
  std::string normalized;
  HandRangeDiagnosticVec diagnostics;
  // PL6x additions (plo_ui.md §6.3, §7.3): matched hands disjoint from dead_cards (== hands / weighted when empty)
  uint64_t live = 0;
  double live_weighted = 0;
};
// As parse_hand_range without the weight arrays (no dense array for any K). An empty range counts 0 with status ok
// and its error in `diagnostics`.
HandCount count_hands(const std::string& variant, const std::string& expr) noexcept;
// PL6x: also counts live hands disjoint from `dead_cards` (distinct card indices 0..51; kInvalidArgument at
// "dead_cards" for an out-of-range or repeated card).
HandCount count_hands(const std::string& variant, const std::string& expr, const I32Vec& dead_cards) noexcept;

// PL6x (plo_ui.md §3.2, §7.3): largest legal street bet-to (pass-through of core max_bet_to). `limit` is "pl"
// (pot-limit: min(stack, pot_start + 3 * prev)) or "nl" (no-limit: stack).
int64_t pot_limit_max(const std::string& limit, int64_t pot_start, int64_t stack, int64_t prev) noexcept;

// PL6x (plo_ui.md §6.4, §7.3): hand rankings available for a variant ("plo4", "plo5", "plo6"). Empty when none.
struct RankingInfo {
  std::string name;          // machine name, e.g. "plo4_eq_v1"
  std::string label;         // display label, e.g. "Equity vs a random hand (PLO4)"
  double approx_stderr = 0;  // approximate equity standard error (0 for exact rankings)
};
using RankingInfoVec = std::vector<RankingInfo>;
RankingInfoVec rankings(const std::string& variant) noexcept;

// PL6x (plo_ui.md §6.2, §7.3): PLO range macros valid for `variant` ("plo4", "plo5", "plo6") with their exact
// expansion and plain-English description, for the "?" syntax help.
struct MacroInfo {
  std::string macro;        // e.g. "$ds"
  std::string expansion;    // e.g. "xxyy"
  std::string description;  // e.g. "Exactly two suits, two cards each"
};
using MacroInfoVec = std::vector<MacroInfo>;
MacroInfoVec range_macros(const std::string& variant) noexcept;

// PL6x (plo.md §3.6-§3.7): preflop suit-isomorphism class index in Waugh RoundIndexer({K}) order for every
// hand in colex order. For "plo4": 270,725 entries in 0..16431. Empty for unsupported variants.
U16Vec preflop_class_of_hand(const std::string& variant) noexcept;

// A hand's text and its colex index in the variant's hand space (plo.md §3.2-§3.3); "nlhe" uses the same colex
// numbering of 2-card hands (not the 1326-combo order of combos.hpp). Text is canonical: descending card index.
struct HandText {
  Status status;
  std::string text;
  uint32_t index = 0;
};
HandText hand_text(const std::string& variant, uint32_t index) noexcept;
HandText hand_index(const std::string& variant, const std::string& text) noexcept;

struct HandEquity {
  Status status;
  bool exact = false;
  uint64_t boards = 0;     // exact: runouts enumerated; Monte Carlo: samples
  uint64_t attempts = 0;   // Monte Carlo: deals drawn, rejected ones included
  DoubleVec equity, se;    // per player, ties split; se is 0 for exact results
  U64Vec share;            // exact: player i's equity is share[i] / denominator
  uint64_t denominator = 0;
  U64Vec wins, ties;       // exact: runouts won alone / tied for the best
};
// Exact all-in equity of 2 to 10 hands over every runout of `board` (0 to 5 cards): "plo4" / "plo5" / "plo6" and
// "nlhe". kInvalidArgument (location "hands/<i>" or "board") for a bad hand, board or shared card.
HandEquity equity(const std::string& variant, const StringVec& hands, const I32Vec& board) noexcept;
// Monte Carlo equity of 2 to 10 ranges (PLO syntax for plo*, hold'em syntax for nlhe; a single hand is a range of
// one; "*" is a random hand), `samples` accepted deals, seeded; the result does not depend on `threads` (0 = all
// cores). kParseError at "ranges/<i>" for a range that does not parse; kInvalidArgument for ranges that cannot be
// dealt together.
HandEquity equity_mc(const std::string& variant, const StringVec& ranges, const I32Vec& board, uint64_t samples,
                     uint64_t seed, int32_t threads) noexcept;

// TR2 (docs/design/trainer.md §7.2): board-free family key ("3f:<32 hex>") grouping solutions of one spot
// across different flops. Computed from normalized gs.spot/2 JSON before dead-combo stripping.
std::string spot_family_key(const std::string& spot_json, Status& out) noexcept;

}  // namespace gs::api
