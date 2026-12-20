#include "runouts_controller.hpp"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <vector>

#include "adapters.hpp"
#include "app.hpp"
#include "app/cards.hpp"
#include "app/line_view.hpp"
#include "app/palette.hpp"
#include "browser_nav.hpp"
#include "document.hpp"

namespace isolver {

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

std::shared_ptr<slint::VectorModel<GridBandData>> make_bands(const std::vector<gs::app::GridBand>& bands) {
  auto m = std::make_shared<slint::VectorModel<GridBandData>>();
  for (const auto& b : bands) {
    GridBandData d{};
    d.x0 = float(b.x0);
    d.x1 = float(b.x1);
    d.color = to_slint(b.color);
    m->push_back(d);
  }
  return m;
}

RunoutCellData to_slint_cell(const gs::app::RunoutCell& c) {
  RunoutCellData d{};
  d.card = c.card;
  d.col = c.col;
  d.row = c.row;
  d.label = ss(c.label);
  d.value_text = ss(c.value_text);
  d.detail = ss(c.detail);
  d.path = ss(c.path);
  d.available = c.available;
  d.isomorphic = c.isomorphic;
  d.current = c.current;
  d.matched = c.matched;
  d.background = to_slint(c.background);
  d.text_color = to_slint(c.text_color);
  d.suit_color = to_slint(c.suit_color);
  d.bands = make_bands(c.bands);
  return d;
}

RunoutTableRowData to_slint_table_row(const gs::app::RunoutTableRow& r) {
  RunoutTableRowData d{};
  d.label = ss(r.label);
  d.path = ss(r.path);
  d.is_average = r.is_average;
  d.current = r.current;
  d.suit_color = to_slint(r.suit_color);
  auto vals = std::make_shared<slint::VectorModel<slint::SharedString>>();
  for (const auto& v : r.values) vals->push_back(ss(v));
  d.values = std::move(vals);
  return d;
}

const gs::app::RunoutMetricChoice& resolve_metric(const std::vector<gs::app::RunoutMetricChoice>& choices,
                                                  std::string& id) {
  for (const auto& c : choices) {
    if (c.id == id) return c;
  }
  if (!choices.empty()) {
    id = choices.front().id;
    return choices.front();
  }
  static const gs::app::RunoutMetricChoice kFallback{"strategy", "Strategy", "Strat",
                                                     gs::app::RunoutMetricKind::kStrategy, 0, false, false};
  id = kFallback.id;
  return kFallback;
}

uint32_t metric_fields(const std::vector<gs::app::RunoutMetricChoice>& choices, const std::string& id) {
  for (const auto& c : choices) {
    if (c.id == id) {
      uint32_t f = gs::api::kStrategy;
      if (c.needs_values) f |= gs::api::kValues;
      if (c.needs_equity) f |= gs::api::kEquity;
      return f;
    }
  }
  uint32_t f = gs::api::kStrategy;
  if (id.starts_with("ev:")) f |= gs::api::kValues;
  if (id.starts_with("eq:")) f |= gs::api::kEquity;
  return f;
}

std::vector<int32_t> board_before_chance(const gs::api::NodeView& node, std::string_view current_path,
                                         std::string_view chance_path) {
  // Flop board = current node's board minus all cards dealt along current_path,
  // then re-append cards dealt along chance_path (strictly before the D* step).
  const auto cur_deals = gs::app::deal_steps(current_path);
  std::vector<int32_t> flop;
  for (int32_t card : node.header.board) {
    bool is_dealt = false;
    for (const auto& d : cur_deals) {  // UA1: a flop step deals three cards
      if (std::find(d.cards.begin(), d.cards.end(), card) != d.cards.end()) {
        is_dealt = true;
        break;
      }
    }
    if (!is_dealt) flop.push_back(card);
  }
  const auto prefix_deals = gs::app::deal_steps(chance_path);
  for (const auto& d : prefix_deals)
    for (const int c : d.cards)
      if (std::find(flop.begin(), flop.end(), c) == flop.end()) flop.push_back(c);
  return flop;
}

std::string street_title(gs::api::Street s) {
  switch (s) {
    case gs::api::Street::kTurn: return "Turn";
    case gs::api::Street::kRiver: return "River";
    case gs::api::Street::kFlop: return "Flop";
    case gs::api::Street::kPreflop: return "Preflop";
  }
  return "Runouts";
}

std::string seat_name(const gs::api::Seat& s) {
  return !s.role.empty() ? s.role : s.id;
}

}  // namespace

