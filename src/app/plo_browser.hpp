// C3' app core, PL7b (docs/design/plo_ui.md §4, §7.4, §8, §10.2): PLO Browser hand views adapter.
//
// Toolkit-free logic for K > 2 hand spaces (PLO4/5/6, detected by HandSpace::cards > 2 and Capabilities,
// never by engine id):
//   * Classes tab: drives HandTableModel with street-appropriate default chains (preflop Pairs > Suits >
//     Top two > Class; postflop Made > Draw > Hand; river Made > Hand; blueprint Bucket > Hand), breadcrumb
//     and `within` drill-down, frozen sort while solving, totals readout, and display-ready row formatting;
//   * Top two tab: builds a 13 x 13 StrategyGrid feed from query_hands(group_by=["top2s"]);
//   * Made x draw tab: builds a labelled StrategyGrid feed from query_hands(group_by=["made","draw"],
//     flatten=true) ordered by category_defs("plo/1"), with single-column river handling;
//   * Hands tab & hover tiles: builds paged ComboTable (page 200) and ComboTiles (up to 24) from
//     query_hands(group_by=[], within=pinned_or_hovered_key);
//   * Blueprint / abstracted mode: Bucket column when caps.card_abstraction && node.flags.abstracted,
//     "≈ abstracted" badge, and capability-based disabled reasons for Node Locking / Runouts.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/hand_table_model.hpp"
#include "app/key_cards.hpp"
#include "app/palette.hpp"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/size_group.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- Hand space & Omaha detection (capability / hand-space driven, never engine id) -------------------------

int hand_cards_for_variant(std::string_view variant);
gs::api::HandSpace hand_space_for_spot(std::string_view spot_or_doc_json);
inline bool is_omaha_hand_space(const gs::api::HandSpace& hs) { return hs.cards > 2; }
bool is_omaha_node(const gs::api::HandSpace& hs, const gs::api::Capabilities* caps = nullptr);

// Blueprint / abstracted PLO capability gates (plo_ui.md §4.8, §8).
bool show_bucket_column(const gs::api::Capabilities* caps, const gs::api::NodeView& node);
std::string plo_node_lock_disabled_reason(const gs::api::Capabilities* caps, const gs::api::NodeView& node);
std::string plo_runouts_disabled_reason(const gs::api::Capabilities* caps, const gs::api::NodeView& node);

// ---- Layouts, group-by chains & breadcrumbs ----------------------------------------------------------------

enum class PloHandLayout : uint8_t {
  kClasses = 0,
  kTopTwo = 1,
  kMadeDraw = 2,
  kKeyCards = 3,  // PL7e (pl7e.md §2): postflop nodes only
};

bool plo_layout_available(PloHandLayout layout, const gs::api::NodeView& node);

struct PloChainPreset {
  std::string id;
  std::string label;
  std::vector<std::string> chain;
  bool operator==(const PloChainPreset&) const = default;
};

std::vector<PloChainPreset> plo_chain_presets(const gs::api::NodeView& node, const gs::api::Capabilities* caps,
                                              bool has_custom_groups = false);
std::vector<std::string> default_plo_chain(const gs::api::NodeView& node, const gs::api::Capabilities* caps);
std::vector<std::string> drill_chain_for(PloHandLayout from_layout, bool is_postflop, gs::api::Street street);
std::string group_key_label(std::string_view key);
std::string format_chain_label(const std::vector<std::string>& chain);
uint32_t plo_table_fields(ViewMode mode, bool show_bucket);

struct PloCrumb {
  std::string within;  // "" = root ("All")
  std::string label;
  bool operator==(const PloCrumb&) const = default;
};

std::string format_within_segment(std::string_view segment);
std::vector<PloCrumb> build_breadcrumb(const std::string& root_within);
std::string parent_within(const std::string& root_within);

// ---- Display formatting for HandClassTable -----------------------------------------------------------------

struct PloActionColumn {
  int action = 0;  // engine action index (or group representative)
  std::string label;
  std::string short_label;
  Rgb color;
  Rgb ink;
  std::vector<int> group_actions;
};

std::vector<PloActionColumn> plo_action_columns(const gs::api::NodeView& node, const GridOptions& options);

struct PloTableRowDisplay {
  std::string key;
  std::string label;
  int depth = 0;
  bool loaded = false;
  bool expandable = false;
  bool expanded = false;
  std::vector<GridBand> bands;
  bool heat = false;
  Rgb heat_color;
  Rgb heat_ink;
  std::string heat_text;
  float bar_width = 1.0f;
  std::string range_pct;
  std::string hands_text;
  std::vector<std::string> action_freqs;
  std::string ev_text;
  std::string eq_text;
  std::string eqr_text;
  std::string bucket_text;
  std::string description;
};

