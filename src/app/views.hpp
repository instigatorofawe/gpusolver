// C3' app core, S2 U4b: the browser's content views (gui.md §2.5 "VIEW" and "NODE" columns, §2.6, §2.7,
// §2.12 context menus, §2.13 colours). Toolkit-free display models that the Slint BrowserViews component
// (apps/isolver/ui/browser/views.slint) only draws:
//
//  * the VIEW column: view modes (⌥⌘1-7), grid player (Actor / OOP / IP, ⌥⌘G), units (⌃⌘U, Space; D14),
//    frequencies (v0.2) and Show Folded Hands, each a catalog command id with its title, shortcut text,
//    enabled and checked state;
//  * the NODE values panel: board, pot, stacks, per-seat combos / EV / equity / EQR, the iteration stamps
//    ("strategy @ it 412", "values @ it 400 (stale)") and the Refresh button's state (⇧⌘R, nav.refresh);
//  * the grid heading, the cell context menu (copy the class range in Pio text, copy the combo table, pin,
//    selection, Show in Range Explorer (U7); locking hidden until U11) and the texts it copies;
//  * the "Show folded hands" overlay: classes in the starting range whose reach is zero at the node;
//  * the dock tabs (Log; Range Explorer, Runouts, Combos are v0.2).
//
// L2 (ui_layout_plan.md §3.2) keeps these models and adds the "Select data to display" buttons and the node
// info box's lines; the VIEW and NODE columns and the log dock are gone from the screen (the View menu and
// Settings keep the units, frequency and folded-hands controls), and the dock became the right column's
// Range Explorer | Combos tabs.
//
// UI thread; microseconds per node (one pass over the 1326 arrays at most).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/commands.hpp"
#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/line_view.hpp"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/settings.hpp"
#include "app/view_state.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- VIEW column (gui.md §2.5) ------------------------------------------------------------------------------

struct ViewOption {
  std::string id;        // the catalog command it runs: "view.mode.ev", "view.grid.oop", "view.units.pct"
  std::string title;     // "EV", "OOP (BB)", "% pot"
  std::string shortcut;  // "⌥⌘3" / "Ctrl+Alt+3"; "" when none
  std::string tip;       // tooltip: "EV heat map  (⌥⌘3)"
  bool enabled = true;
  bool checked = false;
};

struct ViewColumn {
  std::vector<ViewOption> modes;    // Strategy, Strategy+EV, EV, Equity, Range (EQR / Compare gated in features.hpp)
  std::vector<ViewOption> players;  // Actor, OOP, IP, Both (gated on Feature::kDoubleGrid)
  std::vector<ViewOption> units;    // chips, % pot, bb
  std::vector<ViewOption> freqs;    // combo, real (gated on Feature::kRealFrequency)
  ViewOption folded;                // Show Folded Hands (a setting; checkable)
  std::string player_cycle;         // "⌥⌘G" (View ▸ Cycle Grid Player)
  std::string units_cycle;          // "⌃⌘U, Space" (D14)
};

struct ViewColumnInput {
  ViewState view;
  gs::api::SeatVec seats;  // the node's seats, for "OOP (BB)"; empty: plain "OOP" / "IP"
  bool show_folded_hands = false;
  Platform platform = Platform::kMac;
  FrequencyMode frequency_mode = FrequencyMode::kCombo;
};
ViewColumn view_column(const ViewColumnInput& in);

// ---- "Select data to display" (L2: the Browser's middle column, ui_layout_plan.md §3.2 B6) -------------------
// Pio's order: the strategy views first (Strategy, Strategy+EV, S+R, Compare), then one row per seat of the
// node, in the node's seat order, with that seat's Range, Eq (equity), EV and Blockers. The short labels are
// the reference product's 3.8 ones; the tooltips carry the long names. A per-seat button sets the view mode
// and the grid seat in one step; Strategy and Strategy+EV show the player to act. The button ids are
// "view.data:<what>[:<seat>]" (data_button_view() applies them); S+R (Strategy+React), Compare and Blockers
// are hidden until their feature switches in features.hpp flip on.

struct DataRow {
  std::string label;                // "OOP (BB)"
  int seat = 0;
  std::vector<ViewOption> buttons;  // Range, Eq, EV (Blockers gated on Feature::kBlockersView)
};
struct DataButtons {
  std::vector<ViewOption> strategy;  // Strategy, Strategy+EV (S+R / Compare gated in features.hpp)
  std::vector<DataRow> seats;        // one per seat of the node
};
// `actor` is the node's actor (-1 at chance / terminal nodes: the grid then shows seat 0 unless a seat is picked).
// `only` (UA1): the seats that get a row (panel_seats(): the two live seats at a postflop node); nullptr = all.
DataButtons data_buttons(const ViewState& view, const gs::api::SeatVec& seats, int actor,
                         Platform platform = Platform::kMac, const std::vector<int>* only = nullptr);