RunoutsController::RunoutsController(App& app, Document& doc, gs::app::Workspace& ws)
    : app_(app),
      doc_(doc),
      ws_(&ws),
      browser_runouts_([](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); }),
      window_runouts_([](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); }),
      picker_runouts_([](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); }),
      runout_box_rows_(std::make_shared<slint::VectorModel<FreqBoxRowData>>()),
      runout_box_mix_(std::make_shared<slint::VectorModel<GridBandData>>()),
      strip_metric_labels_(std::make_shared<slint::VectorModel<slint::SharedString>>()),
      strip_cards_(std::make_shared<slint::VectorModel<RunoutStripCardData>>()),
      win_metrics_(std::make_shared<slint::VectorModel<RunoutMetricData>>()),
      win_cells_(std::make_shared<slint::VectorModel<RunoutCellData>>()),
      win_suit_avgs_(std::make_shared<slint::VectorModel<RunoutCellData>>()),
      win_suit_colors_(std::make_shared<slint::VectorModel<slint::Color>>()),
      win_legend_stops_(std::make_shared<slint::VectorModel<slint::Color>>()),
      win_highest_(std::make_shared<slint::VectorModel<RunoutShortlistData>>()),
      win_lowest_(std::make_shared<slint::VectorModel<RunoutShortlistData>>()),
      win_table_cols_(std::make_shared<slint::VectorModel<slint::SharedString>>()),
      win_table_tips_(std::make_shared<slint::VectorModel<slint::SharedString>>()),
      window_focus_([](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); }),
      win_table_rows_(std::make_shared<slint::VectorModel<RunoutTableRowData>>()),
      pick_metric_labels_(std::make_shared<slint::VectorModel<slint::SharedString>>()),
      pick_metric_colors_(std::make_shared<slint::VectorModel<slint::Color>>()),
      pick_metric_text_colors_(std::make_shared<slint::VectorModel<slint::Color>>()),
      pick_metric_values_(std::make_shared<slint::VectorModel<slint::SharedString>>()) {
  browser_runouts_.on_changed = [this] {
    if (!ws_) return;
    apply_browser_box();
    apply_strip();
    if (!picker_chance_path_.empty() && picker_ctx_.tpl && browser_ctx_.tpl &&
        browser_ctx_.tpl->template_path == picker_ctx_.tpl->template_path) {
      apply_picker();
    }
  };
  window_runouts_.on_changed = [this] {
    if (!ws_) return;
    request_focus();  // PL7e: a new report (or none) restarts (or drops) the focus queries
    apply_window();
  };
  picker_runouts_.on_changed = [this] {
    if (!ws_) return;
    apply_picker();
  };
  window_focus_.on_changed = [this] {
    if (!ws_) return;
    apply_window();
  };
  doc_.views().on_focus_offer_changed = [this] { sync_focus_offer(); };
  bind_browser_bridges();
}

RunoutsController::~RunoutsController() {
  *alive_ = false;
  browser_runouts_.on_changed = nullptr;
  window_runouts_.on_changed = nullptr;
  picker_runouts_.on_changed = nullptr;
  window_focus_.on_changed = nullptr;
  doc_.views().on_focus_offer_changed = nullptr;
  unbind_browser_bridges();
  unbind_window();
  // Defer dropping ComponentHandle<RunoutsWindow> via the event loop (Slint 1.19.1 timer safety).
  if (win_) {
    (*win_)->hide();
    auto w = std::move(*win_);
    win_.reset();
    slint::invoke_from_event_loop([w = std::move(w)] {});
  }
}

void RunoutsController::detach() {
  *alive_ = false;
  browser_runouts_.on_changed = nullptr;
  window_runouts_.on_changed = nullptr;
  picker_runouts_.on_changed = nullptr;
  window_focus_.on_changed = nullptr;
  doc_.views().on_focus_offer_changed = nullptr;
  browser_runouts_.clear();
  window_runouts_.clear();
  picker_runouts_.clear();
  window_focus_.clear();
  focus_on_ = false;
  ws_ = nullptr;
  unbind_browser_bridges();
  unbind_window();
  hide();
}

void RunoutsController::bind_browser_bridges() {
  auto& vb = doc_.window()->global<ViewsBridge>();
  vb.set_runout_box_rows(runout_box_rows_);
  vb.set_runout_box_mix(runout_box_mix_);
  vb.set_strip_metric_labels(strip_metric_labels_);
  vb.set_strip_cards(strip_cards_);

  vb.on_runout_box_clicked([this] {
    if (!ws_ || !ws_->supports_runouts()) return;
    doc_.emit("runouts:box-clicked");
    show();
  });
  vb.on_strip_metric_changed([this](int idx) {
    if (!ws_) return;
    if (idx >= 0 && size_t(idx) < strip_choices_.size()) {
      strip_metric_id_ = strip_choices_[size_t(idx)].id;
      doc_.emit("runouts:strip-metric:" + strip_metric_id_);
      request_browser(false);
      apply_strip();
    }
  });
  vb.on_strip_sort_toggled([this] {
    if (!ws_) return;
    strip_sort_by_value_ = !strip_sort_by_value_;
    doc_.emit(std::string("runouts:strip-sort:") + (strip_sort_by_value_ ? "value" : "rank"));
    apply_strip();
  });
  vb.on_strip_card_clicked([this](slint::SharedString path) {
    if (!ws_) return;
    const std::string p(path);
    doc_.emit("runouts:strip-card:" + p);
    navigate_to_runout(p);
  });

  auto& nav = doc_.window()->global<BrowserNav>();
  pick_metric_labels_->set_vector({ss("Off")});
  nav.set_pick_metric_labels(pick_metric_labels_);
  nav.set_pick_metric_colors(pick_metric_colors_);
  nav.set_pick_metric_text_colors(pick_metric_text_colors_);
  nav.set_pick_metric_values(pick_metric_values_);
  nav.set_pick_metric_available(false);
  nav.set_pick_show_metric(false);
  nav.set_pick_metric_index(0);

  nav.on_pick_metric_changed([this](int idx) {
    if (!ws_) return;
    picker_metric_index_ = std::max(0, idx);
    if (picker_metric_index_ == 0) {
      picker_metric_id_.clear();
      doc_.emit("runouts:picker-metric:off");
    } else if (size_t(picker_metric_index_ - 1) < picker_choices_.size()) {
      picker_metric_id_ = picker_choices_[size_t(picker_metric_index_ - 1)].id;
      doc_.emit("runouts:picker-metric:" + picker_metric_id_);
      request_picker(false);
    }
    apply_picker();
  });
}

void RunoutsController::unbind_browser_bridges() {
  auto& vb = doc_.window()->global<ViewsBridge>();
  vb.on_runout_box_clicked([] {});
  vb.on_strip_metric_changed([](int) {});
  vb.on_strip_sort_toggled([] {});
  vb.on_strip_card_clicked([](slint::SharedString) {});

  auto& nav = doc_.window()->global<BrowserNav>();
  nav.on_pick_metric_changed([](int) {});
}

void RunoutsController::ensure_window() {
  if (win_) return;
  win_ = RunoutsWindow::create();
  std::weak_ptr<bool> alive = alive_;
  app_.attach_runouts_menus(**win_, [this, alive] {
    if (alive.lock()) hide();
  });
  bind_window();
}

