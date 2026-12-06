#include "document.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <thread>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/format.hpp"
#include "app/hand_math.hpp"
#include "app/paths.hpp"
#include "core_shim.hpp"
#include "gpusolver/api/poker.hpp"

namespace isolver {

using gs::api::JobState;
using gs::app::JobCommand;
using gs::app::NumberFormat;
using gs::app::Tab;
using gs::app::ViewMode;
using Clock = std::chrono::steady_clock;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

std::shared_ptr<slint::VectorModel<InfoRow>> info_rows(const std::vector<std::pair<std::string, std::string>>& rows) {
  auto m = std::make_shared<slint::VectorModel<InfoRow>>();
  for (const auto& [k, v] : rows) m->push_back(InfoRow{ss(k), ss(v)});
  return m;
}

std::string fmt(double v, int decimals) { return NumberFormat::fixed(v, decimals); }

std::string perf_name(gs::api::Performance p) {
  return p == gs::api::Performance::kMax ? "max" : p == gs::api::Performance::kBackground ? "background" : "balanced";
}

std::string backend_of(const gs::api::EngineOptions& e) {
  if (e.engine_json.empty()) return "hybrid";
  try {
    return nlohmann::json::parse(e.engine_json).value("backend", "hybrid");
  } catch (...) {
    return "hybrid";
  }
}

// Tooltips carry the shortcut (gui.md §2.12: "every toolbar button's tooltip shows its shortcut").
std::string tip(std::string_view id, const std::string& text) {
  if (const auto c = find_shell_command(id); c && !c->shortcut.empty())
    return text + "  (" + gs::app::shortcut_text(c->shortcut, gs::app::current_platform()) + ")";
  return text;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------

SparkPaths sparkline_paths(const gs::api::Progress& p, double target) {
  SparkPaths out;
  const size_t n = std::min(p.trace_seconds.size(), p.trace_value.size());
  std::vector<std::pair<double, double>> pts;
  for (size_t i = 0; i < n; ++i)
    if (std::isfinite(p.trace_value[i]) && p.trace_value[i] > 0) pts.emplace_back(p.trace_seconds[i], p.trace_value[i]);
  if (pts.size() < 2) return out;
  double t0 = pts.front().first, t1 = pts.back().first;
  if (t1 <= t0) t1 = t0 + 1;
  double lo = 1e300, hi = -1e300;
  for (const auto& [t, v] : pts) lo = std::min(lo, std::log10(v)), hi = std::max(hi, std::log10(v));
  if (target > 0) lo = std::min(lo, std::log10(target)), hi = std::max(hi, std::log10(target));
  lo = std::floor(lo);
  hi = std::ceil(hi);
  if (hi - lo < 1) hi = lo + 1;
  auto y = [&](double v) { return 100.0 - (std::log10(v) - lo) / (hi - lo) * 100.0; };
  char buf[64];
  for (size_t i = 0; i < pts.size(); ++i) {
    std::snprintf(buf, sizeof buf, "%s %.2f %.2f ", i ? "L" : "M", (pts[i].first - t0) / (t1 - t0) * 100.0,
                  y(pts[i].second));
    out.line += buf;
  }
  if (target > 0) {
    std::snprintf(buf, sizeof buf, "M 0 %.2f L 100 %.2f", y(target), y(target));
    out.target = buf;
  }
  out.caption = fmt(pts.back().second, 3) + "% pot after " + NumberFormat::seconds(pts.back().first);
  return out;
}

// ---------------------------------------------------------------------------------------------------------

Document::Document(App& app, int serial, DocumentSource src)
    : app_(app), serial_(serial), window_(DocumentWindow::create()) {
  const auto& opt = app_.options();
  switch (src.kind) {
    case DocumentSource::Kind::kSpotFile:
      spot_ = SpotDocument::load(src.path);  // throws with a message
      file_ = src.path;
      break;
    case DocumentSource::Kind::kSolutionFile:
      browse_ = true;
      file_ = src.path;
      break;
    case DocumentSource::Kind::kNewSpot:
      spot_ = std::move(src.spot);
      break;
  }
  const auto eo = spot_.engine_options(app_.settings());
  backend_ = opt.backend ? *opt.backend : backend_of(eo);
  perf_ = eo.perf;
  autostart_ = opt.autostart && !browse_;

  job_ = std::make_unique<gs::app::JobModel>(opt.engine_id);
  browser_ = std::make_unique<gs::app::BrowserModel>(
      [](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); });
  log_ = std::make_shared<slint::VectorModel<slint::SharedString>>();

  const auto& st = app_.settings();
  panel_node_ = panel_detail_ = panel_dock_ = true;
  fill_by_weight_ = st.appearance.fill_by_weight;
  folded_hands_ = st.data.show_folded_hands;
  browser_->set_appearance(appearance());
  gs::app::ViewState v = browser_->view();
  v.units = st.data.units;
  if (const auto ui = spot_.doc.find("ui"); ui != spot_.doc.end() && ui->is_object())
    if (const std::string q = ui->value("view", ""); !q.empty()) {
      const auto saved = gs::app::ViewState::decode(q);
      v.mode = saved.mode;
      v.grid = saved.grid;
      v.units = saved.units;
    }
  tab_ = browse_ ? Tab::kBrowser : Tab::kTree;
  v.tab = tab_;
  browser_->set_view(v);
  browser_->on_changed = [this] { apply_browser(); };

  auto& w = *window_;
  menus_.attach(w);
  w.set_grid_cells(grid_.cells);
  w.set_grid_bands(grid_.bands);
  w.set_actions(grid_.actions);
  w.set_mix_bands(grid_.mix);
  w.set_log_lines(log_);
  w.set_browse_mode(browse_);
  w.set_tip_tab_tree(ss(tip("view.tab.tree", "Spot setup and the solve")));
  w.set_tip_tab_browser(ss(tip("view.tab.browser", "Browse the strategies of the tree")));
  w.set_tip_build(ss(tip("tree.build", "Build the tree and allocate the solver")));
  w.set_tip_go(ss(tip("solver.go", "Start or resume solving")));
  w.set_tip_stop(ss(tip("solver.stop", "Stop at the next iteration boundary")));
  w.set_tip_copy_node(ss("Copy the node id (" + std::string(st.data.node_id == gs::app::NodeIdForm::kPio ? "Pio form" : "canonical") + ")"));

  w.on_command([this](slint::SharedString id) { command(std::string_view(id)); });
  w.on_node_entered([this](slint::SharedString text) {
    emit("node-entered:" + std::string(text));
    std::string path(text);
    if (auto src = browser_->source()) {
      gs::api::Status s;
      const std::string canon = src->canonical_path(path, s);  // Pio id, canonical path or link
      if (s.ok() && !canon.empty()) path = canon;
    }
    browser_->go_to(path);
  });
  w.on_cell_hovered([this](int c) {
    if (app_.settings().data.refresh_on_hover) set_hover(c);
  });
  w.on_cell_clicked([this](int c) {
    emit("cell-clicked:" + std::to_string(c));
    pinned_ = pinned_ == c ? -1 : c;
    window_->set_pinned_cell(pinned_);
    set_hover(c);
  });
  w.on_action_clicked([this](int a, bool add) {
    emit("action-clicked:" + std::to_string(a) + (add ? "+" : ""));
  });
  w.on_take_action([this](int display) {
    emit("take-action:" + std::to_string(display));
    if (!app_.settings().shortcuts.number_keys_take_actions) return;
    const auto* s = browser_->snapshot();
    if (!s || display < 0 || size_t(display) >= s->grid.actions.size()) return;
    browser_->take_action(s->grid.actions[size_t(display)].action);
  });
  w.on_text_focus_changed([this](bool focused) {
    text_focused_ = focused;
    refresh_menus();
  });
  w.on_copy_log([this] {
    std::string all;
    for (size_t i = 0; i < log_->row_count(); ++i) all += std::string(*log_->row_data(i)) + "\n";
    copy_text(all, "log");
  });
  w.on_copy_last_log([this] {
    if (log_->row_count()) copy_text(std::string(*log_->row_data(log_->row_count() - 1)), "last log line");
  });
  w.on_clear_log([this] {
    emit("clear-log");
    log_->clear();
  });
  w.window().on_close_requested([this] {
    if (closing_) return slint::CloseRequestResponse::HideWindow;
    request_close();
    return slint::CloseRequestResponse::KeepWindowShown;
  });
  if (opt.measure_s > 0) {
    std::string err;
    if (!probe_.attach(w.window(), &err)) std::fprintf(stderr, "isolver-gui: frame probe: %s\n", err.c_str());
  }
  if (!browse_) apply_spot_summary(spot_.spot_json(), spot_.name());
  apply_view();
  update_title();
  refresh_job_view();
}

void Document::emit(const std::string& e) {
  if (on_event) on_event(e);
  app_.event(e);
}

Document::~Document() {
  *alive_ = false;
  poll_timer_.stop();
  measure_timer_.stop();
  offscreen_timer_.stop();
  browser_.reset();  // joins the query thread before the job closes
  job_.reset();
}

std::string Document::display_name() const {
  if (!file_.empty()) return file_.filename().string();
  return serial_ > 1 ? "Untitled " + std::to_string(serial_) : "Untitled";
}

void Document::show(const std::optional<WindowState>& restore) {
  auto& win = window_->window();
  if (restore && restore->width > 0) {
    win.set_size(slint::LogicalSize({float(restore->width), float(restore->height)}));
  }
  if (restore) {
    show_log_ = restore->show_log;
    if (!browse_ || restore->tab == "browser") tab_ = restore->tab == "browser" ? Tab::kBrowser : Tab::kTree;
    if (!restore->view.empty()) {
      auto v = gs::app::ViewState::decode(restore->view);
      v.tab = tab_;
      browser_->set_view(v);
    }
    restore_path_ = restore->path;
  }
  window_->show();
  // The position after show(): before the native window exists winit takes it as the content origin, after
  // as the frame origin, which position() reports (a restore before show() drifts by the title bar).
  if (restore && restore->width > 0 && restore->has_position) {
    // Once the size applies: placed while still at the preferred size, AppKit would pull a low window up.
    std::weak_ptr<bool> alive = alive_;
    const slint::LogicalPosition pos({float(restore->x), float(restore->y)});
    slint::Timer::single_shot(std::chrono::milliseconds(0), [this, alive, pos] {
      if (!alive.expired()) window_->window().set_position(pos);
    });
  }
  if (restore && restore->maximized) win.set_maximized(true);
  apply_view();
  poll_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(100), [this] { tick(); });
  if (browse_) open_solution_async();
  if (autostart_) command("tree.build");
}

