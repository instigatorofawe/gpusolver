// S2 U4b, L2: the Browser's content views of one document window (gui.md §2.5-§2.7; ui_layout_plan.md §3.2):
// the toolkit side of the top row's node info box and of the BrowserViews component (ui/browser/views.slint).
// It owns the views' state and models and feeds the window's `ViewsBridge` global:
//
//  * the strategy grid (StrategyGridFeed) with the hover / pin / selection / focus / ⌥ freeze interaction
//    (GridInteraction), the action filter (ActionFilter, filter_view), the heat legend in the value views,
//    the Show Folded Hands outlines and the cell context menu (copy range / combos, pin, selection);
//  * the node info box (heading, board cards with the line box that dealt each, pot, stacks, "values @ it N",
//    Refresh) and the graph slot's values table;
//  * "Select data to display" (data_buttons: the strategy views and a Range / Eq / EV / Blockers row per
//    seat) and the options (refresh on click; the weight modes and suit rows disabled until U15 / U7);
//  * the action boxes, the combo tiles of GridInteraction::detail_class() (all at once, ⌥ freeze) and the
//    right column's tabs, Range Explorer | Combos (the per-combo table: sort, Copy);
//  * U7: the graph (gs::app::range_graph), the Range Explorer (gs::app::range_explorer) and the hand filter
//    they and the suit rows edit (ViewState::filter; the grid, tiles and tables draw what it leaves out as
//    out of range), the explorer row hover preview, the action boxes' weighted selection, Customize….
//
// The logic is the app core's (src/app/views.hpp, grid_model.hpp, pk_grid.hpp, pk_combo.hpp); this class
// only converts and wires. The document window (document.cpp) calls bind() once and apply_*() when the
// browser model or the view changed; clicks that are commands (view.data:*, nav.refresh, browser.option:*)
// go back to it through Host::command, so menus, shortcuts and these controls share one path.
// UI thread only.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "app.h"
#include "app/browser_layout.hpp"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/plo_browser.hpp"
#include "app/plo_compare.hpp"  // PL7e-3
#include "app/range_explorer.hpp"
#include "app/range_graph.hpp"
#include "app/runouts_model.hpp"
#include "app/settings.hpp"
#include "app/views.hpp"
#include "app/workspace.hpp"
#include "component_adapters.hpp"
#include "plo_hand_table_model.hpp"