void RunoutsController::bind_window() {
  if (!win_) return;
  auto& w = **win_;
  w.set_metrics(win_metrics_);
  w.set_cells(win_cells_);
  w.set_suit_averages(win_suit_avgs_);
  w.set_suit_colors(win_suit_colors_);
  w.set_legend_stops(win_legend_stops_);
  w.set_highest_cards(win_highest_);
  w.set_lowest_cards(win_lowest_);
  w.set_table_columns(win_table_cols_);
  w.set_table_column_tips(win_table_tips_);
  w.set_table_rows(win_table_rows_);

  w.window().on_close_requested([this] {
    visible_ = false;
    doc_.emit("runouts:close");
    return slint::CloseRequestResponse::HideWindow;
  });
  w.on_close_requested([this] {
    doc_.emit("runouts:close");
    hide();
  });
  w.on_metric_selected([this](slint::SharedString id) {
    if (!ws_) return;
    window_metric_id_ = std::string(id);
    doc_.emit("runouts:metric:" + window_metric_id_);
    request_window(false);
    apply_window();
  });
  w.on_filter_tag_toggled([this](int bit) {
    if (!ws_) return;
    window_filter_.required_tags ^= uint8_t(bit & 0xff);
    doc_.emit("runouts:filter-tags:" + std::to_string(int(window_filter_.required_tags)));
    apply_window();
  });
  w.on_filter_text_changed([this](slint::SharedString text) {
    if (!ws_) return;
    window_filter_.text = std::string(text);
    doc_.emit("runouts:filter-text:" + window_filter_.text);
    apply_window();
  });
  w.on_filter_cleared([this] {
    if (!ws_) return;
    window_filter_ = {};
    if (win_) (*win_)->set_filter_text(ss(""));
    doc_.emit("runouts:filter-clear");
    apply_window();
  });
  w.on_card_clicked([this](slint::SharedString path) {
    if (!ws_) return;
    const std::string p(path);
    doc_.emit("runouts:card-clicked:" + p);
    navigate_to_runout(p);
  });
  w.on_table_sort_requested([this](int col) {
    if (!ws_) return;
    if (col == table_sort_col_)
      table_sort_desc_ = !table_sort_desc_;
    else {
      table_sort_col_ = col;
      table_sort_desc_ = true;
    }
    doc_.emit("runouts:table-sort:" + std::to_string(table_sort_col_) + (table_sort_desc_ ? "-" : "+"));
    apply_window();
  });
  w.on_copy_table_requested([this] {
    if (!ws_ || cached_table_tsv_.empty()) return;
    doc_.emit("runouts:copy-table");
    doc_.copy_text(cached_table_tsv_, "runout table");
  });
  w.on_follow_toggled([this](bool on) {
    if (!ws_) return;
    follow_browser_ = on;
    doc_.emit(std::string("runouts:follow:") + (on ? "on" : "off"));
    if (follow_browser_) {
      window_ctx_ = browser_context();
      request_window(false);
    }
    apply_window();
  });
  w.on_refresh_requested([this] {
    if (!ws_) return;
    doc_.emit("runouts:refresh");
    if (follow_browser_) window_ctx_ = browser_context();
    request_window(true);
    request_browser(true);
    apply_window();
  });
  w.on_tab_changed([this](int tab) {
    active_tab_ = tab;
    doc_.emit("runouts:tab:" + std::to_string(tab));
    request_window(false);
    apply_window();
  });
  w.on_focus_toggled([this] { toggle_focus(); });
}

void RunoutsController::unbind_window() {
  if (!win_) return;
  auto& w = **win_;
  w.global<AppMenu>().on_command([](slint::SharedString) {});
  w.window().on_close_requested([] { return slint::CloseRequestResponse::HideWindow; });
  w.on_metric_selected([](slint::SharedString) {});
  w.on_filter_tag_toggled([](int) {});
  w.on_filter_text_changed([](slint::SharedString) {});
  w.on_filter_cleared([] {});
  w.on_card_clicked([](slint::SharedString) {});
  w.on_table_sort_requested([](int) {});
  w.on_copy_table_requested([] {});
  w.on_follow_toggled([](bool) {});
  w.on_refresh_requested([] {});
  w.on_tab_changed([](int) {});
  w.on_focus_toggled([] {});
  w.on_close_requested([] {});
}

void RunoutsController::show() {
  if (!ws_ || !ws_->supports_runouts()) return;
  ensure_window();
  auto& w = **win_;
  app_.push_theme_to_window(w, app_.settings());
  visible_ = true;
  if (follow_browser_ || !window_ctx_.tpl) {
    window_ctx_ = browser_context();
  }
  w.set_follow_browser(follow_browser_);
  w.set_active_tab(active_tab_);
  request_window(false);
  apply_window();
  w.show();
  w.invoke_focus_window();
  doc_.emit("runouts:shown");
}

void RunoutsController::hide() {
  visible_ = false;
  if (win_) (*win_)->hide();
}

// ---- PL7e: group focus (pl7e.md §3) ------------------------------------------------------------------------

void RunoutsController::sync_focus_offer() {
  if (!ws_) return;
  focus_offer_ = doc_.views().runout_focus_offer();
  apply_window();
}

void RunoutsController::toggle_focus() {
  if (!ws_) return;
  if (focus_on_) {
    focus_on_ = false;
    focus_target_ = {};
    window_focus_.clear();
    doc_.emit("runouts:focus:off");
  } else {
    focus_offer_ = doc_.views().runout_focus_offer();
    if (!focus_offer_.valid()) return;
    // Latched: the Browser drops a PLO pin on navigation (a click on a runout card), the focus stays.
    focus_on_ = true;
    focus_target_ = focus_offer_;
    doc_.emit("runouts:focus:on:" + focus_target_.label);
    request_focus();
  }
  apply_window();
}

