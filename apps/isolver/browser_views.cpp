#include "browser_views.hpp"

#include <algorithm>

#include "app/cards.hpp"
#include "app/commands.hpp"
#include "app/features.hpp"
#include "app/grid_model.hpp"
#include "app/palette.hpp"
#include "app/pk_cards.hpp"
#include "app/hand_math.hpp"
#include "app/live_seats.hpp"
#include "app/node_export.hpp"
#include "app/node_lock.hpp"
#include "app/runouts_model.hpp"

namespace isolver {

using gs::app::GridModel;
using pk::str;

namespace {

bool g_views_probes = false;  // set_views_probes_enabled

template <class T>
std::shared_ptr<slint::VectorModel<T>> vec() {
  return std::make_shared<slint::VectorModel<T>>();
}

ViewOptionData option_data(const gs::app::ViewOption& o) {
  ViewOptionData d{};
  d.id = str(o.id);
  d.title = str(o.title);
  d.short_title = str(gs::app::compact_data_label(o.title));
  d.shortcut = str(o.shortcut);
  d.tip = str(o.tip);
  d.enabled = o.enabled;
  d.checked = o.checked;
  return d;
}

std::vector<ViewOptionData> options(const std::vector<gs::app::ViewOption>& v) {
  std::vector<ViewOptionData> out;
  out.reserve(v.size());
  for (const auto& o : v) out.push_back(option_data(o));
  return out;
}

std::string class_names(const std::vector<int>& classes) {
  if (classes.size() == 1) return gs::app::class_table()[size_t(classes[0])].name;
  return std::to_string(classes.size()) + " hands";
}

GridBandData band_data(const gs::app::GridBand& b) {
  GridBandData d{};
  d.cell = b.cell;
  d.x0 = b.x0;
  d.x1 = b.x1;
  d.color = pk::color(b.color);
  d.y0 = b.y0;
  d.y1 = b.y1;
  return d;
}

std::string with_shortcut(std::string_view id, const std::string& text) {
  if (const auto* c = gs::app::find_command(id); c && !c->shortcut.empty())
    return text + "  (" + gs::app::shortcut_text(c->shortcut, gs::app::current_platform()) + ")";
  return text;
}

}  // namespace

void set_views_probes_enabled(bool on) { g_views_probes = on; }

int views_tile_fit(const ViewsBridge& b, int tile, int line) {
  const auto m = b.get_tile_fits();
  const int i = tile * views_slot::kTileLineProbes + line;
  if (!m || tile < 0 || line < 0 || line >= views_slot::kTileLineProbes || size_t(i) >= m->row_count())
    return -1;
  return m->row_data(size_t(i)).value_or(-1);
}

ViewsProbeRect views_probe(const ViewsBridge& b, int slot) {
  const auto m = b.get_probes();
  if (!m || slot < 0 || size_t(slot) >= m->row_count()) return {};
  const auto r = m->row_data(size_t(slot));
  if (!r) return {};
  return {r->x, r->y, r->width, r->height};
}

BrowserViews::BrowserViews(slint::ComponentHandle<DocumentWindow>& window, Host host)
    : window_(window),
      host_(std::move(host)),
      menu_copy_(vec<MenuEntry>()),
      menu_select_(vec<MenuEntry>()),
      menu_later_(vec<MenuEntry>()),
      seats_(vec<NodeSeatData>()),
      data_strategy_(vec<ViewOptionData>()),
      options_(vec<ViewOptionData>()),
      data_seats_(vec<DataRowData>()),
      board_cards_(vec<BoardCardData>()),
      tiles_(vec<ComboTileData>()),
      dock_tabs_(vec<DockTabData>()),
      probes_(std::make_shared<slint::VectorModel<ViewsRect>>(
          std::vector<ViewsRect>(size_t(views_slot::kCount)))),
      tile_fits_(std::make_shared<slint::VectorModel<int>>(
          std::vector<int>(size_t(views_slot::kTileProbes * views_slot::kTileLineProbes), -1))),
      outlined_(vec<int>()),
      outlined2_(vec<int>()),
      locked_(vec<int>()),
      locked2_(vec<int>()),
      graph_series_(vec<GraphSeriesData>()),
      graph_legend_(vec<GraphLegendData>()),
      graph_x_(vec<GraphTickData>()),
      graph_y_(vec<GraphTickData>()),
      graph_seats_(vec<GraphSeatData>()),
      explorer_rows_(vec<ExplorerRowData>()),
      explorer_seats_(vec<slint::SharedString>()),
      compare_actions_(vec<slint::SharedString>()),
      suit_on_(vec<int>()),
      combo_box_rows_(vec<FreqBoxRowData>()),
      combo_box_mix_(vec<GridBandData>()),
      plo_table_model_(std::make_shared<PloHandTableSlintModel>()),
      plo_chain_presets_(vec<slint::SharedString>()),
      plo_breadcrumbs_(vec<PloCrumbData>()),
      plo_action_cols_(vec<PloActionColData>()),
      plo_suit_chips_(vec<PloSuitChipData>()) {
  plo_table_model_->attach(&plo_);
}

BrowserViews::~BrowserViews() {
  alive_.reset();
  if (plo_table_model_) plo_table_model_->attach(nullptr);
  plo_lane_->fetch_add(1, std::memory_order_relaxed);
  plo_grid2_lane_->fetch_add(1, std::memory_order_relaxed);
  plo_explorer_lane_->fetch_add(1, std::memory_order_relaxed);
  plo_graph_lane_->fetch_add(1, std::memory_order_relaxed);
  plo_graph_hover_lane_->fetch_add(1, std::memory_order_relaxed);
  const ViewsBridge& b = bridge();
  b.on_command([](slint::SharedString) {});
  b.on_cell_hovered([](int) {});
  b.on_context_cell([](int) {});
  b.on_cell_clicked([](int) {});
  b.on_cell_toggled([](int) {});
  b.on_cell_command_clicked([](int) {});
  b.on_cell_activated([](int) {});
  b.on_focus_moved([](int) {});
  b.on_freeze_changed([](bool) {});
  b.on_cell_menu([](slint::SharedString) {});
  b.on_action_clicked([](int, bool) {});
  b.on_filter_cleared([] {});
  b.on_combo_sort_requested([](int) {});
  b.on_combo_copy_requested([] {});
  b.on_dock_tab_clicked([](int) {});
  b.on_board_card_clicked([](int) {});
  b.on_graph_resized([](float, float) {});
  b.on_explorer_row_clicked([](slint::SharedString, bool) {});
  b.on_explorer_row_hovered([](slint::SharedString) {});
  b.on_filter_edited([](slint::SharedString) {});
  b.on_filter_committed([] {});
  b.on_customize_accepted([](slint::SharedString) {});
  b.on_customize_edited([](slint::SharedString) {});
  b.on_customize_cancelled([] {});
  b.on_grid2_cell_hovered([](int) {});
  b.on_grid2_cell_clicked([](int) {});
  b.on_grid2_cell_toggled([](int) {});
  b.on_grid2_cell_command_clicked([](int) {});
  b.on_grid2_cell_activated([](int) {});
  b.on_grid2_focus_moved([](int) {});
  b.on_grid2_context_cell([](int) {});
  b.on_small_tab_clicked([](int) {});
  b.on_splitter_drag_start([](slint::SharedString) {});
  b.on_splitter_dragged([](slint::SharedString, float, float) {});
  b.on_splitter_drag_end([](slint::SharedString) {});
  b.on_splitter_reset([](slint::SharedString) {});
  b.on_compare_changed([](int, int) {});
  b.on_compare_swapped([] {});
  b.on_size_grouping_changed([](int) {});
  b.on_plo_layout_selected([](int) {});
  b.on_plo_chain_preset_selected([](int) {});
  b.on_plo_crumb_clicked([](int) {});
  b.on_plo_crumb_cleared([] {});
  b.on_plo_table_toggle_expand([](int) {});
  b.on_plo_table_expand([](int) {});
  b.on_plo_table_collapse([](int) {});
  b.on_plo_table_expand_all([] {});
  b.on_plo_table_collapse_all([] {});
  b.on_plo_table_row_clicked([](int) {});
  b.on_plo_table_row_hovered([](int) {});
  b.on_plo_table_row_activated([](int) {});
  b.on_plo_table_context_row([](int) {});
  b.on_plo_table_sort_requested([](slint::SharedString) {});
  b.on_plo_table_viewport_changed([](int, int) {});
  b.on_plo_hands_page_changed([](int) {});
  b.on_plo_suit_chip_toggled([](int, bool) {});
}

void BrowserViews::detach() {
  ws_ = nullptr;
  if (plo_table_model_) plo_table_model_->attach(nullptr);
  plo_lane_->fetch_add(1, std::memory_order_relaxed);
  plo_grid2_lane_->fetch_add(1, std::memory_order_relaxed);
  plo_explorer_lane_->fetch_add(1, std::memory_order_relaxed);
  plo_graph_lane_->fetch_add(1, std::memory_order_relaxed);
  plo_graph_hover_lane_->fetch_add(1, std::memory_order_relaxed);
}

void BrowserViews::plo_unfreeze_sort() {
  if (!ws_ || !is_omaha_active()) return;
  plo_.unfreeze_sort();
  pump_plo_queries();
  apply_plo_ui();
}

const ViewsBridge& BrowserViews::bridge() const { return window_->global<ViewsBridge>(); }

const gs::app::BrowserSnapshot* BrowserViews::snapshot() const {
  return ws_ ? ws_->browser().snapshot() : nullptr;
}

const GridModel& BrowserViews::grid_model_for(int grid_index) const {
  static const GridModel kEmpty;
  const auto* s = snapshot();
  if (!s) return kEmpty;
  if (ws_ && ws_->browser().view().is_double_grid() && s->seat_grids.size() >= 2) {
    const int idx = std::clamp(grid_index, 0, int(s->seat_grids.size()) - 1);
    return s->seat_grids[size_t(idx)];
  }
  return s->grid;
}

const GridModel& BrowserViews::active_grid_model() const { return grid_model_for(active_grid_); }

int BrowserViews::seat_for_grid(int grid_index) const {
  const auto* s = snapshot();
  if (!s) return 0;
  const GridModel& g = grid_model_for(grid_index);
  if (g.seat >= 0) return g.seat;
  return s->node().header.actor >= 0 ? s->node().header.actor : 0;
}

int BrowserViews::active_seat() const { return seat_for_grid(active_grid_); }

bool BrowserViews::explorer_panels_visible() const {
  if (!ws_) return false;
  return ws_->active_layout() != gs::app::ActiveBrowserLayout::kSmall || ws_->small_main_tab() != 0;
}

void BrowserViews::switch_active_grid(int target, bool reset_interaction) {
  if (target == active_grid_) return;
  active_grid_ = target;
  if (reset_interaction) {
    interaction_.pinned = -1;
    interaction_.focused = -1;
    interaction_.selection.clear();
  }
  bridge().set_active_grid(active_grid_);
  apply_graph_readout();
}

void BrowserViews::on_grid_hovered(int grid_index, int cell) {
  if (!ws_ || !host_.settings().data.refresh_on_hover) return;
  if (is_omaha_active() && plo_.layout() != gs::app::PloHandLayout::kClasses) {
    if (interaction_.frozen) return;
    const bool dbl = ws_->browser().view().is_double_grid();
    const GridModel& pg = (dbl && grid_index == 1) ? plo_grid2_ : plo_.active_grid();
    if (cell >= 0 && size_t(cell) < pg.cell_keys.size() && !pg.cell_keys[size_t(cell)].empty()) {
      const std::string& tip = size_t(cell) < pg.cell_tips.size() ? pg.cell_tips[size_t(cell)] : pg.cells[size_t(cell)].label;
      plo_.set_hovered(pg.cell_keys[size_t(cell)], tip, false);
      pump_plo_queries();
    } else if (cell < 0) {
      plo_.set_hovered("", "", false);
      pump_plo_queries();
    }
    return;
  }
  const bool dbl = ws_->browser().view().is_double_grid();
  const int target = dbl ? grid_index : 0;
  const bool switched = (cell >= 0 && target != active_grid_ && interaction_.pinned < 0 && !interaction_.frozen);
  if (switched) switch_active_grid(target, false);
  if (interaction_.hover(cell) || switched) apply_combo();
}

void BrowserViews::on_grid_context(int grid_index, int cell) {
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  const int target = dbl ? grid_index : 0;
  if (cell == context_cell_ && target == context_grid_ && !plo_context_from_table_) return;
  plo_context_from_table_ = false;
  context_grid_ = target;
  context_cell_ = cell;
  apply_menus();
}

void BrowserViews::on_grid_clicked(int grid_index, int cell, bool toggle, bool command) {
  host_.emit(std::string(toggle ? "cell-toggled:" : "cell-clicked:") + std::to_string(cell));
  if (is_omaha_active() && plo_.layout() != gs::app::PloHandLayout::kClasses) {
    const bool dbl = ws_ && ws_->browser().view().is_double_grid();
    const GridModel& pg = (dbl && grid_index == 1) ? plo_grid2_ : plo_.active_grid();
    if (cell >= 0 && size_t(cell) < pg.cell_keys.size() && !pg.cell_keys[size_t(cell)].empty()) {
      const std::string& key = pg.cell_keys[size_t(cell)];
      const std::string& tip = size_t(cell) < pg.cell_tips.size() ? pg.cell_tips[size_t(cell)] : pg.cells[size_t(cell)].label;
      // PL7e (pl7e.md §2, decision 5): on Key cards a plain click pins; ⌘-click filters to the hands holding
      // the card; ⇧-click (the grid's other toggle) is a plain click there (the hand views have no selection).
      if (plo_.layout() == gs::app::PloHandLayout::kKeyCards) {
        if (command) {
          if (const auto card = gs::app::key_card_of_key(key)) apply_key_card_filter(*card, true);
          return;
        }
        toggle = false;
      }
      if (interaction_.pinned == cell && !toggle) {
        interaction_.pinned = -1;
        plo_.clear_pin();
      } else {
        interaction_.pinned = cell;
        plo_.set_pinned(key, tip, false);
        // PL7e: the cell's seat (Double Grid's second grid is the other seat's) and its name for Focus.
        plo_pin_seat_ = plo_.seat();
        if (dbl && grid_index == 1)  // pump_plo_grid2's seat: the first listed seat other than the hand view's
          if (const auto* s = snapshot()) {
            plo_pin_seat_ = plo_.seat() == 0 ? 1 : 0;
            for (const int si : gs::app::panel_seats(s->node()))
              if (si != plo_.seat()) {
                plo_pin_seat_ = si;
                break;
              }
          }
        plo_pin_focus_label_ = tip;
        plo_pin_focus_key_ = key;
      }
      bridge().set_pinned_cell(interaction_.pinned);
      pump_plo_queries();
    }
    return;
  }
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  const int target = dbl ? grid_index : 0;
  switch_active_grid(target, true);
  interaction_.click(cell, toggle);
  apply_grid();
  apply_combo();
}

void BrowserViews::on_grid_activated(int grid_index, int cell) {
  host_.emit("cell-activated:" + std::to_string(cell));
  if (is_omaha_active() && plo_.layout() != gs::app::PloHandLayout::kClasses) {
    const bool dbl = ws_ && ws_->browser().view().is_double_grid();
    const GridModel& pg = (dbl && grid_index == 1) ? plo_grid2_ : plo_.active_grid();
    if (cell >= 0 && size_t(cell) < pg.cell_keys.size() && !pg.cell_keys[size_t(cell)].empty()) {
      plo_pin_focus_key_.clear();  // PL7e: a drill-in pins the hand view's row
      plo_.drill_into(pg.cell_keys[size_t(cell)], plo_.layout());
      interaction_.pinned = -1;
      pump_plo_queries();
      apply_plo_ui();
      apply_grid();
    }
    return;
  }
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  const int target = dbl ? grid_index : 0;
  switch_active_grid(target, true);
  interaction_.activate(cell);
  apply_grid();
  apply_combo();
}

void BrowserViews::on_grid_focus_moved(int grid_index, int cell) {
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  const int target = dbl ? grid_index : 0;
  const bool switched = target != active_grid_;
  switch_active_grid(target, true);
  interaction_.focused = cell;
  if (switched) apply_grid();
  apply_combo();
}

void BrowserViews::on_splitter_start(std::string_view id) {
  // Every window saves all eight fractions: start from the stored ones so a drag here keeps what another
  // window changed meanwhile (else its stale copy would undo that).
  if (host_.load_splits) {
    splits_ = host_.load_splits();
    apply_splits();
  }
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  if (id == "large.split1")
    drag_start_ = dbl ? splits_.large_double_split1 : splits_.large_split1;
  else if (id == "large.split2")
    drag_start_ = dbl ? splits_.large_double_split2 : splits_.large_split2;
  else if (id == "large.mid_v")
    drag_start_ = splits_.large_mid_vsplit;
  else if (id == "small.grid")
    drag_start_ = dbl ? splits_.small_double_grid_split : splits_.small_grid_split;
  else if (id == "small.explorer")
    drag_start_ = splits_.small_explorer_split;
}

void BrowserViews::on_splitter_dragged(std::string_view id, float delta, float total) {
  if (!ws_ || total <= 1.0f) return;
  const bool dbl = ws_->browser().view().is_double_grid();
  const double df = double(delta) / double(total);
  if (id == "large.split1") {
    double& s1 = dbl ? splits_.large_double_split1 : splits_.large_split1;
    const double s2 = dbl ? splits_.large_double_split2 : splits_.large_split2;
    s1 = gs::app::drag_large_split1(drag_start_, s2, df, dbl);
  } else if (id == "large.split2") {
    const double s1 = dbl ? splits_.large_double_split1 : splits_.large_split1;
    double& s2 = dbl ? splits_.large_double_split2 : splits_.large_split2;
    s2 = gs::app::drag_large_split2(s1, drag_start_, df, dbl);
  } else if (id == "large.mid_v") {
    splits_.large_mid_vsplit = gs::app::clamp_mid_vsplit(drag_start_ + df);
  } else if (id == "small.grid") {
    double& sg = dbl ? splits_.small_double_grid_split : splits_.small_grid_split;
    sg = gs::app::clamp_small_grid_split(drag_start_ + df, dbl);
  } else if (id == "small.explorer") {
    splits_.small_explorer_split = gs::app::clamp_small_explorer_split(drag_start_ + df);
  } else {
    return;
  }
  apply_splits();
  if (host_.save_splits) host_.save_splits(splits_, false);
}

void BrowserViews::bump_probes() {
  bridge().set_probe_epoch(++probe_epoch_);
  std::weak_ptr<bool> alive = alive_;
  slint::Timer::single_shot(std::chrono::milliseconds(16), [this, alive] {
    if (!alive.expired() && ws_) bridge().set_probe_epoch(++probe_epoch_);
  });
}

void BrowserViews::on_splitter_end(std::string_view id) {
  host_.emit("splitter-drag:" + std::string(id));
  if (host_.save_splits) host_.save_splits(splits_, true);
  bump_probes();
}

void BrowserViews::on_splitter_reset(std::string_view id) {
  if (host_.load_splits) splits_ = host_.load_splits();  // as on_splitter_start
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  const gs::app::BrowserSplits def{};
  if (id == "large.split1") {
    if (dbl)
      splits_.large_double_split1 = def.large_double_split1;
    else
      splits_.large_split1 = def.large_split1;
  } else if (id == "large.split2") {
    if (dbl)
      splits_.large_double_split2 = def.large_double_split2;
    else
      splits_.large_split2 = def.large_split2;
  } else if (id == "large.mid_v") {
    splits_.large_mid_vsplit = def.large_mid_vsplit;
  } else if (id == "small.grid") {
    if (dbl)
      splits_.small_double_grid_split = def.small_double_grid_split;
    else
      splits_.small_grid_split = def.small_grid_split;
  } else if (id == "small.explorer") {
    splits_.small_explorer_split = def.small_explorer_split;
  } else {
    return;
  }
  if (dbl)
    gs::app::clamp_large_splits(splits_.large_double_split1, splits_.large_double_split2, true);
  else
    gs::app::clamp_large_splits(splits_.large_split1, splits_.large_split2, false);
  apply_splits();
  if (host_.save_splits) host_.save_splits(splits_, true);
  host_.emit("splitter-reset:" + std::string(id));
  bump_probes();
}

void BrowserViews::apply_splits() {
  const ViewsBridge& b = bridge();
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  b.set_large_split1(float(dbl ? splits_.large_double_split1 : splits_.large_split1));
  b.set_large_split2(float(dbl ? splits_.large_double_split2 : splits_.large_split2));
  b.set_large_mid_vsplit(float(splits_.large_mid_vsplit));
  b.set_small_grid_split(float(dbl ? splits_.small_double_grid_split : splits_.small_grid_split));
  b.set_small_explorer_split(float(splits_.small_explorer_split));
}

void BrowserViews::apply_layout(gs::app::ActiveBrowserLayout layout) {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  b.set_small_layout(layout == gs::app::ActiveBrowserLayout::kSmall);
  b.set_small_tab(ws_->small_main_tab());
  dock_tab_ = ws_->dock_tab_for(layout);
  b.set_dock_tab(dock_tab_);
  apply_splits();
  apply_state();
  apply_panels();
  bump_probes();
}

void BrowserViews::bind(gs::app::Workspace* ws) {
  ws_ = ws;
  const ViewsBridge& b = bridge();
  b.set_grid_cells(grid_.cells);
  b.set_grid_bands(grid_.bands);
  b.set_grid_descriptions(grid_.descriptions);
  b.set_grid_selected(grid_.selected);
  b.set_grid_row_labels(grid_.row_labels);
  b.set_grid_col_labels(grid_.col_labels);
  b.set_grid_outlined(outlined_);
  b.set_grid_locked(locked_);
  b.set_grid2_cells(grid2_.cells);
  b.set_grid2_bands(grid2_.bands);
  b.set_grid2_descriptions(grid2_.descriptions);
  b.set_grid2_selected(grid2_.selected);
  b.set_grid2_row_labels(grid2_.row_labels);
  b.set_grid2_col_labels(grid2_.col_labels);
  b.set_grid2_outlined(outlined2_);
  b.set_grid2_locked(locked2_);
  b.set_actions(summary_.actions);
  b.set_mix_bands(summary_.mix);
  b.set_chip_selected(summary_.selected);
  b.set_chip_states(summary_.chip_states);
  b.set_chip_descriptions(summary_.descriptions);
  b.set_heat_stops(heat_.stops);
  b.set_grid2_heat_stops(heat2_.stops);
  b.set_combo_rows(combo_.rows);
  b.set_combo_columns(combo_.columns);
  b.set_combo_statuses(combo_.statuses);
  b.set_combo_descriptions(combo_.descriptions);
  b.set_combo_matrix(combo_.matrix);
  b.set_combo_matrix_rows(combo_.matrix_rows);
  b.set_combo_matrix_columns(combo_.matrix_columns);
  b.set_menu_copy(menu_copy_);
  b.set_menu_select(menu_select_);
  b.set_menu_later(menu_later_);
  b.set_node_seats(seats_);
  b.set_node_board_cards(board_cards_);
  b.set_data_strategy(data_strategy_);
  b.set_data_seats(data_seats_);
  b.set_options(options_);
  b.set_tiles(tiles_);
  {
    std::vector<slint::SharedString> rows;
    for (const auto& r : gs::app::suit_filter_rows(suit_rows_)) rows.push_back(str(r));
    b.set_suit_rows(std::make_shared<slint::VectorModel<slint::SharedString>>(rows));
  }
  b.set_suit_tip(str("Click: only this suit; again: any suit; ⌘-click: add or remove a suit"));
  b.set_graph_series(graph_series_);
  b.set_graph_legend(graph_legend_);
  b.set_graph_x_ticks(graph_x_);
  b.set_graph_y_ticks(graph_y_);
  b.set_graph_seats(graph_seats_);
  b.set_explorer_rows(explorer_rows_);
  b.set_explorer_seats(explorer_seats_);
  b.set_compare_actions(compare_actions_);
  b.set_suit_on(suit_on_);
  b.set_combo_box_rows(combo_box_rows_);
  b.set_combo_box_mix(combo_box_mix_);
  b.set_filter_help(str(gs::app::filter_syntax_help()));
  b.set_node_id_tip(str(with_shortcut("nav.go_to_node", "Click to type a node id") +
                        "; right-click to copy it in either form or as a link"));
  {
    std::vector<DockTabData> tabs;
    for (const auto& t : gs::app::dock_tabs())
      tabs.push_back(DockTabData{str(t.title), t.enabled, str(t.tip)});
    dock_tabs_->set_vector(tabs);
    b.set_dock_tabs(dock_tabs_);
    if (ws_) dock_tab_ = ws_->dock_tab_for(ws_->active_layout());
    b.set_dock_tab(dock_tab_);
  }
  splits_ = host_.load_splits ? host_.load_splits() : gs::app::BrowserSplits{};
  apply_splits();
  if (ws_) {
    b.set_small_layout(ws_->active_layout() == gs::app::ActiveBrowserLayout::kSmall);
    b.set_small_tab(ws_->small_main_tab());
  }
  b.set_probes(probes_);
  b.set_tile_fits(tile_fits_);
  b.set_plo_table_rows(plo_table_model_);
  b.set_plo_chain_presets(plo_chain_presets_);
  b.set_plo_breadcrumbs(plo_breadcrumbs_);
  b.set_plo_action_cols(plo_action_cols_);
  b.set_plo_suit_chips(plo_suit_chips_);
  b.set_show_runout_boxes(gs::app::feature_available(gs::app::Feature::kRunouts));
  b.set_probes_on(g_views_probes);
  bump_probes();

  b.on_command([this](slint::SharedString id) {
    if (host_.command) host_.command(std::string_view(id));
  });
  // U7: the graph's size, the explorer's rows and field, Customize….
  b.on_graph_resized([this](float w, float h) {
    if (std::abs(w - graph_w_) < 0.5f && std::abs(h - graph_h_) < 0.5f) return;
    graph_w_ = w;
    graph_h_ = h;
    apply_panels();
  });
  b.on_explorer_row_clicked([this](slint::SharedString id, bool negated) {
    host_.command(std::string(negated ? "explorer.row_not:" : "explorer.row:") + std::string(id));
  });
  b.on_explorer_row_hovered([this](slint::SharedString id) { hover_row(std::string(id)); });
  b.on_filter_edited([this](slint::SharedString t) { filter_edited(std::string(t)); });
  b.on_filter_committed([this] { filter_committed(); });
  b.on_plo_suit_chip_toggled([this](int chip, bool solo) {
    if (!ws_ || !is_omaha_active()) return;
    if (chip < 0 || chip >= int(gs::app::PloSuitChip::kCount)) return;
    const gs::app::FilterSet cur = ws_->browser().view().filter;
    set_filter(gs::app::toggled_suit_class(cur, gs::app::PloSuitChip(chip), solo, plo_variant()), true);
  });
  b.on_customize_edited([this](slint::SharedString t) {
    const gs::app::CustomParse p =
        is_omaha_active() ? gs::app::parse_plo_custom_groups(std::string(t), plo_variant())
                          : gs::app::parse_custom_groups(std::string(t));
    std::string e;
    for (const auto& x : p.errors) e += (e.empty() ? "" : "\n") + x;
    bridge().set_customize_errors(str(e));
  });
  b.on_customize_accepted([this](slint::SharedString t) {
    const bool omaha = is_omaha_active();
    const gs::app::CustomParse p =
        omaha ? gs::app::parse_plo_custom_groups(std::string(t), plo_variant())
              : gs::app::parse_custom_groups(std::string(t));
    if (!p.errors.empty()) return;
    host_.emit("customize-ok:" + std::to_string(p.groups.size()));
    bridge().set_customize_open(false);
    update_settings([&](gs::app::Settings& s) {
      if (omaha)
        s.data.explorer.plo_custom = p.groups;
      else
        s.data.explorer.custom = p.groups;
    });
  });
  b.on_customize_cancelled([this] {
    host_.emit("customize-cancel");
    bridge().set_customize_open(false);
  });
  // Grid interaction (gui_s1_components.md §4.2 item 1): GridInteraction is the state; the grid reports.
  b.on_cell_hovered([this](int c) { on_grid_hovered(0, c); });
  b.on_context_cell([this](int c) { on_grid_context(0, c); });
  b.on_cell_clicked([this](int c) { on_grid_clicked(0, c, false); });
  b.on_cell_toggled([this](int c) { on_grid_clicked(0, c, true); });
  b.on_cell_command_clicked([this](int c) { on_grid_clicked(0, c, true, true); });
  b.on_cell_activated([this](int c) { on_grid_activated(0, c); });
  b.on_focus_moved([this](int c) { on_grid_focus_moved(0, c); });
  b.on_grid2_cell_hovered([this](int c) { on_grid_hovered(1, c); });
  b.on_grid2_context_cell([this](int c) { on_grid_context(1, c); });
  b.on_grid2_cell_clicked([this](int c) { on_grid_clicked(1, c, false); });
  b.on_grid2_cell_toggled([this](int c) { on_grid_clicked(1, c, true); });
  b.on_grid2_cell_command_clicked([this](int c) { on_grid_clicked(1, c, true, true); });
  b.on_grid2_cell_activated([this](int c) { on_grid_activated(1, c); });
  b.on_grid2_focus_moved([this](int c) { on_grid_focus_moved(1, c); });
  b.on_small_tab_clicked([this](int i) {
    if (!ws_) return;
    const int tab = i == 1 ? 1 : 0;
    host_.emit("small-tab:" + std::to_string(tab));
    ws_->set_small_main_tab(tab);
    bridge().set_small_tab(tab);
    update_extra_fields();
    apply_panels();
    bump_probes();
  });
  b.on_splitter_drag_start([this](slint::SharedString id) { on_splitter_start(std::string_view(id)); });
  b.on_splitter_dragged([this](slint::SharedString id, float delta, float total) {
    on_splitter_dragged(std::string_view(id), delta, total);
  });
  b.on_splitter_drag_end([this](slint::SharedString id) { on_splitter_end(std::string_view(id)); });
  b.on_splitter_reset([this](slint::SharedString id) { on_splitter_reset(std::string_view(id)); });
  b.on_freeze_changed([this](bool f) {
    host_.emit(std::string("freeze:") + (f ? "on" : "off"));
    interaction_.frozen = f;
    bridge().set_combo_frozen(f);
  });
  b.on_cell_menu([this](slint::SharedString id) { cell_menu(std::string_view(id)); });
  // Action filter (cut-list item 1 + U15 grouped action boxes).
  b.on_action_clicked([this](int a, bool add) {
    host_.emit("action-clicked:" + std::to_string(a) + (add ? "+" : ""));
    std::vector<int> group{a};
    if (const auto* s = snapshot()) {
      for (const auto& chip : s->grid.actions) {
        if (chip.action == a && !chip.group_actions.empty()) {
          group = chip.group_actions;
          break;
        }
      }
    }
    if (group.size() <= 1) {
      filter_ = gs::app::toggled(filter_, a, add);
    } else {
      bool all_in = true;
      for (const int ga : group)
        if (std::find(filter_.begin(), filter_.end(), ga) == filter_.end()) all_in = false;
      if (!add) {
        filter_ = all_in && filter_.size() == group.size() ? gs::app::ActionFilter{} : group;
      } else if (all_in) {
        for (const int ga : group) filter_ = gs::app::toggled(filter_, ga, true);
      } else {
        for (const int ga : group)
          if (std::find(filter_.begin(), filter_.end(), ga) == filter_.end())
            filter_ = gs::app::toggled(filter_, ga, true);
      }
    }
    if (is_omaha_active()) {
      sync_plo_action_filter();
      apply_plo_ui();
    }
    apply_grid();
  });
  b.on_compare_changed([this](int ai, int bi) {
    if (!ws_ || ai < 0 || bi < 0 || size_t(ai) >= compare_order_.size() || size_t(bi) >= compare_order_.size()) return;
    int ea = compare_order_[size_t(ai)];
    int eb = compare_order_[size_t(bi)];
    if (ea == eb) {
      // Swap the existing distinct pair when the user picks the other dropdown's action.
      const auto* s = snapshot();
      if (s && s->grid.compare_a >= 0 && s->grid.compare_b >= 0 && s->grid.compare_a != s->grid.compare_b) {
        ea = s->grid.compare_b;
        eb = s->grid.compare_a;
      } else {
        for (const int cand : compare_order_) {
          if (cand != ea) {
            eb = cand;
            break;
          }
        }
      }
    }
    host_.emit("compare-changed:" + std::to_string(ea) + ":" + std::to_string(eb));
    ws_->browser().set_compare_actions(ea, eb);
    apply_state();
  });
  b.on_compare_swapped([this] {
    if (!ws_) return;
    const auto* s = snapshot();
    if (!s || s->grid.compare_a < 0 || s->grid.compare_b < 0) return;
    host_.emit("compare-swapped");
    ws_->browser().set_compare_actions(s->grid.compare_b, s->grid.compare_a);
  });
  b.on_size_grouping_changed([this](int gi) {
    if (!ws_) return;
    const auto g = gs::app::SizeGrouping(std::clamp(gi, 0, 2));
    host_.emit("size-grouping:" + std::string(gs::app::size_grouping_name(g)));
    ws_->browser().set_size_grouping(g);
  });
  b.on_filter_cleared([this] {
    host_.emit("filter-cleared");
    filter_.clear();
    if (is_omaha_active()) {
      sync_plo_action_filter();
      apply_plo_ui();
    }
    apply_grid();
  });
  // Combos / Hands tab.
  b.on_combo_sort_requested([this](int col) {
    if (!ws_) return;
    host_.emit("combo-sort:" + std::to_string(col));
    if (is_omaha_active()) {
      std::string key = "reach";
      if (col == 0) {
        key = "label";
      } else if (col > 0 && size_t(col - 1) < combo_table_.columns.size()) {
        const std::string& name = combo_table_.columns[size_t(col - 1)];
        if (name == "EV") {
          key = "ev";
        } else if (name == "Eq") {
          key = "equity";
        } else if (name == "EQR") {
          key = "eqr";
        } else if (name == "Weight") {
          key = "reach";
        } else if (name.starts_with("EV·")) {
          const size_t n_act = combo_table_.order.size();
          int act_idx = -1;
          for (size_t k = 0; k < n_act && k < combo_table_.columns.size(); ++k) {
            if ("EV·" + combo_table_.columns[k] == name) {
              act_idx = combo_table_.order[k];
              break;
            }
          }
          if (act_idx >= 0) key = "action_ev:" + std::to_string(act_idx);
        } else if (size_t(col - 1) < combo_table_.order.size()) {
          key = "freq:" + std::to_string(combo_table_.order[size_t(col - 1)]);
        }
      }
      const bool desc = (key == plo_.hands_sort_key()) ? !plo_.hands_sort_descending() : (key != "label");
      combo_descending_ = desc;
      plo_.set_hands_sort(key, desc);
      pump_plo_queries();
      apply_plo_detail();
      return;
    }
    if (const auto c = gs::app::sort_on_click(combo_table_, col, combo_.sort_column, combo_.descending)) {
      combo_sort_ = c->sort;
      combo_descending_ = c->descending;
      apply_combo();
    }
  });
  b.on_combo_copy_requested([this] {
    if (!combo_table_.rows.empty()) host_.copy(gs::app::combo_table_tsv(combo_table_), "combo table");
  });
  // Right column tabs.
  b.on_dock_tab_clicked([this](int i) {
    host_.emit("dock-tab:" + std::to_string(i));
    const auto tabs = gs::app::dock_tabs();
    if (i < 0 || size_t(i) >= tabs.size() || !tabs[size_t(i)].enabled) return;
    dock_tab_ = i;
    if (ws_) ws_->set_dock_tab_for(ws_->active_layout(), i);
    bridge().set_dock_tab(i);
    update_extra_fields();
    apply_panels();
  });
  // A card of the spot's own board (no chance node on this line): it is changed on the tree tab.
  b.on_board_card_clicked([this](int i) {
    host_.emit("board-card:" + std::to_string(i));
    host_.status(
        i < 0
            ? "No card is dealt above this node: the board is the spot's, change it on the tree-building tab"
            : "That card is part of the spot's board: change the board on the tree-building tab");
  });
  // PL7b: PLO hand-view callbacks.
  b.on_plo_layout_selected([this](int l) {
    if (!ws_) return;
    set_plo_layout(gs::app::PloHandLayout(std::clamp(l, 0, 3)));
  });
  b.on_plo_chain_preset_selected([this](int i) {
    if (!ws_) return;
    if (plo_.set_chain_preset(i)) {
      pump_plo_queries();
      apply_plo_ui();
    }
  });
  b.on_plo_crumb_clicked([this](int i) {
    if (!ws_) return;
    if (plo_.pop_to_crumb(i)) {
      pump_plo_queries();
      apply_plo_ui();
    }
  });
  b.on_plo_crumb_cleared([this] {
    if (!ws_) return;
    if (plo_.pop_to_crumb(0)) {
      pump_plo_queries();
      apply_plo_ui();
    }
  });
  b.on_plo_table_toggle_expand([this](int r) {
    if (!ws_) return;
    if (plo_.toggle_expand(r)) {
      pump_plo_queries();
      apply_plo_ui();
    }
  });
  b.on_plo_table_expand([this](int r) {
    if (!ws_) return;
    const auto vr = plo_.table().row(r);
    if (vr.expandable && !vr.expanded) {
      plo_.expand(r);
      pump_plo_queries();
      apply_plo_ui();
    } else if (vr.expanded && r + 1 < plo_.table().row_count()) {
      bridge().set_plo_focus_row(r + 1);
    }
  });
  b.on_plo_table_collapse([this](int r) {
    if (!ws_) return;
    const auto vr = plo_.table().row(r);
    if (vr.expanded) {
      plo_.collapse(r);
      apply_plo_ui();
    } else {
      const int parent = plo_.table().parent_row(r);
      if (parent >= 0) bridge().set_plo_focus_row(parent);
    }
  });
  b.on_plo_table_expand_all([this] {
    if (!ws_) return;
    plo_.expand_all();
    pump_plo_queries();
    apply_plo_ui();
  });
  b.on_plo_table_collapse_all([this] {
    if (!ws_) return;
    plo_.collapse_all();
    apply_plo_ui();
  });
  b.on_plo_table_row_clicked([this](int r) {
    if (!ws_) return;
    const auto vr = plo_.table().row(r);
    if (!vr.loaded || !vr.row) return;
    if (plo_.pinned_key() == vr.row->key) {
      plo_.clear_pin();
    } else {
      plo_.set_pinned(vr.row->key, vr.row->label, vr.row->leaf);
      plo_pin_seat_ = plo_.seat();
      plo_pin_focus_label_ = plo_row_focus_label(r);
      plo_pin_focus_key_ = vr.row->key;
    }
    plo_table_model_->set_display_state(ws_->browser().grid_options(), filter_, plo_.pinned_key());
    plo_table_model_->notify_all_changed();
    pump_plo_queries();
  });
  b.on_plo_table_row_hovered([this](int r) {
    if (!ws_ || !host_.settings().data.refresh_on_hover || interaction_.frozen) return;
    const auto vr = plo_.table().row(r);
    if (vr.loaded && vr.row) {
      plo_.set_hovered(vr.row->key, vr.row->label, vr.row->leaf);
      pump_plo_queries();
    }
  });
  b.on_plo_table_row_activated([this](int r) {
    if (!ws_) return;
    const auto vr = plo_.table().row(r);
    if (!vr.loaded || !vr.row) return;
    if (vr.expandable) {
      plo_.toggle_expand(r);
      pump_plo_queries();
      apply_plo_ui();
    } else {
      plo_.set_pinned(vr.row->key, vr.row->label, vr.row->leaf);
      plo_pin_seat_ = plo_.seat();
      plo_pin_focus_label_ = plo_row_focus_label(r);
      plo_pin_focus_key_ = vr.row->key;
      plo_table_model_->set_display_state(ws_->browser().grid_options(), filter_, plo_.pinned_key());
      plo_table_model_->notify_all_changed();
      pump_plo_queries();
    }
  });
  b.on_plo_table_context_row([this](int r) {
    if (!ws_) return;
    plo_context_row_ = r;
    plo_context_from_table_ = true;
    apply_menus();
  });
  b.on_plo_table_sort_requested([this](slint::SharedString key) {
    if (!ws_) return;
    plo_.sort_by(std::string(key));
    pump_plo_queries();
    apply_plo_ui();
  });
  b.on_plo_table_viewport_changed([this](int first, int count) {
    if (!ws_) return;
    plo_.set_viewport(first, count);
    pump_plo_queries();
    plo_table_model_->apply_changes();
  });
  b.on_plo_hands_page_changed([this](int offset) {
    if (!ws_) return;
    plo_.set_hands_offset(uint32_t(std::max(0, offset)));
    pump_plo_queries();
  });
}

// ---- State -------------------------------------------------------------------------------------------------

void BrowserViews::apply_state() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto& p = ws_->panels();
  const bool prev_node = b.get_show_node();
  const bool prev_combo = b.get_show_combo();
  const bool prev_dock = b.get_show_dock();
  const bool prev_dbl = b.get_double_grid();
  const bool dbl = bm.view().is_double_grid();
  b.set_has_source(bm.source() != nullptr);
  b.set_show_node(p.node);
  b.set_show_combo(p.combo);
  b.set_show_dock(p.dock);
  b.set_show_line_freq(gs::app::feature_available(gs::app::Feature::kLineFreqOverlay) &&
                       bm.view().line_freq_overlay && bm.source() != nullptr);
  b.set_show_runout_strip(gs::app::feature_available(gs::app::Feature::kRunouts) &&
                          bm.view().runout_strip && ws_->supports_runouts());
  b.set_double_grid(dbl);
  if (!dbl) {
    context_grid_ = 0;
    if (active_grid_ != 0) {
      active_grid_ = 0;
      b.set_active_grid(0);
    }
  }
  apply_splits();
  if (!dbl) {
    b.set_show_heat(gs::app::shows_heat_map(bm.view().mode));
    b.set_grid2_show_heat(false);
  }
  b.set_size_grouping(int(bm.view().size_grouping));
  // U15: Compare view action A/B selector.
  const auto* s = snapshot();
  const bool plo_actor_shown =
      is_omaha_active() && s && s->node().header.actor >= 0 &&
      (dbl || plo_.seat() == s->node().header.actor || bm.view().grid.kind != gs::app::GridSelection::Kind::kSeat);
  const bool show_cmp = bm.view().mode == gs::app::ViewMode::kCompareEv && s &&
                        s->node().header.actions.size() >= 2 &&
                        (is_omaha_active() ? plo_actor_shown : (dbl ? s->node().header.actor >= 0 : s->grid.actor_shown));
  b.set_show_compare(show_cmp);
  if (show_cmp) {
    const auto& acts = s->node().header.actions;
    compare_order_ = gs::app::band_permutation(acts, bm.appearance().band_order);
    std::vector<slint::SharedString> labels;
    labels.reserve(compare_order_.size());
    int ia = 0, ib = std::min<int>(1, int(compare_order_.size()) - 1);
    int ca = s->grid.compare_a, cb = s->grid.compare_b;
    if (ca < 0 || cb < 0) {
      std::tie(ca, cb) = gs::app::resolve_compare_actions(s->node(), bm.grid_options());
    }
    if (dbl && s->seat_grids.size() >= 2) {
      for (const auto& sg : s->seat_grids) {
        if (sg.actor_shown && sg.compare_a >= 0 && sg.compare_b >= 0) {
          ca = sg.compare_a;
          cb = sg.compare_b;
          break;
        }
      }
    }
    for (size_t i = 0; i < compare_order_.size(); ++i) {
      const int ea = compare_order_[i];
      labels.push_back(str(gs::app::sized_action_label(acts[size_t(ea)], bm.number_format())));
      if (ea == ca) ia = int(i);
      if (ea == cb) ib = int(i);
    }
    pk::sync(*compare_actions_, labels);
    if (b.get_compare_a_index() != ia) b.set_compare_a_index(ia);
    if (b.get_compare_b_index() != ib) b.set_compare_b_index(ib);
  }
  b.set_grid_numbers(host_.settings().appearance.action_numbers);
  b.set_can_copy_link(!ws_->solution_id().empty());
  // The Board button: the picker of the nearest deal above, or (none, e.g. on the flop) a note.
  const bool can_choose = ws_->can("nav.choose_card");
  b.set_can_choose_card(can_choose);
  const bool omaha = is_omaha_active();
  b.set_is_omaha(omaha);
  if (omaha != plo_dock_tabs_omaha_) {
    plo_dock_tabs_omaha_ = omaha;
    std::vector<DockTabData> tabs;
    for (const auto& t : gs::app::dock_tabs(omaha))
      tabs.push_back(DockTabData{str(t.title), t.enabled, str(t.tip)});
    dock_tabs_->set_vector(tabs);
  }
  // gui_contracts.md §4.14: a preflop node has no board to choose and class-level strategies (no suit rows);
  // runouts only where the capabilities offer them (before a solution: not for preflop spots). UA1 (unified_app.md
  // §3.1): the document keeps its kind, the Browser follows the node: a preflop document's postflop nodes (a
  // blueprint's flop, turn and river) get the board, the suit rows and the two-seat panels, and runouts where the
  // node's flags allow them (gui_contracts.md §4.15).
  const bool preflop = ws_->preflop();
  const bool postflop = s ? gs::app::postflop_node(s->node()) : !preflop;
  b.set_postflop_controls(preflop ? postflop : true);
  const auto caps = ws_->capabilities();
  b.set_runouts_shown(caps ? caps->runouts && (!preflop || (s && s->node().flags.runouts)) : !preflop);
  b.set_board_tip(
      str(can_choose ? with_shortcut("nav.choose_card", "Choose the card of the nearest deal above this node")
                     : std::string("No card is dealt above this node: the board is the spot's (change it on "
                                   "the tree-building tab)")));
  apply_data();
  apply_node();
  update_extra_fields();
  if ((!prev_node && p.node) || (!prev_dock && p.dock)) apply_panels();
  if (prev_node != p.node || prev_combo != p.combo || prev_dock != p.dock || prev_dbl != dbl) {
    bump_probes();
  }
}