namespace isolver {

// ViewsBridge.probes slots (the Slint files write the same numbers): the gate's handles on the Browser's
// controls, each reported by the control itself (ViewsProbe) wherever a repeater put it.
namespace views_slot {
enum : int {
  kStrategy0 = 0,  // + i: Strategy, Strategy+EV, S+R, Compare
  kSeat0 = 10,     // + kSeatButtons seat + {0 Range, 1 Eq, 2 EV, 3 Blockers}
  kSeatButtons = 4,
  kOption0 = 40,   // + i: the options checkboxes
  // Seats with probe slots (7): a seat past them reports none (views.slint), so the gate probes at most
  // this many seats' buttons. Raise kOption0 and the later slots for more.
  kSeatProbeSeats = (kOption0 - kSeat0) / kSeatButtons,
  kSuit0 = 50,     // + 4 row + {♠ ♥ ♦ ♣}
  kRefresh = 60, kBoardButton = 61, kNodeId = 62,
  kTab0 = 65,      // + i: Range Explorer, Combos
  kFrameCombo = 70, kFrameRunouts = 71, kGraph = 72, kNodeInfo = 73, kLine = 74,
  kBoardCard0 = 80,  // + i
  kBox0 = 90,        // + i: the action boxes, as laid out (ActionSummary.box-placed); up to kBoxProbes
  kBoxProbes = 8,
  kTile0 = 100,      // + i: the combo tiles, as laid out (ComboTiles.tile-placed); up to kTileProbes
  kTileProbes = 64,
  // U7: the Range Explorer (ui/browser/range_explorer.slint).
  kExplorer = 165, kExplorerClear = 166, kFilterField = 167, kExplorerCopy = 168, kExplorerCustomize = 169,
  kExplorerRow0 = 170,  // + i: the list's rows (the first kExplorerRowProbes)
  kExplorerRowProbes = 24,
  kCustomizeCancel = 194, kCustomizeOk = 195, kFilterHelp = 196,
  // U8: persistent splitters, Small layout tabs/controls, and Double Grid secondary pane.
  kSplitter1 = 197, kSplitter2 = 198, kMidVSplitter = 199,
  kSmallTab0 = 200, kSmallTab1 = 201,
  kSmallGridSplitter = 202, kSmallExplorerSplitter = 203,
  kSmallDetailToggle = 204, kSmallDoubleToggle = 205,
  kGrid2 = 206,
  // U15: Compare swap and Size Grouping segmented buttons (All / Bucket / Simple).
  kCompareSwap = 207, kSizeGroup0 = 208,
  // Browser grid header Copy Range buttons (primary and Double Grid secondary).
  kCopyRange = 211, kCopyRange2 = 212,
  kCount = 213,
  kTileLineProbes = 8,  // ViewsBridge.tile-fits: tile i, line k at i * kTileLineProbes + k
};
static_assert(kSeat0 + kSeatButtons * kSeatProbeSeats <= kOption0, "seat probe slots overlap the options'");
static_assert(kTile0 + kTileProbes <= kExplorer && kExplorerRow0 + kExplorerRowProbes <= kCustomizeCancel,
              "probe slots overlap");
}  // namespace views_slot

// A probed rectangle in window coordinates (logical px); w = 0 = never reported.
struct ViewsProbeRect {
  float x = 0, y = 0, w = 0, h = 0;
  float cx() const { return x + w / 2; }
  float cy() const { return y + h / 2; }
  bool valid() const { return w > 0 && h > 0; }
};
ViewsProbeRect views_probe(const ViewsBridge& b, int slot);
// How line `line` of combo tile `tile` fits (ComboTile line-fit): 1 its label, 2 the short label, 3 the
// swatch alone, 4 the value elided, 0 not shown ("+N"), -1 never reported.
int views_tile_fit(const ViewsBridge& b, int tile, int line);
// The gate, e2e and perf runs turn the probes on before any window opens (ViewsBridge.probes-on).
void set_views_probes_enabled(bool on);

class BrowserViews {
 public:
  struct Host {
    std::function<void(std::string_view)> command;                       // a catalog command id
    std::function<void(const std::string&)> emit;                        // the event log (gate, --measure)
    std::function<void(const std::string&, const std::string&)> copy;  // text, what ("range of AKs")
    std::function<void(const std::string&)> status;                      // the status line
    std::function<const gs::app::Settings&()> settings;
    std::function<void(const gs::app::Settings&)> set_settings;  // U7: the explorer's and graph's boxes
    std::function<gs::app::BrowserSplits()> load_splits;         // U8: persisted splitter fractions
    std::function<void(const gs::app::BrowserSplits&, bool flush)> save_splits;
    std::function<void(std::vector<int>)> open_node_locking;     // U11: cell.lock opens with pre-selected classes
  };

  BrowserViews(slint::ComponentHandle<DocumentWindow>& window, Host host);
  // Replaces the bridge's handlers with no-ops: the window outlives this object (it is the Document's
  // earlier member), and tearing its items down can still report a hover.
  ~BrowserViews();
  BrowserViews(const BrowserViews&) = delete;
  BrowserViews& operator=(const BrowserViews&) = delete;

  // Binds the models and callbacks to the window's ViewsBridge.
  void bind(gs::app::Workspace* ws);
  void detach();  // the Workspace is gone (window closing): detaches table model & cancels lanes

  // A new browser snapshot (navigation, refresh, a view change re-derived the grid): everything.
  void apply_snapshot();
  // Source changes and view-state changes (mode, units, grid seat, panels, settings): the data buttons and
  // options, the panels' visibility, the node info and its Refresh state.
  void apply_state();
  void apply_grid();   // the grid, the summary, the heat legend and the context menu (interaction, filter)
  void apply_combo();  // the combo tiles and the Combos table of GridInteraction::detail_class()
  // U8: applies Large vs Small layout, per-layout tabs/panels, and persistent splitter fractions.
  void apply_layout(gs::app::ActiveBrowserLayout layout);
  void apply_splits();
  const gs::app::BrowserSplits& splits() const { return splits_; }
  int active_grid() const { return active_grid_; }
  int context_grid() const { return context_grid_; }
  // Esc (gui.md §2.12, gui_s1_integration.md): the pin and focus cell, then the selection, then the filter.
  void escape();

  const gs::app::GridInteraction& interaction() const { return interaction_; }
  const gs::app::ActionFilter& filter() const { return filter_; }
  const gs::app::ComboTable& combo_table() const { return combo_table_; }
  int context_cell() const { return context_cell_; }
  int dock_tab() const { return dock_tab_; }
  std::vector<int> folded() const { return folded_; }
  const std::vector<int>& locked_classes() const { return locked_classes_; }