WindowState Document::current_window_state() const {
  WindowState s;
  const auto& win = window_->window();
  const float scale = win.scale_factor() > 0 ? win.scale_factor() : 1.0f;
  const auto pos = win.position();
  const auto size = win.size();
  s.maximized = win.is_maximized();
  s.x = pos.x / scale;
  s.y = pos.y / scale;
  s.has_position = true;
  s.width = size.width / scale;
  s.height = size.height / scale;
  s.tab = tab_ == Tab::kBrowser ? "browser" : "tree";
  s.view = browser_->view().encode();
  s.path = has_source() ? browser_->path() : restore_path_;
  s.show_log = show_log_;
  return s;
}

// ---- Engine options and targets: the document's, the settings' defaults, then launch overrides.

gs::api::EngineOptions Document::engine_options() const {
  auto e = spot_.engine_options(app_.settings());
  e.engine_id = app_.options().engine_id;
  nlohmann::json j = nlohmann::json::object();
  try {
    if (!e.engine_json.empty()) j = nlohmann::json::parse(e.engine_json);
  } catch (...) {
  }
  j["backend"] = backend_;
  e.engine_json = j.dump();
  e.perf = perf_;
  if (app_.options().threads > 0) e.threads = app_.options().threads;
  return e;
}

gs::api::Targets Document::targets() const {
  auto t = spot_.targets(app_.settings());
  const auto& o = app_.options();
  if (o.target) t.target_metric = *o.target;
  if (o.max_iters) t.max_iterations = o.max_iters;
  if (o.measure_s > 0 && !o.target) {  // keep solving through the measurement window
    t.target_metric = 0.001;
    t.max_iterations = 0;
    t.max_seconds = o.measure_delay_s + o.measure_s + 30;
  }
  return t;
}

gs::app::GridAppearance Document::appearance() const {
  const auto& st = app_.settings();
  gs::app::GridAppearance a = browser_ ? browser_->appearance() : gs::app::GridAppearance{};
  a.palette = st.action_palette();
  a.band_order = st.appearance.band_order;
  a.fill_by_weight = fill_by_weight_;
  return a;
}

void Document::apply_settings(const gs::app::Settings& s) {
  fill_by_weight_ = s.appearance.fill_by_weight;
  folded_hands_ = s.data.show_folded_hands;
  browser_->set_appearance(appearance());
  shown_path_.clear();  // re-show the node id in the new form
  applied_ = nullptr;
  apply_browser();
  refresh_menus();
}

// ---- Commands --------------------------------------------------------------------------------------------

bool Document::solving() const {
  const auto s = job_->state();
  return s == JobState::kRunning || s == JobState::kStopping || s == JobState::kBuilding;
}

bool Document::solve_running() const {
  const auto s = job_->state();
  return s == JobState::kRunning || s == JobState::kStopping;
}

bool Document::has_unsaved_solve() const {
  if (browse_ || solution_saved_) return false;
  const auto s = job_->state();
  return (s == JobState::kStopped || s == JobState::kFinished || s == JobState::kRunning ||
          s == JobState::kStopping) &&
         job_->progress().iteration > 0;
}

std::string Document::node_id() const {
  const auto* s = browser_->snapshot();
  if (!s) return "";
  const auto& h = s->node().header;
  return node_display(h.path, h.pio_id);
}

