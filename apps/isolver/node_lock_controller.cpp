#include "node_lock_controller.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/filter_set.hpp"
#include "app/format.hpp"
#include "app/node_path.hpp"
#include "app/palette.hpp"
#include "app/pk_cards.hpp"

namespace isolver {

using gs::app::LockPresentation;
using gs::app::LockSelectCriterion;
using gs::app::NumberFormat;
using pk::str;

namespace {

template <class T>
std::shared_ptr<slint::VectorModel<T>> vec() {
  return std::make_shared<slint::VectorModel<T>>();
}

template <class W>
void push_theme_to(W& w, const gs::app::Settings& s) {
  using gs::app::PaletteKey;
  w.template global<ThemeState>().set_id(
      s.appearance.ui_theme() == gs::app::UiTheme::kDark ? ThemeId::Dark : ThemeId::Light);
  const gs::app::ActionPalette pal = s.action_palette();
  auto sw = [&](PaletteKey k) {
    const auto x = pal.swatch(k);
    return ActionColor{pk::color(x.fill), pk::color(x.ink)};
  };
  auto& dc = w.template global<DataColors>();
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

bool is_job_solving(const gs::app::Workspace& ws) {
  const auto st = ws.job().state();
  return st == gs::api::JobState::kBuilding || st == gs::api::JobState::kRunning ||
         st == gs::api::JobState::kStopping;
}

}  // namespace

NodeLockController::NodeLockController(App& app, gs::app::Workspace& ws, Host host)
    : app_(app),
      ws_(&ws),
      host_(std::move(host)),
      grid_locked_(vec<int>()),
      grid_unlocked_(vec<int>()),
      mini_weights_(vec<float>()),
      mini_labels_(vec<slint::SharedString>()),
      mini_blocked_(vec<bool>()),
      slider_rows_(vec<LockSliderData>()),
      preview_bands_(vec<GridBandData>()),
      tiles_(vec<LockTileData>()),
      explorer_rows_(vec<LockExplorerRowData>()),
      conflict_rows_(vec<LockConflictRowData>()),
      error_lines_(vec<slint::SharedString>()) {}

NodeLockController::~NodeLockController() { detach(); }

void NodeLockController::detach() {
  alive_.reset();
  ++op_gen_;
  busy_ = false;
  fetching_ = false;
  ws_ = nullptr;
  shown_ = false;
  model_.close();
  if (window_) {
    auto& w = *(*window_);
    w.on_presentation_changed([](int) {});
    w.on_highlights_changed([](bool, bool, bool) {});
    w.on_criterion_changed([](int) {});
    w.on_cell_hovered([](int) {});
    w.on_cell_clicked([](int) {});
    w.on_cell_toggled([](int) {});
    w.on_freeze_changed([](bool) {});
    w.on_whole_action_clicked([](int, bool) {});
    w.on_whole_filter_cleared([] {});
    w.on_mini_clicked([](int) {});
    w.on_tile_clicked([](int) {});
    w.on_expr_applied([](slint::SharedString) {});
    w.on_explorer_row_selected([](slint::SharedString) {});
    w.on_slider_moved([](int, float) {});
    w.on_slider_text_committed([](int, slint::SharedString) {});
    w.on_dont_touch_toggled([](int, bool) {});
    w.on_action_set_full([](int) {});
    w.on_all_runouts_changed([](bool) {});
    w.on_mixing_threshold_changed([](float) {});
    w.on_action([](slint::SharedString) {});
    w.on_conflict_apply_class([] {});
    w.on_conflict_rebuild([] {});
    w.on_conflict_cancel([] {});
    w.on_error_dismiss([] {});
    w.window().on_close_requested([] { return slint::CloseRequestResponse::HideWindow; });
    w.hide();
    slint::invoke_from_event_loop([keep = std::move(*window_)] {});
    window_.reset();
  }
}

void NodeLockController::ensure_window() {
  if (window_) return;
  window_.emplace(NodeLockWindow::create());
  bind_window();
  push_theme();
}

void NodeLockController::bind_window() {
  auto& w = *(*window_);
  w.set_grid_cells(grid_.cells);
  w.set_grid_bands(grid_.bands);
  w.set_grid_descriptions(grid_.descriptions);
  w.set_grid_selected(grid_.selected);
  w.set_grid_locked(grid_locked_);
  w.set_grid_unlocked(grid_unlocked_);
  w.set_heat_stops(heat_.stops);
  w.set_whole_actions(whole_summary_.actions);
  w.set_whole_mix_bands(whole_summary_.mix);
  w.set_whole_chip_selected(whole_summary_.selected);
  w.set_whole_chip_states(whole_summary_.chip_states);
  w.set_whole_chip_descriptions(whole_summary_.descriptions);
  w.set_mini_weights(mini_weights_);
  w.set_mini_labels(mini_labels_);
  w.set_mini_blocked(mini_blocked_);
  w.set_slider_rows(slider_rows_);
  w.set_preview_bands(preview_bands_);
  w.set_tiles(tiles_);
  w.set_explorer_rows(explorer_rows_);
  w.set_conflict_rows(conflict_rows_);
  w.set_error_lines(error_lines_);
  w.set_expr_help(str(gs::app::filter_syntax_help()));

  w.on_presentation_changed([this](int p) {
    if (!ws_ || !model_.is_open()) return;
    p = std::clamp(p, 0, 4);
    model_.set_presentation(LockPresentation(p));
    if (host_.emit) host_.emit("nodelock-pres:" + std::to_string(p));
    push_grid_and_summary();
  });
  w.on_highlights_changed([this](bool sel, bool lck, bool unl) {
    if (!ws_ || !model_.is_open()) return;
    model_.set_highlights(sel, lck, unl);
    push_grid_and_summary();
  });
  w.on_criterion_changed([this](int c) {
    if (!ws_ || !model_.is_open()) return;
    c = std::clamp(c, 0, 2);
    model_.set_criterion(LockSelectCriterion(c));
    if (host_.emit) host_.emit("nodelock-criterion:" + std::to_string(c));
    push_all();
  });
  w.on_cell_hovered([this](int cls) {
    if (!ws_ || !model_.is_open() || frozen_) return;
    if (cls == hovered_class_) return;
    hovered_class_ = cls;
    push_tiles();
  });
  w.on_cell_clicked([this](int cls) {
    if (!ws_ || !model_.is_open()) return;
    pinned_class_ = cls;
    model_.click_class(cls, false);
    if (host_.emit) host_.emit("nodelock-cell:" + std::to_string(cls));
    push_all();
  });
  w.on_cell_toggled([this](int cls) {
    if (!ws_ || !model_.is_open()) return;
    pinned_class_ = cls;
    model_.click_class(cls, true);
    if (host_.emit) host_.emit("nodelock-cell-toggle:" + std::to_string(cls));
    push_all();
  });
  w.on_freeze_changed([this](bool f) {
    frozen_ = f;
    if (window_) (*window_)->set_tiles_frozen(f);
  });
  w.on_whole_action_clicked([this](int action, bool add) {
    if (!ws_ || !model_.is_open()) return;
    action_filter_ = gs::app::toggled(action_filter_, action, add);
    if (host_.emit) host_.emit("nodelock-action-filter:" + std::to_string(action));
    push_grid_and_summary();
  });
  w.on_whole_filter_cleared([this] {
    if (!ws_ || !model_.is_open()) return;
    action_filter_.clear();
    push_grid_and_summary();
  });
  w.on_mini_clicked([this](int cls) {
    if (!ws_ || !model_.is_open()) return;
    pinned_class_ = cls;
    model_.toggle_mini_class(cls);
    if (host_.emit) host_.emit("nodelock-mini:" + std::to_string(cls));
    push_all();
  });
  w.on_tile_clicked([this](int combo) {
    if (!ws_ || !model_.is_open()) return;
    model_.toggle_combo(combo);
    if (host_.emit) host_.emit("nodelock-tile:" + std::to_string(combo));
    push_all();
  });
  w.on_expr_applied([this](slint::SharedString text) {
    if (!ws_ || !model_.is_open()) return;
    const std::string err = model_.apply_expression(std::string(text));
    if (host_.emit) host_.emit(std::string("nodelock-expr:") + (err.empty() ? "ok" : "err"));
    push_all();
  });
  w.on_explorer_row_selected([this](slint::SharedString id) {
    if (!ws_ || !model_.is_open()) return;
    const std::string key(id);
    for (const auto& [k, mask] : explorer_masks_) {
      if (k == key) {
        model_.apply_mask(mask);
        if (host_.emit) host_.emit("nodelock-explorer:" + key);
        push_all();
        return;
      }
    }
  });
  w.on_slider_moved([this](int display_idx, float pct) {
    if (!ws_ || !model_.is_open() || !model_.can_edit()) return;
    if (model_.move_slider(display_idx, double(pct))) {
      push_grid_and_summary();
      push_sliders_and_preview();
      push_tiles();
      push_header_and_status();
    }
  });
  w.on_slider_text_committed([this](int display_idx, slint::SharedString text) {
    commit_slider_text(display_idx, std::string(text));
  });
  w.on_dont_touch_toggled([this](int display_idx, bool on) {
    if (!ws_ || !model_.is_open() || !model_.can_edit()) return;
    if (model_.set_dont_touch(display_idx, on)) {
      if (host_.emit) host_.emit("nodelock-dont-touch:" + std::to_string(display_idx) + (on ? ":on" : ":off"));
      push_sliders_and_preview();
    }
  });
  w.on_action_set_full([this](int display_idx) {
    if (!ws_ || !model_.is_open() || !model_.can_edit()) return;
    const auto rows = model_.slider_rows();
    if (display_idx < 0 || size_t(display_idx) >= rows.size()) return;
    model_.set_selection_to_action(rows[size_t(display_idx)].engine_action);
    if (host_.emit) host_.emit("nodelock-full:" + std::to_string(display_idx));
    push_all();
  });
  w.on_all_runouts_changed([this](bool on) {
    if (!ws_ || !model_.is_open() || !model_.can_edit()) return;
    model_.set_all_runouts(on);
    if (host_.emit) host_.emit(std::string("nodelock-all-runouts:") + (on ? "on" : "off"));
    push_header_and_status();
  });
  w.on_mixing_threshold_changed([this](float pct) {
    if (!ws_ || !model_.is_open()) return;
    model_.set_mixing_threshold_pct(double(pct));
    if (host_.emit) host_.emit("nodelock-mix:" + NumberFormat::fixed(pct, 1));
    push_header_and_status();
  });
  w.on_action([this](slint::SharedString id) { handle_action(std::string(id)); });
  w.on_conflict_apply_class([this] { trigger_conflict_apply_class(); });
  w.on_conflict_rebuild([this] { trigger_conflict_rebuild(); });
  w.on_conflict_cancel([this] { trigger_conflict_cancel(); });
  w.on_error_dismiss([this] {
    error_open_ = false;
    if (window_) (*window_)->set_error_open(false);
  });
  w.window().on_close_requested([this] {
    ++op_gen_;
    busy_ = false;
    fetching_ = false;
    shown_ = false;
    model_.close();
    return slint::CloseRequestResponse::HideWindow;
  });
}

bool NodeLockController::open(const std::vector<int>& preselect_classes,
                              const std::vector<uint8_t>& browser_filter_mask) {
  if (!ws_) return false;
  const auto* snap = ws_->browser().snapshot();
  if (!snap || snap->node().header.kind != gs::api::NodeKind::kDecision) {
    if (host_.status) host_.status("Node Locking requires a decision node");
    return false;
  }

  if (in_flight_ > 0) {
    // The window would open on the locks from before the apply that is still running (and its Save would
    // then replace them): wait for it.
    if (host_.status) host_.status("Node locks are still being applied; open Node Locking again in a moment");
    return false;
  }
  const gs::api::NodeView& node = snap->node();
  // MC18: preflop documents follow the node's flags (Workspace::node_lock_access); heads-up ones the capability.
  const gs::app::Workspace::NodeLockAccess access = ws_->node_lock_access(node);
  if (!access.enabled) {
    if (host_.status) host_.status(access.reason.empty() ? "Node Locking is not available at this node" : access.reason);
    return false;
  }
  const bool read_only = !access.editable;
  read_only_reason_ = access.reason;
  const bool solving = is_job_solving(*ws_);
  const auto& settings = app_.settings();
  if (!model_.open(node, ws_->locks_doc(), read_only, solving, settings.data.explorer.custom,
                   settings.action_palette(), settings.appearance.band_order,
                   ws_->browser().number_format(), preselect_classes)) {
    if (host_.status) host_.status("Cannot open Node Locking for this node");
    return false;
  }

  browser_filter_mask_ = browser_filter_mask;
  strategy_outdated_ = false;
  action_filter_.clear();
  hovered_class_ = preselect_classes.empty() ? -1 : preselect_classes.front();
  pinned_class_ = hovered_class_;
  frozen_ = false;
  conflict_open_ = false;
  error_open_ = false;
  busy_ = false;
  fetching_ = false;
  pending_locks_json_.clear();
  const uint64_t gen = ++op_gen_;

  ensure_window();
  push_theme();
  (*window_)->set_conflict_open(false);
  (*window_)->set_error_open(false);
  (*window_)->set_tiles_frozen(false);
  (*window_)->set_expr_text(str(""));
  (*window_)->set_expr_rev(++expr_rev_);
  push_all();
  (*window_)->show();
  shown_ = true;
  if (host_.emit) host_.emit("nodelock-opened:" + node.header.path);

  // Fetch full fields (action EV, equity, categories) asynchronously off the UI thread so EV mistakes,
  // EV-aware sliders, and Range Explorer categories populate without blocking the event loop.
  if (const auto src = ws_->browser().source()) {
    fetching_ = true;
    const std::string path = node.header.path;
    const std::weak_ptr<bool> alive = alive_;
    worker_.submit([this, alive, src, path, gen] {
      gs::api::NodeQuery q;
      q.path = path;
      q.fields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues |
                 gs::api::kActionValues | gs::api::kEquity | gs::api::kCategories;
      q.allow_stale_values = true;
      q.with_line = false;
      gs::api::NavResult nav = src->navigate(q);
      slint::invoke_from_event_loop([this, alive, gen, nav = std::move(nav)] {
        if (alive.expired() || !ws_ || !model_.is_open() || gen != op_gen_) return;
        fetching_ = false;
        if (nav.status.ok() && nav.node.status.ok() && !nav.node.strategy.empty()) {
          model_.update_node_values(nav.node);
          push_all();
        }
      });
    });
  }
  return true;
}

void NodeLockController::close() {
  ++op_gen_;
  busy_ = false;
  fetching_ = false;
  shown_ = false;
  conflict_open_ = false;
  error_open_ = false;
  model_.close();
  if (window_) (*window_)->hide();
}

void NodeLockController::apply_settings() {
  if (!ws_) return;
  if (window_) push_theme();
  if (!model_.is_open()) return;
  const auto& s = app_.settings();
  model_.set_appearance(s.action_palette(), s.appearance.band_order, ws_->browser().number_format());
  push_all();
}

void NodeLockController::sync_solving(bool solving) {
  if (!model_.is_open()) return;
  if (model_.solving() == solving) return;
  const bool stopped_now = model_.solving() && !solving;
  model_.set_solving(solving);
  // Opened while solving: the window shows the strategy of that moment, and saving would lock it over the
  // current one. Without edits, take the stopped solve's strategy now; with edits, say so.
  if (stopped_now) {
    if (model_.has_edits())
      strategy_outdated_ = true;
    else
      rebase_on_current_strategy();
  }
  push_header_and_status();
}

void NodeLockController::rebase_on_current_strategy() {
  if (!ws_ || !model_.is_open()) return;
  const auto src = ws_->browser().source();
  if (!src) return;
  fetching_ = true;
  const std::string path = model_.node().header.path;
  const uint64_t gen = op_gen_;
  const std::weak_ptr<bool> alive = alive_;
  worker_.submit([this, alive, src, path, gen] {
    gs::api::NodeQuery q;
    q.path = path;
    q.fields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues | gs::api::kActionValues |
               gs::api::kEquity | gs::api::kCategories;
    q.allow_stale_values = true;
    q.with_line = false;
    gs::api::NavResult nav = src->navigate(q);
    slint::invoke_from_event_loop([this, alive, gen, nav = std::move(nav)] {
      if (alive.expired() || !ws_ || !model_.is_open() || gen != op_gen_) return;
      fetching_ = false;
      if (!nav.status.ok() || !nav.node.status.ok() || nav.node.strategy.empty()) return;
      if (model_.has_edits()) {  // edited while the answer was on its way
        strategy_outdated_ = true;
        push_header_and_status();
        return;
      }
      const auto& settings = app_.settings();
      const gs::app::Workspace::NodeLockAccess access = ws_->node_lock_access(nav.node);
      read_only_reason_ = access.reason;
      model_.open(nav.node, ws_->locks_doc(), !access.editable, is_job_solving(*ws_),
                  settings.data.explorer.custom, settings.action_palette(), settings.appearance.band_order,
                  ws_->browser().number_format());
      push_all();
    });
  });
}

void NodeLockController::push_theme() {
  if (!window_) return;
  push_theme_to(*(*window_), app_.settings());
}

void NodeLockController::push_all() {
  if (!window_ || !model_.is_open()) return;
  push_header_and_status();
  push_grid_and_summary();
  push_selection_block();
  push_sliders_and_preview();
  push_tiles();
}

void NodeLockController::push_header_and_status() {
  if (!window_ || !model_.is_open()) return;
  auto& w = *(*window_);
  const auto form = app_.settings().data.node_id;
  std::string id;
  // A preflop node has no legacy-format id (MC7, as has_pio_ids), even where the engine fills one; heads-up
  // postflop nodes keep theirs.
  const auto& hdr = model_.node().header;
  const bool pio_ids = hdr.street != gs::api::Street::kPreflop;
  if (form == gs::app::NodeIdForm::kPio && !hdr.pio_id.empty() && pio_ids) {
    id = hdr.pio_id;
  } else {
    id = gs::app::display_node_id(model_.node_path(), form, pio_ids);
  }
  const std::string heading = model_.actor_label() + " · " + (id.empty() ? model_.node_path() : id);
  w.set_window_title(str("Node Locking — " + heading));
  w.set_node_heading(str(heading));
  w.set_seat_note(str(model_.seat_note()));  // MC18: the actor of N seats; locks hold per hand class
  w.set_read_only(model_.read_only());
  w.set_solving(model_.solving());
  w.set_can_edit(model_.can_edit() && !busy_);
  w.set_can_save(model_.can_save() && !busy_);
  w.set_can_all_runouts(model_.can_all_runouts());
  w.set_all_runouts(model_.all_runouts());
  w.set_mixing_threshold(float(model_.mixing_threshold_pct()));
  w.set_mixing_label(str("Mix ≤ " + NumberFormat::fixed(model_.mixing_threshold_pct(), 1) + "% pot"));
  w.set_fill_by_weight(model_.fill_by_weight());
  w.set_show_numbers(model_.show_numbers());
  w.set_has_action_ev(model_.has_action_ev());
  w.set_status_summary(str(busy_ ? "Applying locks…" : model_.status_summary()));

  std::string banner;
  std::string save_tip = "Check and apply locks to the live solve";
  if (model_.read_only()) {
    banner = read_only_reason_;
    if (banner.empty()) banner = "Read-only";
    save_tip = "Locks cannot be applied here";
  } else if (model_.solving()) {
    banner = "Solving in progress: stop the solve to apply locks.";
    save_tip = "Stop the solve to apply locks";
  } else if (strategy_outdated_) {
    banner = "The solve moved on after this window opened: Save locks the strategy shown here. Reopen Node "
             "Locking to start from the current strategy.";
  } else if (busy_) {
    banner = "Checking and applying locks…";
    save_tip = "Lock operation in progress";
  }
  w.set_banner_text(str(banner));
  w.set_save_tip(str(save_tip));
}

void NodeLockController::push_grid_and_summary() {
  if (!window_ || !model_.is_open()) return;
  auto& w = *(*window_);
  w.set_presentation(int(model_.presentation()));
  w.set_hl_selected(model_.highlight_selected());
  w.set_hl_locked(model_.highlight_locked());
  w.set_hl_unlocked(model_.highlight_unlocked());

  const gs::app::GridModel gm = model_.build_grid();
  const gs::app::FilterView fv = gs::app::filter_view(gm, action_filter_);
  grid_.apply(gm, fv);
  w.set_grid_columns(gm.columns);
  w.set_grid_numbers_sample(str(gm.numbers_sample));
  w.set_grid_pinned(pinned_class_);

  grid_.set_selection(model_.highlight_selected() ? model_.selected_classes() : std::vector<int>{});
  pk::sync(*grid_locked_, model_.highlight_locked() ? model_.locked_classes() : std::vector<int>{});
  pk::sync(*grid_unlocked_, model_.highlight_unlocked() ? model_.unlocked_classes() : std::vector<int>{});

  // Whole-range action summary.
  gs::app::GridModel whole_gm;
  whole_gm.actions = model_.whole_range_chips();
  const gs::app::FilterView whole_fv = gs::app::filter_view(whole_gm, action_filter_);
  whole_summary_.apply(whole_gm, whole_fv, action_filter_);

  // Heat legend (consistent with build_grid() across all presentations, incl. EV mistakes).
  const bool heat = model_.shows_heat();
  w.set_show_heat(heat);
  if (heat) {
    const auto fmt = ws_ ? ws_->browser().number_format() : gs::app::NumberFormat{};
    heat_.apply(model_.active_heat_legend(fmt));
    w.set_heat_low(str(heat_.low));
    w.set_heat_mid(str(heat_.mid));
    w.set_heat_high(str(heat_.high));
    w.set_heat_description(str(heat_.description));
  }
}

void NodeLockController::push_selection_block() {
  if (!window_ || !model_.is_open()) return;
  auto& w = *(*window_);
  w.set_criterion(int(model_.criterion()));
  w.set_selection_summary(str(model_.selection_summary()));
  w.set_expr_error(str(model_.expression_error()));
  w.set_has_browser_filter(browser_filter_mask_.size() == size_t(gs::app::kNumCombos));

  // Mini 13x13 grid.
  const auto mw = model_.mini_grid_weights();
  const auto& cls_tbl = gs::app::class_table();
  const gs::app::CardMask board = gs::app::board_mask(model_.node().header.board);
  std::vector<slint::SharedString> labels;
  std::vector<bool> blocked;
  labels.reserve(size_t(gs::app::kNumClasses));
  blocked.reserve(size_t(gs::app::kNumClasses));
  for (int cl = 0; cl < gs::app::kNumClasses; ++cl) {
    const auto& info = cls_tbl[size_t(cl)];
    labels.push_back(str(info.name));
    bool any_live = false;
    for (int i = 0; i < info.count; ++i)
      if ((gs::app::combo_mask(info.combos[size_t(i)]) & board) == 0) {
        any_live = true;
        break;
      }
    blocked.push_back(!any_live);
  }
  pk::sync(*mini_weights_, mw);
  pk::sync(*mini_labels_, labels);
  pk::sync(*mini_blocked_, blocked);

  // Range Explorer category picker rows.
  const gs::app::RangeExplorer exp = model_.explorer_for_selection(app_.settings().data.explorer);
  const int actor = model_.node().header.actor;
  int seat_col = 0;
  for (size_t i = 0; i < model_.node().seats.size(); ++i)
    if (model_.node().seats[i].index == actor) seat_col = int(i);
  std::vector<LockExplorerRowData> erows;
  explorer_masks_.clear();
  for (const auto& grp : exp.groups) {
    for (const auto& r : grp.rows) {
      if (size_t(seat_col) >= r.seats.size()) continue;
      const auto& sc = r.seats[size_t(seat_col)];
      LockExplorerRowData d{};
      d.id = str(r.id);
      d.name = str(r.label);
      d.combos = str(NumberFormat::fixed(sc.combos, 1) + "c");
      d.pct = str(NumberFormat::percent(sc.share, 1));
      d.share = float(sc.share);
      d.depth = 0;
      erows.push_back(d);
      auto mask = gs::app::explorer_row_mask(model_.node(), actor, r.id, app_.settings().data.explorer.custom);
      if (mask.size() == size_t(gs::app::kNumCombos)) explorer_masks_.emplace_back(r.id, std::move(mask));
    }
  }
  pk::sync(*explorer_rows_, erows);
}

void NodeLockController::push_sliders_and_preview() {
  if (!window_ || !model_.is_open()) return;
  auto& w = *(*window_);
  const auto rows = model_.slider_rows();
  ++slider_rev_;
  std::vector<LockSliderData> sv;
  sv.reserve(rows.size());
  for (const auto& r : rows) {
    LockSliderData d{};
    d.label = str(r.label);
    d.color = pk::color(r.color);
    d.ink = pk::color(r.ink);
    d.pct = float(r.pct);
    d.pct_text = str(NumberFormat::fixed(r.pct, 1) + "%");
    d.rev = slider_rev_;
    d.dont_touch = r.dont_touch;
    sv.push_back(d);
  }
  pk::sync(*slider_rows_, sv);

  // Selection preview bands + text.
  const auto chips = model_.selection_preview_chips();
  std::vector<GridBandData> pb;
  std::string preview_text;
  float x = 0.0f;
  for (const auto& ch : chips) {
    if (ch.freq > 1e-4) {
      GridBandData b{};
      b.cell = 0;
      b.x0 = x;
      b.x1 = std::min(1.0f, x + float(ch.freq));
      b.color = pk::color(ch.color);
      pb.push_back(b);
      x += float(ch.freq);
    }
    if (!preview_text.empty()) preview_text += " · ";
    preview_text += ch.label + " " + NumberFormat::percent(ch.freq, 1);
  }
  pk::sync(*preview_bands_, pb);
  w.set_preview_text(str(preview_text.empty() ? "No hands selected" : preview_text));
  w.set_ev_cost_text(str(model_.ev_cost_text()));
}

void NodeLockController::push_tiles() {
  if (!window_ || !model_.is_open()) return;
  auto& w = *(*window_);
  const int cls = hovered_class_ >= 0 ? hovered_class_ : pinned_class_;
  if (cls < 0 || cls >= gs::app::kNumClasses) {
    tiles_->set_vector({});
    w.set_tiles_title(str("Hover or click a hand in the grid"));
    w.set_tiles_columns(2);
    w.set_tiles_rows(2);
    return;
  }
  const auto tv = model_.combo_tiles(cls);
  const bool four = app_.settings().appearance.four_colour_deck;
  std::vector<LockTileData> out;
  out.reserve(tv.tiles.tiles.size());
  for (size_t i = 0; i < tv.tiles.tiles.size(); ++i) {
    const auto& t = tv.tiles.tiles[i];
    LockTileData d{};
    d.combo = i < tv.combos.size() ? tv.combos[i] : -1;
    std::vector<TileCardData> cards;
    for (int c : t.cards)
      cards.push_back({str(gs::app::card_face(c)),
                       pk::color(gs::app::suit_color(gs::app::card_suit(c), four))});
    d.cards = std::make_shared<slint::VectorModel<TileCardData>>(std::move(cards));
    d.state = t.state;
    d.status = str(t.status);
    std::vector<GridBandData> bands;
    for (const auto& b : t.bands) {
      GridBandData gb{};
      gb.cell = b.cell;
      gb.x0 = b.x0;
      gb.x1 = b.x1;
      gb.color = pk::color(b.color);
      bands.push_back(gb);
    }
    d.bands = std::make_shared<slint::VectorModel<GridBandData>>(std::move(bands));
    std::string sum;
    for (const auto& ln : t.lines) {
      if (!sum.empty()) sum += " ";
      sum += (ln.short_label.empty() ? ln.label : ln.short_label) + " " + ln.value;
    }
    d.summary = str(sum);
    d.selected = i < tv.selected.size() && tv.selected[i] != 0;
    d.locked = i < tv.locked.size() && tv.locked[i] != 0;
    out.push_back(d);
  }
  tiles_->set_vector(std::move(out));
  w.set_tiles_title(str(tv.tiles.title + (model_.class_mode() ? " — click a tile to toggle the whole class"
                                                                 : " — click a tile to toggle selection")));
  w.set_tiles_columns(std::max(1, tv.tiles.grid.columns));
  w.set_tiles_rows(std::max(1, tv.tiles.grid.rows));
}

void NodeLockController::commit_slider_text(int display_index, const std::string& text) {
  if (!ws_ || !model_.is_open() || !model_.can_edit() || busy_) return;
  const auto rows = model_.slider_rows();
  if (display_index >= 0 && size_t(display_index) < rows.size()) {
    const std::string cur = NumberFormat::fixed(rows[size_t(display_index)].pct, 1) + "%";
    if (text == cur) return;
  }
  // Strict: a plain decimal number with an optional trailing %, surrounding spaces allowed. Anything else
  // ("1e2", "12,5", "abc") is rejected and the field shows the current value again.
  size_t b = 0, e = text.size();
  while (b < e && std::isspace(static_cast<unsigned char>(text[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(text[e - 1]))) --e;
  if (e > b && text[e - 1] == '%') --e;
  while (e > b && std::isspace(static_cast<unsigned char>(text[e - 1]))) --e;
  const std::string num = text.substr(b, e - b);
  bool ok = !num.empty();
  int dots = 0, digits = 0;
  for (char c : num) {
    if (c == '.') ++dots;
    else if (std::isdigit(static_cast<unsigned char>(c))) ++digits;
    else ok = false;
  }
  if (!ok || dots > 1 || digits == 0) {
    if (host_.status) host_.status("Enter a percentage between 0 and 100");
    push_sliders_and_preview();
    return;
  }
  const double v = std::strtod(num.c_str(), nullptr);
  if (std::isfinite(v)) model_.move_slider(display_index, std::clamp(v, 0.0, 100.0));
  push_grid_and_summary();
  push_sliders_and_preview();
  push_tiles();
  push_header_and_status();
}

void NodeLockController::handle_action(const std::string& id) {
  if (!ws_ || !model_.is_open()) return;
  if (host_.emit) host_.emit("nodelock-action:" + id);
  if (id == "lock_selected") {
    model_.lock_selected();
    push_all();
  } else if (id == "unlock_selected") {
    model_.unlock_selected();
    push_all();
  } else if (id == "revert") {
    model_.revert_selected();
    push_all();
  } else if (id == "revert_all") {
    model_.revert_all();
    push_all();
  } else if (id == "lock_all") {
    model_.lock_all();
    push_all();
  } else if (id == "unlock_all") {
    model_.unlock_all();
    push_all();
  } else if (id == "clear_tree_locks") {
    if (!model_.can_save() || busy_) return;
    // Destructive and not undoable: ask first.
    ConfirmSpec spec;
    spec.message = "Clear all node locks in this tree?";
    spec.detail = "Every locked node is released, on every runout. This cannot be undone.";
    spec.accept = "";
    spec.destructive = "Clear All Locks";
    std::weak_ptr<bool> alive = alive_;
    app_.confirm(spec, [this, alive](DialogChoice c) {
      if (alive.expired() || c != DialogChoice::kDestructive) return;
      clear_tree_locks();
    });
  } else if (id == "select_all") {
    model_.select_all();
    push_all();
  } else if (id == "clear_selection") {
    model_.clear_selection();
    push_all();
  } else if (id == "invert_selection") {
    model_.invert_selection();
    push_all();
  } else if (id == "select_locked") {
    model_.select_locked();
    push_all();
  } else if (id == "select_unlocked") {
    model_.select_unlocked();
    push_all();
  } else if (id == "browser_filter") {
    if (browser_filter_mask_.size() == size_t(gs::app::kNumCombos)) {
      model_.apply_mask(browser_filter_mask_);
      push_all();
    }
  } else if (id == "toggle_fill") {
    model_.set_fill_by_weight(!model_.fill_by_weight());
    push_header_and_status();
    push_grid_and_summary();
  } else if (id == "toggle_numbers") {
    model_.set_show_numbers(!model_.show_numbers());
    push_header_and_status();
    push_grid_and_summary();
  } else if (id == "copy") {
    if (window_) (*window_)->invoke_copy_to_clipboard(str(model_.copy_strategy_json()));
    if (host_.status) host_.status("Copied node locking strategy (gs.locks/1 JSON)");
  } else if (id == "paste") {
    if (!model_.can_edit() || !window_) return;
    const std::string text((*window_)->invoke_paste_from_clipboard());
    const std::string err = model_.paste_strategy(text);
    if (!err.empty()) {
      show_errors({"Paste Strategy: " + err});
      return;
    }
    if (host_.status) host_.status("Pasted strategy into Node Locking");
    push_all();
  } else if (id == "compare") {
    if (host_.open_compare_preview) host_.open_compare_preview(model_.node(), model_.adjusted_node_view());
  } else if (id == "cancel") {
    close();
  } else if (id == "save") {
    trigger_save();
  }
}

void NodeLockController::show_errors(const std::vector<std::string>& lines) {
  std::vector<slint::SharedString> v;
  for (const auto& s : lines) v.push_back(str(s));
  pk::sync(*error_lines_, v);
  error_open_ = true;
  if (window_) (*window_)->set_error_open(true);
}

void NodeLockController::show_conflicts(const gs::api::LockResult& r, const gs::api::LockResult& cls_check) {
  // MC18: preflop conflicts are hand-class conflicts (the reason names the class): no whole-class apply, no
  // rebuild (gs::app::lock_conflict_sheet).
  const gs::app::LockConflictSheet sheet =
      gs::app::lock_conflict_sheet(r, cls_check, model_.class_mode(), model_.all_runouts());
  std::vector<LockConflictRowData> rows;
  for (const auto& c : sheet.rows) {
    LockConflictRowData d{};
    d.path = str(c.path);
    d.runouts = str(c.runouts);
    d.reason = str(c.reason);
    rows.push_back(d);
  }
  pk::sync(*conflict_rows_, rows);

  conflict_can_apply_class_ = sheet.can_apply_class;
  conflict_can_rebuild_ = sheet.can_rebuild;
  conflict_open_ = true;
  if (window_) {
    auto& w = *(*window_);
    w.set_conflict_title(str(sheet.title));
    w.set_conflict_intro(str(sheet.intro));
    w.set_conflict_class_mode(sheet.class_mode);
    w.set_conflict_note(str(sheet.note));
    w.set_conflict_memory_text(str(sheet.memory_text));
    w.set_conflict_can_apply_class(conflict_can_apply_class_);
    w.set_conflict_can_rebuild(conflict_can_rebuild_);
    w.set_conflict_rebuild_label(str(sheet.rebuild_label));
    w.set_conflict_open(true);
  }
  if (host_.emit) host_.emit("nodelock-conflict:" + std::to_string(r.conflicts.size()));
}

void NodeLockController::trigger_save() {
  if (!ws_ || !model_.is_open() || !model_.can_save() || busy_) return;
  const auto job = ws_->job().job_handle();
  if (!job) {
    show_errors({"Build the tree first"});
    return;
  }
  if (const std::string problem = model_.save_problem(); !problem.empty()) {
    show_errors({problem});
    return;
  }
  if (!model_.has_edits()) {  // an apply resets the engine's lock state for nothing
    if (host_.status) host_.status("No lock changes to apply");
    close();
    return;
  }
  const std::string json_reject = model_.build_locks_json("reject");
  const std::string json_cur_reject = model_.build_current_node_locks_json("reject");
  const std::string json_cls = model_.build_locks_json("apply_to_class");
  const std::string existing_iso = model_.existing_isomorphism();
  const gs::api::NodeView before = model_.node();
  pending_locks_json_ = json_reject;
  ws_->remember_unlocked_values();  // MC18: the exploit's value compares against the values from before the locks
  busy_ = true;
  ++in_flight_;
  push_header_and_status();

  const uint64_t gen = ++op_gen_;
  const uint64_t build_gen = ws_->job().build_generation();
  const std::weak_ptr<bool> alive = alive_;
  worker_.submit([this, alive, job, json_reject, json_cur_reject, json_cls, existing_iso, before, gen, build_gen] {
    struct SaveOutcome {
      enum class Kind { kApplied, kConflicts, kErrors } kind = Kind::kErrors;
      gs::api::LockResult chk;
      gs::api::LockResult cls_chk;
      gs::api::LockResult app;
      std::string applied_json;
      std::vector<std::string> errors;
    };
    SaveOutcome out;
    out.chk = job->check_locks(json_reject);
    if (!out.chk.errors.empty()) {
      out.kind = SaveOutcome::Kind::kErrors;
      for (const auto& e : out.chk.errors)
        out.errors.push_back((e.lock >= 0 ? "Entry " + std::to_string(e.lock) : std::string("Document")) +
                             (e.status.location.empty() ? "" : " (" + e.status.location + ")") + ": " +
                             e.status.message);
    } else if (!out.chk.conflicts.empty()) {
      // M6: if prior nodes already accepted apply_to_class and this node alone introduces no conflict under
      // "reject", preserve apply_to_class without re-prompting for unrelated nodes.
      bool auto_apply_class = false;
      if (existing_iso == "apply_to_class") {
        const gs::api::LockResult cur_chk = job->check_locks(json_cur_reject);
        if (cur_chk.status.ok() && cur_chk.conflicts.empty() && cur_chk.errors.empty()) {
          out.cls_chk = job->check_locks(json_cls);
          if (out.cls_chk.status.ok() && out.cls_chk.errors.empty()) auto_apply_class = true;
        }
      }
      if (auto_apply_class) {
        out.kind = SaveOutcome::Kind::kApplied;
        out.app = job->apply_locks(json_cls);
        if (out.app.applied) out.applied_json = job->get_locks();
      } else {
        out.kind = SaveOutcome::Kind::kConflicts;
        out.cls_chk = job->check_locks(json_cls);
      }
    } else if (!out.chk.status.ok()) {
      out.kind = SaveOutcome::Kind::kErrors;
      out.errors.push_back(out.chk.status.message);
    } else {
      out.kind = SaveOutcome::Kind::kApplied;
      out.app = job->apply_locks(json_reject);
      if (out.app.applied) out.applied_json = job->get_locks();
    }

    slint::invoke_from_event_loop([this, alive, gen, build_gen, before, out = std::move(out)] {
      if (alive.expired()) return;
      --in_flight_;
      if (!ws_) return;
      const bool current = model_.is_open() && gen == op_gen_;  // see clear_tree_locks
      if (current) busy_ = false;
      if (ws_->job().build_generation() != build_gen) {
        if (current) push_header_and_status();
        return;
      }
      if (out.kind == SaveOutcome::Kind::kApplied) {
        ws_->on_locks_applied(out.app, out.applied_json, &before);
        if (out.app.status.ok() && host_.locks_applied) host_.locks_applied();
      } else {
        // MC18: nothing was applied (errors, or conflicts the sheet may cancel): the baseline taken for this Save
        // would go stale; the conflict sheet's class apply takes a fresh one.
        ws_->forget_unapplied_unlocked_values();
      }
      if (!current) return;
      if (out.kind == SaveOutcome::Kind::kErrors) {
        push_header_and_status();
        show_errors(out.errors);
        if (host_.emit) host_.emit("nodelock-errors:" + std::to_string(out.errors.size()));
        return;
      }
      if (out.kind == SaveOutcome::Kind::kConflicts) {
        push_header_and_status();
        show_conflicts(out.chk, out.cls_chk);
        return;
      }
      if (!out.app.status.ok()) {
        push_header_and_status();
        show_errors({out.app.status.message});
        return;
      }
      if (host_.emit) host_.emit("nodelock-saved");
      close();
    });
  });
}

void NodeLockController::trigger_conflict_apply_class() {
  if (!ws_ || !model_.is_open() || !conflict_can_apply_class_ || busy_) return;
  const auto job = ws_->job().job_handle();
  if (!job) {
    show_errors({"Build the tree first"});
    return;
  }
  const std::string json = model_.build_locks_json("apply_to_class");
  const gs::api::NodeView before = model_.node();
  conflict_open_ = false;
  if (window_) (*window_)->set_conflict_open(false);
  ws_->remember_unlocked_values();
  busy_ = true;
  ++in_flight_;
  push_header_and_status();

  const uint64_t gen = ++op_gen_;
  const uint64_t build_gen = ws_->job().build_generation();
  const std::weak_ptr<bool> alive = alive_;
  worker_.submit([this, alive, job, json, before, gen, build_gen] {
    gs::api::LockResult app = job->apply_locks(json);
    std::string applied_json = app.applied ? job->get_locks() : std::string{};
    slint::invoke_from_event_loop([this, alive, gen, build_gen, before, app = std::move(app),
                                   applied_json = std::move(applied_json)] {
      if (alive.expired()) return;
      --in_flight_;
      if (!ws_) return;
      const bool current = model_.is_open() && gen == op_gen_;  // see clear_tree_locks
      if (current) busy_ = false;
      if (ws_->job().build_generation() != build_gen) {
        if (current) push_header_and_status();
        return;
      }
      ws_->on_locks_applied(app, applied_json, &before);
      if (app.status.ok() && host_.locks_applied) host_.locks_applied();
      if (!current) return;
      if (!app.status.ok()) {
        push_header_and_status();
        show_errors({app.status.message});
        return;
      }
      if (host_.emit) host_.emit("nodelock-saved-class");
      close();
    });
  });
}

void NodeLockController::trigger_conflict_rebuild() {
  if (!ws_ || !model_.is_open() || !conflict_can_rebuild_) return;
  const std::string json = pending_locks_json_.empty() ? model_.build_locks_json("reject") : pending_locks_json_;
  conflict_open_ = false;
  if (window_) (*window_)->set_conflict_open(false);
  if (host_.emit) host_.emit("nodelock-rebuild-no-iso");
  close();
  if (host_.rebuild_without_isomorphism) host_.rebuild_without_isomorphism(json);
}

void NodeLockController::trigger_conflict_cancel() {
  conflict_open_ = false;
  if (window_) (*window_)->set_conflict_open(false);
  if (host_.emit) host_.emit("nodelock-conflict-cancel");
}

void NodeLockController::clear_tree_locks() {
  if (!ws_ || !model_.is_open() || !model_.can_save() || busy_) return;
  const auto job = ws_->job().job_handle();
  if (!job) {
    show_errors({"Build the tree first"});
    return;
  }
  busy_ = true;
  ++in_flight_;
  push_header_and_status();
  const uint64_t gen = ++op_gen_;
  const uint64_t build_gen = ws_->job().build_generation();
  const std::weak_ptr<bool> alive = alive_;
  worker_.submit([this, alive, job, gen, build_gen] {
    const gs::api::Status st = job->clear_locks();
    slint::invoke_from_event_loop([this, alive, gen, build_gen, st] {
      if (alive.expired()) return;
      --in_flight_;
      if (!ws_) return;
      // The engine's locks changed whatever happened to the window meanwhile (Cancel, close, reopen): the
      // Workspace always hears about it; only the window's own follow-up needs the window to be current.
      const bool current = model_.is_open() && gen == op_gen_;
      if (current) busy_ = false;
      if (ws_->job().build_generation() != build_gen) {
        if (current) push_header_and_status();
        return;
      }
      ws_->on_locks_cleared(st);
      if (st.ok() && host_.locks_applied) host_.locks_applied();
      if (!current) return;
      if (!st.ok()) {
        show_errors({st.message});
        push_header_and_status();
        return;
      }
      if (host_.status) host_.status("Cleared all node locks in the tree");
      close();
    });
  });
}

}  // namespace isolver