void BrowserViews::apply_data() {
  if (!ws_) return;
  const auto* s = snapshot();
  const auto platform = gs::app::current_platform();
  // UA1: at a postflop node of an N-seat solution one row per live seat (the two-seat panels).
  const std::vector<int> listed = s ? gs::app::panel_seats(s->node()) : std::vector<int>{};
  const gs::app::DataButtons d = gs::app::data_buttons(ws_->browser().view(), s ? s->node().seats : gs::api::SeatVec{},
                                                       s ? s->node().header.actor : -1, platform,
                                                       s ? &listed : nullptr);
  pk::sync(*data_strategy_, options(d.strategy));
  std::vector<DataRowData> rows;
  for (const auto& r : d.seats) {
    DataRowData row{};
    row.label = str(r.label);
    row.buttons = std::make_shared<slint::VectorModel<ViewOptionData>>(options(r.buttons));
    rows.push_back(row);
  }
  // Rows carry their own models: replace them only when a title or state moved.
  bool same = data_seats_->row_count() == rows.size();
  for (size_t i = 0; same && i < rows.size(); ++i) {
    const auto old = data_seats_->row_data(i);
    same = old && old->label == rows[i].label && old->buttons->row_count() == d.seats[i].buttons.size();
    for (size_t k = 0; same && k < d.seats[i].buttons.size(); ++k)
      same = old->buttons->row_data(k) == options(d.seats[i].buttons)[k];
  }
  if (!same) data_seats_->set_vector(rows);

  // Options (gs::app::view_options): keep Browser checkboxes synchronized with the window's CellFill state.
  const auto& app = ws_->browser().appearance();
  pk::sync(*options_,
           options(gs::app::view_options(host_.settings(), app.effective_cell_fill(), app.normalize_weights)));
}