std::string Document::node_display(const std::string& path, const std::string& pio_id) const {
  return app_.settings().data.node_id == gs::app::NodeIdForm::kPio && !pio_id.empty() ? pio_id : path;
}

MenuState Document::menu_state(std::string_view id) const {
  MenuState m;
  const bool src = has_source();
  const auto view = browser_->view();
  const auto checked = [&](bool b) {
    m.checked = b;
    return m;
  };
  using K = gs::app::GridSelection::Kind;
  if (id == "file.save" || id == "file.save_as") {
    m.enabled = !browse_;
  } else if (id == "file.revert") {
    m.enabled = !browse_ && !file_.empty() && dirty_;
  } else if (id == "file.save_solution") {
    m.enabled = kCanSaveSolution && !browse_ && !saving_solution() && job_->can(JobCommand::kSave) &&
                job_->progress().iteration > 0;
  } else if (id == "file.edit_as_new") {
    m.enabled = browse_ && loaded_ != nullptr;
  } else if (id == "edit.undo") {
    m.enabled = !browse_ && undo_.can_undo() && !text_focused_;
    m.title = undo_.undo_title();
  } else if (id == "edit.redo") {
    m.enabled = !browse_ && undo_.can_redo() && !text_focused_;
    m.title = undo_.redo_title();
  } else if (id == "edit.copy") {
    m.enabled = !text_focused_;
    m.title = tab_ == Tab::kBrowser && src ? "Copy Node ID" : "Copy";
  } else if (id == "edit.paste") {
    m.enabled = !text_focused_ && tab_ == Tab::kBrowser && src;
    m.title = tab_ == Tab::kBrowser ? "Paste Node ID" : "Paste";
  } else if (id == "edit.cut" || id == "edit.select_all") {
    m.enabled = false;  // text fields handle these keys themselves (the shortcut is dropped while focused)
  } else if (id == "view.tab.tree") {
    return checked(tab_ == Tab::kTree);
  } else if (id == "view.tab.browser") {
    return checked(tab_ == Tab::kBrowser);
  } else if (id.starts_with("view.mode.")) {
    m.enabled = src;
    const auto mode = gs::app::mode_from_name(id.substr(10));
    m.checked = mode && *mode == view.mode;
  } else if (id == "view.grid.actor") {
    m.enabled = src;
    return checked(view.grid.kind == K::kActor);
  } else if (id == "view.grid.oop" || id == "view.grid.ip") {
    m.enabled = src;
    return checked(view.grid.kind == K::kSeat && view.grid.seat == (id == "view.grid.oop" ? 0 : 1));
  } else if (id == "view.grid_player" || id == "view.units") {
    m.enabled = src;
  } else if (id.starts_with("view.units.")) {
    const auto u = id == "view.units.chips" ? gs::app::Units::kChips
                   : id == "view.units.pot" ? gs::app::Units::kPotPercent
                                            : gs::app::Units::kBigBlinds;
    return checked(view.units == u);
  } else if (id == "view.folded_hands") {
    return checked(folded_hands_);
  } else if (id == "view.cell.fill_height") {
    return checked(fill_by_weight_);
  } else if (id == "view.cell.full") {
    return checked(!fill_by_weight_);
  } else if (id == "view.panel.node") {
    return checked(panel_node_);
  } else if (id == "view.panel.combo_detail") {
    return checked(panel_detail_);
  } else if (id == "view.panel.dock") {
    return checked(panel_dock_);
  } else if (id == "view.zoom_in") {
    m.enabled = zoom_ < 1.5f;
  } else if (id == "view.zoom_out") {
    m.enabled = zoom_ > 0.8f;
  } else if (id == "view.fullscreen") {
    m.title = fullscreen_ ? "Exit Full Screen" : "Enter Full Screen";
  } else if (id == "nav.back") {
    m.enabled = src && browser_->can_back();
  } else if (id == "nav.forward") {
    m.enabled = src && browser_->can_forward();
  } else if (id.starts_with("nav.")) {
    m.enabled = src;
  } else if (id == "tree.build") {
    m.enabled = !browse_ && job_->can(JobCommand::kBuild);
  } else if (id == "tree.paste_config") {
    m.enabled = !browse_ && !solving() && !text_focused_;
  } else if (id == "tree.copy_config") {
    m.enabled = !text_focused_ && !spot_.doc.empty();
  } else if (id == "solver.go") {
    m.enabled = !browse_ && job_->can(JobCommand::kGo);
  } else if (id == "solver.stop") {
    m.enabled = !browse_ && job_->can(JobCommand::kStop);
  } else if (id == "solver.reset") {
    m.enabled = !browse_ && job_->can(JobCommand::kBuild) && job_->solution() != nullptr;
  } else if (id.starts_with("solver.perf.")) {
    m.enabled = !browse_;
    return checked(perf_name(perf_) == id.substr(12));
  } else if (id.starts_with("solver.backend.")) {
    m.enabled = !browse_ && !solving();
    return checked(backend_ == id.substr(15));
  } else if (id == "solver.show_log") {
    return checked(show_log_);
  }
  return m;
}

void Document::refresh_menus() {
  menus_.refresh([this](std::string_view id) { return menu_state(id); }, text_focused_);
}

void Document::set_dynamic_menus(const std::vector<DynamicItem>& templates, const std::vector<DynamicItem>& recent,
                                 const std::vector<DynamicItem>& windows) {
  menus_.set_dynamic("sub:templates", templates);
  std::vector<DynamicItem> tree_templates;
  for (size_t i = 0; i < templates.size(); ++i) {
    DynamicItem d = templates[i];
    d.id = "tree.template:" + std::to_string(i);
    d.title = "Use Tree of " + templates[i].title;
    d.enabled = !browse_;
    tree_templates.push_back(std::move(d));
  }
  menus_.set_dynamic("sub:tree_templates", tree_templates);
  menus_.set_dynamic("sub:recent", recent);
  std::vector<DynamicItem> win = windows;
  for (auto& d : win) d.checked = d.id == "window.doc:" + std::to_string(serial_);
  menus_.set_dynamic("window:list", win);
}

