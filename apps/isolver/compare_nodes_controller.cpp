#include "compare_nodes_controller.hpp"

#include <algorithm>
#include <cmath>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/palette.hpp"

namespace isolver {

using gs::app::CompareMode;
using pk::str;

namespace {

template <class T>
std::shared_ptr<slint::VectorModel<T>> vec() {
  return std::make_shared<slint::VectorModel<T>>();
}

void push_theme_to(CompareNodesWindow& w, const gs::app::Settings& s) {
  using gs::app::PaletteKey;
  w.global<ThemeState>().set_id(
      s.appearance.ui_theme() == gs::app::UiTheme::kDark ? ThemeId::Dark : ThemeId::Light);
  const gs::app::ActionPalette pal = s.action_palette();
  auto sw = [&](PaletteKey k) {
    const auto x = pal.swatch(k);
    return ActionColor{pk::color(x.fill), pk::color(x.ink)};
  };
  auto& dc = w.global<DataColors>();
  dc.set_fold(sw(PaletteKey::kFold));
  dc.set_check(sw(PaletteKey::kCheck));
  dc.set_call(sw(PaletteKey::kCall));
  dc.set_bet_le25(sw(PaletteKey::kBetLE25));
  dc.set_bet_le50(sw(PaletteKey::kBetLE50));
  dc.set_bet_le80(sw(PaletteKey::kBetLE80));
  dc.set_bet_le125(sw(PaletteKey::kBetLE125));
  dc.set_bet_over(sw(PaletteKey::kBetOver));
  dc.set_allin(sw(PaletteKey::kAllIn));
  auto suits = vec<slint::Color>();
  for (const auto& c : gs::app::deck_suit_colors(s.appearance.four_colour_deck))
    suits->push_back(pk::color(c));
  dc.set_suits(suits);
}

}  // namespace

CompareNodesController::CompareNodesController(App& app, gs::app::Workspace& ws, Host host)
    : app_(app),
      ws_(&ws),
      host_(std::move(host)),
      seat_labels_(vec<slint::SharedString>()),
      seat_deltas_(vec<CompareSeatData>()),
      action_deltas_(vec<CompareActionData>()),
      combo_rows_(vec<CompareComboData>()) {}

CompareNodesController::~CompareNodesController() { detach(); }

void CompareNodesController::detach() {
  alive_.reset();
  ++op_gen_;
  busy_ = false;
  ws_ = nullptr;
  shown_ = false;
  if (window_) {
    auto& w = *(*window_);
    w.on_mode_changed([](int) {});
    w.on_seat_changed([](int) {});
    w.on_cell_hovered([](int) {});
    w.on_cell_clicked([](int) {});
    w.on_refresh_requested([] {});
    w.on_close_requested([] {});
    w.window().on_close_requested([] { return slint::CloseRequestResponse::HideWindow; });
    w.hide();
    slint::invoke_from_event_loop([keep = std::move(*window_)] {});
    window_.reset();
  }
}

void CompareNodesController::ensure_window() {
  if (window_) return;
  window_.emplace(CompareNodesWindow::create());
  bind_window();
  push_theme();
}

void CompareNodesController::bind_window() {
  auto& w = *(*window_);
  w.set_seat_labels(seat_labels_);
  w.set_seat_deltas(seat_deltas_);
  w.set_action_deltas(action_deltas_);
  w.set_before_cells(before_grid_.cells);
  w.set_before_bands(before_grid_.bands);
  w.set_before_descriptions(before_grid_.descriptions);
  w.set_after_cells(after_grid_.cells);
  w.set_after_bands(after_grid_.bands);
  w.set_after_descriptions(after_grid_.descriptions);
  w.set_diff_cells(diff_grid_.cells);
  w.set_diff_bands(diff_grid_.bands);
  w.set_diff_descriptions(diff_grid_.descriptions);
  w.set_heat_stops(heat_.stops);
  w.set_combo_rows(combo_rows_);

  w.on_mode_changed([this](int m) {
    if (!ws_ || !model_.valid()) return;
    model_.set_mode(CompareMode(std::clamp(m, 0, 3)));
    if (host_.emit) host_.emit("compare-mode:" + std::to_string(m));
    push_grids();
  });
  w.on_seat_changed([this](int idx) {
    if (!ws_ || !model_.valid()) return;
    const auto& seats = model_.before().seats;
    if (idx < 0 || size_t(idx) >= seats.size()) return;
    model_.set_seat(seats[size_t(idx)].index);
    if (host_.emit) host_.emit("compare-seat:" + std::to_string(idx));
    if (window_) {
      (*window_)->set_window_title(str("Compare Nodes — " + model_.heading()));
      (*window_)->set_heading(str(model_.heading()));
    }
    push_grids();
    push_combos();
  });
  w.on_cell_hovered([this](int cls) {
    if (!ws_ || !model_.valid() || cls == hovered_class_) return;
    hovered_class_ = cls;
    push_combos();
  });
  w.on_cell_clicked([this](int cls) {
    if (!ws_ || !model_.valid()) return;
    pinned_class_ = (pinned_class_ == cls) ? -1 : cls;
    if (window_) (*window_)->set_pinned_cell(pinned_class_);
    push_combos();
  });
  w.on_refresh_requested([this] { refresh_after(); });
  w.on_close_requested([this] { close(); });
  w.window().on_close_requested([this] {
    ++op_gen_;
    busy_ = false;
    shown_ = false;
    return slint::CloseRequestResponse::HideWindow;
  });
}

bool CompareNodesController::open_workspace_compare() {
  if (!ws_ || !ws_->compare_before()) {
    if (host_.status) host_.status("Compare Nodes: apply a node lock first to capture a Before snapshot");
    return false;
  }
  const gs::api::NodeView& before = *ws_->compare_before();
  const gs::api::NodeView after = ws_->compare_after() ? *ws_->compare_after() : before;
  const std::string before_lbl =
      "Before" + (before.values_iteration > 0 ? " (it " + std::to_string(before.values_iteration) + ")" : "");
  const std::string after_lbl =
      "After" + (after.values_iteration > 0 ? " (it " + std::to_string(after.values_iteration) + ")" : "");
  if (!open_pair(before, after, before_lbl, after_lbl, true)) return false;

  // Query live node asynchronously off the UI thread so the latest After values/strategies populate without
  // blocking the event loop.
  if (const auto src = ws_->browser().source()) {
    const uint64_t gen = ++op_gen_;
    const std::string path = before.header.path;
    const std::weak_ptr<bool> alive = alive_;
    busy_ = true;
    if (window_) (*window_)->set_can_refresh(false);
    worker_.submit([this, alive, src, path, gen] {
      gs::api::NodeQuery q;
      q.path = path;
      q.fields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues | gs::api::kActionValues | gs::api::kEquity;
      q.allow_stale_values = true;
      q.with_line = false;
      gs::api::NavResult nav = src->navigate(q);
      slint::invoke_from_event_loop([this, alive, gen, nav = std::move(nav)] {
        if (alive.expired() || !ws_ || !model_.valid() || gen != op_gen_) return;
        busy_ = false;
        if (nav.status.ok() && nav.node.status.ok()) {
          ws_->set_compare_after(nav.node);
          const std::string lbl = "After" + (nav.node.values_iteration > 0
                                                 ? " (it " + std::to_string(nav.node.values_iteration) + ")"
                                                 : "");
          model_.update_after(nav.node, lbl);
        }
        push_all();
      });
    });
  }
  return true;
}

bool CompareNodesController::open_pair(const gs::api::NodeView& before, const gs::api::NodeView& after,
                                       std::string before_label, std::string after_label, bool live_refreshable) {
  if (!ws_) return false;
  ++op_gen_;
  busy_ = false;
  const auto& s = app_.settings();
  model_.set_appearance(s.action_palette(), s.appearance.band_order, ws_->browser().number_format());
  model_.set_nodes(before, after, std::move(before_label), std::move(after_label));
  model_.set_seat(before.header.actor);
  live_refreshable_ = live_refreshable;
  hovered_class_ = -1;
  pinned_class_ = -1;

  ensure_window();
  push_theme();
  push_all();
  (*window_)->show();
  shown_ = true;
  if (host_.emit) host_.emit("compare-opened:" + before.header.path);
  return true;
}

void CompareNodesController::close() {
  ++op_gen_;
  busy_ = false;
  shown_ = false;
  if (window_) (*window_)->hide();
}

void CompareNodesController::apply_settings() {
  if (!ws_) return;
  if (window_) push_theme();
  if (!model_.valid()) return;
  const auto& s = app_.settings();
  model_.set_appearance(s.action_palette(), s.appearance.band_order, ws_->browser().number_format());
  push_all();
}

void CompareNodesController::refresh_after() {
  if (!ws_ || !model_.valid() || !live_refreshable_ || busy_) return;
  const auto src = ws_->browser().source();
  if (!src) return;
  const uint64_t gen = ++op_gen_;
  const std::string path = model_.node_path();
  const std::weak_ptr<bool> alive = alive_;
  busy_ = true;
  if (window_) (*window_)->set_can_refresh(false);
  worker_.submit([this, alive, src, path, gen] {
    gs::api::NodeQuery q;
    q.path = path;
    q.fields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues | gs::api::kActionValues | gs::api::kEquity;
    q.allow_stale_values = false;
    q.with_line = false;
    gs::api::NavResult nav = src->navigate(q);
    slint::invoke_from_event_loop([this, alive, gen, nav = std::move(nav)] {
      if (alive.expired() || !ws_ || !model_.valid() || gen != op_gen_) return;
      busy_ = false;
      if (!nav.status.ok() || !nav.node.status.ok()) {
        if (window_) (*window_)->set_can_refresh(live_refreshable_);
        if (host_.status) host_.status("Compare Nodes refresh: " + nav.status.message);
        return;
      }
      ws_->set_compare_after(nav.node);
      const std::string after_lbl = "After" + (nav.node.values_iteration > 0
                                                   ? " (it " + std::to_string(nav.node.values_iteration) + ")"
                                                   : "");
      model_.update_after(nav.node, after_lbl);
      if (host_.emit) host_.emit("compare-refreshed");
      push_all();
    });
  });
}

void CompareNodesController::push_theme() {
  if (!window_) return;
  push_theme_to(*(*window_), app_.settings());
}

void CompareNodesController::push_all() {
  if (!window_ || !model_.valid()) return;
  auto& w = *(*window_);
  w.set_window_title(str("Compare Nodes — " + model_.heading()));
  w.set_heading(str(model_.heading()));
  w.set_before_label(str(model_.before_label()));
  w.set_after_label(str(model_.after_label()));
  w.set_can_refresh(live_refreshable_ && !busy_);
  w.set_pinned_cell(pinned_class_);

  std::vector<slint::SharedString> sl;
  for (const auto& s : model_.seat_labels()) sl.push_back(str(s));
  pk::sync(*seat_labels_, sl);

  push_summary();
  push_grids();
  push_combos();
}

void CompareNodesController::push_summary() {
  std::vector<CompareSeatData> sv;
  for (const auto& d : model_.seat_deltas()) {
    sv.push_back({str(d.name), str(d.before_ev), str(d.after_ev), str(d.delta_ev),
                  str(d.before_eq), str(d.after_eq), d.positive, d.negative});
  }
  pk::sync(*seat_deltas_, sv);

  std::vector<CompareActionData> av;
  for (const auto& d : model_.action_deltas()) {
    av.push_back({str(d.label), pk::color(d.color), pk::color(d.ink),
                  str(d.before_pct), str(d.after_pct), str(d.delta_pct)});
  }
  pk::sync(*action_deltas_, av);
}

void CompareNodesController::push_grids() {
  if (!window_ || !model_.valid()) return;
  auto& w = *(*window_);
  w.set_mode(int(model_.mode()));
  // Selected seat index in seat_labels.
  int seat_idx = 0;
  for (size_t i = 0; i < model_.before().seats.size(); ++i)
    if (model_.before().seats[i].index == model_.seat()) seat_idx = int(i);
  w.set_selected_seat(seat_idx);

  const gs::app::GridModel bg = model_.before_grid();
  const gs::app::GridModel ag = model_.after_grid();
  const gs::app::GridModel dg = model_.diff_grid();
  before_grid_.apply(bg, {});
  after_grid_.apply(ag, {});
  diff_grid_.apply(dg, {});
  w.set_grid_columns(bg.columns > 0 ? bg.columns : 13);

  const bool show_heat = model_.mode() != CompareMode::kStrategy;
  w.set_show_heat(show_heat);
  if (show_heat) {
    const auto sc = model_.diff_scale();
    const gs::app::ViewMode vm =
        model_.mode() == CompareMode::kStrategyDiff ? gs::app::ViewMode::kEquity : gs::app::ViewMode::kEv;
    heat_.apply(gs::app::heat_legend(sc, vm, ws_ ? ws_->browser().number_format() : gs::app::NumberFormat{},
                                     double(model_.before().header.pot)));
    w.set_heat_low(str(heat_.low));
    w.set_heat_mid(str(heat_.mid));
    w.set_heat_high(str(heat_.high));
    w.set_heat_description(str(model_.mode() == CompareMode::kEvDiff ? "EV Difference (After − Before)"
                               : model_.mode() == CompareMode::kStrategyDiff ? "Max Strategy Shift (0% – 100%)"
                                                                             : "EV"));
  }
}

void CompareNodesController::push_combos() {
  if (!window_ || !model_.valid()) return;
  auto& w = *(*window_);
  const int cls = hovered_class_ >= 0 ? hovered_class_ : pinned_class_;
  if (cls < 0 || cls >= gs::app::kNumClasses) {
    w.set_combo_heading(str("Hover or click a hand in the grid"));
    pk::sync(*combo_rows_, {});
    return;
  }
  w.set_combo_heading(str("Per-combo changes: " + gs::app::class_table()[size_t(cls)].name));
  std::vector<CompareComboData> rows;
  for (const auto& d : model_.combo_deltas(cls)) {
    rows.push_back({str(d.combo), str(d.before_str), str(d.after_str), str(d.before_ev),
                    str(d.after_ev), str(d.delta_ev), d.has_ev && d.delta_val > 1e-4,
                    d.has_ev && d.delta_val < -1e-4});
  }
  pk::sync(*combo_rows_, rows);
}

}  // namespace isolver