void BrowserViews::apply_node() {
  if (!ws_) return;
  const auto* s = snapshot();
  const gs::app::BrowserModel& bm = ws_->browser();
  const gs::app::NodeValues v = gs::app::node_values(
      s ? &s->node() : nullptr, bm.number_format(), s ? s->grid.seat : -1, ws_->can("nav.refresh"),
      gs::app::current_platform(), s ? s->nav->line : gs::api::NodeHeaderVec{}, bm.game_label(), bm.is_omaha());
  std::vector<NodeSeatData> seats;
  for (const auto& x : v.seats)
    seats.push_back(NodeSeatData{str(x.name), x.acting, x.shown, str(x.combos), str(x.ev), str(x.ev_pot),
                                 str(x.equity), str(x.eqr)});
  pk::sync(*seats_, seats);
  // Board cards: the face in the deck's colours and the line box that dealt each (the picker's target).
  const bool four = host_.settings().appearance.four_colour_deck;
  const std::vector<int> boxes = gs::app::board_card_boxes(v.board_cards, bm.line_boxes());
  std::vector<BoardCardData> cards;
  for (size_t i = 0; i < v.board_cards.size(); ++i) {
    const int c = v.board_cards[i];
    BoardCardData d{};
    d.label = str(gs::app::card_face(c));
    d.color = pk::color(gs::app::suit_color(gs::app::card_suit(c), four));
    d.box = boxes[i];
    d.slot = -1;
    // UA1: a card of a flop dealt on the line (a preflop-rooted tree): its picker opens with that card's slot free.
    const auto& lb = bm.line_boxes();
    if (boxes[i] >= 0 && size_t(boxes[i]) < lb.size() && lb[size_t(boxes[i])].cards.size() == 3)
      for (int k = 0; k < 3; ++k)
        if (lb[size_t(boxes[i])].cards[size_t(k)] == c) d.slot = k;
    d.tip = str(gs::app::card_face(c) + (d.slot >= 0       ? ": click to choose another flop card here"
                                         : boxes[i] >= 0 ? ": click to choose another card here"
                                                         : ": part of the spot's board (tree-building tab)"));
    cards.push_back(d);
  }
  pk::sync(*board_cards_, cards);
  const ViewsBridge& b = bridge();
  b.set_node_has_node(v.has_node);
  b.set_node_heading(str(v.heading));
  b.set_node_game_label(str(v.game_label));
  b.set_node_badge(str(v.badge));
  b.set_node_board(str(v.board));
  b.set_node_pot(str(v.pot));
  b.set_node_pot_line(str(v.pot_line));
  b.set_node_stacks(str(v.stacks));
  b.set_node_stacks_line(str(v.stacks_line));
  b.set_node_to_act(str(v.to_act));
  b.set_node_ev_header(str(v.ev_header));
  b.set_node_strategy_note(str(v.strategy_note));
  b.set_node_values_note(str(v.values_note));
  b.set_node_values_state(int(v.state));
  b.set_refresh_enabled(v.refresh_enabled);
  b.set_refresh_tip(str(v.refresh_tip));
  b.set_node_description(str(v.description));
  // U11: locked-node summary in Node Info and StrategyGrid locked-cell marks (per grid in Double Grid).
  if (s) {
    const gs::app::NodeLockSummary ls = gs::app::summarize_node_locks(ws_->locks_doc(), s->node());
    const bool dbl = bm.view().is_double_grid() && s->seat_grids.size() >= 2;
    if (dbl) {
      locked_classes_ = s->seat_grids[0].actor_shown ? ls.locked_classes : std::vector<int>{};
      locked_classes2_ = s->seat_grids[1].actor_shown ? ls.locked_classes : std::vector<int>{};
    } else {
      locked_classes_ = s->grid.actor_shown ? ls.locked_classes : std::vector<int>{};
      locked_classes2_.clear();
    }
    b.set_node_locked(ls.any_locked);
    b.set_node_lock_note(str(ls.note));
  } else {
    locked_classes_.clear();
    locked_classes2_.clear();
    b.set_node_locked(false);
    b.set_node_lock_note(str(""));
  }
  pk::sync(*locked_, locked_classes_);
  pk::sync(*locked2_, locked_classes2_);
}