  // The context menu's commands (also what the gate runs on macOS, where the menu is a native popup).
  void cell_menu(std::string_view id);

  // ---- U7
  // The views' own commands: explorer.row:<id>, explorer.row_not:<id>, explorer.clear, explorer.full_bars,
  // explorer.percent, explorer.copy, explorer.customize, graph.seat:<i>, graph.equity, graph.ev,
  // filter.suit:<row>:<suit>[:add], filter.clear, browser.copy_box_range:<box>,
  // browser.copy_seat_range[:<grid>], analysis.range_explorer.
  // false: not one of them.
  bool command(std::string_view id);
  bool has_hand_filter() const;
  // The expression field's text (typed; applies while it parses). The gate calls it like the field does.
  void filter_edited(const std::string& text);
  void filter_committed();
  // The node as CSV (File ▸ Export ▸ Node as CSV…); "" without a node.
  std::string node_csv() const;
  // U15: Edit ▸ Copy Node Table (tab-separated per-class summary); "" without a node.
  std::string node_table_tsv() const;
  const gs::app::RangeExplorer& explorer() const { return explorer_; }
  const gs::app::RangeGraph& graph() const { return graph_; }
  const std::string& hovered_row() const { return hovered_row_; }
  void hover_row(const std::string& id);  // the explorer's row hover (the gate calls it like the panel)
  // PL7b: PLO hand layout accessors for menu state & tests.
  gs::app::PloHandLayout plo_hand_layout() const { return plo_.layout(); }
  bool plo_made_draw_enabled() const;
  bool plo_key_cards_enabled() const;  // PL7e: postflop PLO nodes
  const gs::app::PloBrowserState& plo_state() const { return plo_; }
  void plo_unfreeze_sort();
  // PL7e-3: what Compare with Blueprint queries on both sides: the hand view's chain, scope, filter and groups.
  gs::app::PloCompareQuery plo_compare_query() const;

  // PL7e (pl7e.md §3): the hand group the Runouts window can focus on: the pinned PLO row or cell (Classes,
  // Top two, Made x draw, Key cards) or the pinned NLHE grid class, with the seat whose hands it holds; invalid
  // without a pin. on_focus_offer_changed runs when it changes (the Runouts window's Focus control).
  gs::app::RunoutFocusTarget runout_focus_offer() const;
  std::function<void()> on_focus_offer_changed;

 private:
  const ViewsBridge& bridge() const;
  const gs::app::BrowserSnapshot* snapshot() const;
  const gs::app::GridModel& grid_model_for(int grid_index) const;
  const gs::app::GridModel& active_grid_model() const;
  int seat_for_grid(int grid_index) const;
  int active_seat() const;
  bool explorer_panels_visible() const;
  void switch_active_grid(int target, bool reset_interaction);
  void apply_graph_readout();
  void bump_probes();
  void on_grid_hovered(int grid_index, int cell);
  void on_grid_context(int grid_index, int cell);
  // toggle: ⇧ / ⌘ / Ctrl-click; command: ⌘ / Ctrl was held (Key cards filters on ⌘-click only, pl7e.md §2).
  void on_grid_clicked(int grid_index, int cell, bool toggle, bool command = false);
  void on_grid_activated(int grid_index, int cell);
  void on_grid_focus_moved(int grid_index, int cell);
  void on_splitter_start(std::string_view id);
  void on_splitter_dragged(std::string_view id, float delta, float total);
  void on_splitter_end(std::string_view id);
  void on_splitter_reset(std::string_view id);
  void apply_menus();
  void notify_focus_offer();  // PL7e: runs on_focus_offer_changed when runout_focus_offer() changed
  std::string plo_row_focus_label(int r) const;  // PL7e: "Top set · Nut FD" (breadcrumb, parents, the row)
  void apply_node();
  void apply_data();
  void apply_combo_vs_box();  // U10: top-right box #1 ("Frequencies vs one combo")
  void update_folded();
  void apply_panels();    // the suit rows, the filter's state, the explorer and the graph
  void apply_explorer();  // writes only when the model changed
  void apply_graph();     // recomputes when its inputs changed; a hover re-marks only
  std::vector<std::vector<uint8_t>> hover_masks(const std::vector<std::vector<uint8_t>>& masks) const;
  void apply_summary();  // the action boxes: the row hover preview, the weighted selection, else the grid's
  void set_filter(const gs::app::FilterSet& f, bool show_text);
  void update_extra_fields();
  void update_settings(const std::function<void(gs::app::Settings&)>& edit);
  std::vector<double> selection_weights() const;  // the action boxes' selection (empty = none)
  std::vector<std::vector<uint8_t>> filter_masks() const;  // per seat; empty without a hand filter
  // PL7b / PL7c: PLO Browser hand views, explorer, graph & filters.
  bool is_omaha_active() const;
  std::string plo_variant() const;
  const gs::app::CustomGroups& active_custom_groups() const;
  std::string plo_compiled_filter_text() const;
  void sync_plo_state();
  void pump_plo_queries();
  void apply_plo_ui();
  void apply_plo_detail();
  void set_plo_layout(gs::app::PloHandLayout layout);
  // PL7e: Key cards ⌘-click and menu: AND "hands holding / without <card>" into the Browser filter.
  void apply_key_card_filter(int card, bool holding);
  // The action filter changed (a chip, Clear, Esc, navigation): hand it to the PLO state (the Key cards corner,
  // the Classes sort) and re-derive Double Grid's other Key cards grid; queues the table's re-queries.
  void sync_plo_action_filter();
  void rederive_plo_grid2_key_cards();
  void pump_plo_grid2();
  void apply_plo_explorer();
  void push_plo_explorer();
  void apply_plo_graph();
  void push_plo_graph();
  void push_explorer_model(gs::app::RangeExplorer next);
  void push_graph_model(gs::app::RangeGraph next, bool hover_only);

