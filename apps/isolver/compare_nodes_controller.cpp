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
      combo_rows_(vec<CompareComboData>()),
      plo_columns_(vec<CompareColumnData>()),
      plo_rows_(vec<CompareGroupData>()) {}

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
    w.on_plo_sort([](slint::SharedString) {});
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
  w.set_plo_columns(plo_columns_);
  w.set_plo_rows(plo_rows_);

  w.on_mode_changed([this](int m) {
    if (!ws_ || !model_.valid() || plo_mode_) return;
    model_.set_mode(CompareMode(std::clamp(m, 0, 3)));
    if (host_.emit) host_.emit("compare-mode:" + std::to_string(m));
    push_grids();
  });
  w.on_seat_changed([this](int idx) {
    if (!ws_ || !model_.valid()) return;
    const auto& seats = model_.before().seats;
    if (idx < 0 || size_t(idx) >= seats.size()) return;
    // PL7e-3: in the PLO form the seat is a row [OOP, IP] (the blueprint numbers its seats its own way).
    model_.set_seat(plo_mode_ ? idx : seats[size_t(idx)].index);
    if (host_.emit) host_.emit("compare-seat:" + std::to_string(idx));
    if (window_) {
      (*window_)->set_window_title(str("Compare Nodes — " + model_.heading()));
      (*window_)->set_heading(str(model_.heading()));
    }
    push_grids();
    push_combos();
    if (plo_mode_) requery_plo(idx);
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
  w.on_plo_sort([this](slint::SharedString key) {
    if (!ws_ || !plo_mode_) return;
    plo_.sort_by(std::string(key));
    if (host_.emit) host_.emit("compare-plo-sort:" + std::string(key));
    push_plo();
  });
  w.on_close_requested([this] { close(); });
  w.window().on_close_requested([this] {
    ++op_gen_;
    busy_ = false;
    shown_ = false;
    release_plo();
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
  plo_mode_ = false;
  plo_busy_ = false;
  plo_.clear();
  plo_before_src_.reset();
  plo_after_src_.reset();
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

bool CompareNodesController::open_plo(const gs::app::AppModel::CrossCompare& c) {
  if (!ws_ || !c.plo) return false;
  ++op_gen_;
  busy_ = false;
  const auto& s = app_.settings();
  const gs::app::NumberFormat nf = ws_->browser().number_format();
  model_.set_appearance(s.action_palette(), s.appearance.band_order, nf);
  model_.set_nodes(c.before, c.after, c.before_label, c.after_label);
  model_.set_seat(c.before.header.actor);
  live_refreshable_ = false;
  hovered_class_ = -1;
  pinned_class_ = -1;
  plo_mode_ = true;
  plo_busy_ = false;
  plo_before_src_ = c.before_source;
  plo_after_src_ = c.after_source;
  plo_before_seats_ = c.before_seats;
  plo_after_seats_ = c.after_seats;
  plo_before_path_ = c.before_path;
  plo_after_path_ = c.after_path;
  plo_query_ = c.plo_query;
  plo_suits_ = c.suit_map;
  plo_.set_appearance(s.action_palette(), s.appearance.band_order, nf);
  plo_.set_sort("shift", true);
  plo_.set_pages(model_.before(), model_.after(), c.plo_pages, c.before_label, c.after_label, plo_suits_);

  ensure_window();
  push_theme();
  push_all();
  (*window_)->show();
  shown_ = true;
  if (host_.emit) {
    host_.emit("compare-opened:" + c.before.header.path);
    host_.emit("compare-plo:" + std::to_string(plo_.rows().size()));
  }
  return true;
}

void CompareNodesController::requery_plo(int seat_row) {
  if (!ws_ || !plo_mode_ || !plo_before_src_ || !plo_after_src_) return;
  // The blueprint window was closed: its solution is not queried again (and no longer held here).
  bool blueprint_open = false;
  const auto link = ws_->exact_link();
  for (const gs::app::Workspace* w : app_.model().windows())
    if (w && (w->browser().source() == plo_before_src_ || (link && link->blueprint == w))) blueprint_open = true;
  if (!blueprint_open) {
    release_plo();
    if (host_.status) host_.status("Compare with Blueprint: open the blueprint first (From Blueprint)");
    push_plo();
    return;
  }
  // Each side's own seat numbers for the row (CrossCompare::before_seats / after_seats).
  auto seat_of = [seat_row](const std::vector<int>& v) {
    return seat_row >= 0 && size_t(seat_row) < v.size() ? v[size_t(seat_row)] : -1;
  };
  const int bseat = seat_of(plo_before_seats_);
  const int aseat = seat_of(plo_after_seats_);
  const std::array<uint8_t, 4> back = gs::app::inverse_suits(plo_suits_);  // exact suit -> blueprint suit
  const uint64_t gen = ++op_gen_;
  const std::weak_ptr<bool> alive = alive_;
  plo_busy_ = true;
  if (window_) (*window_)->set_plo_busy(true);
  worker_.submit([this, alive, gen, bsrc = plo_before_src_, asrc = plo_after_src_, bpath = plo_before_path_,
                  apath = plo_after_path_, q = plo_query_, bseat, aseat, back] {
    auto pages = std::make_shared<gs::app::PloComparePages>(
        gs::app::fetch_plo_compare(*bsrc, bpath, bseat, *asrc, apath, aseat, q, back));
    slint::invoke_from_event_loop([this, alive, gen, pages] {
      if (alive.expired() || !ws_ || !plo_mode_ || gen != op_gen_) return;
      plo_busy_ = false;
      if (!pages->status.ok() && host_.status)
        host_.status("Compare with Blueprint: " + (pages->status.message.empty() ? std::string("failed")
                                                                                 : pages->status.message));
      plo_.set_pages(model_.before(), model_.after(), *pages, model_.before_label(), model_.after_label(), plo_suits_);
      if (host_.emit) host_.emit("compare-plo:" + std::to_string(plo_.rows().size()));
      push_plo();
    });
  });
}

void CompareNodesController::close() {
  ++op_gen_;
  busy_ = false;
  shown_ = false;
  release_plo();
  if (window_) (*window_)->hide();
}

void CompareNodesController::release_plo() {
  // PL7e-3: a hidden Compare window does not keep the blueprint's solution (and its arena) alive.
  plo_before_src_.reset();
  plo_after_src_.reset();
  plo_busy_ = false;
  plo_.clear();
}

void CompareNodesController::apply_settings() {
  if (!ws_) return;
  if (window_) push_theme();
  if (!model_.valid()) return;
  const auto& s = app_.settings();
  model_.set_appearance(s.action_palette(), s.appearance.band_order, ws_->browser().number_format());
  if (plo_mode_) plo_.set_appearance(s.action_palette(), s.appearance.band_order, ws_->browser().number_format());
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
  push_plo();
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
  if (plo_mode_) {  // PL7e-3: the model's seat is a row there
    const int n = int(model_.before().seats.size());
    seat_idx = model_.seat() >= 0 && model_.seat() < n ? model_.seat()
               : model_.before().header.actor >= 0 && model_.before().header.actor < n ? model_.before().header.actor
                                                                                        : 0;
  } else {
    for (size_t i = 0; i < model_.before().seats.size(); ++i)
      if (model_.before().seats[i].index == model_.seat()) seat_idx = int(i);
  }
  w.set_selected_seat(seat_idx);
  if (plo_mode_) return;  // PL7e-3: the compare table replaces the per-combo grids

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
  if (plo_mode_) {
    pk::sync(*combo_rows_, {});
    return;
  }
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

void CompareNodesController::push_plo() {
  if (!window_) return;
  auto& w = *(*window_);
  w.set_plo(plo_mode_);
  if (!plo_mode_) {
    pk::sync(*plo_columns_, {});
    pk::sync(*plo_rows_, {});
    return;
  }
  w.set_plo_heading(str(plo_.heading()));
  w.set_plo_caption(str(plo_.caption()));
  w.set_plo_busy(plo_busy_);
  w.set_plo_sort_key(str(plo_.sort_key()));
  w.set_plo_sort_descending(plo_.sort_descending());
  std::vector<CompareColumnData> cols;
  for (const auto& c : plo_.columns()) cols.push_back({str(c.label), pk::color(c.color), pk::color(c.ink)});
  pk::sync(*plo_columns_, cols);
  std::vector<CompareGroupData> rows;
  rows.reserve(plo_.rows().size());
  for (const auto& r : plo_.rows()) {
    CompareGroupData g{};
    g.label = str(r.label);
    g.note = str(r.in_before && r.in_after ? std::string()
                 : r.in_before             ? plo_.before_label() + " only"
                                           : plo_.after_label() + " only");
    g.range = str(r.range_before + " → " + r.range_after);
    std::string desc = r.label + ": range " + r.range_before + " to " + r.range_after;
    for (size_t i = 0; i < r.actions.size() && i < 6; ++i) {
      const auto& c = r.actions[i];
      const auto text = str(c.before + " → " + c.after);
      const auto delta = str(c.delta);
      const auto heat = pk::color(c.heat);
      const auto ink = pk::color(c.ink);
      switch (i) {
        case 0: g.a0 = text; g.d0 = delta; g.h0 = heat; g.k0 = ink; g.e0 = c.has_delta; break;
        case 1: g.a1 = text; g.d1 = delta; g.h1 = heat; g.k1 = ink; g.e1 = c.has_delta; break;
        case 2: g.a2 = text; g.d2 = delta; g.h2 = heat; g.k2 = ink; g.e2 = c.has_delta; break;
        case 3: g.a3 = text; g.d3 = delta; g.h3 = heat; g.k3 = ink; g.e3 = c.has_delta; break;
        case 4: g.a4 = text; g.d4 = delta; g.h4 = heat; g.k4 = ink; g.e4 = c.has_delta; break;
        default: g.a5 = text; g.d5 = delta; g.h5 = heat; g.k5 = ink; g.e5 = c.has_delta; break;
      }
      if (i < plo_.columns().size())
        desc += "; " + plo_.columns()[i].label + " " + c.before + " to " + c.after + " (" + c.delta + ")";
    }
    g.ev_before = str(r.ev.before);
    g.ev_after = str(r.ev.after);
    g.ev_delta = str(r.ev.delta);
    g.ev_heat = pk::color(r.ev.heat);
    g.ev_ink = pk::color(r.ev.ink);
    g.ev_has = r.ev.has_delta;
    g.shift = str(r.shift_text);
    desc += "; EV " + r.ev.before + " to " + r.ev.after + " (" + r.ev.delta + "); largest shift " + r.shift_text;
    g.description = str(desc);
    rows.push_back(std::move(g));
  }
  pk::sync(*plo_rows_, rows);
}

}  // namespace isolver