void BrowserViews::apply_snapshot() {
  if (!ws_) return;
  const auto* s = snapshot();
  const gs::app::BrowserModel& bm = ws_->browser();
  const ViewsBridge& b = bridge();
  const auto fm = bm.appearance().frequency_mode;
  if (bm.view().is_double_grid() && s && s->seat_grids.size() >= 2) {
    const int actor = s->node().header.actor;
    const auto m0 = gs::app::double_grid_seat_mode(bm.view().mode, s->seat_grids[0].seat, actor);
    const auto m1 = gs::app::double_grid_seat_mode(bm.view().mode, s->seat_grids[1].seat, actor);
    b.set_heading(str(gs::app::grid_heading(s->seat_grids[0], m0, bm.view().units, fm)));
    b.set_grid2_heading(str(gs::app::grid_heading(s->seat_grids[1], m1, bm.view().units, fm)));
  } else {
    b.set_heading(str(s ? gs::app::grid_heading(s->grid, bm.view().mode, bm.view().units, fm) : std::string()));
    b.set_grid2_heading(str(""));
  }
  apply_state();
  if (is_omaha_active()) {
    sync_plo_state();
    pump_plo_queries();
    apply_plo_ui();
  }
  update_folded();
  apply_grid();
  apply_combo();
}

// ---- Grid, summary, heat legend, menus ---------------------------------------------------------------------

void BrowserViews::update_folded() {
  folded_.clear();
  folded2_.clear();
  const auto* s = snapshot();
  if (ws_ && s && host_.settings().data.show_folded_hands) {
    const auto& src = ws_->browser().source();
    if (src && initial_for_.lock() != src) {
      initial_ = gs::app::initial_weights(src->spot_json(), s->node().seats);
      initial_for_ = src;
    }
    const auto& seats = s->node().seats;
    auto folded_for = [&](int seat) {
      for (size_t i = 0; i < seats.size() && i < initial_.size(); ++i)
        if (seats[i].index == seat) return gs::app::folded_classes(s->node(), seat, initial_[i]);
      return std::vector<int>{};
    };
    if (ws_->browser().view().is_double_grid() && s->seat_grids.size() >= 2) {
      folded_ = folded_for(s->seat_grids[0].seat);
      folded2_ = folded_for(s->seat_grids[1].seat);
    } else {
      const int seat = s->grid.seat >= 0 ? s->grid.seat : s->node().header.actor;
      folded_ = folded_for(seat);
    }
  }
  pk::sync(*outlined_, folded_);
  pk::sync(*outlined2_, folded2_);
}

void BrowserViews::apply_grid() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  static const GridModel kEmpty;
  const bool dbl = bm.view().is_double_grid() && s && s->seat_grids.size() >= 2;
  if (!dbl) {
    active_grid_ = 0;
    context_grid_ = 0;
  }
  const bool dbl_changed = b.get_double_grid() != dbl;
  b.set_double_grid(dbl);
  b.set_active_grid(active_grid_);
  if (dbl_changed) bump_probes();
  // The filter names engine actions of one node: navigating elsewhere drops it.
  const std::string path = s ? s->node().header.path : std::string();
  if (path != filter_path_) {
    filter_.clear();
    filter_path_ = path;
    sync_plo_action_filter();  // before g1 below: Double Grid's Key cards grid may re-derive
  }
  const GridModel& g0 =
      is_omaha_active() && plo_.layout() != gs::app::PloHandLayout::kClasses
          ? plo_.active_grid()
          : (dbl ? s->seat_grids[0] : (s ? s->grid : kEmpty));
  const GridModel& g1 =
      dbl ? (is_omaha_active() && plo_.layout() != gs::app::PloHandLayout::kClasses ? plo_grid2_ : s->seat_grids[1])
          : kEmpty;
  if (is_omaha_active() && plo_.layout() != gs::app::PloHandLayout::kClasses) {
    if (!g0.title.empty())
      b.set_heading(str(gs::app::grid_heading(g0, bm.view().mode, bm.view().units, bm.appearance().frequency_mode)));
    if (dbl && !g1.title.empty()) {
      const int actor = s->node().header.actor;
      const auto m1 = gs::app::double_grid_seat_mode(bm.view().mode, g1.seat, actor);
      b.set_grid2_heading(str(gs::app::grid_heading(g1, m1, bm.view().units, bm.appearance().frequency_mode)));
    }
  }
  const gs::app::FilterView fv0 = gs::app::filter_view(g0, !dbl || g0.actor_shown ? filter_ : gs::app::ActionFilter{});
  grid_.apply(g0, fv0);
  if (is_omaha_active()) {
    plo_table_model_->set_display_state(bm.grid_options(), filter_, plo_.pinned_key());
    plo_table_model_->notify_all_changed();
  }
  if (b.get_grid_columns() != g0.columns) b.set_grid_columns(g0.columns);
  if (std::string_view(b.get_grid_numbers_sample()) != g0.numbers_sample)
    b.set_grid_numbers_sample(str(g0.numbers_sample));

  const std::vector<int> no_sel;
  grid_.set_selection(active_grid_ == 0 ? interaction_.selection : no_sel);
  b.set_pinned_cell(active_grid_ == 0 ? interaction_.pinned : -1);
  const int focus0 = active_grid_ == 0 ? interaction_.focused : -1;
  if (b.get_grid_focus_cell() != focus0) b.set_grid_focus_cell(focus0);

  if (dbl) {
    const gs::app::FilterView fv1 = gs::app::filter_view(g1, g1.actor_shown ? filter_ : gs::app::ActionFilter{});
    grid2_.apply(g1, fv1);
    if (b.get_grid2_columns() != g1.columns) b.set_grid2_columns(g1.columns);
    if (std::string_view(b.get_grid2_numbers_sample()) != g1.numbers_sample)
      b.set_grid2_numbers_sample(str(g1.numbers_sample));
    grid2_.set_selection(active_grid_ == 1 ? interaction_.selection : no_sel);
    b.set_grid2_pinned_cell(active_grid_ == 1 ? interaction_.pinned : -1);
    const int focus1 = active_grid_ == 1 ? interaction_.focused : -1;
    if (b.get_grid2_focus_cell() != focus1) b.set_grid2_focus_cell(focus1);
  } else {
    grid2_.apply(kEmpty, gs::app::filter_view(kEmpty, {}));
    grid2_.set_selection(no_sel);
    b.set_grid2_pinned_cell(-1);
    if (b.get_grid2_focus_cell() != -1) b.set_grid2_focus_cell(-1);
  }

  apply_summary();

  const auto apply_heat = [&](pk::HeatLegendFeed& feed, const GridModel& g, gs::app::ViewMode m, bool secondary) {
    const bool show = s && gs::app::shows_heat_map(m);
    if (secondary)
      b.set_grid2_show_heat(show);
    else
      b.set_show_heat(show);
    if (!show) return;
    gs::app::GridOptions o = bm.grid_options();
    o.mode = m;
    o.seat = g.seat;
    const gs::app::HeatScale scale =
        is_omaha_active()
            ? (secondary ? plo_grid2_scale_
                         : (plo_.layout() == gs::app::PloHandLayout::kKeyCards ? plo_.key_cards().heat_scale()
                                                                               : plo_.table_heat_scale()))
            : gs::app::value_scale(s->node(), o);
    feed.apply(gs::app::heat_legend(scale, o.mode, o.format, double(s->node().header.pot)));
    if (secondary) {
      b.set_grid2_heat_low(str(feed.low));
      b.set_grid2_heat_mid(str(feed.mid));
      b.set_grid2_heat_high(str(feed.high));
      b.set_grid2_heat_description(str(feed.description));
    } else {
      b.set_heat_low(str(feed.low));
      b.set_heat_mid(str(feed.mid));
      b.set_heat_high(str(feed.high));
      b.set_heat_description(str(feed.description));
    }
  };
  if (dbl) {
    const int actor = s->node().header.actor;
    apply_heat(heat_, g0, gs::app::double_grid_seat_mode(bm.view().mode, g0.seat, actor), false);
    apply_heat(heat2_, g1, gs::app::double_grid_seat_mode(bm.view().mode, g1.seat, actor), true);
  } else {
    apply_heat(heat_, g0, bm.view().mode, false);
    b.set_grid2_show_heat(false);
  }
  apply_menus();
  apply_panels();
}

void BrowserViews::apply_menus() {
  if (!ws_) return;
  const auto* s = snapshot();
  if (is_omaha_active()) {
    std::vector<MenuEntry> g0, g1, g2;
    bool has_target = false;
    bool can_drill = false;
    if (plo_context_from_table_ || plo_.layout() == gs::app::PloHandLayout::kClasses) {
      const auto vr = plo_.table().row(plo_context_row_);
      has_target = vr.loaded && vr.row != nullptr;
      can_drill = has_target && !vr.row->leaf;
    } else {
      const bool dbl = ws_->browser().view().is_double_grid();
      const GridModel& pg = (dbl && context_grid_ == 1) ? plo_grid2_ : plo_.active_grid();
      has_target = context_cell_ >= 0 && size_t(context_cell_) < pg.cell_keys.size() &&
                   !pg.cell_keys[size_t(context_cell_)].empty();
      can_drill = has_target;
    }
    auto mk = [](const std::string& mid, const std::string& mtitle, bool menabled) {
      MenuEntry e{};
      e.id = str(mid);
      e.title = str(mtitle);
      e.enabled = menabled;
      return e;
    };
    if (!plo_context_from_table_ && plo_.layout() == gs::app::PloHandLayout::kKeyCards) {
      // PL7e (pl7e.md §2): Filter to hands holding A♥ · Filter to hands without A♥ · Copy row (TSV).
      const bool dbl = ws_->browser().view().is_double_grid();
      const GridModel& pg = (dbl && context_grid_ == 1) ? plo_grid2_ : plo_.active_grid();
      const int card = gs::app::key_card_of_cell(context_cell_);
      const bool dead = context_cell_ >= 0 && size_t(context_cell_) < pg.cells.size() &&
                        pg.cells[size_t(context_cell_)].state == gs::app::CellState::kBlocked;
      const std::string face = card >= 0 ? gs::app::card_face(card) : std::string("this card");
      g0.push_back(mk("plo.key_card_tsv", "Copy row (TSV)", has_target));
      // Only a card some hand of the seat holds under the filter: a dead or "not in range" card would empty the
      // view (holding) or change nothing (without).
      const bool filterable = card >= 0 && !dead && has_target;
      g1.push_back(mk("plo.key_card_with", "Filter to hands holding " + face, filterable));
      g1.push_back(mk("plo.key_card_without", "Filter to hands without " + face, filterable));
      pk::sync(*menu_copy_, g0);
      pk::sync(*menu_select_, g1);
      pk::sync(*menu_later_, g2);
      return;
    }
    g0.push_back(mk("plo.copy_range", "Copy as range text", s != nullptr));
    g0.push_back(mk("plo.copy_tsv", "Copy rows (TSV)", s != nullptr && plo_.table().row_count() > 0));
    g1.push_back(mk("plo.filter_row", plo_context_from_table_ ? "Filter to this row" : "Filter to this cell", has_target));
    if (can_drill) g1.push_back(mk("plo.drill_row", "Drill into this group", true));
    pk::sync(*menu_copy_, g0);
    pk::sync(*menu_select_, g1);
    pk::sync(*menu_later_, g2);
    return;
  }
  const bool dbl = ws_->browser().view().is_double_grid() && s && s->seat_grids.size() >= 2;
  const int ctx_grid = dbl ? context_grid_ : 0;
  const gs::app::GridInteraction ctx_interaction = (ctx_grid == active_grid_) ? interaction_ : gs::app::GridInteraction{};
  const auto items = gs::app::cell_menu(grid_model_for(ctx_grid), s ? &s->node() : nullptr, ctx_interaction,
                                        s ? context_cell_ : -1, filter_);
  std::vector<MenuEntry> groups[3];
  for (const auto& it : items) {
    MenuEntry e{};
    e.id = str(it.id);
    e.title = str(it.title);
    e.enabled = it.enabled;
    groups[std::clamp(it.group, 0, 2)].push_back(e);
  }
  pk::sync(*menu_copy_, groups[0]);
  pk::sync(*menu_select_, groups[1]);
  pk::sync(*menu_later_, groups[2]);
}

void BrowserViews::cell_menu(std::string_view id) {
  host_.emit("cell-menu:" + std::string(id) + ":" + std::to_string(context_cell_));
  if (!ws_) return;
  const auto* s = snapshot();
  if (!s) return;
  if (is_omaha_active()) {
    if (id == "plo.copy_range") {
      command("explorer.copy");
      return;
    }
    if (id == "plo.copy_tsv") {
      const std::string tsv = node_table_tsv();
      if (!tsv.empty()) host_.copy(tsv, "hand class table");
      return;
    }
    if (id == "plo.key_card_with" || id == "plo.key_card_without") {
      const int card = gs::app::key_card_of_cell(context_cell_);
      if (card >= 0) apply_key_card_filter(card, id == "plo.key_card_with");
      return;
    }
    if (id == "plo.key_card_tsv") {
      const bool dbl = ws_->browser().view().is_double_grid();
      std::string tsv;
      if (dbl && context_grid_ == 1) {
        tsv = plo_grid2_key_cards_.row_tsv(context_cell_, s->node(), ws_->browser().grid_options());
      } else {
        tsv = plo_.key_cards().row_tsv(context_cell_, s->node(), ws_->browser().grid_options());
      }
      const int card = gs::app::key_card_of_cell(context_cell_);
      if (!tsv.empty()) host_.copy(tsv, "hands holding " + (card >= 0 ? gs::app::card_face(card) : std::string()));
      return;
    }
    std::string key;
    if (plo_context_from_table_ || plo_.layout() == gs::app::PloHandLayout::kClasses) {
      const auto vr = plo_.table().row(plo_context_row_);
      if (vr.loaded && vr.row) key = vr.row->key;
    } else {
      const bool dbl = ws_->browser().view().is_double_grid();
      const GridModel& pg = (dbl && context_grid_ == 1) ? plo_grid2_ : plo_.active_grid();
      if (context_cell_ >= 0 && size_t(context_cell_) < pg.cell_keys.size()) key = pg.cell_keys[size_t(context_cell_)];
    }
    if (key.empty()) return;
    if (id == "plo.drill_row") {
      plo_pin_focus_key_.clear();  // PL7e: a drill-in pins the hand view's row
      plo_.drill_into(key, plo_.layout());
      interaction_.pinned = -1;
      pump_plo_queries();
      apply_plo_ui();
      apply_grid();
    } else if (id == "plo.filter_row") {
      // Convert row/cell within key into a Browser filter expression.
      std::string expr = key;
      if (const size_t sl = key.rfind('/'); sl != std::string::npos) expr = key.substr(sl + 1);
      if (expr.starts_with("made:") || expr.starts_with("draw:") || expr.starts_with("flag:")) {
        // Already valid filter syntax.
      } else if (expr.starts_with("pair:") || expr.starts_with("suits:") || expr.starts_with("top2:") ||
                 expr.starts_with("top2s:") || expr.starts_with("high:")) {
        // Convert to a PL2 hand expression via plo_explorer_row_filter / drill-down fallback.
        const std::string rf = gs::app::plo_explorer_row_filter(expr, active_custom_groups(), plo_variant());
        if (!rf.empty()) {
          expr = rf;
        } else {
          plo_pin_focus_key_.clear();  // PL7e: a drill-in pins the hand view's row
          plo_.drill_into(key, plo_.layout());
          pump_plo_queries();
          apply_plo_ui();
          apply_grid();
          return;
        }
      } else if (expr.starts_with("hand:")) {
        expr = "{" + expr.substr(5) + "}";
      } else {
        plo_pin_focus_key_.clear();  // PL7e: a drill-in pins the hand view's row
        plo_.drill_into(key, plo_.layout());
        pump_plo_queries();
        apply_plo_ui();
        apply_grid();
        return;
      }
      gs::app::FilterSet f = ws_->browser().view().filter;
      f = gs::app::with_typed(f, expr);
      set_filter(f, true);
    }
    return;
  }
  const int c = context_cell_;
  if (c < 0 || c >= gs::app::kNumClasses) return;
  const gs::api::NodeView& node = s->node();
  const bool dbl = ws_->browser().view().is_double_grid() && s->seat_grids.size() >= 2;
  const int ctx_grid = dbl ? context_grid_ : 0;
  const int seat = seat_for_grid(ctx_grid);
  const std::vector<int> targets =
      (ctx_grid == active_grid_) ? gs::app::menu_targets(interaction_, c) : std::vector<int>{c};
  const std::string who = class_names(targets);
  if (id == "cell.copy_range" || id == "cell.copy_action_range") {
    const bool by_action = id == "cell.copy_action_range";
    const std::string text = gs::app::class_range_text(node, seat, targets, by_action ? filter_ : std::vector<int>{});
    if (text.empty()) {
      host_.status("Nothing of " + who + " is in the range here");
      return;
    }
    host_.copy(text, "range of " + who + (by_action ? " taking the filtered actions" : ""));
  } else if (id == "cell.copy_combos") {
    gs::app::ComboTableOptions o;
    o.sort = combo_sort_;
    o.descending = combo_descending_;
    o.band_order = ws_->browser().appearance().band_order;
    o.palette = ws_->browser().appearance().palette;
    o.format = ws_->browser().number_format();
    host_.copy(gs::app::combo_tables_tsv(node, seat, targets, o), "combos of " + who);
  } else if (id == "cell.copy_seat_range") {
    command("browser.copy_seat_range:" + std::to_string(ctx_grid));
  } else if (id == "cell.pin") {
    if (ctx_grid != active_grid_) {
      switch_active_grid(ctx_grid, true);
      interaction_.activate(c);
    } else if (interaction_.pinned == c) {
      interaction_.pinned = -1;
    } else {
      interaction_.activate(c);
    }
    apply_grid();
    apply_combo();
  } else if (id == "cell.select") {
    if (ctx_grid != active_grid_) switch_active_grid(ctx_grid, true);
    interaction_.click(c, true);
    apply_grid();
    apply_combo();
  } else if (id == "cell.clear_selection") {
    interaction_.selection.clear();
    apply_grid();
    apply_combo();
  } else if (id == "cell.range_explorer") {
    // U7: the hands as the filter's expression, the explorer shows their composition.
    std::string expr;
    for (const int k : targets) expr += (expr.empty() ? "" : " || ") + gs::app::class_table()[size_t(k)].name;
    gs::app::FilterSet f = ws_->browser().view().filter;
    f = gs::app::with_typed(f, expr);
    command("analysis.range_explorer");
    set_filter(f, true);
  } else if (id == "cell.lock") {
    if (host_.open_node_locking) host_.open_node_locking(targets);
  }
}