// The view a data button gives (mode and grid seat; tab and units unchanged); nullopt for an unknown, disabled
// or out-of-range id (seat >= num_seats).
std::optional<ViewState> data_button_view(const ViewState& view, std::string_view id, size_t num_seats);
// Whether data button `id` is on: the current mode is its mode and the grid shows its seat (the actor for
// Strategy and Strategy+EV), whichever way the view names that seat (Actor or the seat index). The buttons'
// checked state and Workspace::is_on both use it.
bool data_button_on(const ViewState& view, std::string_view id, int actor, size_t num_seats);

// ---- NODE values panel (gui.md §2.5, §2.7; C5 values) -------------------------------------------------------

enum class ValuesState : uint8_t {
  kNone,       // no node, or the node has no value pass yet (Refresh computes one)
  kUnsolved,   // iteration 0: the tree is built but not solved
  kCurrent,    // values of the strategy shown
  kStale,      // values of an earlier iteration (the solver ran on); Refresh brings them up to date
  kEstimated,  // the engine estimated them (values_estimated): "≈"
};

struct NodeSeatValues {
  std::string name;  // "OOP (BB)"
  bool acting = false;
  bool shown = false;  // the grid shows this seat
  std::string combos, ev, ev_pot, equity, eqr;  // "287.3", "24.60" (current units), "44.7%", "47.2%", "95%"; "" = none
};

struct NodeValues {
  bool has_node = false;
  std::string board;   // "Qs Jh 2h 8d"
  std::string pot;     // current units
  std::string stacks;  // "OOP 943 / IP 943"
  std::string to_act;  // "OOP (BB) to act", "Turn card", "Showdown"
  // L2's node info box (ui_layout_plan.md §3.2 B1): "OOP (BB) Decision", or the street dealt at a chance node
  // ("Turn card"), "Fold", "Showdown"; the board as card indices (display suits) for the card chips; the pot
  // with each seat's chips in front on this street; the stacks.
  std::string heading;
  std::vector<int> board_cards;
  std::string pot_line;     // "Pot 73 (OOP 0 · IP 18)" (street_chips)
  std::string stacks_line;  // "Stacks OOP 943 · IP 925"
  std::vector<NodeSeatValues> seats;
  std::string ev_header;      // "EV" / "EV (% pot)" / "EV (bb)": the column title in the current units
  std::string strategy_note;  // "strategy @ it 412"
  std::string values_note;    // "values @ it 400 (stale)", "no values yet", "not solved", "≈ values @ it 400"
  ValuesState state = ValuesState::kNone;
  bool refresh_enabled = false;  // nav.refresh can run (a source is attached)
  std::string refresh_tip;       // "Refresh Values (⇧⌘R): a value pass at the current iteration"
  std::string description;       // one line for screen readers
  // PL7b: game caption ("PLO4 · pot-limit"; empty for NLHE no-limit) and optional node badge ("≈ abstracted").
  std::string game_label;
  std::string badge;
};
// `shown_seat` is the seat the grid shows (GridModel::seat), -1 for none. `line` is the navigation's line
// (NavResult::line, root .. node): the pot line's chips in front come from it (street_chips); without it (or
// when it ends elsewhere) the pot line has no per-seat part.
NodeValues node_values(const gs::api::NodeView* node, const NumberFormat& f, int shown_seat, bool can_refresh,
                       Platform platform = Platform::kMac, const gs::api::NodeHeaderVec& line = {},
                       std::string_view game_label = {}, bool is_omaha = false);

// PL7b (plo_ui.md §4.1, §4.8): game caption for NodeInfo ("PLO4 · pot-limit"; empty for NLHE no-limit) and
// hand noun ("Hands"/"hands" for K>2 Omaha spaces, "Combos"/"combos" for NLHE).
std::string game_label_for(std::string_view variant, std::string_view limit);
std::string game_label_for_spot(std::string_view spot_or_doc_json);
std::string hand_noun(bool is_omaha, bool plural = true, bool capitalized = false);

// Each seat's chips in front at the line's last node: what it has put in on the node's street. The street
// began at the line's last chance node (dealing moves no chips; at a chance node the new street has none in
// front yet) or, before any deal, at the spot root, whose `committed` holds the pre-spot share
// (nodeview.md §1). Per seat in the node's seat order; empty for an empty line.
std::vector<int64_t> street_chips(const gs::api::NodeHeaderVec& line);

// L2 options under the data buttons (Pio's checkboxes, in our words), ids "browser.option:…":
// "Update the tiles on click only" (refresh_on_click: Settings::data.refresh_on_hover inverted, wired), then
// Square size by weight, Normalize squares and Bar width by weight ("browser.option:weight:<n>", hidden
// until Feature::kWeightModes flips on in U15).
std::vector<ViewOption> view_options(const Settings& settings, std::optional<CellFill> cell_fill = std::nullopt,
                                     std::optional<bool> normalize_weights = std::nullopt);

// L2 options: the suit filter's rows, one per hole card of a hand ("1st card", "2nd card"; PLO passes 4).
// The game's hand size comes from the caller (hold'em: kHoldemHandCards).
inline constexpr int kHoldemHandCards = 2;
std::vector<std::string> suit_filter_rows(int hand_cards);