void RunoutsController::request_focus() {
  if (!ws_ || !focus_on_ || !window_ctx_.tpl) {
    window_focus_.clear();
    return;
  }
  const auto rep = window_runouts_.report();
  const auto src = ws_->browser().source();
  if (!src || !rep || !rep->status.ok() || rep->template_path != window_ctx_.tpl->template_path) {
    window_focus_.clear();
    return;
  }
  window_focus_.request(src, rep, focus_target_, window_runouts_.report_fields());
}

void RunoutsController::apply_settings() {
  if (!ws_) return;
  if (win_) app_.push_theme_to_window(**win_, app_.settings());
  apply_browser_box();
  apply_strip();
  apply_window();
  apply_picker();
}

std::string RunoutsController::stale_marker(const gs::api::RunoutReport& rep) const {
  // While solving, Box #2 and the strip re-query only when the template changes (ui_u10.md §2): say which
  // iteration they show once the solve has moved past it.
  if (!ws_ || ws_->browse_mode() || ws_->job().state() != gs::api::JobState::kRunning || rep.iteration == 0)
    return {};
  if (ws_->job().progress().iteration <= rep.iteration) return {};
  return " · @ it " + std::to_string(rep.iteration);
}

uint64_t RunoutsController::current_cache_key() const {
  if (!ws_) return 0;
  if (ws_->browse_mode()) return 1;
  const auto& pr = ws_->job().progress();
  const uint64_t iter = uint64_t(pr.iteration);
  const uint64_t val_iter = uint64_t(pr.values_iteration);
  // A node lock changes the strategy without moving the iteration: its generation is part of the key.
  return (iter << 32) ^ val_iter ^ (uint64_t(ws_->job().state()) << 56) ^ (ws_->locks_generation() << 44);
}

RunoutsController::ContextInfo RunoutsController::browser_context() const {
  ContextInfo ctx;
  if (!ws_) return ctx;
  const auto* snap = ws_->browser().snapshot();
  if (!snap) return ctx;
  const auto& node = snap->node();
  ctx.tpl = gs::app::runout_template_for(node.header.path, node.header.kind);
  ctx.pot = node.header.pot;
  if (ctx.tpl) {
    ctx.board_before_deal = board_before_chance(node, node.header.path, ctx.tpl->chance_path);
  }
  return ctx;
}

RunoutsController::ContextInfo RunoutsController::picker_context(const std::string& chance_path,
                                                                 int current_card) const {
  ContextInfo ctx;
  if (!ws_ || chance_path.empty()) return ctx;
  gs::app::RunoutTemplate tpl;
  tpl.chance_path = chance_path;
  tpl.template_path = (chance_path == "-" || chance_path.empty()) ? "D*" : (chance_path + "/D*");
  tpl.current_card = current_card;
  ctx.tpl = tpl;
  if (const auto* snap = ws_->browser().snapshot()) {
    ctx.pot = snap->node().header.pot;
    if (snap->nav) {
      for (const auto& h : snap->nav->line) {
        if (h.path == chance_path) {
          ctx.pot = h.pot;
          break;
        }
      }
    }
    ctx.board_before_deal = board_before_chance(snap->node(), snap->node().header.path, chance_path);
  }
  return ctx;
}

gs::app::RunoutGridOptions RunoutsController::make_grid_options(const gs::app::RunoutMetricChoice& metric,
                                                                const gs::app::RunoutFilter& filter,
                                                                const std::vector<int32_t>& board, int current_card,
                                                                double pot) const {
  const auto& s = app_.settings();
  gs::app::RunoutGridOptions opts;
  opts.metric = metric;
  opts.filter = filter;
  opts.board = board;
  opts.current_card = current_card;
  opts.pot = pot;
  opts.format = ws_->browser().number_format();
  opts.palette = s.action_palette();
  opts.band_order = s.appearance.band_order;
  opts.four_colour_deck = s.appearance.four_colour_deck;
  opts.theme = s.appearance.ui_theme();
  return opts;
}

void RunoutsController::sync_from_browser(bool force) {
  if (!ws_) return;
  const auto src = ws_->browser().source();
  const gs::api::Solution* raw_src = src.get();
  const bool source_changed = raw_src != last_source_;
  last_source_ = raw_src;

  const bool running = !ws_->browse_mode() && ws_->job().state() == gs::api::JobState::kRunning;
  const bool stopped_now = last_running_ && !running;
  last_running_ = running;

  const bool strip_on = ws_->browser().view().runout_strip;
  const bool strip_enabled_now = strip_on && !last_strip_on_;
  last_strip_on_ = strip_on;

  if (source_changed) {
    window_ctx_ = {};
    window_runouts_.clear();
    picker_ctx_ = {};
    picker_runouts_.clear();
    focus_on_ = false;  // PL7e: a group of another solution means nothing here
    focus_target_ = {};
    window_focus_.clear();
  }

  if (!src || !ws_->supports_runouts()) {
    browser_ctx_ = {};
    browser_runouts_.clear();
    if (follow_browser_ || source_changed) {
      window_ctx_ = {};
      window_runouts_.clear();
    }
    apply_browser_box();
    apply_strip();
    apply_window();
    if (!picker_chance_path_.empty()) apply_picker();
    return;
  }

  const ContextInfo prev_browser = browser_ctx_;
  browser_ctx_ = browser_context();
  const bool browser_tpl_changed = browser_ctx_.tpl != prev_browser.tpl;

  // Throttle while solving: do not re-query Solution::runouts() on passive 10 Hz live ticks when the
  // template has not changed. Re-query immediately on template/source change, strip enable, solve stop,
  // or explicit force.
  const bool should_query_browser = force || source_changed || stopped_now || browser_tpl_changed ||
                                    strip_enabled_now || (!running && browser_ctx_.tpl.has_value());
  if (should_query_browser) {
    request_browser(force);
  } else {
    // Even if we skip re-querying during live solve ticks, refresh current-card highlight & strip state.
    apply_browser_box();
    apply_strip();
  }

  if (visible_) {
    const ContextInfo prev_win = window_ctx_;
    if (follow_browser_ || source_changed || !window_ctx_.tpl) {
      window_ctx_ = browser_ctx_;
    } else if (window_ctx_.tpl && browser_ctx_.tpl &&
               window_ctx_.tpl->template_path == browser_ctx_.tpl->template_path) {
      window_ctx_.tpl->current_card = browser_ctx_.tpl->current_card;
    }
    const bool win_tpl_changed = window_ctx_.tpl != prev_win.tpl;
    if (force || source_changed || stopped_now || win_tpl_changed || !running) {
      request_window(force);
    } else {
      apply_window();
    }
  }

  if (!picker_chance_path_.empty()) {
    apply_picker();
  }
}