// The combo tiles and the Combos table of GridInteraction::detail_class().
void BrowserViews::apply_combo() {
  if (!ws_) return;
  notify_focus_offer();  // PL7e: a pin or navigation may change what the Runouts window can focus on
  if (is_omaha_active()) {
    apply_plo_detail();
    return;
  }
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  static const gs::api::NodeView kNoNode;
  const gs::api::NodeView& node = s ? s->node() : kNoNode;
  const int seat = active_seat();
  const int cls = s ? interaction_.detail_class() : -1;

  // Tiles: every combo of the class at once, in the app core's grid.
  gs::app::ComboTileOptions to;
  to.mode = bm.view().is_double_grid() && s
                ? gs::app::double_grid_seat_mode(bm.view().mode, seat, node.header.actor)
                : bm.view().mode;
  to.band_order = bm.appearance().band_order;
  to.palette = bm.appearance().palette;
  to.format = bm.number_format();
  if (s && gs::app::shows_heat_map(to.mode)) {
    gs::app::GridOptions go = bm.grid_options();
    go.mode = to.mode;
    go.seat = seat;
    to.scale = gs::app::value_scale(node, go);
  }
  to.filter = bm.hand_filter();
  to.size_grouping = bm.view().size_grouping;
  to.bucket_edges = bm.appearance().bucket_edges;
  to.compare_a = bm.compare_a();
  to.compare_b = bm.compare_b();
  if (s && s->react) to.react = s->react;
  const gs::app::ComboTiles tiles = gs::app::combo_tiles(node, seat, cls, to);
  const bool four = host_.settings().appearance.four_colour_deck;
  std::vector<ComboTileData> tv;
  for (const auto& t : tiles.tiles) {
    ComboTileData d{};
    std::vector<TileCardData> cards;
    for (const int c : t.cards)
      cards.push_back(
          {str(gs::app::card_face(c)), pk::color(gs::app::suit_color(gs::app::card_suit(c), four))});
    d.cards = std::make_shared<slint::VectorModel<TileCardData>>(cards);
    d.state = t.state;
    d.status = str(t.status);
    std::vector<GridBandData> bands;
    for (const auto& x : t.bands) bands.push_back(band_data(x));
    d.bands = std::make_shared<slint::VectorModel<GridBandData>>(bands);
    d.heat = t.heat;
    d.fill = pk::color(t.fill);
    d.ink = pk::color(t.fill.legible_text());
    std::vector<TileLineData> lines;
    for (const auto& l : t.lines) {
      TileLineData x{};
      x.label = str(l.label);
      x.value = str(l.value);
      x.swatch = l.swatch;
      x.color = pk::color(l.color);
      x.short_label = str(l.short_label);
      x.value_template = str(l.value_template);  // UA6: the label's form holds (TileLine::value_template)
      lines.push_back(x);
    }
    d.lines = std::make_shared<slint::VectorModel<TileLineData>>(lines);
    d.description = str(t.description);
    tv.push_back(d);
  }
  tiles_->set_vector(tv);
  b.set_tiles_title(str(tiles.title));
  b.set_tiles_columns(tiles.grid.columns);
  b.set_tiles_rows(tiles.grid.rows);
  b.set_tiles_empty_text(str(tiles.empty_text.empty() ? "Hover a hand in the grid" : tiles.empty_text));
  apply_combo_vs_box();

  gs::app::ComboTableOptions o;
  o.sort = combo_sort_;
  o.descending = combo_descending_;
  o.band_order = bm.appearance().band_order;
  o.palette = bm.appearance().palette;
  o.format = bm.number_format();
  o.filter = bm.hand_filter();
  combo_table_ = gs::app::combo_table(node, seat, cls, o);
  if (!combo_.apply(combo_table_, combo_sort_, combo_descending_)) return;
  b.set_combo_title(str(combo_.title));
  b.set_combo_caption(str(combo_.caption));
  b.set_combo_empty_text(str(combo_.empty_text.empty() ? "Hover or click a hand in the grid" : combo_.empty_text));
  b.set_combo_class_row(combo_.class_row);
  b.set_combo_sort_column(combo_.sort_column);
  b.set_combo_sort_descending(combo_.descending);
}

void BrowserViews::apply_combo_vs_box() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  if (!s) {
    b.set_combo_box_subtitle(str(""));
    b.set_combo_box_note(str("Hover a hand in the grid"));
    b.set_combo_box_has_data(false);
    pk::sync(*combo_box_rows_, std::vector<FreqBoxRowData>{});
    pk::sync(*combo_box_mix_, std::vector<GridBandData>{});
    return;
  }
  const int cls = interaction_.detail_class();
  const gs::app::FreqBoxModel m = gs::app::combo_vs_frequencies(
      s->node(), cls, -1, bm.number_format(), bm.appearance().palette, bm.appearance().band_order);
  std::vector<FreqBoxRowData> rows;
  rows.reserve(m.rows.size());
  for (const auto& r : m.rows) {
    FreqBoxRowData d{};
    d.label = str(r.label);
    d.short_label = str(r.short_label);
    d.freq_text = str(r.freq_text);
    d.delta_text = str(r.delta_text);
    d.tip = str(r.tip);
    d.color = pk::color(r.color);
    rows.push_back(d);
  }
  std::vector<GridBandData> mix;
  mix.reserve(m.mix.size());
  for (const auto& mb : m.mix) {
    GridBandData d{};
    d.cell = mb.cell;
    d.x0 = mb.x0;
    d.x1 = mb.x1;
    d.color = pk::color(mb.color);
    mix.push_back(d);
  }
  pk::sync(*combo_box_rows_, rows);
  pk::sync(*combo_box_mix_, mix);
  b.set_combo_box_subtitle(str(m.subtitle));
  b.set_combo_box_note(str(m.note));
  b.set_combo_box_has_data(m.has_data);
}

// ---- PL7e: what the Runouts window can focus on -------------------------------------------------------------

gs::app::RunoutFocusTarget BrowserViews::runout_focus_offer() const {
  gs::app::RunoutFocusTarget t;
  if (!ws_ || !snapshot()) return t;
  if (is_omaha_active()) {
    if (plo_.pinned_key().empty()) return t;
    t.key = plo_.pinned_key();
    // The label and seat a click recorded belong to that click's key only: a pin made another way (a drill-in
    // from a cell or the context menu) is the hand view's own row, under the PLO state's label.
    const bool clicked = !plo_pin_focus_key_.empty() && plo_pin_focus_key_ == t.key;
    t.label = clicked && !plo_pin_focus_label_.empty() ? plo_pin_focus_label_ : plo_.pinned_label();
    t.seat = clicked && plo_pin_seat_ >= 0 ? plo_pin_seat_ : plo_.seat();
    t.filter = plo_compiled_filter_text();
    t.at_path = plo_.node().header.path;  // the group's hands are the ones pinned here (within_at)
    t.custom_groups = gs::app::to_api_custom_groups(active_custom_groups());
    return t;
  }
  const int cls = interaction_.pinned;
  if (cls < 0 || cls >= gs::app::kNumClasses) return t;
  t.hand_class = cls;
  t.label = gs::app::class_table()[size_t(cls)].name;
  t.seat = active_seat();
  return t;
}

void BrowserViews::notify_focus_offer() {
  if (plo_.pinned_key().empty()) plo_pin_focus_key_.clear();  // the click's label and seat went with its pin
  gs::app::RunoutFocusTarget now = runout_focus_offer();
  if (now.same(focus_offer_)) return;
  focus_offer_ = std::move(now);
  if (on_focus_offer_changed) on_focus_offer_changed();
}

std::string BrowserViews::plo_row_focus_label(int r) const {
  std::vector<std::string> parts;
  const auto& tbl = plo_.table();
  for (int i = r; i >= 0; i = tbl.parent_row(i)) {
    const auto vr = tbl.row(i);
    if (!vr.loaded || !vr.row) break;
    parts.insert(parts.begin(), vr.row->label);
  }
  const auto& crumbs = plo_.breadcrumb();
  for (size_t i = crumbs.size(); i-- > 1;) parts.insert(parts.begin(), crumbs[i].label);
  std::string out;
  for (const auto& p : parts) out += (out.empty() ? "" : " · ") + p;
  return out;
}

void BrowserViews::escape() {
  if (is_omaha_active()) {
    if (!plo_.pinned_key().empty()) {
      plo_.clear_pin();
      interaction_.pinned = -1;
      bridge().set_pinned_cell(-1);
      plo_table_model_->set_display_state(ws_->browser().grid_options(), filter_, plo_.pinned_key());
      plo_table_model_->notify_all_changed();
      pump_plo_queries();
      return;
    }
    if (plo_.breadcrumb_up()) {
      pump_plo_queries();
      apply_plo_ui();
      return;
    }
  }
  // gui.md §2.12 Esc: unpin / focus cell / selection first, then the action filter, then (U7) the hand filter.
  if (interaction_.clear()) {
  } else if (!filter_.empty()) {
    filter_.clear();
    if (is_omaha_active()) {
      sync_plo_action_filter();
      apply_plo_ui();
    }
  } else if (has_hand_filter()) {
    set_filter({}, true);
    return;
  }
  apply_grid();
  apply_combo();
}

// ---- U7: the hand filter, the Range Explorer, the graph ------------------------------------------------------

bool BrowserViews::has_hand_filter() const { return ws_ && !ws_->browser().view().filter.empty(); }

void BrowserViews::update_settings(const std::function<void(gs::app::Settings&)>& edit) {
  if (!host_.set_settings) return;
  gs::app::Settings s = host_.settings();
  edit(s);
  host_.set_settings(s);
}

void BrowserViews::set_filter(const gs::app::FilterSet& f, bool show_text) {
  if (!ws_) return;
  gs::app::ViewState v = ws_->browser().view();
  if (show_text) {
    filter_error_.clear();
    live_filter_.set_committed(f);
  }
  const bool same = v.filter == f;
  v.filter = f;
  if (show_text) {
    const ViewsBridge& b = bridge();
    const std::string disp =
        is_omaha_active() ? gs::app::plo_filter_display_expression(f, plo_variant()) : gs::app::filter_expression(f);
    b.set_filter_text(str(disp));
    b.set_filter_error(str(filter_error_));
    b.set_filter_epoch(++filter_epoch_);
  }
  if (!same) ws_->browser().set_view(v);  // notifies: the document re-applies the snapshot
  if (is_omaha_active()) {
    sync_plo_state();
    pump_plo_queries();
    apply_plo_ui();
  }
  apply_panels();
}

void BrowserViews::filter_edited(const std::string& text) {
  if (!ws_) return;
  host_.emit("filter-edited:" + text);
  const bool omaha = is_omaha_active();
  const gs::app::FilterSet cur = ws_->browser().view().filter;
  if (live_filter_.committed() != cur) live_filter_.set_committed(cur);
  const bool changed = live_filter_.edit(text, omaha, plo_variant(), active_custom_groups());
  if (!live_filter_.error().empty()) {
    // D-8: keep the last valid filter active while typing; show error and "(last valid filter)".
    filter_error_ = live_filter_.error();
    bridge().set_filter_error(str(filter_error_));
    if (omaha) apply_panels();
    return;
  }
  filter_error_.clear();
  const std::string shown = live_filter_.converted_suits() ? live_filter_.draft() : text;
  bridge().set_filter_error(str(""));
  bridge().set_filter_text(str(shown));
  // Sync the twin unfocused PLO filter field; force-sync focused field too if suit symbols were converted.
  bridge().set_filter_epoch(++filter_epoch_);
  if (live_filter_.converted_suits()) bridge().set_filter_force_epoch(++filter_force_epoch_);
  if (changed) set_filter(live_filter_.committed(), false);
}

void BrowserViews::filter_committed() {
  if (!ws_) return;
  const bool omaha = is_omaha_active();
  const bool had_error = !filter_error_.empty() || live_filter_.using_last_valid();
  const bool dropped = live_filter_.commit(omaha, plo_variant(), active_custom_groups());
  if (dropped || had_error) {
    filter_error_.clear();
    set_filter(live_filter_.committed(), true);
    bridge().set_filter_force_epoch(++filter_force_epoch_);
  }
}

void BrowserViews::hover_row(const std::string& id) {
  if (id == hovered_row_) return;
  hovered_row_ = id;
  host_.emit("explorer-hover:" + id);
  apply_summary();
  apply_graph();  // the explorer's rows do not change on hover
}

std::vector<double> BrowserViews::selection_weights() const {
  const auto* s = snapshot();
  if (!s || filter_.empty() || s->node().header.actor < 0) return {};
  return gs::app::action_weights(s->node(), s->node().header.actor, filter_);
}

std::vector<std::vector<uint8_t>> BrowserViews::filter_masks() const {
  const auto* s = snapshot();
  if (!ws_ || !s) return {};
  const auto& h = ws_->browser().hand_filter();
  if (!h || !h->active()) return {};
  std::vector<std::vector<uint8_t>> m;
  for (int seat = 0; seat < int(s->node().seats.size()); ++seat) m.push_back(h->mask(s->node(), seat));
  return m;
}

void BrowserViews::apply_summary() {
  if (!ws_) return;
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  static const GridModel kEmpty;
  const GridModel& g = s ? s->grid : kEmpty;
  const gs::app::FilterView fv = gs::app::filter_view(g, filter_);
  const std::string noun = gs::app::hand_noun(is_omaha_active(), true, false);
  if (!s || s->node().header.actor < 0) {
    summary_.apply(g, fv, filter_, noun);
    return;
  }
  if (is_omaha_active()) {
    summary_.apply(g, fv, filter_, noun);
    return;
  }
  const gs::api::NodeView& n = s->node();
  const int actor = n.header.actor;
  // The hovered explorer row (with the filter) previews its strategy; an action selection shows the strategy
  // of the range weighted by it; else the grid's boxes (the filter's already).
  std::vector<uint8_t> mask;
  if (const auto& h = bm.hand_filter(); h && h->active()) mask = h->mask(n, actor);
  if (!hovered_row_.empty()) {
    std::vector<uint8_t> row = gs::app::explorer_row_mask(n, actor, hovered_row_, bm.custom_groups());
    if (!row.empty()) {
      for (size_t c = 0; c < row.size() && c < mask.size(); ++c) row[c] = row[c] && mask[c];
      GridModel t = g;
      t.actions = gs::app::action_chips(n, bm.grid_options(), &row);
      summary_.apply(t, gs::app::filter_view(t, filter_), filter_);
      return;
    }
  }
  const std::vector<double> w = selection_weights();
  if (!w.empty()) {
    GridModel t = g;
    t.actions = gs::app::action_chips(n, bm.grid_options(), mask.empty() ? nullptr : &mask, &w);
    summary_.apply(t, gs::app::filter_view(t, filter_), filter_);
    return;
  }
  summary_.apply(g, fv, filter_);
}