// L2 node info: per card of the node's board (display suits), the index of the line box (gs::app::build_line)
// whose chance node dealt it, or -1 for a card of the spot's own board (no chance node on this line).
std::vector<int> board_card_boxes(const std::vector<int>& board, const std::vector<LineBox>& line);
// Right-click ▸ Copy Link to Node: "isolver://open?sol=<solution_id>&file=<hint>&path=<canonical>"
// (node_paths.md, gui.md D36), the values percent-encoded; "" without a solution id.
std::string node_link(const std::string& solution_id, const std::string& file_hint, const std::string& path);

// ---- Grid heading ------------------------------------------------------------------------------------------

// "OOP (BB) to act   Strategy+EV   287.3 combos   @ it 412   EV in % pot" (the grid's title, the
// iteration stamp, and the EV unit in the modes that print EVs).
std::string grid_heading(const GridModel& g, ViewMode mode, Units units,
                         FrequencyMode freq = FrequencyMode::kCombo);

// ---- Cell context menu (gui.md §2.12 "Context menus on cells") ---------------------------------------------

struct CellMenuItem {
  std::string id;     // "cell.copy_range", "cell.copy_action_range", "cell.copy_combos", "cell.pin",
                      // "cell.select", "cell.clear_selection", "cell.range_explorer", "cell.lock"
  std::string title;  // "Copy Range of AKs (range text)"
  bool enabled = true;
  int group = 0;      // 0 copy, 1 pin / selection, 2 later versions; a separator goes between groups
};
// The classes a context-menu command on `cls` applies to: the whole multi-selection when `cls` is in it,
// else `cls` alone; empty for cls < 0.
std::vector<int> menu_targets(const GridInteraction& interaction, int cls);
// The menu for a right click on `cls` (-1: no cell; every item disabled). `filter` (engine action indices)
// adds "Copy Range of AKs Taking Bet 18" when the grid shows the acting seat.
std::vector<CellMenuItem> cell_menu(const GridModel& grid, const gs::api::NodeView* node,
                                    const GridInteraction& interaction, int cls, const ActionFilter& filter);

// Pio range text (gs::api::format_range) of `classes` for `seat` at the node: each combo's weight is its
// reach (starting weight x the seat's own strategy along the line). With `actions` (engine indices of the
// acting seat) the weight is reach x the summed strategy of those actions: the part of the range taking
// them (gui.md §2.12 "Copy = the selected action's range at the node in Pio text"). "" when nothing is left.
// `mask` (U7): only the combos the hand filter keeps (the Range Explorer's Copy, a box's Copy Range).
std::string class_range_text(const gs::api::NodeView& node, int seat, const std::vector<int>& classes,
                             const std::vector<int>& actions = {}, const std::vector<uint8_t>* mask = nullptr);
// Full range text for `seat` at the node (all 169 classes, optionally filtered by `actions` and/or `mask`).
std::string seat_range_text(const gs::api::NodeView& node, int seat, const std::vector<int>& actions = {},
                            const std::vector<uint8_t>* mask = nullptr);
// The combo tables of `classes` (gs::app::combo_table) as one tab-separated text with a single header line
// and a leading "class" column when there is more than one class. The header is the union of the classes'
// columns (an out-of-range class has no per-action EV columns): every value sits under its own heading.
std::string combo_tables_tsv(const gs::api::NodeView& node, int seat, const std::vector<int>& classes,
                             const ComboTableOptions& options);

// ---- Show folded hands (gui.md §2.6 "Show folded hands outlines them") ----------------------------------

// Starting weights (1326 each) per seat in the node's seat order, from the spot's `seats[].range` (gs.spot/2,
// or the "spot" of a gs.spotdoc/2), matched by seat id. A seat whose range is missing or does not parse gets an
// empty vector.
std::vector<std::vector<float>> initial_weights(const std::string& spot_json, const gs::api::SeatVec& seats);
// Classes that were in `seat`'s starting range (some live combo, i.e. not touching the board, has a
// starting weight) but have no reach at the node: the hands folded (or checked / called out of the range)
// earlier on the line. Ascending class indices; empty when `initial` is not 1326 long.
std::vector<int> folded_classes(const gs::api::NodeView& node, int seat, const std::vector<float>& initial);

// ---- Right column tabs (L2, ui_layout_plan.md §3.2 B10; the S2 dock's successor) -----------------------------

struct DockTab {
  std::string id;     // "dock.range_explorer", "dock.combos"
  std::string title;  // "Range Explorer", "Combos"
  std::string tip;
  bool enabled = true;
};
// Range Explorer (U7; the default tab) | Combos / Hands (the hovered class's / group's table). The log moved
// to the Tree tab (Solver ▸ Show Log).
std::vector<DockTab> dock_tabs(bool is_omaha = false);
inline constexpr int kDockRangeExplorerTab = 0;
inline constexpr int kDockCombosTab = 1;

}  // namespace gs::app