void RunoutsController::request_browser(bool force) {
  if (!ws_ || !ws_->supports_runouts() || !browser_ctx_.tpl) {
    browser_runouts_.clear();
    apply_browser_box();
    apply_strip();
    return;
  }
  const auto src = ws_->browser().source();
  if (!src) return;
  const bool strip_on = ws_->browser().view().runout_strip;
  uint32_t fields = gs::api::kStrategy;
  if (strip_on) fields |= metric_fields(strip_choices_, strip_metric_id_);
  const bool running = !ws_->browse_mode() && ws_->job().state() == gs::api::JobState::kRunning;
  const uint64_t key = running ? 0 : current_cache_key();
  browser_runouts_.request(src, browser_ctx_.tpl->template_path, fields, key, /*allow_stale_values=*/!force, force);
  apply_browser_box();
  apply_strip();
}

void RunoutsController::request_window(bool force) {
  if (!ws_ || !ws_->supports_runouts() || !window_ctx_.tpl) {
    window_runouts_.clear();
    apply_window();
    return;
  }
  const auto src = ws_->browser().source();
  if (!src) return;
  const uint32_t fields = (active_tab_ == 1)
                              ? (gs::api::kStrategy | gs::api::kValues | gs::api::kEquity)
                              : metric_fields(window_choices_, window_metric_id_);
  const bool running = !ws_->browse_mode() && ws_->job().state() == gs::api::JobState::kRunning;
  const uint64_t key = running ? 0 : current_cache_key();
  window_runouts_.request(src, window_ctx_.tpl->template_path, fields, key, /*allow_stale_values=*/!force, force);
  apply_window();
}

void RunoutsController::sync_picker() {
  if (!ws_) return;
  auto& nav = doc_.window()->global<BrowserNav>();
  const auto* pick = ws_->browser().chance_pick();
  if (!pick || !ws_->supports_runouts()) {
    const bool was_open = !picker_chance_path_.empty();
    picker_chance_path_.clear();
    picker_current_card_ = -1;
    picker_ctx_ = {};
    picker_metric_index_ = 0;
    picker_metric_id_.clear();
    picker_choices_.clear();
    nav.set_pick_metric_available(false);
    nav.set_pick_show_metric(false);
    nav.set_pick_metric_loading(false);
    nav.set_pick_metric_index(0);
    if (was_open && doc_.nav_) doc_.nav_->set_pick_description_suffixes({});
    return;
  }

  nav.set_pick_metric_available(true);
  const bool path_changed = (pick->chance_path != picker_chance_path_);
  picker_chance_path_ = pick->chance_path;
  picker_current_card_ = pick->current;
  picker_ctx_ = picker_context(pick->chance_path, pick->current);

  if (path_changed) {
    // Card-picker colouring is off by default whenever a chance picker opens (gui.md §2.8, §2.14).
    picker_metric_index_ = 0;
    picker_metric_id_.clear();
    nav.set_pick_metric_index(0);
    nav.set_pick_show_metric(false);
    // Request lightweight kStrategy so the dropdown immediately lists real actions + per-seat metrics.
    request_picker(false);
  }
  apply_picker();
}

void RunoutsController::request_picker(bool force) {
  if (!ws_ || !ws_->supports_runouts() || !picker_ctx_.tpl) return;
  const auto src = ws_->browser().source();
  if (!src) return;
  uint32_t fields = gs::api::kStrategy;
  if (picker_metric_index_ > 0) fields |= metric_fields(picker_choices_, picker_metric_id_);
  const bool running = !ws_->browse_mode() && ws_->job().state() == gs::api::JobState::kRunning;
  const uint64_t key = running ? 0 : current_cache_key();
  // Reuse browser_runouts_ report if it already covers the exact cached template and fields.
  const auto brep = browser_runouts_.report();
  if (!force && brep && brep->status.ok() && brep->template_path == picker_ctx_.tpl->template_path &&
      (browser_runouts_.report_fields() & fields) == fields) {
    return;
  }
  picker_runouts_.request(src, picker_ctx_.tpl->template_path, fields, key, /*allow_stale_values=*/!force, force);
}