PloTableRowDisplay format_plo_table_row(const HandTableVisibleRow& vr, const gs::api::NodeView& node,
                                        const GridOptions& options, const ActionFilter& action_filter,
                                        const HeatScale& heat_scale, double total_reach, bool show_bucket,
                                        bool values_estimated, uint32_t available_fields);

std::string format_plo_totals(const std::optional<gs::api::HandTableRow>& totals, bool has_filter);

// ---- Top two (13x13) and Made x draw (category) StrategyGrid feeds -----------------------------------------

gs::api::HandTableQuery top2s_query(const std::string& path, int seat, const std::string& filter,
                                    uint32_t fields, uint64_t epoch = 0);
GridModel build_top2s_grid(const gs::api::NodeView& node, const gs::api::HandTablePage& page,
                           const GridOptions& options, int seat);

gs::api::HandTableQuery made_draw_query(const std::string& path, int seat, const std::string& filter,
                                        uint32_t fields, uint64_t epoch = 0);
GridModel build_made_draw_grid(const gs::api::NodeView& node, const gs::api::HandTablePage& page,
                               const GridOptions& options, int seat);

// PL7e: the cell code the group grids share (Top two, Made x draw, Key cards): one group row as a StrategyGrid
// cell (fill, bands or heat, corner), the value a value view shows for a row, and the seat's display name.
void populate_group_grid_cell(GridCell& c, std::vector<GridBand>& bands_out, int cell_idx,
                              const gs::api::HandTableRow& r, const std::vector<ActionGroup>& groups,
                              const GridOptions& o, bool actor_shown, bool value_mode, const HeatScale& scale,
                              uint32_t avail, double total_reach, double max_reach, double pot, int compare_a,
                              int compare_b, bool values_estimated, bool show_range_pct_corner);
std::optional<double> group_row_value(const gs::api::HandTableRow& r, ViewMode mode, uint32_t avail, int compare_a,
                                      int compare_b, double total_reach);
std::string group_grid_seat_name(const gs::api::NodeView& node, int seat);

// ---- Paged Hands tab & hover tiles -------------------------------------------------------------------------

inline constexpr uint32_t kPloHandsPageSize = 200;
inline constexpr uint32_t kPloLeafTilesLimit = 24;
inline constexpr uint32_t kPloGroupTilesLimit = 12;

gs::api::HandTableQuery plo_hands_query(const std::string& path, int seat, const std::string& within,
                                        const std::string& filter, const std::string& sort_key, bool descending,
                                        uint32_t offset, uint32_t limit, uint32_t fields, uint64_t epoch = 0);

struct PloHandsPage {
  std::string title;
  std::string caption;
  std::string bucket_note;  // "Hands in a bucket share a strategy (≈)" when abstracted
  uint64_t total_hands = 0;
  uint32_t offset = 0;
  uint32_t limit = kPloHandsPageSize;
  bool show_bucket = false;
  ComboTable table;
};

// Parse K card tokens ("AsKhQdJc") into card indices (0..51, display suits). Empty on invalid text.
std::vector<int> parse_hand_cards(std::string_view hand_text);

PloHandsPage build_plo_hands_table(const gs::api::NodeView& node, const gs::api::HandTablePage& page,
                                   const std::string& group_label, const GridOptions& options, int seat,
                                   uint32_t offset, uint32_t limit, bool show_bucket);

ComboTiles build_plo_hover_tiles(const gs::api::NodeView& node, const gs::api::HandTablePage& page,
                                 const std::string& group_label, const GridOptions& options, int seat,
                                 int max_tiles = int(kPloLeafTilesLimit));

// ---- Stateful PLO Browser adapter (toolkit-free; drives HandTableModel + grids + Hands/Tiles) --------------

class PloBrowserState {
 public:
  struct PendingGridQuery {
    uint64_t id = 0;
    PloHandLayout layout = PloHandLayout::kTopTwo;
    gs::api::HandTableQuery query;
  };
  struct PendingHandsQuery {
    uint64_t id = 0;
    std::string within;
    std::string label;
    bool for_tiles_only = false;
    gs::api::HandTableQuery query;
  };

  PloBrowserState() = default;