void BrowserViews::update_extra_fields() {
  if (!ws_) return;
  const auto& st = host_.settings().data;
  const auto& p = ws_->panels();
  const bool visible = explorer_panels_visible();
  const bool graph_eq = visible && p.node && st.graph.equity;
  const bool explorer_eq = visible && p.dock && dock_tab_ == gs::app::kDockRangeExplorerTab && st.explorer.show_eq;
  ws_->browser().set_extra_fields(graph_eq || explorer_eq ? uint32_t(gs::api::kEquity) : 0u);
}

void BrowserViews::apply_panels() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const bool omaha = is_omaha_active();

  if (plo_help_omaha_ != omaha) {
    plo_help_omaha_ = omaha;
    b.set_filter_help(str(omaha ? gs::app::plo_filter_syntax_help() : gs::app::filter_syntax_help()));
  }

  // Suit rows (NLHE) or suit-class chips (PLO), Clear button, filter caption and error.
  {
    const gs::app::FilterSet& f = bm.view().filter;
    if (omaha) {
      const std::string var = plo_variant();
      std::vector<PloSuitChipData> chips;
      for (const auto& c : gs::app::plo_suit_chips(var)) {
        PloSuitChipData d{};
        d.chip = int(c.chip);
        d.label = str(c.label);
        d.tip = str(c.tip);
        d.checked = (f.suit_classes & (1u << uint8_t(c.chip))) != 0;
        chips.push_back(std::move(d));
      }
      pk::sync(*plo_suit_chips_, chips);
      const gs::app::PloFilterText compiled = gs::app::plo_filter_text(f, var, active_custom_groups());
      std::string cap = gs::app::plo_filter_caption(f, compiled, var);
      if (live_filter_.using_last_valid()) cap += cap.empty() ? "(last valid filter)" : " · (last valid filter)";
      if (std::string_view(b.get_plo_filter_caption()) != cap) b.set_plo_filter_caption(str(cap));
      b.set_explorer_filtered(!f.empty());
      const std::string err = !filter_error_.empty() ? filter_error_
                              : !compiled.error.empty() ? "Filter off: " + compiled.error
                                                        : std::string();
      if (std::string_view(b.get_filter_error()) != err) b.set_filter_error(str(err));
    } else {
      if (plo_suit_chips_->row_count() > 0) plo_suit_chips_->set_vector({});
      if (!std::string_view(b.get_plo_filter_caption()).empty()) b.set_plo_filter_caption(str(""));
      std::vector<int> on;
      for (int r = 0; r < suit_rows_; ++r)
        for (int suit = 0; suit < 4; ++suit) {
          const uint8_t m = size_t(r) < f.suits.size() ? f.suits[size_t(r)] : 0;
          on.push_back(m == 0 || (m >> suit & 1) ? 1 : 0);
        }
      pk::sync(*suit_on_, on);
      b.set_explorer_filtered(!f.empty());
      const auto& hf = bm.hand_filter();
      const std::string err = !filter_error_.empty()             ? filter_error_
                              : hf && !hf->error().empty() ? "Filter off: " + hf->error()
                                                           : std::string();
      if (std::string_view(b.get_filter_error()) != err) b.set_filter_error(str(err));
    }
  }
  apply_explorer();
  apply_graph();
}

void BrowserViews::push_explorer_model(gs::app::RangeExplorer next) {
  if (explorer_pushed_ && next == explorer_) return;
  const ViewsBridge& b = bridge();
  const auto& st = host_.settings().data;

  using Flat = std::vector<std::pair<const gs::app::ExplorerRow*, const std::string*>>;  // row, group title
  auto flatten = [](const gs::app::RangeExplorer& x) {
    static const std::string kNone;
    Flat out;
    for (const auto& g : x.groups)
      for (size_t i = 0; i < g.rows.size(); ++i) out.emplace_back(&g.rows[i], i == 0 ? &g.title : &kNone);
    return out;
  };
  auto row_data = [](const gs::app::ExplorerRow& r, const std::string& title) {
    ExplorerRowData d{};
    d.id = str(r.id);
    d.label = str(r.label);
    d.tip = str(r.tip);
    d.pick = r.pick;
    d.group_title = str(title);
    std::vector<ExplorerCellData> cells;
    for (const auto& c : r.seats) {
      ExplorerCellData x{};
      x.text = str(c.text);
      x.bar = c.bar;
      x.blank = c.blank;
      x.split = c.split;
      std::vector<ExplorerSegmentData> segs;
      for (const auto& sg : c.segments) segs.push_back({sg.x0, sg.x1, pk::color(sg.color)});
      x.segments = std::make_shared<slint::VectorModel<ExplorerSegmentData>>(segs);
      cells.push_back(x);
    }
    d.cells = std::make_shared<slint::VectorModel<ExplorerCellData>>(cells);
    return d;
  };
  const Flat old_rows = flatten(explorer_), new_rows = flatten(next);
  if (!explorer_pushed_ || old_rows.size() != new_rows.size() || explorer_rows_->row_count() != new_rows.size()) {
    std::vector<ExplorerRowData> rows;
    for (const auto& [r, title] : new_rows) rows.push_back(row_data(*r, *title));
    explorer_rows_->set_vector(rows);
  } else {
    for (size_t i = 0; i < new_rows.size(); ++i)
      if (!(*old_rows[i].first == *new_rows[i].first) || *old_rows[i].second != *new_rows[i].second)
        explorer_rows_->set_row_data(i, row_data(*new_rows[i].first, *new_rows[i].second));
  }
  explorer_ = std::move(next);
  explorer_pushed_ = true;
  std::vector<slint::SharedString> names;
  for (const auto& n : explorer_.seat_names) names.push_back(str(n));
  pk::sync(*explorer_seats_, names);
  b.set_explorer_footer(str(explorer_.footer_line));
  b.set_explorer_empty_text(str(explorer_.empty_text));
  b.set_explorer_full_bars(st.explorer.full_bars);
  b.set_explorer_percent(st.explorer.percent);
}

// The Range Explorer (only while its tab shows). Rows are written only when the model changed, and in place
// when the row count is the same (the Repeater keeps the rows' TouchAreas: a hover survives an update).
void BrowserViews::apply_explorer() {
  if (!ws_ || !explorer_panels_visible()) return;
  const auto& p = ws_->panels();
  if (!p.dock || dock_tab_ != gs::app::kDockRangeExplorerTab) return;
  if (is_omaha_active() && ws_->browser().supports_hand_tables()) {
    apply_plo_explorer();
    return;
  }
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  const auto& st = host_.settings().data;
  const std::vector<double> weights = selection_weights();
  gs::app::ExplorerInput in;
  in.filter = bm.hand_filter().get();
  in.state = &bm.view().filter;
  in.action_weights = weights.empty() ? nullptr : &weights;
  in.settings = st.explorer;
  in.settings.custom = bm.custom_groups();
  in.palette = bm.appearance().palette;
  in.band_order = bm.appearance().band_order;
  in.size_grouping = bm.view().size_grouping;
  in.bucket_edges = bm.appearance().bucket_edges;
  push_explorer_model(gs::app::range_explorer(s ? &s->node() : nullptr, in));
}

// Per seat: the hovered explorer row's combos with the filter (`masks`); empty without a hover.
std::vector<std::vector<uint8_t>> BrowserViews::hover_masks(const std::vector<std::vector<uint8_t>>& masks) const {
  std::vector<std::vector<uint8_t>> hover;
  const auto* s = snapshot();
  if (!s || hovered_row_.empty()) return hover;
  const gs::api::NodeView& node = s->node();
  for (const int seat : gs::app::panel_seats(node)) {  // UA1: the graph's seats (the two live ones postflop)
    std::vector<uint8_t> m = gs::app::explorer_row_mask(node, seat, hovered_row_, ws_->browser().custom_groups());
    if (m.empty()) return {};
    if (size_t(seat) < masks.size())
      for (size_t c = 0; c < m.size(); ++c) m[c] = m[c] && masks[size_t(seat)][c];
    hover.push_back(std::move(m));
  }
  return hover;
}

void BrowserViews::apply_graph_readout() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  const gs::api::NodeView* node = s ? &s->node() : nullptr;
  const int seat = s ? active_seat() : 0;
  const gs::app::ViewMode mode =
      s && bm.view().is_double_grid()
          ? gs::app::double_grid_seat_mode(bm.view().mode, seat, node->header.actor)
          : bm.view().mode;
  const std::string readout = !s ? std::string()
                              : is_omaha_active() ? gs::app::plo_value_readout(node, mode, seat, bm.number_format())
                                                  : gs::app::value_readout(node, mode, seat, bm.number_format());
  if (std::string_view(b.get_graph_readout()) != readout) b.set_graph_readout(str(readout));
}

void BrowserViews::push_graph_model(gs::app::RangeGraph next, bool hover_only) {
  const ViewsBridge& b = bridge();
  graph_ = std::move(next);
  const int tones = 6;  // ChartColors.series
  std::vector<GraphSeriesData> series;
  for (const auto& x : graph_.series) series.push_back({str(x.line), str(x.marks), str(x.hover), x.tone % tones, x.thin});
  pk::sync(*graph_series_, series);
  if (hover_only) return;
  std::vector<GraphLegendData> legend;
  for (const auto& l : graph_.legend) legend.push_back({str(l.text), l.tone % tones, str(l.tip)});
  pk::sync(*graph_legend_, legend);
  auto ticks = [](const std::vector<gs::app::GraphTick>& t) {
    std::vector<GraphTickData> out;
    for (const auto& x : t) out.push_back({str(x.label), x.at});
    return out;
  };
  pk::sync(*graph_x_, ticks(graph_.x_ticks));
  pk::sync(*graph_y_, ticks(graph_.y_ticks));
  std::vector<GraphSeatData> seats;
  for (const auto& x : graph_.seats) seats.push_back({str(x.name), x.on});
  pk::sync(*graph_seats_, seats);
  b.set_graph_view_width(float(graph_.view_width));
  b.set_graph_pad_x(graph_.pad_x);
  b.set_graph_pad_y(graph_.pad_y);
  b.set_graph_equity(graph_.equity);
  b.set_graph_ev(graph_.ev);
  b.set_graph_note(str(graph_.note));
  b.set_graph_description(str(graph_.description));
}

// The graph: recomputed when what it draws changed (node, filter, selection, boxes, units, size); a new hovered
// row only re-marks its combos (set_graph_hover). Only changed rows reach Slint.
void BrowserViews::apply_graph() {
  if (!ws_ || !explorer_panels_visible() || !ws_->panels().node) return;
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  const gs::api::NodeView* node = s ? &s->node() : nullptr;
  apply_graph_readout();
  if (is_omaha_active() && bm.supports_hand_tables()) {
    apply_plo_graph();
    return;
  }
  GraphKey key;
  key.nav = s ? s->nav : nullptr;
  key.settings = host_.settings().data.graph;
  key.format = bm.number_format();
  key.custom = bm.custom_groups();
  key.w = graph_w_;
  key.h = graph_h_;
  key.masks = filter_masks();
  key.weights = selection_weights();
  const bool same = graph_key_ && *graph_key_ == key;
  if (same && graph_hover_ == hovered_row_) return;
  const std::vector<std::vector<uint8_t>> hover = hover_masks(key.masks);
  gs::app::RangeGraph next = graph_;
  if (same) {
    gs::app::set_graph_hover(next, hover.empty() ? nullptr : &hover);
  } else {
    gs::app::GraphInput in;
    in.settings = key.settings;
    in.format = key.format;
    in.plot_width = graph_w_;
    in.plot_height = graph_h_;
    in.filter = key.masks.empty() ? nullptr : &key.masks;
    in.action_weights = key.weights.empty() ? nullptr : &key.weights;
    in.hover = hover.empty() ? nullptr : &hover;
    if (const auto* c = gs::app::find_command("nav.refresh"); c && !c->shortcut.empty())
      in.refresh_shortcut = gs::app::shortcut_text(c->shortcut, gs::app::current_platform());
    next = gs::app::range_graph(node, in);
    graph_key_ = std::move(key);
  }
  graph_hover_ = hovered_row_;
  push_graph_model(std::move(next), same);
}

bool BrowserViews::command(std::string_view id) {
  if (!ws_) return false;
  const auto* s = snapshot();
  const gs::app::FilterSet cur = ws_->browser().view().filter;
  auto seat_title = [&](int seat) -> std::string {
    if (!s || seat < 0 || size_t(seat) >= s->node().seats.size()) return "player";
    const auto& si = s->node().seats[size_t(seat)];
    if (!si.role.empty() && !si.id.empty() && si.role != si.id) return si.role + " (" + si.id + ")";
    return !si.id.empty() ? si.id : !si.role.empty() ? si.role : ("Seat " + std::to_string(seat + 1));
  };
  auto copy_range = [&](int seat, const std::vector<int>& actions, const std::string& what) {
    if (!s) return;
    if (is_omaha_active() && ws_->browser().source() && ws_->browser().supports_hand_tables()) {
      const gs::api::NodeView node_copy = s->node();
      const std::string filt = plo_compiled_filter_text();
      std::weak_ptr<bool> alive = alive_;
      host_.status("Preparing " + what + "…");
      auto out_text = std::make_shared<std::string>();
      auto out_rounded = std::make_shared<bool>(false);
      ws_->browser().run_solution_async(
          [node_copy, seat, filt, actions, out_text, out_rounded](const gs::app::SolutionRef& sol) {
            if (!sol) return;
            *out_text = gs::app::plo_node_copy_range(*sol, node_copy, seat, filt, actions, out_rounded.get());
          },
          [this, alive, out_text, out_rounded, what]() {
            if (alive.expired() || !ws_) return;
            if (out_text->empty()) {
              host_.status("Nothing to copy: the range is empty here");
            } else {
              host_.copy(*out_text, what);
              if (*out_rounded) host_.status("Copied " + what + " (class weights rounded to 1%)");
            }
          });
      return;
    }
    std::vector<uint8_t> mask;
    if (const auto& h = ws_->browser().hand_filter(); h && h->active()) mask = h->mask(s->node(), seat);
    const std::string text =
        gs::app::seat_range_text(s->node(), seat, actions, mask.empty() ? nullptr : &mask);
    if (text.empty())
      host_.status("Nothing to copy: the range is empty here");
    else
      host_.copy(text, what);
  };
  if (id.starts_with("explorer.row:") || id.starts_with("explorer.row_not:")) {
    const bool negated = id.starts_with("explorer.row_not:");
    const std::string row(id.substr(negated ? 17 : 13));
    set_filter(gs::app::toggled_pick(cur, row, negated), true);
  } else if (id == "explorer.clear" || id == "filter.clear") {
    set_filter({}, true);
  } else if (id == "explorer.full_bars") {
    update_settings([](gs::app::Settings& x) { x.data.explorer.full_bars = !x.data.explorer.full_bars; });
  } else if (id == "explorer.percent") {
    update_settings([](gs::app::Settings& x) { x.data.explorer.percent = !x.data.explorer.percent; });
  } else if (id == "explorer.copy") {
    const int seat = s ? active_seat() : -1;
    if (seat >= 0)
      copy_range(seat, {}, (has_hand_filter() ? "filtered range of " : "range of ") + seat_title(seat));
  } else if (id == "browser.copy_seat_range" || id.starts_with("browser.copy_seat_range:")) {
    int seat = -1;
    if (s) {
      if (id.starts_with("browser.copy_seat_range:")) {
        const int gidx = std::atoi(std::string(id.substr(24)).c_str());
        seat = seat_for_grid(gidx);
      } else {
        seat = active_seat();
      }
    }
    if (seat >= 0)
      copy_range(seat, {}, (has_hand_filter() ? "filtered range of " : "range of ") + seat_title(seat));
  } else if (id == "explorer.customize") {
    const ViewsBridge& b = bridge();
    b.set_customize_text(str(gs::app::custom_groups_text(active_custom_groups())));
    b.set_customize_errors(str(""));
    b.set_customize_open(true);
  } else if (id.starts_with("graph.seat:")) {
    const int seat = std::atoi(std::string(id.substr(11)).c_str());
    update_settings([seat](gs::app::Settings& x) {
      auto& h = x.data.graph.hidden_seats;
      const auto it = std::find(h.begin(), h.end(), seat);
      if (it == h.end())
        h.push_back(seat);
      else
        h.erase(it);
    });
  } else if (id == "graph.equity") {
    update_settings([](gs::app::Settings& x) { x.data.graph.equity = !x.data.graph.equity; });
  } else if (id == "graph.ev") {
    update_settings([](gs::app::Settings& x) { x.data.graph.ev = !x.data.graph.ev; });
  } else if (id.starts_with("filter.suit:")) {
    // filter.suit:<row>:<suit>[:add]
    const std::string rest(id.substr(12));
    const int row = std::atoi(rest.c_str());
    const size_t c = rest.find(':');
    const int suit = c == std::string::npos ? -1 : std::atoi(rest.c_str() + c + 1);
    const bool add = rest.ends_with(":add");
    if (row < 0 || row >= suit_rows_ || suit < 0 || suit > 3) return true;
    set_filter(gs::app::toggled_suit(cur, row, suit, add, suit_rows_), true);
  } else if (id.starts_with("browser.copy_box_range:")) {
    const int box = std::atoi(std::string(id.substr(23)).c_str());
    const auto* snap = snapshot();
    if (!snap || box < 0 || size_t(box) >= snap->grid.actions.size()) return true;
    const auto& chip = snap->grid.actions[size_t(box)];
    const std::vector<int> acts = chip.group_actions.empty() ? std::vector<int>{chip.action} : chip.group_actions;
    copy_range(snap->node().header.actor, acts, "range taking " + chip.label);
  } else if (id == "view.hand_layout.classes") {
    set_plo_layout(gs::app::PloHandLayout::kClasses);
  } else if (id == "view.hand_layout.top_two") {
    set_plo_layout(gs::app::PloHandLayout::kTopTwo);
  } else if (id == "view.hand_layout.made_draw") {
    set_plo_layout(gs::app::PloHandLayout::kMadeDraw);
  } else if (id == "view.hand_layout.key_cards") {
    set_plo_layout(gs::app::PloHandLayout::kKeyCards);
  } else if (id == "analysis.range_explorer") {
    if (ws_->active_layout() == gs::app::ActiveBrowserLayout::kSmall) {
      ws_->set_small_main_tab(1);
      bridge().set_small_tab(1);
    }
    if (!ws_->panels().dock) {
      auto p = ws_->panels();
      p.dock = true;
      ws_->set_panels(p);
    }
    dock_tab_ = gs::app::kDockRangeExplorerTab;
    ws_->set_dock_tab_for(ws_->active_layout(), dock_tab_);
    bridge().set_dock_tab(dock_tab_);
    update_extra_fields();
    apply_state();
    apply_panels();
    bump_probes();
  } else {
    return false;
  }
  return true;
}