void RunoutsController::apply_browser_box() {
  if (!ws_) return;
  auto& vb = doc_.window()->global<ViewsBridge>();
  vb.set_runout_box_loading(browser_runouts_.loading());

  if (!ws_->supports_runouts() || !browser_ctx_.tpl) {
    vb.set_runout_box_has_data(false);
    vb.set_runout_box_subtitle(ss(""));
    vb.set_runout_box_note(ss("Navigate to a chance or turn / river node"));
    runout_box_rows_->clear();
    runout_box_mix_->clear();
    return;
  }

  const auto rep = browser_runouts_.report();
  if (!rep || !rep->status.ok() || rep->template_path != browser_ctx_.tpl->template_path) {
    vb.set_runout_box_has_data(false);
    vb.set_runout_box_subtitle(ss(""));
    vb.set_runout_box_note(ss(browser_runouts_.loading()
                                  ? "Computing runouts…"
                                  : (!browser_runouts_.error().ok() ? browser_runouts_.error().message
                                                                    : "No runout frequencies at this node")));
    runout_box_rows_->clear();
    runout_box_mix_->clear();
    return;
  }

  const auto& s = app_.settings();
  const gs::app::FreqBoxModel box =
      gs::app::runout_avg_frequencies(*rep, ws_->browser().number_format(), s.action_palette(), s.appearance.band_order);
  vb.set_runout_box_subtitle(ss(box.subtitle + stale_marker(*rep)));
  vb.set_runout_box_note(ss(box.note));
  vb.set_runout_box_has_data(box.has_data);

  std::vector<FreqBoxRowData> rows;
  rows.reserve(box.rows.size());
  for (const auto& r : box.rows) {
    FreqBoxRowData d{};
    d.label = ss(r.label);
    d.short_label = ss(r.short_label);
    d.freq_text = ss(r.freq_text);
    d.delta_text = ss(r.delta_text);
    d.tip = ss(r.tip);
    d.color = to_slint(r.color);
    rows.push_back(std::move(d));
  }
  runout_box_rows_->set_vector(rows);

  std::vector<GridBandData> mix;
  mix.reserve(box.mix.size());
  for (const auto& b : box.mix) {
    GridBandData d{};
    d.x0 = float(b.x0);
    d.x1 = float(b.x1);
    d.color = to_slint(b.color);
    mix.push_back(d);
  }
  runout_box_mix_->set_vector(mix);
}

void RunoutsController::apply_strip() {
  if (!ws_) return;
  auto& vb = doc_.window()->global<ViewsBridge>();
  const bool strip_on = ws_->browser().view().runout_strip && ws_->supports_runouts();
  vb.set_strip_loading(browser_runouts_.loading());
  vb.set_strip_sort_by_value(strip_sort_by_value_);
  if (!strip_on) return;

  if (!browser_ctx_.tpl) {
    vb.set_strip_has_data(false);
    vb.set_strip_summary(ss(""));
    vb.set_strip_empty_text(ss("Navigate to a chance node or a turn / river card to inspect runouts"));
    strip_cards_->clear();
    return;
  }

  const auto rep = browser_runouts_.report();
  if (!rep || !rep->status.ok() || rep->template_path != browser_ctx_.tpl->template_path) {
    vb.set_strip_has_data(false);
    vb.set_strip_summary(ss(""));
    vb.set_strip_empty_text(ss(browser_runouts_.loading()
                                   ? "Computing runouts…"
                                   : (!browser_runouts_.error().ok() ? browser_runouts_.error().message
                                                                     : "No runouts available")));
    strip_cards_->clear();
    return;
  }

  const auto& s = app_.settings();
  strip_choices_ = gs::app::runout_metric_choices(*rep, ws_->browser().number_format(), s.appearance.band_order);
  const auto& metric = resolve_metric(strip_choices_, strip_metric_id_);

  std::vector<slint::SharedString> labels;
  labels.reserve(strip_choices_.size());
  int active_idx = 0;
  for (size_t i = 0; i < strip_choices_.size(); ++i) {
    labels.push_back(ss(strip_choices_[i].label));
    if (strip_choices_[i].id == metric.id) active_idx = int(i);
  }
  strip_metric_labels_->set_vector(labels);
  vb.set_strip_metric_index(active_idx);

  const auto opts =
      make_grid_options(metric, {}, browser_ctx_.board_before_deal, browser_ctx_.tpl->current_card, browser_ctx_.pot);
  const gs::app::RunoutStripModel strip = gs::app::build_runout_strip(*rep, opts, strip_sort_by_value_);
  vb.set_strip_has_data(strip.has_data);
  vb.set_strip_is_strategy(metric.kind == gs::app::RunoutMetricKind::kStrategy && !rep->actions.empty());
  vb.set_strip_summary(ss(strip.summary + stale_marker(*rep)));

  std::vector<RunoutStripCardData> cards;
  cards.reserve(strip.cards.size());
  for (const auto& c : strip.cards) {
    RunoutStripCardData d{};
    d.card = c.card;
    d.label = ss(c.label);
    d.value_text = ss(c.value_text);
    d.detail = ss(c.detail);
    d.path = ss(c.path);
    d.isomorphic = c.isomorphic;
    d.current = c.current;
    d.background = to_slint(c.background);
    d.text_color = to_slint(c.text_color);
    d.suit_color = to_slint(c.suit_color);
    d.bands = make_bands(c.bands);
    cards.push_back(std::move(d));
  }
  strip_cards_->set_vector(cards);
}

