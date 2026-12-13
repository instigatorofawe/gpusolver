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
      combo_box_mix_(vec<GridBandData>()) {}

BrowserViews::~BrowserViews() {
  alive_.reset();
  const ViewsBridge& b = bridge();
  b.on_command([](slint::SharedString) {});
  b.on_cell_hovered([](int) {});
  b.on_context_cell([](int) {});
  b.on_cell_clicked([](int) {});
  b.on_cell_toggled([](int) {});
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
  b.on_customize_accepted([](slint::SharedString) {});
  b.on_customize_edited([](slint::SharedString) {});
  b.on_customize_cancelled([] {});
  b.on_grid2_cell_hovered([](int) {});
  b.on_grid2_cell_clicked([](int) {});
  b.on_grid2_cell_toggled([](int) {});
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
  const bool dbl = ws_->browser().view().is_double_grid();
  const int target = dbl ? grid_index : 0;
  const bool switched = (cell >= 0 && target != active_grid_ && interaction_.pinned < 0 && !interaction_.frozen);
  if (switched) switch_active_grid(target, false);
  if (interaction_.hover(cell) || switched) apply_combo();
}

void BrowserViews::on_grid_context(int grid_index, int cell) {
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  const int target = dbl ? grid_index : 0;
  if (cell == context_cell_ && target == context_grid_) return;
  context_grid_ = target;
  context_cell_ = cell;
  apply_menus();
}

void BrowserViews::on_grid_clicked(int grid_index, int cell, bool toggle) {
  host_.emit(std::string(toggle ? "cell-toggled:" : "cell-clicked:") + std::to_string(cell));
  const bool dbl = ws_ && ws_->browser().view().is_double_grid();
  const int target = dbl ? grid_index : 0;
  switch_active_grid(target, true);
  interaction_.click(cell, toggle);
  apply_grid();
  apply_combo();
}