void Document::command(std::string_view id) {
  emit("command:" + std::string(id));
  if (app_.dry_run) return;
  app_.note_activated(*this);
  if (App::is_app_command(id)) {
    app_.app_command(id, this);
    return;
  }
  const auto set_view = [&](auto&& change) {
    auto v = browser_->view();
    change(v);
    browser_->set_view(v);
    apply_view();
  };
  using K = gs::app::GridSelection::Kind;
  const MenuState st = menu_state(id);
  if (find_shell_command(id) && !st.enabled) return;  // a disabled item (e.g. a key while it is disabled)

  if (id == "tree.build" || id == "solver.reset") {
    build_confirming_discard();
  } else if (id == "solver.go") {
    go();
  } else if (id == "solver.stop") {
    const auto s = job_->stop();
    if (!s.ok()) set_status("Stop: " + s.message);
  } else if (id == "view.tab.tree") {
    set_tab(Tab::kTree);
  } else if (id == "view.tab.browser") {
    set_tab(Tab::kBrowser);
  } else if (id.starts_with("view.mode.")) {
    if (const auto m = gs::app::mode_from_name(id.substr(10))) set_view([&](auto& v) { v.mode = *m; });
  } else if (id == "view.grid.actor") {
    set_view([&](auto& v) { v.grid = {K::kActor, 0}; });
  } else if (id == "view.grid.oop") {
    set_view([&](auto& v) { v.grid = {K::kSeat, 0}; });
  } else if (id == "view.grid.ip") {
    set_view([&](auto& v) { v.grid = {K::kSeat, 1}; });
  } else if (id == "view.grid_player") {
    set_view([&](auto& v) {
      if (v.grid.kind == K::kActor)
        v.grid = {K::kSeat, 0};
      else if (v.grid.seat == 0)
        v.grid = {K::kSeat, 1};
      else
        v.grid = {K::kActor, 0};
    });
  } else if (id == "view.units") {
    set_view([&](auto& v) { v.units = gs::app::Units((int(v.units) + 1) % 3); });
  } else if (id == "view.units.chips") {
    set_view([&](auto& v) { v.units = gs::app::Units::kChips; });
  } else if (id == "view.units.pot") {
    set_view([&](auto& v) { v.units = gs::app::Units::kPotPercent; });
  } else if (id == "view.units.bb") {
    set_view([&](auto& v) { v.units = gs::app::Units::kBigBlinds; });
  } else if (id == "view.folded_hands") {
    folded_hands_ = !folded_hands_;  // v0.1: the state only; the grid's folded-hand overlay is U4b
    apply_view();
  } else if (id == "view.cell.fill_height" || id == "view.cell.full") {
    fill_by_weight_ = id == "view.cell.fill_height";
    browser_->set_appearance(appearance());
    apply_view();
  } else if (id == "view.panel.node") {
    panel_node_ = !panel_node_;
    apply_view();
  } else if (id == "view.panel.combo_detail") {
    panel_detail_ = !panel_detail_;
    apply_view();
  } else if (id == "view.panel.dock") {
    panel_dock_ = !panel_dock_;
    apply_view();
  } else if (id == "view.zoom_in" || id == "view.zoom_out") {
    zoom_ = std::clamp(zoom_ + (id == "view.zoom_in" ? 0.1f : -0.1f), 0.8f, 1.5f);
    apply_view();
  } else if (id == "view.fullscreen") {
    fullscreen_ = !fullscreen_;
    window_->window().set_fullscreen(fullscreen_);
    refresh_menus();
  } else if (id == "window.minimize") {
    window_->window().set_minimized(true);
  } else if (id == "window.zoom") {
    window_->window().set_maximized(!window_->window().is_maximized());
  } else if (id == "nav.back") {
    browser_->back();
  } else if (id == "nav.forward") {
    browser_->forward();
  } else if (id == "nav.up") {
    browser_->up();
  } else if (id == "nav.root") {
    browser_->root();
  } else if (id == "nav.refresh") {
    browser_->refresh(true);
  } else if (id == "nav.go_to_node") {
    set_tab(Tab::kBrowser);
    window_->invoke_focus_node_field();
  } else if (id == "nav.action") {
    window_->invoke_take_action(0);
  } else if (id == "nav.clear" || id == "browser.escape") {
    pinned_ = -1;
    window_->set_pinned_cell(-1);
    set_hover(hover_);
  } else if (id == "browser.copy_node_id") {
    copy_text(node_id(), "node id");
  } else if (id == "edit.copy") {
    if (tab_ == Tab::kBrowser && has_source())
      copy_text(node_id(), "node id");
    else
      copy_text(browse_ ? (loaded_ ? loaded_->spot_json() : "") : spot_.text(), "spot");
  } else if (id == "edit.paste") {
    const std::string text = std::string(window_->invoke_paste_from_clipboard());
    std::string t = text;
    while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
    if (!t.empty()) {
      window_->set_node_path(ss(t));
      window_->invoke_node_entered(ss(t));
    }
  } else if (id == "edit.undo") {
    undo_.undo();
  } else if (id == "edit.redo") {
    undo_.redo();
  } else if (id == "tree.copy_config") {
    const auto r = gs::api::export_pio_config(browse_ && loaded_ ? loaded_->spot_json() : spot_.spot_json());
    if (!r.status.ok())
      set_status("Copy Config: " + r.status.message);
    else
      copy_text(r.text, "tree configuration (" + std::to_string(r.diagnostics.size()) + " notes)");
  } else if (id == "tree.paste_config") {
    paste_config();
  } else if (id.starts_with("tree.template:")) {
    apply_tree_template(size_t(std::atoi(std::string(id.substr(14)).c_str())));
  } else if (id.starts_with("solver.perf.")) {
    const auto p = id == "solver.perf.max"          ? gs::api::Performance::kMax
                   : id == "solver.perf.background" ? gs::api::Performance::kBackground
                                                    : gs::api::Performance::kBalanced;
    perf_ = p;
    if (job_->can(JobCommand::kSetPerformance)) {
      const auto s = job_->set_performance(perf_, app_.options().threads);
      if (!s.ok()) set_status("Performance: " + s.message);
    }
    apply_view();
  } else if (id.starts_with("solver.backend.")) {
    const std::string b(id.substr(15));
    if (b != backend_) {
      backend_ = b;
      if (job_->solution()) job_->set_setup_edited();  // the tree must be rebuilt for a new backend
      set_status("Backend " + backend_ + (job_->solution() ? ": rebuild the tree to apply" : ""));
    }
    refresh_job_view();
  } else if (id == "solver.show_log") {
    show_log_ = !show_log_;
    apply_view();
  } else if (id == "file.close") {
    request_close();
  } else if (id == "file.save") {
    save_spot(false);
  } else if (id == "file.save_as") {
    save_spot(true);
  } else if (id == "file.revert") {
    try {
      set_spot(SpotDocument::load(file_));
      undo_.clear();
      dirty_ = false;
      update_title();
    } catch (const std::exception& e) {
      set_status(std::string("Revert: ") + e.what());
    }
  } else if (id == "file.save_solution") {
    save_solution();
  } else if (id == "file.edit_as_new") {
    if (loaded_) {
      DocumentSource s;
      s.kind = DocumentSource::Kind::kNewSpot;
      s.spot = SpotDocument::from_spot_json(loaded_->spot_json(), file_.stem().string());
      app_.open_document(std::move(s));
    }
  } else if (id == "help.help") {
    set_status("iSolver Help: docs/design/gui.md in the source tree (the help book comes later)");
  } else {
    const auto c = find_shell_command(id);
    set_status(std::string(id) + (c && c->later() ? ": coming in " + c->since
                                   : c && !c->owner.empty() ? ": arrives with " + c->owner
                                                            : ": not available"));
  }
  refresh_menus();
}