void RunoutsController::apply_window() {
  if (!win_ || !ws_) return;
  auto& w = **win_;
  const auto& s = app_.settings();
  w.set_loading(window_runouts_.loading());
  w.set_follow_browser(follow_browser_);
  w.set_active_tab(active_tab_);
  w.set_filter_tags(int(window_filter_.required_tags));
  w.set_filter_active(window_filter_.active());

  // PL7e: the Focus chip offers the Browser's pinned group, or shows the latched one while on.
  const bool omaha = ws_->omaha();
  const gs::app::RunoutFocusTarget& shown_focus = focus_on_ ? focus_target_ : focus_offer_;
  w.set_focus_available(shown_focus.valid());
  w.set_focus_on(focus_on_);
  w.set_focus_label(ss(shown_focus.valid() ? gs::app::runout_focus_caption(shown_focus) : std::string()));
  w.set_focus_tip(ss(shown_focus.valid() ? gs::app::runout_focus_tip(omaha) : std::string()));
  const bool focus_live = focus_on_ && window_focus_.active();
  w.set_focus_loading(focus_live && window_focus_.loading());
  w.set_focus_progress(focus_live && window_focus_.total() > 0
                           ? float(window_focus_.done()) / float(window_focus_.total())
                           : 0.f);
  w.set_focus_status(ss(focus_live ? std::to_string(window_focus_.done()) + " / " +
                                         std::to_string(window_focus_.total()) + " cards"
                                   : std::string()));

  const auto suit_cols = gs::app::deck_suit_colors(s.appearance.four_colour_deck);
  std::vector<slint::Color> sc_vec;
  sc_vec.reserve(4);
  for (const auto& c : suit_cols) sc_vec.push_back(to_slint(c));
  win_suit_colors_->set_vector(sc_vec);

  if (!window_ctx_.tpl) {
    w.set_has_report(false);
    w.set_headline(ss("Runouts"));
    w.set_subtitle(ss(""));
    w.set_status_stamp(ss(""));
    w.set_error_text(ss(""));
    w.set_empty_text(ss("Navigate to a chance node or a turn / river node in the Browser to view runouts."));
    cached_table_tsv_.clear();
    return;
  }

  const auto base_rep = window_runouts_.report();
  if (!base_rep || !base_rep->status.ok() || base_rep->template_path != window_ctx_.tpl->template_path) {
    w.set_has_report(false);
    w.set_headline(ss("Runouts"));
    w.set_subtitle(ss(window_ctx_.tpl->template_path));
    w.set_status_stamp(ss(""));
    const bool has_err = !window_runouts_.error().ok();
    w.set_error_text(ss(has_err ? window_runouts_.error().message : ""));
    w.set_empty_text(ss(has_err ? "Runout report unavailable." : "No runout report available for this node."));
    cached_table_tsv_.clear();
    return;
  }

  // PL7e: with focus on, the group's metrics per card (the cards answered so far).
  std::shared_ptr<const gs::api::RunoutReport> rep = base_rep;
  const std::vector<gs::app::RunoutFocusCard>* focus_cards = nullptr;
  bool focus_actor_actions = false;  // the focused seat does not act: the actions are the actor's range
  if (focus_live && window_focus_.report() == base_rep) {
    rep = std::make_shared<gs::api::RunoutReport>(gs::app::focused_runout_report(
        *base_rep, focus_target_, window_focus_.cards(), &focus_actor_actions));
    focus_cards = &window_focus_.cards();
  }

  w.set_has_report(true);
  w.set_error_text(ss(""));
  std::string headline = street_title(rep->street) + " Runouts";
  if (rep->actor >= 0 && size_t(rep->actor) < rep->seats.size())
    headline += " · " + seat_name(rep->seats[size_t(rep->actor)]);
  w.set_headline(ss(headline));
  w.set_subtitle(ss(rep->template_path));

  int avail_count = 0;
  for (const auto& r : rep->rows)
    if (r.available) ++avail_count;
  std::string stamp = "it " + std::to_string(rep->iteration);
  if (rep->values_stale) stamp += " · values stale";
  if (avail_count > 0) stamp += " · " + std::to_string(avail_count) + " cards";
  w.set_status_stamp(ss(stamp));

  window_choices_ = gs::app::runout_metric_choices(*rep, ws_->browser().number_format(), s.appearance.band_order);
  const auto& metric = resolve_metric(window_choices_, window_metric_id_);

  std::vector<RunoutMetricData> metrics;
  metrics.reserve(window_choices_.size());
  for (const auto& m : window_choices_) {
    metrics.push_back(RunoutMetricData{ss(m.id), ss(m.label), m.id == metric.id});
  }
  win_metrics_->set_vector(metrics);

  auto opts = make_grid_options(metric, window_filter_, window_ctx_.board_before_deal,
                                window_ctx_.tpl->current_card, window_ctx_.pot);
  opts.focus = focus_cards;
  opts.focus_omaha = omaha;
  const gs::app::RunoutGridModel grid = gs::app::build_runout_grid(*rep, opts);

  w.set_is_strategy(grid.is_strategy);
  std::string summary = grid.summary_line;
  if (focus_cards) {
    summary += " · " + gs::app::runout_focus_caption(focus_target_);
    if (focus_actor_actions) summary += " · " + gs::app::runout_focus_actor_note();
  }
  w.set_summary_text(ss(summary));
  w.set_default_detail(ss(window_filter_.active() ? grid.filtered_average.detail : grid.average.detail));

  std::vector<RunoutCellData> cells;
  cells.reserve(grid.cells.size());
  for (const auto& c : grid.cells) cells.push_back(to_slint_cell(c));
  win_cells_->set_vector(cells);

  std::vector<RunoutCellData> savgs;
  savgs.reserve(4);
  for (int i = 0; i < 4; ++i) savgs.push_back(to_slint_cell(grid.suit_averages[size_t(i)]));
  win_suit_avgs_->set_vector(savgs);

  const gs::app::RunoutCell& avg_cell = window_filter_.active() ? grid.filtered_average : grid.average;
  w.set_overall_average(to_slint_cell(avg_cell));

  w.set_show_legend(grid.show_legend);
  std::vector<slint::Color> stops;
  for (const auto& st : grid.legend.stops) stops.push_back(to_slint(st));
  win_legend_stops_->set_vector(stops);
  w.set_legend_low(ss(grid.legend.low));
  w.set_legend_mid(ss(grid.legend.mid));
  w.set_legend_high(ss(grid.legend.high));
  w.set_legend_description(ss(grid.legend.description));

  auto to_shortlist = [](const std::vector<gs::app::RunoutShortlistItem>& src) {
    std::vector<RunoutShortlistData> out;
    out.reserve(src.size());
    for (const auto& it : src) {
      out.push_back(RunoutShortlistData{ss(it.label), ss(it.value_text), ss(it.path), to_slint(it.background),
                                        to_slint(it.text_color)});
    }
    return out;
  };
  win_highest_->set_vector(to_shortlist(grid.highest));
  win_lowest_->set_vector(to_shortlist(grid.lowest));

  // PL7e: the focus column (index 1) comes and goes with the focus: keep the sort on the same column.
  if ((focus_cards != nullptr) != table_focus_col_) {
    table_focus_col_ = focus_cards != nullptr;
    if (table_focus_col_ && table_sort_col_ >= 1) {
      ++table_sort_col_;
    } else if (!table_focus_col_ && table_sort_col_ == 1) {  // sorted by the focus column: back to the default
      table_sort_col_ = 0;
      table_sort_desc_ = true;
    } else if (!table_focus_col_ && table_sort_col_ > 1) {
      --table_sort_col_;
    }
  }

  // Build Table model (always keep cached_table_tsv_ fresh for Copy TSV).
  const gs::app::RunoutTableModel table = gs::app::build_runout_table(*rep, opts, table_sort_col_, table_sort_desc_);
  cached_table_tsv_ = table.to_tsv();

  std::vector<slint::SharedString> cols, tips;
  cols.reserve(table.columns.size());
  for (const auto& c : table.columns) {
    cols.push_back(ss(c.title));
    // PL7e: only the focus column's tooltip (the other columns keep none, as before).
    tips.push_back(ss(focus_cards && cols.size() == 2 ? c.tip : std::string()));
  }
  win_table_cols_->set_vector(cols);
  win_table_tips_->set_vector(tips);
  w.set_table_sort_column(table.sort_column);
  w.set_table_sort_descending(table.sort_descending);

  std::vector<RunoutTableRowData> rows;
  if (!table.rows.empty()) {
    w.set_table_average_row(to_slint_table_row(table.rows.front()));
    for (size_t i = 1; i < table.rows.size(); ++i) rows.push_back(to_slint_table_row(table.rows[i]));
  } else {
    w.set_table_average_row(RunoutTableRowData{});
  }
  win_table_rows_->set_vector(rows);
}