  slint::ComponentHandle<DocumentWindow>& window_;
  Host host_;
  gs::app::Workspace* ws_ = nullptr;

  pk::StrategyGridFeed grid_;
  pk::StrategyGridFeed grid2_;  // U8: second player's grid in Double Grid mode
  pk::ActionSummaryFeed summary_;
  pk::ComboDetailFeed combo_;
  pk::HeatLegendFeed heat_;
  pk::HeatLegendFeed heat2_;    // U8: second grid's heat legend in Double Grid mode
  std::shared_ptr<slint::VectorModel<MenuEntry>> menu_copy_, menu_select_, menu_later_;
  std::shared_ptr<slint::VectorModel<NodeSeatData>> seats_;
  std::shared_ptr<slint::VectorModel<ViewOptionData>> data_strategy_, options_;
  std::shared_ptr<slint::VectorModel<DataRowData>> data_seats_;
  std::shared_ptr<slint::VectorModel<BoardCardData>> board_cards_;
  std::shared_ptr<slint::VectorModel<ComboTileData>> tiles_;
  std::shared_ptr<slint::VectorModel<DockTabData>> dock_tabs_;
  std::shared_ptr<slint::VectorModel<ViewsRect>> probes_;
  std::shared_ptr<slint::VectorModel<int>> tile_fits_;
  std::shared_ptr<slint::VectorModel<int>> outlined_;
  std::shared_ptr<slint::VectorModel<int>> outlined2_;  // U8: Show Folded Hands for Grid 2
  std::shared_ptr<slint::VectorModel<int>> locked_;
  std::shared_ptr<slint::VectorModel<int>> locked2_;    // U11 + U8: locked hand classes for Grid 2
  std::shared_ptr<slint::VectorModel<GraphSeriesData>> graph_series_;
  std::shared_ptr<slint::VectorModel<GraphLegendData>> graph_legend_;
  std::shared_ptr<slint::VectorModel<GraphTickData>> graph_x_, graph_y_;
  std::shared_ptr<slint::VectorModel<GraphSeatData>> graph_seats_;
  std::shared_ptr<slint::VectorModel<ExplorerRowData>> explorer_rows_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> explorer_seats_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> compare_actions_;
  std::vector<int> compare_order_;  // ComboBox display index -> engine action index
  std::shared_ptr<slint::VectorModel<int>> suit_on_;  // per suit row x 4 suits (card_suit order): 1 = allowed
  std::shared_ptr<slint::VectorModel<FreqBoxRowData>> combo_box_rows_;  // U10: top-right box #1
  std::shared_ptr<slint::VectorModel<GridBandData>> combo_box_mix_;
  int suit_rows_ = gs::app::kHoldemHandCards;  // the hand's card count (the only place that names hold'em)