void Document::set_tab(Tab t) {
  tab_ = t;
  auto v = browser_->view();
  v.tab = t;
  browser_->set_view(v);
  apply_view();
  if (t == Tab::kBrowser) window_->invoke_focus_browser();
}

void Document::apply_view() {
  auto& w = *window_;
  const auto v = browser_->view();
  w.set_tab(tab_ == Tab::kBrowser ? 1 : 0);
  w.set_view_mode(int(v.mode));
  w.set_show_log(show_log_);
  w.set_show_node_panel(panel_node_);
  w.set_show_combo_detail(panel_detail_);
  w.set_show_dock(panel_dock_);
  w.set_zoom(zoom_);
  w.set_perf_index(perf_ == gs::api::Performance::kBackground ? 1 : perf_ == gs::api::Performance::kMax ? 2 : 0);
  w.set_perf_enabled(!browse_);
  refresh_menus();
}

// ---- Build / Go ------------------------------------------------------------------------------------------

void Document::build_confirming_discard() {
  if (!has_unsaved_solve()) {
    build();
    return;
  }
  ConfirmSpec c;
  c.message = "Rebuild the tree of “" + display_name() + "”?";
  c.detail = "The current solve (iteration " + std::to_string(job_->progress().iteration) +
             ") has not been saved; rebuilding discards it.";
  c.accept = kCanSaveSolution ? "Save Solution..." : "";
  c.destructive = "Discard and Rebuild";
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(c, [this, alive](Answer a) {
    if (alive.expired()) return;
    if (a == Answer::kDestructive) build();
    if (a == Answer::kAccept) save_solution([this](bool ok) {
        if (ok) build();
      });
  });
}

void Document::build() {
  if (browse_) return;
  const auto s = job_->build(spot_.spot_json(), engine_options());
  if (!s.ok()) {
    set_status("Build: " + s.message + (s.location.empty() ? "" : " at " + s.location));
    window_->set_error_text(ss("Build: " + s.message));
  } else {
    window_->set_error_text("");
    set_status("Building the tree (" + backend_ + ")");
  }
  went_ = false;
  solution_saved_ = false;
  refresh_job_view();
}

void Document::go() {
  const auto s = job_->go(targets());
  if (!s.ok()) set_status("Go: " + s.message);
  went_ = true;
  if (s.ok()) solution_saved_ = false;  // more iterations: the saved file no longer holds this solve
  refresh_job_view();
}

// ---- Polling ---------------------------------------------------------------------------------------------

void Document::tick() {
  if (browse_) return;
  const auto u = job_->poll();
  if (save_pending_) continue_save();
  if (saving_)
    if (const auto r = finished_save(*job_, u)) finish_save(*r);
  if (u.new_log_lines) {
    const auto& log = job_->log();
    const size_t n = std::min(u.new_log_lines, log.size());
    for (size_t i = log.size() - n; i < log.size(); ++i) append_log(log[i]);
  }
  if (u.state_changed || u.progressed || u.new_log_lines) refresh_job_view();
  if (u.rebuilt) {
    applied_ = nullptr;  // set_source drops the snapshot; a new one may reuse its address
    browser_->set_source(job_->solution(), restore_path_.empty() ? "-" : restore_path_);
    restore_path_.clear();
    window_->set_has_source(true);
    refresh_menus();
  }
  const auto state = job_->state();
  if (autostart_ && !went_ && state == JobState::kReady) command("solver.go");
  // 10 Hz grid feed while solving (D5): re-query the current node when the iteration moved and the previous
  // query has been answered.
  const bool live = state == JobState::kRunning || state == JobState::kStopping || state == JobState::kStopped ||
                    state == JobState::kFinished;
  if (live && browser_->source() && !browser_->loading() && job_->progress().iteration != shown_iteration_) {
    shown_iteration_ = job_->progress().iteration;
    browser_->refresh();
  }
  if (state == JobState::kRunning && !running_seen_) {
    running_seen_ = true;
    running_since_ = Clock::now();
  }
  if (app_.options().measure_s > 0) measure_tick();
}

void Document::append_log(const std::string& line) {
  log_->push_back(ss(line));
  constexpr size_t kMax = 500;  // the pane shows the tail; Copy Log copies these (the job keeps 5000)
  if (log_->row_count() > kMax) log_->erase(0);
  window_->set_log_scroll_tick(++log_tick_);
}

void Document::set_status(const std::string& message) {
  status_ = message;
  window_->set_status_message(ss(message));
  append_log("[iSolver] " + message);
  emit("status:" + message);
}

void Document::copy_text(const std::string& text, const std::string& what) {
  window_->invoke_copy_to_clipboard(ss(text));
  emit("copied:" + text.substr(0, 200));
  set_status("Copied the " + what);
}

void Document::refresh_job_view() {
  auto& w = *window_;
  const auto& p = job_->progress();
  const auto state = job_->state();
  w.set_can_build(!browse_ && job_->can(JobCommand::kBuild));
  w.set_can_go(!browse_ && job_->can(JobCommand::kGo));
  w.set_can_stop(!browse_ && job_->can(JobCommand::kStop));
  w.set_can_edit_as_new(browse_ && loaded_ != nullptr);
  w.set_stale(job_->stale());
  if (browse_) {
    w.set_state_text(opening_ ? "Opening" : loaded_ ? "Solution (read-only)" : "Not loaded");
    w.set_readout_text(loaded_ ? ss("browse mode") : ss(opening_ ? "opening..." : ""));
    w.set_busy(opening_);
    refresh_menus();
    return;
  }
  std::string state_text(gs::app::state_name(state));
  if (!state_text.empty()) state_text[0] = char(std::toupper(state_text[0]));
  if (state == JobState::kFailed && !p.error.message.empty()) state_text += ": " + p.error.message;
  w.set_state_text(ss(state_text));
  w.set_readout_text(ss(job_->status_line()));
  w.set_busy(state == JobState::kBuilding || state == JobState::kStopping);
  const double target = targets().target_metric;
  const auto sp = sparkline_paths(p, target);
  w.set_spark_commands(ss(sp.line));
  w.set_spark_target(ss(sp.target));
  w.set_big_spark_commands(ss(sp.line));
  w.set_big_spark_target(ss(sp.target));
  w.set_big_spark_caption(ss(sp.caption));
  std::vector<std::pair<std::string, std::string>> rows;
  rows.emplace_back("State", state_text);
  rows.emplace_back("Iteration", std::to_string(p.iteration));
  if (const auto m = job_->metric("exploitability_pct"))
    rows.emplace_back("Exploitability", fmt(*m, 3) + "% pot" +
                                            (job_->metric("exploitability_chips")
                                                 ? "  (" + fmt(*job_->metric("exploitability_chips"), 2) + " chips)"
                                                 : ""));
  rows.emplace_back("Target", fmt(target, 2) + "% pot" +
                                  (targets().max_iterations ? ", max " + std::to_string(targets().max_iterations) + " it" : ""));
  rows.emplace_back("Elapsed", NumberFormat::seconds(p.elapsed_s));
  if (p.ms_per_iteration > 0) rows.emplace_back("Speed", fmt(p.ms_per_iteration, 1) + " ms / iteration");
  if (p.eta_s >= 0) rows.emplace_back("ETA", NumberFormat::seconds(p.eta_s));
  if (p.memory_bytes) rows.emplace_back("Memory", NumberFormat::bytes(p.memory_bytes));
  rows.emplace_back("Backend", (p.backend.empty() ? backend_ : p.backend) +
                                   (p.threads ? ", " + std::to_string(p.threads) + " threads" : "") + ", " +
                                   perf_name(perf_));
  if (!p.stop_reason.empty()) rows.emplace_back("Stopped", p.stop_reason);
  w.set_stats_rows(info_rows(rows));
  refresh_menus();
}