void BrowserViews::on_grid_activated(int grid_index, int cell) {
  host_.emit("cell-activated:" + std::to_string(cell));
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
  b.set_grid_outlined(outlined_);
  b.set_grid_locked(locked_);
  b.set_grid2_cells(grid2_.cells);
  b.set_grid2_bands(grid2_.bands);
  b.set_grid2_descriptions(grid2_.descriptions);
  b.set_grid2_selected(grid2_.selected);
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
  b.on_customize_edited([this](slint::SharedString t) {
    const gs::app::CustomParse p = gs::app::parse_custom_groups(std::string(t));
    std::string e;
    for (const auto& x : p.errors) e += (e.empty() ? "" : "\n") + x;
    bridge().set_customize_errors(str(e));
  });
  b.on_customize_accepted([this](slint::SharedString t) {
    const gs::app::CustomParse p = gs::app::parse_custom_groups(std::string(t));
    if (!p.errors.empty()) return;
    host_.emit("customize-ok:" + std::to_string(p.groups.size()));
    bridge().set_customize_open(false);
    update_settings([&](gs::app::Settings& s) { s.data.explorer.custom = p.groups; });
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
  b.on_cell_activated([this](int c) { on_grid_activated(0, c); });
  b.on_focus_moved([this](int c) { on_grid_focus_moved(0, c); });
  b.on_grid2_cell_hovered([this](int c) { on_grid_hovered(1, c); });
  b.on_grid2_context_cell([this](int c) { on_grid_context(1, c); });
  b.on_grid2_cell_clicked([this](int c) { on_grid_clicked(1, c, false); });
  b.on_grid2_cell_toggled([this](int c) { on_grid_clicked(1, c, true); });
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
    apply_grid();
  });
  // Combos tab.
  b.on_combo_sort_requested([this](int col) {
    host_.emit("combo-sort:" + std::to_string(col));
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
  const bool show_cmp = bm.view().mode == gs::app::ViewMode::kCompareEv && s &&
                        s->node().header.actions.size() >= 2 && (dbl ? s->node().header.actor >= 0 : s->grid.actor_shown);
  b.set_show_compare(show_cmp);
  if (show_cmp) {
    const auto& acts = s->node().header.actions;
    compare_order_ = gs::app::band_permutation(acts, bm.appearance().band_order);
    std::vector<slint::SharedString> labels;
    labels.reserve(compare_order_.size());
    int ia = 0, ib = std::min<int>(1, int(compare_order_.size()) - 1);
    int ca = s->grid.compare_a, cb = s->grid.compare_b;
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
      gs::app::current_platform(), s ? s->nav->line : gs::api::NodeHeaderVec{});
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
  }
  const GridModel& g0 = dbl ? s->seat_grids[0] : (s ? s->grid : kEmpty);
  const GridModel& g1 = dbl ? s->seat_grids[1] : kEmpty;
  const gs::app::FilterView fv0 = gs::app::filter_view(g0, !dbl || g0.actor_shown ? filter_ : gs::app::ActionFilter{});
  grid_.apply(g0, fv0);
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
    feed.apply(gs::app::heat_legend(gs::app::value_scale(s->node(), o), o.mode, o.format,
                                    double(s->node().header.pot)));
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
  const int c = context_cell_;
  if (!s || c < 0 || c >= gs::app::kNumClasses) return;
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

void BrowserViews::escape() {
  // gui.md §2.12 Esc: unpin / focus cell / selection first, then the action filter, then (U7) the hand filter.
  if (interaction_.clear()) {
  } else if (!filter_.empty()) {
    filter_.clear();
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
  if (show_text) filter_error_.clear();
  const bool same = v.filter == f;
  v.filter = f;
  if (show_text) {
    const ViewsBridge& b = bridge();
    b.set_filter_text(str(gs::app::filter_expression(f)));
    b.set_filter_error(str(filter_error_));
    b.set_filter_epoch(++filter_epoch_);
  }
  if (!same) ws_->browser().set_view(v);  // notifies: the document re-applies the snapshot
  apply_panels();
}

void BrowserViews::filter_edited(const std::string& text) {
  if (!ws_) return;
  host_.emit("filter-edited:" + text);
  const gs::app::FilterSet cur = ws_->browser().view().filter;
  std::string t = text;
  while (!t.empty() && (t.back() == ' ' || t.back() == '\n')) t.pop_back();
  const gs::app::FilterParse p = gs::app::parse_filter(t, ws_->browser().custom_groups());
  if (!p.ok()) {
    // The last good filter stays; the field shows the error (red border, tooltip, the line under it).
    filter_error_ = "Column " + std::to_string(p.error_pos + 1) + ": " + p.error;
    bridge().set_filter_error(str(filter_error_));
    return;
  }
  filter_error_.clear();
  bridge().set_filter_error(str(""));
  // An empty field is no hand clause, whether the filter came from typing or from row clicks (with_typed
  // drops the picks; the suit rows stay). Text equal to the active expression changes nothing.
  const gs::app::FilterSet f = t.empty()                                   ? gs::app::with_typed(cur, "")
                               : t != gs::app::filter_expression(cur) ? gs::app::with_typed(cur, t)
                                                                        : cur;
  bridge().set_filter_text(str(text));
  set_filter(f, false);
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
  if (!s || s->node().header.actor < 0) {
    summary_.apply(g, fv, filter_);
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

  // Suit rows, the Clear button, and a filter the current custom groups no longer compile (a renamed group
  // still picked or typed): the field says so (the field's own text only on a change from elsewhere: set_filter).
  {
    const gs::app::FilterSet& f = bm.view().filter;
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
  apply_explorer();
  apply_graph();
}

// The Range Explorer (only while its tab shows). Rows are written only when the model changed, and in place
// when the row count is the same (the Repeater keeps the rows' TouchAreas: a hover survives an update).
void BrowserViews::apply_explorer() {
  if (!ws_ || !explorer_panels_visible()) return;
  const auto& p = ws_->panels();
  if (!p.dock || dock_tab_ != gs::app::kDockRangeExplorerTab) return;
  const ViewsBridge& b = bridge();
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
  gs::app::RangeExplorer next = gs::app::range_explorer(s ? &s->node() : nullptr, in);
  if (explorer_pushed_ && next == explorer_) return;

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
  const std::string readout = s ? gs::app::value_readout(node, mode, seat, bm.number_format()) : std::string();
  if (std::string_view(b.get_graph_readout()) != readout) b.set_graph_readout(str(readout));
}

// The graph: recomputed when what it draws changed (node, filter, selection, boxes, units, size); a new hovered
// row only re-marks its combos (set_graph_hover). Only changed rows reach Slint.
void BrowserViews::apply_graph() {
  if (!ws_ || !explorer_panels_visible() || !ws_->panels().node) return;
  const ViewsBridge& b = bridge();
  const gs::app::BrowserModel& bm = ws_->browser();
  const auto* s = bm.snapshot();
  const gs::api::NodeView* node = s ? &s->node() : nullptr;
  apply_graph_readout();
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
  if (same) {
    gs::app::set_graph_hover(graph_, hover.empty() ? nullptr : &hover);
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
    graph_ = gs::app::range_graph(node, in);
    graph_key_ = std::move(key);
  }
  graph_hover_ = hovered_row_;
  const int tones = 6;  // ChartColors.series
  std::vector<GraphSeriesData> series;
  for (const auto& x : graph_.series) series.push_back({str(x.line), str(x.marks), str(x.hover), x.tone % tones, x.thin});
  pk::sync(*graph_series_, series);
  if (same) return;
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
    b.set_customize_text(str(gs::app::custom_groups_text(host_.settings().data.explorer.custom)));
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
  return gs::app::node_csv(s->node(), ws_->browser().hand_filter().get(), ws_->browser().number_format());
}

std::string BrowserViews::node_table_tsv() const {
  const auto* s = snapshot();
  if (!ws_ || !s) return "";
  return gs::app::node_table_tsv(s->node(), ws_->browser().grid_options());
}

}  // namespace isolver