  // Sync context with the current node, capabilities, options, filter, and solving state.
  // Resets or updates HandTableModel, presets, and invalidates stale grids / hands when node or seat changes.
  void sync_node(const std::string& solution_id, const gs::api::NodeView& node, const gs::api::Capabilities* caps,
                 const GridOptions& options, const std::string& filter_text, bool solving,
                 const gs::api::CustomHandGroupVec& custom_groups = {});
  void clear();

  // Active layout (Classes | Top two | Made x draw | Key cards).
  PloHandLayout layout() const { return layout_; }
  bool set_layout(PloHandLayout l);

  // Chain presets & custom chain.
  const std::vector<PloChainPreset>& presets() const { return presets_; }
  int active_preset() const { return active_preset_; }
  bool set_chain_preset(int index);
  void set_chain(std::vector<std::string> chain);
  const std::vector<std::string>& chain() const { return table_.settings().chain; }

  // Breadcrumb & drill-down (`within` scoping Classes).
  const std::string& root_within() const { return root_within_; }
  const std::vector<PloCrumb>& breadcrumb() const { return breadcrumb_; }
  // Takes the key by value: callers pass keys that live in table rows or pages, which
  // apply_table_settings() frees.
  void drill_into(std::string within_key, PloHandLayout from_layout);
  bool pop_to_crumb(int index);
  bool breadcrumb_up();

  // Table sort & tree actions.
  const std::string& sort_key() const { return sort_key_; }
  bool sort_descending() const { return sort_desc_; }
  void sort_by(const std::string& key);
  // Apply action-filter sibling re-sort (reach * action_freq, plo_ui.md §4.3); empty restores prior sort.
  // sync_node to another path drops the filter (it names the old node's actions), as the Browser's does.
  void set_action_filter(const ActionFilter& af);
  void unfreeze_sort() { table_.unfreeze(); }
  bool expand(int row) { return table_.expand(row); }
  bool collapse(int row) { return table_.collapse(row); }
  bool toggle_expand(int row);
  void expand_all() { table_.expand_all(); }
  void collapse_all() { table_.collapse_all(); }
  void set_viewport(int first, int count) { table_.set_viewport(first, count); }

  // Hover & pin driving the Hands tab and hover tiles.
  void set_hovered(const std::string& key, const std::string& label, bool leaf);
  void set_pinned(const std::string& key, const std::string& label, bool leaf);
  void clear_pin();
  const std::string& detail_within() const;
  const std::string& detail_label() const;
  bool detail_is_leaf() const;
  const std::string& pinned_key() const { return pinned_key_; }
  const std::string& pinned_label() const { return pinned_label_; }  // PL7e: the Runouts window's Focus

  // Hands tab pagination & sort.
  uint32_t hands_offset() const { return hands_offset_; }
  const std::string& hands_sort_key() const { return hands_sort_key_; }
  bool hands_sort_descending() const { return hands_sort_desc_; }
  void set_hands_offset(uint32_t offset);
  void set_hands_sort(const std::string& sort_key, bool descending);

  // Pull pending queries to run (on a worker thread in GUI, or inline via run_sync in tests).
  std::vector<HandTableRequest> take_table_requests();
  std::optional<PendingGridQuery> take_grid_request();
  std::optional<PendingHandsQuery> take_hands_request();

  // Deliver completed query results on the UI thread.
  void deliver_table(uint64_t id, const gs::api::HandTablePage& page);
  void deliver_grid(uint64_t id, const gs::api::HandTablePage& page);
  void deliver_hands(uint64_t id, const gs::api::HandTablePage& page);

  // Synchronous test helper: drains all pending table, grid, and hands queries directly against `sol`.
  int run_sync(const gs::api::Solution& sol);

  // Re-derive display grids / hands from cached pages when appearance or view mode changes without re-query.
  void rederive_views(const GridOptions& options);

  // Accessors.
  HandTableModel& table() { return table_; }
  const HandTableModel& table() const { return table_; }
  const GridModel& top2s_grid() const { return top2s_grid_; }
  const GridModel& made_draw_grid() const { return made_draw_grid_; }
  const KeyCardsModel& key_cards() const { return key_cards_; }  // PL7e
  const GridModel& active_grid() const {
    return layout_ == PloHandLayout::kMadeDraw   ? made_draw_grid_
           : layout_ == PloHandLayout::kKeyCards ? key_cards_.grid()
                                                 : top2s_grid_;
  }
  const ActionFilter& action_filter() const { return action_filter_; }
  const std::string& filter_text() const { return filter_text_; }
  const PloHandsPage& hands_page() const { return hands_page_; }
  const ComboTiles& hover_tiles() const { return hover_tiles_; }
  bool show_bucket() const { return show_bucket_; }
  bool values_estimated() const { return values_estimated_; }
  uint32_t table_available_fields() const { return table_available_; }
  int seat() const { return seat_; }
  const gs::api::NodeView& node() const { return node_; }
  bool has_node() const { return has_node_; }
  const HeatScale& table_heat_scale() const { return table_heat_scale_; }
  std::string totals_text() const;