// ---- Tree tab summary ------------------------------------------------------------------------------------

void Document::apply_spot_summary(const std::string& spot_json, const std::string& name) {
  if (spot_json == spot_summary_for_) return;
  spot_summary_for_ = spot_json;
  auto& w = *window_;
  nlohmann::json s;
  try {
    s = nlohmann::json::parse(spot_json);
  } catch (...) {
    s = nlohmann::json::object();
  }
  w.set_spot_name(ss(name.empty() ? display_name() : name));
  const auto start = s.value("start", nlohmann::json::object());
  w.set_board_text(ss(start.value("board", std::string())));
  std::vector<std::pair<std::string, std::string>> rows;
  rows.emplace_back("Street", start.value("street", std::string("flop")));
  if (start.contains("pot") && start["pot"].is_number()) rows.emplace_back("Pot", fmt(start["pot"].get<double>(), 1));
  const auto game = s.value("game", nlohmann::json::object());
  if (game.contains("bb") && game["bb"].is_number()) rows.emplace_back("Big blind", fmt(game["bb"].get<double>(), 1));
  std::string ranges;
  for (const auto& p : s.value("players", nlohmann::json::array())) {
    const std::string id = p.value("id", std::string("?"));
    std::string v = p.value("role", std::string());
    if (p.contains("stack") && p["stack"].is_number()) v += (v.empty() ? "" : ", ") + std::string("stack ") + fmt(p["stack"].get<double>(), 1);
    rows.emplace_back(id, v);
    const auto r = s.value("ranges", nlohmann::json::object());
    if (r.contains(id) && r[id].is_string()) ranges += id + ": " + r[id].get<std::string>() + "\n";
  }
  if (!ranges.empty()) ranges.pop_back();
  w.set_spot_rows(info_rows(rows));
  w.set_ranges_text(ss(ranges));
  std::string sizes;
  const auto tree = s.value("tree", nlohmann::json::object());
  if (const auto sz = tree.find("sizes"); sz != tree.end() && sz->is_object()) {
    for (const char* street : {"flop", "turn", "river"}) {
      const auto it = sz->find(street);
      if (it == sz->end() || !it->is_array()) continue;
      sizes += std::string(street) + ":";
      for (const auto& e : *it) {
        sizes += "  " + e.value("seat", std::string("?")) + " bet " + e.value("bet", std::string("-"));
        if (const std::string r = e.value("raise", std::string()); !r.empty()) sizes += " raise " + r;
      }
      sizes += "\n";
    }
  }
  if (!sizes.empty()) sizes.pop_back();
  w.set_sizes_text(ss(sizes.empty() ? "(tree from the spot's own description)" : sizes));
}

// ---- Undoable spot edits (S1: Paste Config, Tree ▸ Templates; the editor arrives with U3) ---------------

void Document::set_spot(const SpotDocument& s) {
  spot_ = s;
  dirty_ = true;
  if (job_->solution()) job_->set_setup_edited();
  apply_spot_summary(spot_.spot_json(), spot_.name());
  update_title();
  refresh_job_view();
}

void Document::push_undo(const std::string& label, const SpotDocument& before) {
  const SpotDocument after = spot_;
  std::weak_ptr<bool> alive = alive_;
  undo_.push(
      label,
      [this, alive, before] {
        if (!alive.expired()) set_spot(before);
      },
      [this, alive, after] {
        if (!alive.expired()) set_spot(after);
      });
}

void Document::paste_config() {
  const std::string text(window_->invoke_paste_from_clipboard());
  if (text.empty()) {
    set_status("Paste Config: the clipboard is empty");
    return;
  }
  const auto r = gs::api::import_pio_config(text, spot_.spot_json(), false);
  for (const auto& d : r.diagnostics) append_log("[Paste Config] " + d.message);
  if (!r.status.ok()) {
    set_status("Paste Config: " + r.status.message);
    return;
  }
  const SpotDocument before = spot_;
  SpotDocument next = spot_;
  next.doc["spot"] = nlohmann::json::parse(r.spot_json);
  set_spot(next);
  push_undo("Paste Config", before);
  set_status("Pasted the tree configuration (" + std::to_string(r.diagnostics.size()) + " notes)");
}

void Document::apply_tree_template(size_t index) {
  const auto& t = app_.templates();
  if (browse_ || index >= t.size()) return;
  try {
    const auto tpl = SpotDocument::load(t[index].file);
    const SpotDocument before = spot_;
    SpotDocument next = spot_;
    next.doc["spot"]["tree"] = tpl.doc.at("spot").at("tree");
    set_spot(next);
    push_undo("Use Tree Template", before);
    set_status("Tree of “" + t[index].title + "” applied");
  } catch (const std::exception& e) {
    set_status(std::string("Tree template: ") + e.what());
  }
}

// ---- Browse mode (.isol, D24) ----------------------------------------------------------------------------

void Document::open_solution_async() {
  opening_ = true;
  refresh_job_view();
  set_status("Opening " + file_.filename().string());
  std::weak_ptr<bool> alive = alive_;
  const std::string file = file_.string();
  std::thread([this, alive, file] {
    gs::api::Status st;
    gs::app::SolutionRef sol;
    const auto probe = gs::api::probe_solution(file);
    if (!probe.status.ok()) {
      st = probe.status;
    } else if (!probe.fits_ram) {
      st = {gs::api::Code::kOutOfMemory,
            "opening needs " + NumberFormat::bytes(probe.open_bytes) + ", more than the available memory", ""};
    } else {
      sol = gs::app::adopt_solution(gs::api::solution_open(file, 0, st));
    }
    slint::invoke_from_event_loop([this, alive, sol, st] {
      if (!alive.expired()) on_solution_opened(sol, st);
    });
  }).detach();
}

