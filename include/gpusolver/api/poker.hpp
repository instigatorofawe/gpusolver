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
// The suit map carrying heads-up flop spot `from` onto spot `to` when both have the same spot_key (version 3): their
// boards and ranges are suit-isomorphic (map = inverse(to's suit_perm) after from's). kInvalidArgument when either is
// not a valid postflop spot or the keys differ.
SuitMap spot_suit_map(const std::string& from_spot_json, const std::string& to_spot_json) noexcept;

// v0.2 (E10; gui_contracts.md §4.13): the lock editor's slider move (types.hpp LockAdjust). kInvalidArgument for
// wrong sizes or a target that does not sum to a positive value.
LockAdjustResult adjust_lock_strategy(const LockAdjust& in) noexcept;

}  // namespace gs::api