std::string BrowserViews::node_csv() const {
  const auto* s = snapshot();
  if (!ws_ || !s) return "";
  if (is_omaha_active()) return gs::app::plo_node_csv(plo_, ws_->browser().number_format());
  return gs::app::node_csv(s->node(), ws_->browser().hand_filter().get(), ws_->browser().number_format());
}

std::string BrowserViews::node_table_tsv() const {
  const auto* s = snapshot();
  if (!ws_ || !s) return "";
  if (is_omaha_active()) return gs::app::plo_table_tsv(plo_, ws_->browser().grid_options());
  return gs::app::node_table_tsv(s->node(), ws_->browser().grid_options());
}

// ---- PL7b / PL7c: PLO Browser hand views, explorer, graph & filters ----------------------------------------

bool BrowserViews::is_omaha_active() const {
  if (!ws_) return false;
  if (ws_->browser().source()) return ws_->browser().is_omaha();
  return ws_->omaha();
}

std::string BrowserViews::plo_variant() const {
  if (!ws_) return "plo4";
  const std::string& v = ws_->browser().hand_space().variant;
  return (v == "plo4" || v == "plo5" || v == "plo6") ? v : std::string("plo4");
}

const gs::app::CustomGroups& BrowserViews::active_custom_groups() const {
  return is_omaha_active() ? host_.settings().data.explorer.plo_custom : host_.settings().data.explorer.custom;
}

std::string BrowserViews::plo_compiled_filter_text() const {
  if (!ws_) return "";
  const gs::app::PloFilterText compiled =
      gs::app::plo_filter_text(ws_->browser().view().filter, plo_variant(), active_custom_groups());
  return compiled.text;
}

gs::app::PloCompareQuery BrowserViews::plo_compare_query() const {
  gs::app::PloCompareQuery q;
  if (!plo_.chain().empty()) q.chain = plo_.chain();
  q.within = plo_.root_within();
  q.filter = plo_compiled_filter_text();
  q.custom_groups = gs::app::to_api_custom_groups(active_custom_groups());
  return q;
}

bool BrowserViews::plo_made_draw_enabled() const {
  const auto* s = snapshot();
  return is_omaha_active() && s && gs::app::plo_layout_available(gs::app::PloHandLayout::kMadeDraw, s->node());
}

bool BrowserViews::plo_key_cards_enabled() const {
  const auto* s = snapshot();
  return is_omaha_active() && s && gs::app::plo_layout_available(gs::app::PloHandLayout::kKeyCards, s->node());
}

void BrowserViews::apply_key_card_filter(int card, bool holding) {
  if (!ws_ || !is_omaha_active()) return;
  const std::string variant = plo_variant();
  host_.emit(std::string("key-card-filter:") + (holding ? "with:" : "without:") + gs::app::card_name(card));
  set_filter(gs::app::with_key_card(ws_->browser().view().filter, card, gs::app::hand_cards_for_variant(variant),
                                    holding, variant, active_custom_groups()),
             true);
}

void BrowserViews::sync_plo_action_filter() {
  if (!ws_ || !is_omaha_active()) return;
  plo_.set_action_filter(filter_);
  rederive_plo_grid2_key_cards();
  pump_plo_queries();
}

void BrowserViews::rederive_plo_grid2_key_cards() {
  if (!ws_ || plo_.layout() != gs::app::PloHandLayout::kKeyCards || !plo_grid2_key_cards_.has_page()) return;
  const auto* s = snapshot();
  const int seat2 = plo_grid2_key_cards_seat_;
  // A page of another node waits for its re-query (pump_plo_grid2): its action indices mean nothing here.
  if (!s || seat2 < 0 || s->node().header.path != plo_grid2_key_cards_path_) return;
  gs::app::GridOptions o = ws_->browser().grid_options();
  o.seat = seat2;
  o.mode = gs::app::double_grid_seat_mode(o.mode, seat2, s->node().header.actor);
  plo_grid2_key_cards_.rederive(s->node(), o, seat2, filter_);
  plo_grid2_ = plo_grid2_key_cards_.grid();
  plo_grid2_scale_ = plo_grid2_key_cards_.heat_scale();
}

void BrowserViews::set_plo_layout(gs::app::PloHandLayout layout) {
  if (!ws_ || !is_omaha_active()) return;
  if (!plo_.set_layout(layout)) return;
  interaction_.pinned = -1;
  bridge().set_pinned_cell(-1);
  plo_grid2_key_.clear();
  pump_plo_queries();
  pump_plo_grid2();
  apply_plo_ui();
  apply_grid();
}

void BrowserViews::sync_plo_state() {
  if (!ws_) return;
  const auto* s = snapshot();
  if (!s || !ws_->browser().supports_hand_tables()) {
    plo_lane_->fetch_add(1, std::memory_order_relaxed);
    plo_grid2_lane_->fetch_add(1, std::memory_order_relaxed);
    plo_grid2_ = {};
    plo_grid2_key_cards_.clear();
    plo_grid2_key_.clear();
    plo_.clear();
    plo_table_model_->apply_changes();
    return;
  }
  const auto caps = ws_->capabilities();
  const auto st = ws_->job().state();
  const bool solving = st == gs::api::JobState::kRunning || st == gs::api::JobState::kStopping;
  const std::string filter_text = plo_compiled_filter_text();
  const auto api_custom = gs::app::to_api_custom_groups(active_custom_groups());
  const std::string sol_id = ws_->solution_id().empty() ? std::string("live") : ws_->solution_id();
  const auto opts = ws_->browser().grid_options();
  const std::string skey = sol_id + "|" + s->node().header.path + "|" + std::to_string(opts.seat) + "|" + filter_text;
  if (skey != plo_sync_key_) {
    plo_sync_key_ = skey;
    plo_lane_->fetch_add(1, std::memory_order_relaxed);
  }
  plo_.sync_node(sol_id, s->node(), caps ? &*caps : nullptr, opts, filter_text, solving, api_custom);
  plo_table_model_->set_display_state(ws_->browser().grid_options(), filter_, plo_.pinned_key());
  plo_table_model_->apply_changes();
  pump_plo_grid2();
}

void BrowserViews::pump_plo_grid2() {
  if (!ws_ || !is_omaha_active() || !ws_->browser().source() || !ws_->browser().supports_hand_tables()) return;
  const auto& bm = ws_->browser();
  const auto* s = bm.snapshot();
  const bool dbl = bm.view().is_double_grid() && s && plo_.layout() != gs::app::PloHandLayout::kClasses;
  if (!dbl) {
    if (!plo_grid2_key_.empty()) {
      plo_grid2_lane_->fetch_add(1, std::memory_order_relaxed);
      plo_grid2_key_.clear();
      plo_grid2_ = {};
      plo_grid2_key_cards_.clear();
    }
    return;
  }
  const gs::api::NodeView& node = s->node();
  const std::vector<int> listed = gs::app::panel_seats(node);
  int seat2 = -1;
  for (const int si : listed) {
    if (si != plo_.seat()) {
      seat2 = si;
      break;
    }
  }
  if (seat2 < 0 && node.seats.size() >= 2) seat2 = (plo_.seat() == 0 ? 1 : 0);
  if (seat2 < 0) return;

  const std::string filt = plo_compiled_filter_text();
  const std::string key = ws_->solution_id() + "|" + node.header.path + "|" + std::to_string(node.iteration) + "|" +
                          std::to_string(node.values_iteration) + "|" + std::to_string(int(plo_.layout())) + "|" +
                          std::to_string(seat2) + "|" + filt + "|" + std::to_string(int(bm.view().mode));
  if (key == plo_grid2_key_) return;
  plo_grid2_key_ = key;

  const uint32_t fields = uint32_t(gs::api::HandTableField::kEv) | uint32_t(gs::api::HandTableField::kActionEv) |
                          uint32_t(gs::api::HandTableField::kEquity);
  gs::api::HandTableQuery q =
      plo_.layout() == gs::app::PloHandLayout::kTopTwo     ? gs::app::top2s_query(node.header.path, seat2, filt, fields, 0)
      : plo_.layout() == gs::app::PloHandLayout::kKeyCards ? gs::app::key_cards_query(node.header.path, seat2, filt,
                                                                                     fields | uint32_t(gs::api::HandTableField::kFreq), 0)
                                                           : gs::app::made_draw_query(node.header.path, seat2, filt, fields, 0);
  q.custom_groups = gs::app::to_api_custom_groups(active_custom_groups());

  const uint64_t ep = plo_grid2_lane_->fetch_add(1, std::memory_order_relaxed) + 1;
  const auto layout = plo_.layout();
  std::weak_ptr<bool> alive = alive_;
  ws_->browser().query_hands_async(
      q, plo_grid2_lane_, ep,
      [this, alive, ep, seat2, layout](gs::api::HandTablePage page) {
        if (alive.expired() || !ws_ || plo_grid2_lane_->load(std::memory_order_relaxed) != ep) return;
        const auto* snap = snapshot();
        if (!snap || !page.status.ok()) return;
        gs::app::GridOptions o = ws_->browser().grid_options();
        o.seat = seat2;
        o.mode = gs::app::double_grid_seat_mode(o.mode, seat2, snap->node().header.actor);
        std::vector<double> vals;
        vals.reserve(page.rows.size());
        const auto [ca, cb] = gs::app::resolve_compare_actions(snap->node(), o);
        for (const auto& r : page.rows) {
          if (r.reach <= 0.0) continue;
          if (o.mode == gs::app::ViewMode::kEv)
            vals.push_back(r.ev);
          else if (o.mode == gs::app::ViewMode::kEquity)
            vals.push_back(r.equity);
          else if (o.mode == gs::app::ViewMode::kEqr)
            vals.push_back(r.eqr);
          else if (o.mode == gs::app::ViewMode::kCompareEv && ca >= 0 && cb >= 0 &&
                   size_t(ca) < r.action_ev.size() && size_t(cb) < r.action_ev.size())
            vals.push_back(r.action_ev[size_t(ca)] - r.action_ev[size_t(cb)]);
        }
        const double range_ev =
            (seat2 >= 0 && size_t(seat2) < snap->node().seat_ev.size()) ? snap->node().seat_ev[size_t(seat2)] : 0.0;
        plo_grid2_scale_ = gs::app::value_heat_scale(o.mode, vals, range_ev, double(snap->node().header.pot),
                                                     o.palette.heat);
        if (layout == gs::app::PloHandLayout::kTopTwo) {
          plo_grid2_ = gs::app::build_top2s_grid(snap->node(), page, o, seat2);
        } else if (layout == gs::app::PloHandLayout::kKeyCards) {
          plo_grid2_key_cards_.set_page(snap->node(), page, o, seat2, filter_);
          plo_grid2_key_cards_path_ = snap->node().header.path;
          plo_grid2_key_cards_seat_ = seat2;
          plo_grid2_ = plo_grid2_key_cards_.grid();
          plo_grid2_scale_ = plo_grid2_key_cards_.heat_scale();
        } else {
          plo_grid2_ = gs::app::build_made_draw_grid(snap->node(), page, o, seat2);
        }
        apply_grid();
      });
}

void BrowserViews::pump_plo_queries() {
  notify_focus_offer();  // PL7e: every PLO pin change ends here
  if (!ws_ || !ws_->browser().source() || !ws_->browser().supports_hand_tables()) return;
  auto& bm = ws_->browser();
  const uint64_t ep = plo_lane_->load(std::memory_order_relaxed);
  std::weak_ptr<bool> alive = alive_;

  for (const auto& req : plo_.take_table_requests()) {
    bm.query_hands_async(req.query, plo_lane_, ep, [this, alive, ep, id = req.id](gs::api::HandTablePage page) {
      if (alive.expired() || !ws_ || plo_lane_->load(std::memory_order_relaxed) != ep) return;
      plo_.deliver_table(id, page);
      pump_plo_queries();
      apply_plo_ui();
    });
  }
  if (auto gq = plo_.take_grid_request()) {
    bm.query_hands_async(gq->query, plo_lane_, ep, [this, alive, ep, id = gq->id](gs::api::HandTablePage page) {
      if (alive.expired() || !ws_ || plo_lane_->load(std::memory_order_relaxed) != ep) return;
      plo_.deliver_grid(id, page);
      apply_plo_ui();
      apply_grid();
    });
  }
  if (auto hq = plo_.take_hands_request()) {
    bm.query_hands_async(hq->query, plo_lane_, ep, [this, alive, ep, id = hq->id](gs::api::HandTablePage page) {
      if (alive.expired() || !ws_ || plo_lane_->load(std::memory_order_relaxed) != ep) return;
      plo_.deliver_hands(id, page);
      apply_plo_detail();
      pump_plo_queries();
    });
  }
}

void BrowserViews::apply_plo_ui() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = snapshot();

  b.set_is_omaha(is_omaha_active());
  b.set_plo_hand_layout(int(plo_.layout()));
  b.set_plo_made_draw_enabled(plo_made_draw_enabled());
  b.set_plo_key_cards_enabled(plo_key_cards_enabled());
  b.set_plo_sort_key(str(plo_.sort_key()));
  b.set_plo_sort_descending(plo_.sort_descending());
  b.set_plo_totals_text(str(plo_.totals_text()));
  b.set_plo_table_status(str(plo_.table().status()));

  const bool show_ev = (plo_.table_available_fields() & uint32_t(gs::api::HandTableField::kEv)) != 0 ||
                       bm.view().mode == gs::app::ViewMode::kEv || bm.view().mode == gs::app::ViewMode::kStrategyEv;
  const bool show_eq = (plo_.table_available_fields() & uint32_t(gs::api::HandTableField::kEquity)) != 0 ||
                       bm.view().mode == gs::app::ViewMode::kEquity || bm.view().mode == gs::app::ViewMode::kEqr;
  b.set_plo_show_ev(show_ev);
  b.set_plo_show_eq(show_eq);
  b.set_plo_show_bucket(plo_.show_bucket());

  std::vector<slint::SharedString> preset_labels;
  preset_labels.reserve(plo_.presets().size());
  for (const auto& p : plo_.presets()) preset_labels.push_back(str(p.label));
  pk::sync(*plo_chain_presets_, preset_labels);
  if (plo_.active_preset() >= 0 && b.get_plo_chain_preset_index() != plo_.active_preset())
    b.set_plo_chain_preset_index(plo_.active_preset());

  std::vector<PloCrumbData> crumbs;
  crumbs.reserve(plo_.breadcrumb().size());
  for (const auto& c : plo_.breadcrumb()) crumbs.push_back(PloCrumbData{str(c.within), str(c.label)});
  pk::sync(*plo_breadcrumbs_, crumbs);

  std::vector<PloActionColData> acols;
  if (s && !gs::app::shows_heat_map(bm.view().mode)) {
    for (const auto& ac : gs::app::plo_action_columns(s->node(), bm.grid_options())) {
      PloActionColData d{};
      d.label = str(ac.label);
      d.short_label = str(ac.short_label);
      d.color = pk::color(ac.color);
      d.ink = pk::color(ac.ink);
      d.action = ac.action;
      acols.push_back(d);
    }
  }
  pk::sync(*plo_action_cols_, acols);

  plo_table_model_->set_display_state(bm.grid_options(), filter_, plo_.pinned_key());
  plo_table_model_->apply_changes();

  if (plo_.layout() == gs::app::PloHandLayout::kClasses && s) {
    const bool show_heat = gs::app::shows_heat_map(bm.view().mode);
    b.set_show_heat(show_heat);
    if (show_heat) {
      heat_.apply(gs::app::heat_legend(plo_.table_heat_scale(), bm.view().mode, bm.number_format(),
                                       double(s->node().header.pot)));
      b.set_heat_low(str(heat_.low));
      b.set_heat_mid(str(heat_.mid));
      b.set_heat_high(str(heat_.high));
      b.set_heat_description(str(heat_.description));
    }
  }
}