void Document::on_solution_opened(gs::app::SolutionRef sol, const gs::api::Status& st) {
  opening_ = false;
  if (!sol || !st.ok()) {
    set_status("Open " + file_.filename().string() + ": " + (st.message.empty() ? "failed" : st.message));
    window_->set_browser_placeholder(ss("Could not open the solution: " + st.message));
    refresh_job_view();
    return;
  }
  loaded_ = sol;
  const std::string spot_json = sol->spot_json();
  apply_spot_summary(spot_json, file_.stem().string());
  applied_ = nullptr;
  browser_->set_source(loaded_, restore_path_.empty() ? "-" : restore_path_);
  restore_path_.clear();
  window_->set_has_source(true);
  set_status("Opened " + file_.filename().string() + " (read-only; Edit Spot as New to change it)");
  refresh_job_view();
}

// ---- Saving ----------------------------------------------------------------------------------------------

void Document::save_spot(bool save_as, std::function<void(bool)> done) {
  if (browse_) {
    if (done) done(false);
    return;
  }
  auto write = [this, done](std::filesystem::path p) {
    try {
      SpotDocument out = spot_;
      out.doc["ui"]["view"] = browser_->view().encode();
      if (has_source()) out.doc["ui"]["last_path"] = browser_->path();
      if (out.name().empty()) out.set_name(p.stem().string());
      out.save(p);
      spot_ = out;
      file_ = p;
      dirty_ = false;
      app_.note_saved(p);
      update_title();
      set_status("Saved " + p.filename().string());
      if (done) done(true);
    } catch (const std::exception& e) {
      set_status(std::string("Save: ") + e.what());
      if (done) done(false);
    }
  };
  // Save writes back only to an .ispot: a spot opened from a bare gs.spot/1 .json (read-only, as in the Swift
  // app) goes through the save dialog with "<stem>.ispot", so the .json keeps its schema for other tools.
  if (!save_as && !file_.empty() && file_.extension() == ".ispot") {
    write(file_);
    return;
  }
  DialogRequest r;
  r.kind = DialogKind::kSave;
  r.title = save_as ? "Save Spot As" : "Save Spot";
  r.directory = file_.empty() ? app_.library_folder(int(gs::app::LibraryFolder::kTrees)) : file_.parent_path();
  std::string base = file_.empty() ? spot_.name() : file_.stem().string();
  if (base.empty()) base = display_name();
  r.file_name = base + ".ispot";
  r.filters = {{"iSolver spot", {"ispot"}}};
  r.parent = &window_->window();
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [alive, write, done, filters = r.filters](std::optional<std::filesystem::path> p) {
    if (alive.expired()) return;
    if (!p) {
      if (done) done(false);
      return;
    }
    write(with_default_extension(*p, filters));
  });
}

void Document::save_solution(std::function<void(bool)> done) {
  if (!kCanSaveSolution) {
    set_status("Save Solution: needs JobModel::save_solution in the app core (s1/core); not on main yet");
    if (done) done(false);
    return;
  }
  if (saving_solution()) {
    set_status("Save Solution: a save is already running");
    if (done) done(false);
    return;
  }
  DialogRequest r;
  r.kind = DialogKind::kSave;
  r.title = "Save Solution";
  r.directory = app_.library_folder(int(gs::app::LibraryFolder::kSolutions));
  r.file_name = (file_.empty() ? display_name() : file_.stem().string()) + ".isol";
  r.filters = {{"iSolver solution", {"isol"}}};
  r.parent = &window_->window();
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive, done, filters = r.filters](std::optional<std::filesystem::path> p) {
    if (alive.expired()) return;
    if (!p || saving_solution()) {
      if (done) done(false);
      return;
    }
    save_file_ = with_default_extension(*p, filters);
    save_done_ = done;
    save_pending_ = true;
    set_status("Saving " + save_file_.filename().string() + "...");
    // Stop and Save... (D25): the save starts once the job reports Stopped / Finished (tick()).
    if (job_->state() == JobState::kRunning) job_->stop();
    continue_save();
  });
}

void Document::continue_save() {
  if (!save_pending_ || solve_running()) return;
  save_pending_ = false;
  const auto st = start_save_solution(*job_, save_file_);
  if (!st.ok()) {
    gs::api::SaveResult r;
    r.status = st;
    finish_save(r);
    return;
  }
  saving_ = true;  // Job::save runs on the app core's helper thread; the outcome arrives in a poll
}

void Document::finish_save(const gs::api::SaveResult& r) {
  saving_ = save_pending_ = false;
  auto done = std::move(save_done_);
  save_done_ = nullptr;
  if (!r.status.ok()) {
    set_status("Save Solution: " + r.status.message);
    if (done) done(false);
    return;
  }
  solution_saved_ = true;
  spot_.add_solution(save_file_.string(), r.solution_id, job_->metric("exploitability_pct").value_or(0));
  dirty_ = true;
  app_.note_saved(save_file_);
  set_status("Saved " + save_file_.filename().string() + " (" + NumberFormat::bytes(r.bytes) + ")");
  update_title();
  refresh_menus();
  if (done) done(true);
}

// ---- Closing (D25) ---------------------------------------------------------------------------------------

// A build in progress is not asked about (nothing is lost; Swift's isSolving, gui.md U1-5).
bool Document::needs_close_confirmation() const { return solve_running() || has_unsaved_solve() || dirty_; }

void Document::request_close(std::function<void(bool)> done) {
  if (closing_) {
    if (done) done(true);
    return;
  }
  if (!solve_running() && !has_unsaved_solve()) {
    close_step2(std::move(done));
    return;
  }
  ConfirmSpec c;
  const bool running = solve_running();
  c.message = "Do you want to save the solution of “" + display_name() + "”?";
  c.detail = running ? "The solve is still running (iteration " + std::to_string(job_->progress().iteration) +
                           "). Closing stops it, and the solution is lost unless you save it."
                     : "The solution (iteration " + std::to_string(job_->progress().iteration) +
                           ") has not been saved and is lost when the window closes.";
  c.accept = !kCanSaveSolution ? "" : running ? "Stop and Save..." : "Save Solution...";
  c.destructive = running ? "Stop and Close" : "Don't Save";
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(c, [this, alive, done](Answer a) {
    if (alive.expired()) return;
    if (a == Answer::kCancel) {
      if (done) done(false);
      return;
    }
    if (a == Answer::kDestructive) {
      close_step2(done);
      return;
    }
    save_solution([this, alive, done](bool ok) {
      if (alive.expired()) return;
      if (ok)
        close_step2(done);
      else if (done)
        done(false);
    });
  });
}

void Document::close_step2(std::function<void(bool)> done) {
  if (!dirty_) {
    close_now();
    if (done) done(true);
    return;
  }
  ConfirmSpec c;
  c.message = "Do you want to save the changes made to “" + display_name() + "”?";
  c.detail = "Your changes to the spot will be lost if you don't save them.";
  c.accept = "Save...";
  c.destructive = "Don't Save";
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(c, [this, alive, done](Answer a) {
    if (alive.expired()) return;
    if (a == Answer::kCancel) {
      if (done) done(false);
      return;
    }
    if (a == Answer::kDestructive) {
      close_now();
      if (done) done(true);
      return;
    }
    save_spot(false, [this, alive, done](bool ok) {
      if (alive.expired()) return;
      if (ok) close_now();
      if (done) done(ok);
    });
  });
}