 private:
  void apply_table_settings();
  void rebuild_heat_scale();

  bool has_node_ = false;
  std::string solution_id_;
  gs::api::NodeView node_;
  gs::api::Capabilities caps_;
  bool has_caps_ = false;
  GridOptions options_;
  int seat_ = 0;
  std::string filter_text_;
  gs::api::CustomHandGroupVec custom_groups_;
  bool show_bucket_ = false;
  bool values_estimated_ = false;
  uint32_t table_available_ = 0;
  uint64_t stamp_ = 0;
  bool solving_ = false;

  PloHandLayout layout_ = PloHandLayout::kClasses;
  HandTableModel table_;
  HeatScale table_heat_scale_;
  std::vector<PloChainPreset> presets_;
  int active_preset_ = 0;
  std::vector<std::string> chain_;
  std::string root_within_;
  std::vector<PloCrumb> breadcrumb_{{"", "All"}};
  std::string sort_key_ = "default";
  bool sort_desc_ = true;
  ActionFilter action_filter_;
  std::string saved_sort_key_;
  bool saved_sort_desc_ = true;

  // Grid query state (Top two & Made x draw).
  uint64_t next_aux_id_ = 1;
  uint64_t grid_inflight_id_ = 0;
  PloHandLayout grid_inflight_layout_ = PloHandLayout::kTopTwo;
  bool top2s_dirty_ = false;
  bool made_draw_dirty_ = false;
  bool key_cards_dirty_ = false;  // PL7e
  std::optional<gs::api::HandTablePage> top2s_page_;
  std::optional<gs::api::HandTablePage> made_draw_page_;
  GridModel top2s_grid_;
  GridModel made_draw_grid_;
  KeyCardsModel key_cards_;  // PL7e

  // Hands tab & hover tiles query state.
  std::string hovered_key_, hovered_label_;
  bool hovered_leaf_ = false;
  std::string pinned_key_, pinned_label_;
  bool pinned_leaf_ = false;
  uint32_t hands_offset_ = 0;
  std::string hands_sort_key_ = "ev";
  bool hands_sort_desc_ = true;
  bool hands_dirty_ = false;
  uint64_t hands_inflight_id_ = 0;
  std::string hands_inflight_within_, hands_inflight_label_;
  uint32_t hands_inflight_offset_ = 0;
  bool hands_inflight_leaf_ = false;
  std::string hands_loaded_within_;
  std::optional<gs::api::HandTablePage> hands_page_raw_;
  PloHandsPage hands_page_;
  ComboTiles hover_tiles_;
};

// ---- PL7c: Copy Range & CSV/TSV export for PLO nodes (plo_ui.md §4.8) --------------------------------------

// Query preflop suit-isomorphism classes (`group_by=["iso"]`) for building class-weighted PL2 range text.
gs::api::HandTableQuery plo_copy_range_query(const std::string& path, int seat, const std::string& filter,
                                             uint32_t offset = 0, uint32_t limit = 5000, uint64_t epoch = 0);

// Format class-weighted PL2 range text from `iso` rows (e.g. "AxAyKxKy@75, AxKxQyJz"). Weights are rounded to 1%;
// `rounded` is set true when any row's weight required rounding. If `actions` is non-empty, weights each row by
// the summed frequency of those engine action indices.
std::string plo_copy_range_text(const gs::api::HandTableRowVec& iso_rows, const std::vector<int>& actions = {},
                                bool* rounded = nullptr);

// Synchronous helper: pages through `group_by=["iso"]` on `sol` and returns class-weighted PL2 range text.
std::string plo_node_copy_range(const gs::api::Solution& sol, const gs::api::NodeView& node, int seat,
                                const std::string& filter_text, const std::vector<int>& actions = {},
                                bool* rounded = nullptr);

// Export the currently loaded rows of `PloBrowserState`'s table as TSV or CSV.
std::string plo_table_tsv(const PloBrowserState& state, const GridOptions& options);
std::string plo_node_csv(const PloBrowserState& state, const NumberFormat& format);

}  // namespace gs::app