void RunoutsController::apply_picker() {
  if (!ws_) return;
  auto& nav = doc_.window()->global<BrowserNav>();
  if (picker_chance_path_.empty() || !picker_ctx_.tpl || !ws_->supports_runouts()) {
    nav.set_pick_show_metric(false);
    nav.set_pick_metric_loading(false);
    return;
  }

  // Prefer picker_runouts_ report when its cached template matches, else fall back to browser_runouts_.
  std::shared_ptr<const gs::api::RunoutReport> rep;
  const auto prep = picker_runouts_.report();
  const auto brep = browser_runouts_.report();
  if (prep && prep->status.ok() && prep->template_path == picker_ctx_.tpl->template_path) {
    rep = prep;
  } else if (brep && brep->status.ok() && brep->template_path == picker_ctx_.tpl->template_path) {
    rep = brep;
  }
  nav.set_pick_metric_loading(picker_runouts_.loading());

  const auto& s = app_.settings();
  picker_choices_.clear();
  std::vector<slint::SharedString> labels;
  labels.push_back(ss("Off"));

  if (rep && rep->status.ok()) {
    const auto all = gs::app::runout_metric_choices(*rep, ws_->browser().number_format(), s.appearance.band_order);
    for (const auto& c : all) {
      if (c.kind == gs::app::RunoutMetricKind::kStrategy) continue;  // card picker colours by scalar metrics
      picker_choices_.push_back(c);
      labels.push_back(ss(c.label));
    }
  } else if (const auto* snap = ws_->browser().snapshot()) {
    // Immediate seat choices before the report finishes loading, with the ids the report will give them (its rows:
    // the two live seats at a blueprint's postflop node, UA1).
    for (auto& c : gs::app::runout_seat_choices(snap->node())) {
      labels.push_back(ss(c.label));
      picker_choices_.push_back(std::move(c));
    }
  }

  // Re-resolve active index by metric id if labels expanded after report arrival.
  int resolved_idx = 0;
  if (!picker_metric_id_.empty()) {
    for (size_t i = 0; i < picker_choices_.size(); ++i) {
      if (picker_choices_[i].id == picker_metric_id_) {
        resolved_idx = int(i + 1);
        break;
      }
    }
  }
  picker_metric_index_ = resolved_idx;
  pick_metric_labels_->set_vector(labels);
  nav.set_pick_metric_index(picker_metric_index_);

  if (picker_metric_index_ == 0 || !rep || !rep->status.ok() ||
      size_t(picker_metric_index_ - 1) >= picker_choices_.size()) {
    nav.set_pick_show_metric(false);
    if (doc_.nav_) doc_.nav_->set_pick_description_suffixes({});
    return;
  }

  const auto& metric = picker_choices_[size_t(picker_metric_index_ - 1)];
  const auto opts =
      make_grid_options(metric, {}, picker_ctx_.board_before_deal, picker_current_card_, picker_ctx_.pot);
  const gs::app::PickerMetricData pmd = gs::app::build_picker_metrics(*rep, opts);

  if (!pmd.active) {
    nav.set_pick_show_metric(false);
    if (doc_.nav_) doc_.nav_->set_pick_description_suffixes({});
    return;
  }

  std::vector<slint::Color> cols, tcols;
  std::vector<slint::SharedString> vals;
  cols.reserve(pmd.colors.size());
  tcols.reserve(pmd.text_colors.size());
  vals.reserve(pmd.values.size());
  for (const auto& c : pmd.colors) cols.push_back(to_slint(c));
  for (const auto& c : pmd.text_colors) tcols.push_back(to_slint(c));
  for (const auto& v : pmd.values) vals.push_back(ss(v));
  pick_metric_colors_->set_vector(cols);
  pick_metric_text_colors_->set_vector(tcols);
  pick_metric_values_->set_vector(vals);
  nav.set_pick_show_metric(true);
  if (doc_.nav_) doc_.nav_->set_pick_description_suffixes(pmd.suffixes);
}

void RunoutsController::navigate_to_runout(const std::string& path) {
  if (!ws_ || path.empty()) return;
  ws_->set_tab(gs::app::Tab::kBrowser);
  ws_->browser().go_to(path);
}

}  // namespace isolver