void BrowserViews::apply_plo_detail() {
  if (!ws_) return;
  const ViewsBridge& b = bridge();
  const auto* s = snapshot();
  const bool four = host_.settings().appearance.four_colour_deck;
  const gs::app::ComboTiles& tiles = plo_.hover_tiles();
  std::vector<ComboTileData> tv;
  tv.reserve(tiles.tiles.size());
  for (const auto& t : tiles.tiles) {
    ComboTileData d{};
    std::vector<TileCardData> cards;
    for (const int c : t.cards)
      cards.push_back({str(gs::app::card_face(c)), pk::color(gs::app::suit_color(gs::app::card_suit(c), four))});
    d.cards = std::make_shared<slint::VectorModel<TileCardData>>(cards);
    d.state = t.state;
    d.status = str(t.status);
    std::vector<GridBandData> bands;
    for (const auto& x : t.bands) bands.push_back(band_data(x));
    d.bands = std::make_shared<slint::VectorModel<GridBandData>>(bands);
    d.heat = t.heat;
    d.fill = pk::color(t.fill);
    d.ink = pk::color(t.fill.legible_text());
    std::vector<TileLineData> lines;
    for (const auto& l : t.lines) {
      TileLineData x{};
      x.label = str(l.label);
      x.value = str(l.value);
      x.swatch = l.swatch;
      x.color = pk::color(l.color);
      x.short_label = str(l.short_label);
      x.value_template = str(l.value_template);
      lines.push_back(x);
    }
    d.lines = std::make_shared<slint::VectorModel<TileLineData>>(lines);
    d.description = str(t.description);
    tv.push_back(d);
  }
  tiles_->set_vector(tv);
  b.set_tiles_title(str(tiles.title));
  b.set_tiles_columns(tiles.grid.columns);
  b.set_tiles_rows(tiles.grid.rows);
  b.set_tiles_empty_text(str(tiles.empty_text.empty() ? "Hover a group or hand" : tiles.empty_text));

  const gs::app::PloHandsPage& hp = plo_.hands_page();
  combo_table_ = hp.table;
  combo_.apply(combo_table_, combo_sort_, combo_descending_);
  // Map PloBrowserState's active hands_sort_key() back to the ComboDetail sort column indicator.
  int plo_sort_col = -1;
  const std::string& sk = plo_.hands_sort_key();
  if (sk == "label") {
    plo_sort_col = 0;
  } else {
    for (size_t i = 0; i < combo_table_.columns.size(); ++i) {
      const std::string& col = combo_table_.columns[i];
      if ((sk == "ev" && col == "EV") || (sk == "equity" && col == "Eq") || (sk == "eqr" && col == "EQR") ||
          (sk == "reach" && col == "Weight")) {
        plo_sort_col = int(i + 1);
        break;
      }
      if (sk.starts_with("freq:") && i < combo_table_.order.size() &&
          sk == "freq:" + std::to_string(combo_table_.order[i])) {
        plo_sort_col = int(i + 1);
        break;
      }
      if (sk.starts_with("action_ev:") && col.starts_with("EV·")) {
        for (size_t k = 0; k < combo_table_.order.size() && k < combo_table_.columns.size(); ++k) {
          if ("EV·" + combo_table_.columns[k] == col &&
              sk == "action_ev:" + std::to_string(combo_table_.order[k])) {
            plo_sort_col = int(i + 1);
            break;
          }
        }
        if (plo_sort_col >= 0) break;
      }
    }
  }
  combo_.sort_column = plo_sort_col;
  combo_.descending = plo_.hands_sort_descending();
  b.set_combo_title(str(hp.title));
  b.set_combo_caption(str(hp.caption));
  b.set_combo_empty_text(str(hp.table.empty_text.empty() ? "Hover or click a group in the hand view" : hp.table.empty_text));
  b.set_combo_class_row(combo_.class_row);
  b.set_combo_sort_column(combo_.sort_column);
  b.set_combo_sort_descending(combo_.descending);
  b.set_plo_hands_total(int(hp.total_hands));
  b.set_plo_hands_offset(int(hp.offset));
  b.set_plo_hands_limit(int(hp.limit));
  b.set_plo_hands_bucket_note(str(hp.bucket_note));

  // Populate top-right "Frequencies vs one hand" box from the hovered/pinned PLO hand or group (plo_ui.md §4.1).
  std::vector<FreqBoxRowData> box_rows;
  std::vector<GridBandData> box_mix;
  if (s && s->node().header.actor >= 0 && !s->node().header.actions.empty() && !tiles.tiles.empty()) {
    const auto& first = tiles.tiles.front();
    for (const auto& mb : first.bands) box_mix.push_back(band_data(mb));
    for (const auto& l : first.lines) {
      if (!l.swatch) continue;
      FreqBoxRowData d{};
      d.label = str(l.label);
      d.short_label = str(l.short_label);
      d.freq_text = str(l.value);
      d.color = pk::color(l.color);
      box_rows.push_back(d);
    }
    const std::string sub = plo_.detail_is_leaf()
                                ? plo_.detail_label()
                                : (plo_.detail_label() +
                                   (hp.total_hands > 1 ? " (" + gs::app::NumberFormat::thousands(int64_t(hp.total_hands)) + " hands)"
                                                       : std::string()));
    b.set_combo_box_subtitle(str(sub));
    b.set_combo_box_note(str(box_rows.empty() ? "No action frequencies for this hand" : ""));
    b.set_combo_box_has_data(!box_rows.empty());
  } else {
    b.set_combo_box_subtitle(str(""));
    b.set_combo_box_note(str("Hover a group or hand"));
    b.set_combo_box_has_data(false);
  }
  pk::sync(*combo_box_rows_, box_rows);
  pk::sync(*combo_box_mix_, box_mix);
}

void BrowserViews::apply_plo_explorer() {
  if (!ws_) return;
  const auto* s = snapshot();
  if (!s || !ws_->browser().source()) {
    push_plo_explorer();
    return;
  }
  const gs::api::NodeView& node = s->node();
  const std::string filter_text = plo_compiled_filter_text();
  const auto& st = host_.settings().data.explorer;
  std::string key = ws_->solution_id() + "|" + node.header.path + "|" + std::to_string(node.iteration) + "|" +
                    std::to_string(node.values_iteration) + "|" + filter_text + "|" +
                    (st.show_eq ? "1" : "0") + gs::app::edges_text(st.eq_edges) + "|" +
                    (st.show_ev ? "1" : "0") + gs::app::edges_text(st.ev_edges) + "|" +
                    gs::app::custom_groups_text(st.plo_custom);
  if (key == plo_explorer_key_) {
    push_plo_explorer();
    return;
  }
  plo_explorer_key_ = std::move(key);
  const uint64_t ep = plo_explorer_lane_->fetch_add(1, std::memory_order_relaxed) + 1;
  const size_t nseats = node.seats.size();
  plo_explorer_data_ = {};
  plo_explorer_data_.made.resize(nseats);
  plo_explorer_data_.draw.resize(nseats);
  plo_explorer_data_.flag.resize(nseats);
  plo_explorer_data_.pair.resize(nseats);
  plo_explorer_data_.suits.resize(nseats);
  plo_explorer_data_.eq.resize(nseats);
  plo_explorer_data_.ev.resize(nseats);
  plo_explorer_data_.custom.resize(nseats);
  if (!filter_text.empty()) {
    plo_explorer_data_.base_made.resize(nseats);
    plo_explorer_data_.base_draw.resize(nseats);
    plo_explorer_data_.base_flag.resize(nseats);
    plo_explorer_data_.base_pair.resize(nseats);
    plo_explorer_data_.base_suits.resize(nseats);
    plo_explorer_data_.base_eq.resize(nseats);
    plo_explorer_data_.base_ev.resize(nseats);
  }
  plo_explorer_data_.seat_total_reach.assign(nseats, 0.0);

  auto& bm = ws_->browser();
  std::weak_ptr<bool> alive = alive_;
  const bool has_filter = !filter_text.empty();
  for (const auto& q : gs::app::plo_explorer_queries(node, filter_text, st, 0)) {
    bm.query_hands_async(q.query, plo_explorer_lane_, ep,
                         [this, alive, ep, grp = q.group, seat = q.seat, base = q.base,
                          has_filter](gs::api::HandTablePage page) {
      if (alive.expired() || !ws_ || plo_explorer_lane_->load(std::memory_order_relaxed) != ep || !page.status.ok())
        return;
      const size_t si = size_t(seat);
      using G = gs::app::PloExplorerQuerySpec::Group;
      if (base) {
        if (grp == G::kMade && si < plo_explorer_data_.base_made.size()) {
          plo_explorer_data_.base_made[si] = std::move(page);
          plo_explorer_data_.seat_total_reach[si] = plo_explorer_data_.base_made[si].totals.reach;
        } else if (grp == G::kDraw && si < plo_explorer_data_.base_draw.size()) {
          plo_explorer_data_.base_draw[si] = std::move(page);
        } else if (grp == G::kFlag && si < plo_explorer_data_.base_flag.size()) {
          plo_explorer_data_.base_flag[si] = std::move(page);
        } else if (grp == G::kPair && si < plo_explorer_data_.base_pair.size()) {
          plo_explorer_data_.base_pair[si] = std::move(page);
          plo_explorer_data_.seat_total_reach[si] = plo_explorer_data_.base_pair[si].totals.reach;
        } else if (grp == G::kSuits && si < plo_explorer_data_.base_suits.size()) {
          plo_explorer_data_.base_suits[si] = std::move(page);
        } else if (grp == G::kEq && si < plo_explorer_data_.base_eq.size()) {
          plo_explorer_data_.base_eq[si] = std::move(page);
        } else if (grp == G::kEv && si < plo_explorer_data_.base_ev.size()) {
          plo_explorer_data_.base_ev[si] = std::move(page);
        }
      } else {
        if (grp == G::kMade && si < plo_explorer_data_.made.size()) {
          plo_explorer_data_.made[si] = std::move(page);
          if (!has_filter) plo_explorer_data_.seat_total_reach[si] = plo_explorer_data_.made[si].totals.reach;
        } else if (grp == G::kDraw && si < plo_explorer_data_.draw.size()) {
          plo_explorer_data_.draw[si] = std::move(page);
        } else if (grp == G::kFlag && si < plo_explorer_data_.flag.size()) {
          plo_explorer_data_.flag[si] = std::move(page);
        } else if (grp == G::kPair && si < plo_explorer_data_.pair.size()) {
          plo_explorer_data_.pair[si] = std::move(page);
          if (!has_filter) plo_explorer_data_.seat_total_reach[si] = plo_explorer_data_.pair[si].totals.reach;
        } else if (grp == G::kSuits && si < plo_explorer_data_.suits.size()) {
          plo_explorer_data_.suits[si] = std::move(page);
        } else if (grp == G::kEq && si < plo_explorer_data_.eq.size()) {
          plo_explorer_data_.eq[si] = std::move(page);
        } else if (grp == G::kEv && si < plo_explorer_data_.ev.size()) {
          plo_explorer_data_.ev[si] = std::move(page);
        } else if (grp == G::kCustom && si < plo_explorer_data_.custom.size()) {
          plo_explorer_data_.custom[si] = std::move(page);
        }
      }
      push_plo_explorer();
    });
  }
}

void BrowserViews::push_plo_explorer() {
  if (!ws_) return;
  const auto& bm = ws_->browser();
  const auto* s = bm.snapshot();
  gs::app::PloExplorerInput in;
  in.state = &bm.view().filter;
  in.filtered = !plo_compiled_filter_text().empty();
  in.using_last_valid = live_filter_.using_last_valid();
  in.action_filter = filter_;
  in.settings = host_.settings().data.explorer;
  in.palette = bm.appearance().palette;
  in.band_order = bm.appearance().band_order;
  in.size_grouping = bm.view().size_grouping;
  in.bucket_edges = bm.appearance().bucket_edges;
  push_explorer_model(gs::app::plo_range_explorer(s ? &s->node() : nullptr, plo_explorer_data_, in));
}

void BrowserViews::apply_plo_graph() {
  if (!ws_) return;
  const auto* s = snapshot();
  if (!s || !ws_->browser().source()) {
    push_plo_graph();
    return;
  }
  const gs::api::NodeView& node = s->node();
  const std::string filter_text = plo_compiled_filter_text();
  const std::string base_key = ws_->solution_id() + "|" + node.header.path + "|" + std::to_string(node.iteration) +
                               "|" + std::to_string(node.values_iteration) + "|" + filter_text;
  auto& bm = ws_->browser();
  std::weak_ptr<bool> alive = alive_;
  const size_t nseats = node.seats.size();
  const std::vector<int> active_seats = gs::app::panel_seats(node);

  if (base_key != plo_graph_key_) {
    plo_graph_key_ = base_key;
    const uint64_t ep = plo_graph_lane_->fetch_add(1, std::memory_order_relaxed) + 1;
    plo_graph_data_.eqq.assign(nseats, {});
    plo_graph_data_.eqq_filtered.assign(filter_text.empty() ? 0 : nseats, {});
    for (const int si : active_seats) {
      if (si < 0 || size_t(si) >= nseats) continue;
      bm.query_hands_async(gs::app::plo_graph_query(node.header.path, si, "", 0), plo_graph_lane_, ep,
                           [this, alive, ep, si](gs::api::HandTablePage page) {
                             if (alive.expired() || !ws_ ||
                                 plo_graph_lane_->load(std::memory_order_relaxed) != ep || !page.status.ok())
                               return;
                             if (size_t(si) < plo_graph_data_.eqq.size()) plo_graph_data_.eqq[size_t(si)] = std::move(page);
                             push_plo_graph();
                           });
      if (!filter_text.empty()) {
        bm.query_hands_async(gs::app::plo_graph_query(node.header.path, si, filter_text, 0), plo_graph_lane_, ep,
                             [this, alive, ep, si](gs::api::HandTablePage page) {
                               if (alive.expired() || !ws_ ||
                                   plo_graph_lane_->load(std::memory_order_relaxed) != ep || !page.status.ok())
                                 return;
                               if (size_t(si) < plo_graph_data_.eqq_filtered.size())
                                 plo_graph_data_.eqq_filtered[size_t(si)] = std::move(page);
                               push_plo_graph();
                             });
      }
    }
  }

  const std::string hover_expr =
      hovered_row_.empty() ? std::string()
                           : gs::app::plo_explorer_row_filter(hovered_row_, active_custom_groups(), plo_variant());
  const std::string hover_key = base_key + "|" + hover_expr;
  if (hover_key != plo_graph_hover_key_) {
    plo_graph_hover_key_ = hover_key;
    const uint64_t hep = plo_graph_hover_lane_->fetch_add(1, std::memory_order_relaxed) + 1;
    if (hover_expr.empty()) {
      plo_graph_data_.eqq_hover.clear();
      push_plo_graph();
    } else {
      plo_graph_data_.eqq_hover.assign(nseats, {});
      const std::string full = gs::app::combine_plo_filters(filter_text, hover_expr, plo_variant());
      for (const int si : active_seats) {
        if (si < 0 || size_t(si) >= nseats) continue;
        bm.query_hands_async(gs::app::plo_graph_query(node.header.path, si, full, 0), plo_graph_hover_lane_, hep,
                             [this, alive, hep, si](gs::api::HandTablePage page) {
                               if (alive.expired() || !ws_ ||
                                   plo_graph_hover_lane_->load(std::memory_order_relaxed) != hep || !page.status.ok())
                                 return;
                               if (size_t(si) < plo_graph_data_.eqq_hover.size())
                                 plo_graph_data_.eqq_hover[size_t(si)] = std::move(page);
                               push_plo_graph();
                             });
      }
    }
  } else {
    push_plo_graph();
  }
}

void BrowserViews::push_plo_graph() {
  if (!ws_) return;
  const auto& bm = ws_->browser();
  const auto* s = bm.snapshot();
  gs::app::GraphInput in;
  in.settings = host_.settings().data.graph;
  in.format = bm.number_format();
  in.plot_width = graph_w_;
  in.plot_height = graph_h_;
  if (const auto* c = gs::app::find_command("nav.refresh"); c && !c->shortcut.empty())
    in.refresh_shortcut = gs::app::shortcut_text(c->shortcut, gs::app::current_platform());
  push_graph_model(gs::app::plo_range_graph(s ? &s->node() : nullptr, plo_graph_data_, in), false);
}

}  // namespace isolver