void Document::close_now() {
  if (closing_) return;
  closing_ = true;
  if (app_.options().restore_state) {
    app_.window_states().put(WindowStateStore::key_for(file_), current_window_state());
    app_.window_states().save();
  }
  emit("closed");
  poll_timer_.stop();
  job_->stop();
  window_->hide();
  app_.document_closed(*this);
}

void Document::update_title() {
  std::string t = display_name();
  if (browse_) t += " (solution)";
  if (dirty_) t += " — Edited";
  window_->set_window_title(ss(t));
  app_.refresh_dynamic_menus();
}

// ---- Browser ---------------------------------------------------------------------------------------------

void Document::apply_browser() {
  const auto t0 = Clock::now();
  auto& w = *window_;
  w.set_grid_dimmed(browser_->loading() && browser_->snapshot() &&
                    browser_->snapshot()->node().header.path != browser_->path());
  const gs::api::Status& err = browser_->error();
  w.set_error_text(err.ok() ? slint::SharedString() : ss(err.message));
  const gs::app::BrowserSnapshot* s = browser_->snapshot();
  refresh_menus();
  if (!s || s == applied_) return;  // on_changed also fires for loading / error changes
  applied_ = s;
  grid_.apply(s->grid);
  ++grid_updates_;
  const auto& h = s->node().header;
  const auto& seats = s->node().seats;
  w.set_grid_title(ss(s->grid.title + "   @ it " + std::to_string(s->node().iteration)));
  std::string board;
  for (const int c : h.board) board += gs::app::card_name(c);
  std::string line = board + "  pot " + std::to_string(h.pot) + "   ";
  for (size_t i = 0; i + 1 < s->nav->line.size(); ++i) {
    const auto& n = s->nav->line[i];
    if (n.taken < 0 || size_t(n.taken) >= n.actions.size()) continue;
    const std::string who = n.actor >= 0 && size_t(n.actor) < seats.size() ? seats[size_t(n.actor)].role + " " : "";
    line += (i ? "  >  " : "") + who + n.actions[size_t(n.taken)].label;
  }
  w.set_line_text(ss(line));
  const std::string id = node_display(h.path, h.pio_id);
  if (h.path != shown_path_) {  // only on navigation, so a 10 Hz refresh never overwrites typing
    shown_path_ = h.path;
    w.set_node_path(ss(id));
  }
  w.set_node_id_text(ss(id));
  std::string info = "Board " + board + "    Pot " + std::to_string(h.pot) + "\n";
  for (size_t i = 0; i < seats.size(); ++i) {
    const auto sum = gs::app::range_summary(s->node(), int(i));
    info += seats[i].role + " (" + seats[i].id + ")  " + fmt(sum.combos, 1) + " combos";
    if (i < h.stacks.size()) info += "   stack " + std::to_string(h.stacks[i]);
    if (sum.ev) info += "   EV " + fmt(*sum.ev, 2);
    info += "\n";
  }
  info += "strategy @ it " + std::to_string(s->node().iteration) + "    query " + fmt(s->latency_ms, 1) + " ms";
  w.set_node_info(ss(info));
  w.set_action_rows(action_rows(s->grid));
  set_hover(hover_);
  const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  probe_.note_update(ms);
  probe_.note_latency(s->latency_ms);
  if (!first_grid_) {
    first_grid_ = true;
    if (on_first_grid) on_first_grid();
  }
}

void Document::set_hover(int cls) {
  hover_ = cls;
  const int c = pinned_ >= 0 ? pinned_ : cls;
  const auto* s = browser_->snapshot();
  std::string title;
  std::shared_ptr<slint::Model<ComboRowData>> rows;
  std::shared_ptr<slint::Model<slint::SharedString>> cols;
  if (s) {
    combo_detail(s->node(), s->grid, browser_->appearance().palette, c, title, rows, cols);
  } else {
    rows = std::make_shared<slint::VectorModel<ComboRowData>>();
    cols = std::make_shared<slint::VectorModel<slint::SharedString>>();
  }
  window_->set_combo_title(ss(title));
  window_->set_combo_rows(rows);
  window_->set_combo_columns(cols);
}

// ---- Measurement (--measure; the S0 frame probe) --------------------------------------------------------

void Document::start_autostart() {
  autostart_ = true;
  if (job_->can(JobCommand::kBuild) && job_->state() == JobState::kEmpty) command("tree.build");
}

void Document::measure_tick() {
  if (measuring_done_) return;
  const auto& o = app_.options();
  const bool running = job_->state() == JobState::kRunning;
  if (!probe_.running()) {
    if (running && first_grid_ && running_seen_ &&
        Clock::now() - running_since_ > std::chrono::duration<double>(o.measure_delay_s)) {
      window_->set_frame_probe(true);
      probe_.start();
      std::fprintf(stderr, "isolver-gui: measuring frames for %.1f s at iteration %u\n", o.measure_s,
                   job_->progress().iteration);
      measure_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(int64_t(o.measure_s * 1000)),
                           [this] { finish_measurement(); });
      std::weak_ptr<bool> alive = alive_;
      slint::Timer::single_shot(std::chrono::milliseconds(300), [this, alive] {
        if (alive.expired() || measuring_done_ || probe_.frames() >= 3) return;
        std::fprintf(stderr, "isolver-gui: no on-screen frames (window not composited); rendering offscreen\n");
        offscreen_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(16), [this] {
          const auto t0 = Clock::now();
          (void)window_->window().take_snapshot();
          probe_.note_offscreen(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        });
      });
    }
    return;
  }
  if (!running) finish_measurement();
}

void Document::finish_measurement() {
  if (measuring_done_) return;
  measuring_done_ = true;
  offscreen_timer_.stop();
  probe_.stop();
  window_->set_frame_probe(false);
  const auto st = probe_.stats();
  std::string text = FrameProbe::format(st);
  char extra[400];
  std::snprintf(extra, sizeof extra,
                "  solve: %s, backend %s, %d threads, iteration %u, %.1f ms/iteration, %d grid updates in total\n",
                std::string(gs::app::state_name(job_->state())).c_str(), job_->progress().backend.c_str(),
                job_->progress().threads, job_->progress().iteration, job_->progress().ms_per_iteration,
                grid_updates_);
  text += extra;
  std::fputs(text.c_str(), stdout);
  std::fflush(stdout);
  const auto& o = app_.options();
  if (!o.report.empty()) std::ofstream(o.report, std::ios::app) << text;
  if (!o.snapshot.empty()) {
    std::string err;
    if (snapshot_window(window_->window(), o.snapshot, &err))
      std::fprintf(stderr, "isolver-gui: snapshot %s\n", o.snapshot.c_str());
    else
      std::fprintf(stderr, "isolver-gui: snapshot failed: %s\n", err.c_str());
  }
  app_.quit_now(0);
}

}  // namespace isolver