  gs::app::GridInteraction interaction_;
  gs::app::ActionFilter filter_;
  std::string filter_path_;  // the node the filter applies to (cleared on navigation)
  gs::app::ComboSort combo_sort_ = gs::app::ComboSort::kEv;
  bool combo_descending_ = true;
  gs::app::ComboTable combo_table_;  // the shown table (Copy, header clicks)
  int context_cell_ = -1;            // the cell a right click opens the menu for (the last hovered)
  int dock_tab_ = gs::app::kDockRangeExplorerTab;  // U7: the explorer is the default tab
  gs::app::RangeExplorer explorer_;
  bool explorer_pushed_ = false;  // explorer_ is what the Slint rows show
  gs::app::RangeGraph graph_;
  // What graph_ was computed from (the hovered row apart): an unchanged key skips the recompute.
  struct GraphKey {
    std::shared_ptr<const gs::api::NavResult> nav;  // held: a new answer never reuses the address
    gs::app::GraphSettings settings;
    gs::app::NumberFormat format;
    gs::app::CustomGroups custom;
    float w = 0, h = 0;
    std::vector<std::vector<uint8_t>> masks;
    std::vector<double> weights;
    bool operator==(const GraphKey&) const = default;
  };
  std::optional<GraphKey> graph_key_;
  std::string graph_hover_;  // the row graph_ marks
  std::string hovered_row_;
  float graph_w_ = 300, graph_h_ = 180;
  int filter_epoch_ = 0;
  int filter_force_epoch_ = 0;
  std::string filter_error_;
  int probe_epoch_ = 0;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  std::vector<int> folded_;
  std::vector<int> folded2_;
  // U8: Double Grid active pane (0 = primary/seat 0, 1 = seat 1), context menu pane, and persistent splitters.
  int active_grid_ = 0;
  int context_grid_ = 0;
  gs::app::BrowserSplits splits_;
  double drag_start_ = 0.0;
  std::vector<int> locked_classes_;
  std::vector<int> locked_classes2_;
  // Starting ranges per seat for Show Folded Hands, cached per source. A weak reference, not an address: a
  // later Solution may be allocated where a freed one was.
  std::weak_ptr<gs::api::Solution> initial_for_;
  std::vector<std::vector<float>> initial_;
  // PL7b / PL7c: PLO Browser state & Slint models (unused on NLHE documents).
  gs::app::PloBrowserState plo_;
  gs::app::LiveFilterEditor live_filter_;
  std::shared_ptr<PloHandTableSlintModel> plo_table_model_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> plo_chain_presets_;
  std::shared_ptr<slint::VectorModel<PloCrumbData>> plo_breadcrumbs_;
  std::shared_ptr<slint::VectorModel<PloActionColData>> plo_action_cols_;
  std::shared_ptr<slint::VectorModel<PloSuitChipData>> plo_suit_chips_;
  bool plo_dock_tabs_omaha_ = false;
  bool plo_help_omaha_ = false;
  std::shared_ptr<std::atomic<uint64_t>> plo_lane_ = std::make_shared<std::atomic<uint64_t>>(0);
  std::shared_ptr<std::atomic<uint64_t>> plo_grid2_lane_ = std::make_shared<std::atomic<uint64_t>>(0);
  std::shared_ptr<std::atomic<uint64_t>> plo_explorer_lane_ = std::make_shared<std::atomic<uint64_t>>(0);
  std::shared_ptr<std::atomic<uint64_t>> plo_graph_lane_ = std::make_shared<std::atomic<uint64_t>>(0);
  std::shared_ptr<std::atomic<uint64_t>> plo_graph_hover_lane_ = std::make_shared<std::atomic<uint64_t>>(0);
  std::string plo_sync_key_;
  std::string plo_grid2_key_;
  gs::app::GridModel plo_grid2_;
  gs::app::KeyCardsModel plo_grid2_key_cards_;  // PL7e: Double Grid's other seat on Key cards (Copy row)
  std::string plo_grid2_key_cards_path_;        // the node path of plo_grid2_key_cards_'s page
  int plo_grid2_key_cards_seat_ = -1;
  gs::app::HeatScale plo_grid2_scale_;
  int plo_context_row_ = -1;
  bool plo_context_from_table_ = false;
  gs::app::PloExplorerData plo_explorer_data_;
  gs::app::PloGraphData plo_graph_data_;
  std::string plo_explorer_key_;
  std::string plo_graph_key_;
  std::string plo_graph_hover_key_;
  // PL7e: the PLO pin's seat (Double Grid's second grid pins the other seat's cell) and its focus label.
  int plo_pin_seat_ = -1;
  std::string plo_pin_focus_label_;
  std::string plo_pin_focus_key_;  // the key the seat and label above were recorded for (a click's pin)
  gs::app::RunoutFocusTarget focus_offer_;  // the last offer notify_focus_offer() reported
};

}  // namespace isolver
