#include "controller.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>

#include "app/cards.hpp"
#include "app/format.hpp"
#include "app/paths.hpp"
#include "png.hpp"

namespace isolver {

using gs::app::NumberFormat;
using gs::app::ViewMode;
using Clock = std::chrono::steady_clock;

std::string load_spot(const std::string& file, gs::api::EngineOptions& engine, gs::api::Targets& targets) {
  std::ifstream in(file, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + file);
  std::ostringstream ss;
  ss << in.rdbuf();
  const auto doc = nlohmann::json::parse(ss.str());
  if (doc.value("schema", "") != "gs.spotdoc/1") return ss.str();  // a bare gs.spot/1
  // .ispot (gs.spotdoc/1): the spot plus engine options and targets (schemas/gs.spotdoc.v1.json).
  if (const auto e = doc.find("engine"); e != doc.end()) {
    engine.engine_id = e->value("engine_id", engine.engine_id);
    engine.threads = e->value("threads", 0);
    const std::string perf = e->value("perf", "balanced");
    engine.perf = perf == "max"          ? gs::api::Performance::kMax
                  : perf == "background" ? gs::api::Performance::kBackground
                                         : gs::api::Performance::kBalanced;
    if (const auto o = e->find("options"); o != e->end()) engine.engine_json = o->dump();
  }
  if (const auto t = doc.find("targets"); t != doc.end()) {
    targets.target_metric = t->value("target_metric", targets.target_metric);
    targets.max_iterations = t->value("max_iterations", targets.max_iterations);
    targets.max_seconds = t->value("max_seconds", targets.max_seconds);
  }
  return doc.at("spot").dump();
}

bool snapshot_window(const slint::Window& w, const std::string& png, std::string* error) {
  const auto buf = w.take_snapshot();
  if (!buf) {
    if (error) *error = "take_snapshot failed";
    return false;
  }
  return write_png_rgba(png, reinterpret_cast<const uint8_t*>(buf->begin()), buf->width(), buf->height(),
                        error);
}

SpotController::SpotController(RunOptions o) : opt_(std::move(o)), window_(SpotWindow::create()) {
  settings_ = gs::app::load_settings(gs::app::settings_file());
  engine_ = settings_.engine_options();
  targets_ = settings_.targets();
  spot_json_ = load_spot(opt_.spot_file, engine_, targets_);
  if (opt_.backend) {
    auto j =
        engine_.engine_json.empty() ? nlohmann::json::object() : nlohmann::json::parse(engine_.engine_json);
    j["backend"] = *opt_.backend;
    engine_.engine_json = j.dump();
  }
  if (opt_.threads > 0) engine_.threads = opt_.threads;
  if (opt_.target) targets_.target_metric = *opt_.target;
  if (opt_.max_iters) targets_.max_iterations = opt_.max_iters;
  if (opt_.measure_s > 0 && !opt_.target) {
    // Keep solving through the measurement window: a near-zero target, bounded by time.
    targets_.target_metric = 0.001;
    targets_.max_iterations = 0;
    targets_.max_seconds = opt_.measure_delay_s + opt_.measure_s + 30;
  }

  job_ = std::make_unique<gs::app::JobModel>(opt_.engine_id);
  browser_ = std::make_unique<gs::app::BrowserModel>(
      [](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); });
  gs::app::GridAppearance a;
  a.palette = settings_.action_palette();
  a.band_order = settings_.appearance.band_order;
  a.fill_by_weight = settings_.appearance.fill_by_weight;
  a.big_blind =
      gs::app::spot_big_blind(spot_json_);  // Units::kBigBlinds (set_source re-reads the solution's)
  browser_->set_appearance(a);
  gs::app::ViewState v = browser_->view();
  v.tab = gs::app::Tab::kBrowser;
  v.units = settings_.data.units;
  browser_->set_view(v);
  browser_->on_changed = [this] { apply_browser(); };

  auto& w = *window_;
  const MenuModels menus = make_menu_models();
  w.set_menu_file(menus.file);
  w.set_menu_edit(menus.edit);
  w.set_menu_view(menus.view);
  w.set_menu_navigate(menus.navigate);
  w.set_menu_tree(menus.tree);
  w.set_menu_solver(menus.solver);
  w.set_menu_help(menus.help);
  w.set_grid_cells(grid_.cells);
  w.set_grid_bands(grid_.bands);
  w.set_actions(grid_.actions);
  w.set_mix_bands(grid_.mix);
  w.set_window_title(to_ss("iSolver - " + std::filesystem::path(opt_.spot_file).stem().string()));

  w.on_command([this](slint::SharedString id) { command(std::string_view(id)); });
  w.on_node_entered([this](slint::SharedString text) {
    if (on_event) on_event("node-entered:" + std::string(text));
    std::string path(text);
    if (auto src = browser_->source()) {
      gs::api::Status st;
      const std::string canon = src->canonical_path(path, st);  // Pio id, canonical path or link
      if (st.ok() && !canon.empty()) path = canon;
    }
    browser_->go_to(path);
  });
  w.on_cell_hovered([this](int c) { set_hover(c); });
  w.on_cell_clicked([this](int c) {
    if (on_event) on_event("cell-clicked:" + std::to_string(c));
    pinned_ = pinned_ == c ? -1 : c;
    window_->set_pinned_cell(pinned_);
    set_hover(c);
  });
  w.on_action_clicked([this](int a, bool add) {
    if (on_event) on_event("action-clicked:" + std::to_string(a) + (add ? "+" : ""));
  });
  w.on_take_action([this](int display) {
    if (on_event) on_event("take-action:" + std::to_string(display));
    const auto* s = browser_->snapshot();
    if (!s || display < 0 || size_t(display) >= s->grid.actions.size()) return;
    browser_->take_action(s->grid.actions[size_t(display)].action);
  });
  w.window().on_close_requested([this] {
    if (shortcuts_) (*shortcuts_)->hide();
    job_->stop();
    return slint::CloseRequestResponse::HideWindow;
  });
  if (opt_.measure_s > 0 && !probe_.attach(w.window(), &probe_error_)) {
    std::fprintf(stderr, "isolver-gui: frame probe: %s\n", probe_error_.c_str());
  }
}

SpotController::~SpotController() {
  poll_timer_.stop();
  measure_timer_.stop();
  offscreen_timer_.stop();
  browser_.reset();  // joins the query thread before the job closes
  job_.reset();
}

void SpotController::start() {
  started_ = Clock::now();
  window_->show();
  poll_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(100), [this] { tick(); });
  if (opt_.autostart) command("tree.build");
  if (opt_.auto_quit_s > 0) {
    slint::Timer::single_shot(std::chrono::milliseconds(int64_t(opt_.auto_quit_s * 1000)), [this] {
      std::fprintf(stderr, "isolver-gui: auto-quit after %.1f s\n", opt_.auto_quit_s);
      quit();
    });
  }
}

void SpotController::quit() {
  job_->stop();
  if (shortcuts_) (*shortcuts_)->hide();
  window_->hide();
  slint::quit_event_loop();
}

gs::app::ViewState SpotController::view_with_mode(ViewMode m) const {
  gs::app::ViewState v = browser_->view();
  v.mode = m;
  return v;
}

void SpotController::command(std::string_view id) {
  if (on_event) on_event("command:" + std::string(id));
  using gs::app::JobCommand;
  const auto mode = [&](ViewMode m) {
    browser_->set_view(view_with_mode(m));
    window_->set_view_mode(int(m));
  };
  if (id == "tree.build") {
    const auto st = job_->build(spot_json_, engine_);
    if (!st.ok()) window_->set_error_text(to_ss("Build: " + st.message));
    went_ = false;
  } else if (id == "solver.go") {
    const auto st = job_->go(targets_);
    if (!st.ok()) window_->set_error_text(to_ss("Go: " + st.message));
    went_ = true;
  } else if (id == "solver.stop") {
    job_->stop();
  } else if (id == "view.mode.strategy") {
    mode(ViewMode::kStrategy);
  } else if (id == "view.mode.strategy_ev") {
    mode(ViewMode::kStrategyEv);
  } else if (id == "view.mode.ev") {
    mode(ViewMode::kEv);
  } else if (id == "view.mode.equity") {
    mode(ViewMode::kEquity);
  } else if (id == "view.mode.range") {
    mode(ViewMode::kRange);
  } else if (id == "view.units") {
    auto v = browser_->view();
    v.units = gs::app::Units((int(v.units) + 1) % 3);
    browser_->set_view(v);
  } else if (id == "view.grid_player") {
    auto v = browser_->view();
    using K = gs::app::GridSelection::Kind;
    if (v.grid.kind == K::kActor)
      v.grid = {K::kSeat, 0};
    else if (v.grid.seat == 0)
      v.grid = {K::kSeat, 1};
    else
      v.grid = {K::kActor, 0};
    browser_->set_view(v);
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
    window_->invoke_focus_node_field();
  } else if (id == "browser.escape") {
    pinned_ = -1;
    window_->set_pinned_cell(-1);
    set_hover(hover_);
  } else if (id == "help.shortcuts") {
    show_shortcuts();
  } else if (id == "app.quit") {
    quit();
  } else if (id == "app.about") {
    std::fprintf(stderr, "iSolver %s (S0 prototype); UI: Slint (slint.dev)\n", ISOLVER_VERSION);
  } else {
    window_->set_error_text(to_ss(std::string(id) + ": not in the S0 prototype"));
  }
}

void SpotController::show_shortcuts() {
  if (!shortcuts_) {
    shortcuts_ = ShortcutsWindow::create();
    auto& s = **shortcuts_;
    s.set_rows(shortcut_rows("", -1, true));
    s.on_filter_edited([this](slint::SharedString f) {
      (*shortcuts_)->set_rows(shortcut_rows(std::string(f), sort_column_, sort_ascending_));
    });
    s.on_sort([this](int col, bool asc) {
      sort_column_ = col;
      sort_ascending_ = asc;
      if (on_event) on_event("sort:" + std::to_string(col) + (asc ? "+" : "-"));
      (*shortcuts_)->set_rows(shortcut_rows(std::string((*shortcuts_)->get_filter()), col, asc));
    });
  }
  (*shortcuts_)->show();
}

void SpotController::tick() {
  const auto u = job_->poll();
  if (u.state_changed || u.progressed || u.new_log_lines) apply_job();
  if (u.rebuilt) {
    applied_ = nullptr;  // set_source drops the snapshot; a new one may reuse its address
    browser_->set_source(job_->solution());
  }
  const auto state = job_->state();
  if (opt_.autostart && !went_ && state == gs::api::JobState::kReady) command("solver.go");
  // 10 Hz grid feed while solving (D5): re-query the current node when the iteration moved and the previous
  // query has been answered. A query waits for the next batch boundary (<= one batch).
  const bool live = state == gs::api::JobState::kRunning || state == gs::api::JobState::kStopping ||
                    state == gs::api::JobState::kStopped || state == gs::api::JobState::kFinished;
  if (live && browser_->source() && !browser_->loading() && job_->progress().iteration != shown_iteration_) {
    shown_iteration_ = job_->progress().iteration;
    browser_->refresh();
  }
  if (state == gs::api::JobState::kRunning && !running_seen_) {
    running_seen_ = true;
    running_since_ = Clock::now();
  }
  if (opt_.measure_s > 0) measure_tick();
}

void SpotController::apply_job() {
  auto& w = *window_;
  using gs::app::JobCommand;
  w.set_status_text(to_ss(job_->status_line()));
  w.set_can_build(job_->can(JobCommand::kBuild));
  w.set_can_go(job_->can(JobCommand::kGo));
  w.set_can_stop(job_->can(JobCommand::kStop));
  if (!job_->log().empty()) w.set_log_tail(to_ss(job_->log().back()));
}

void SpotController::apply_browser() {
  const auto t0 = Clock::now();
  auto& w = *window_;
  w.set_grid_dimmed(browser_->loading() && browser_->snapshot() &&
                    browser_->snapshot()->node().header.path != browser_->path());
  const gs::api::Status& err = browser_->error();
  w.set_error_text(err.ok() ? slint::SharedString() : to_ss(err.message));
  const gs::app::BrowserSnapshot* s = browser_->snapshot();
  if (!s || s == applied_) return;  // on_changed also fires for loading / error changes
  applied_ = s;
  grid_.apply(s->grid);
  ++grid_updates_;
  const auto& h = s->node().header;
  const auto& seats = s->node().seats;
  w.set_grid_title(to_ss(s->grid.title + "   @ it " + std::to_string(s->node().iteration)));
  std::string board;
  for (const int c : h.board) board += gs::app::card_name(c);
  std::string line = board + "  pot " + std::to_string(h.pot) + "   ";
  for (size_t i = 0; i + 1 < s->nav->line.size(); ++i) {
    const auto& n = s->nav->line[i];
    if (n.taken < 0 || size_t(n.taken) >= n.actions.size()) continue;
    const std::string who =
        n.actor >= 0 && size_t(n.actor) < seats.size() ? seats[size_t(n.actor)].role + " " : "";
    line += (i ? "  >  " : "") + who + n.actions[size_t(n.taken)].label;
  }
  w.set_line_text(to_ss(line));
  if (h.path != shown_path_) {  // only on navigation, so a 10 Hz refresh never overwrites typing
    shown_path_ = h.path;
    w.set_node_path(
        to_ss(settings_.data.node_id == gs::app::NodeIdForm::kPio && !h.pio_id.empty() ? h.pio_id : h.path));
  }
  std::string info = "Board " + board + "    Pot " + std::to_string(h.pot) + "\n";
  for (size_t i = 0; i < seats.size(); ++i) {
    const auto sum = gs::app::range_summary(s->node(), int(i));
    info += seats[i].role + " (" + seats[i].id + ")  " + NumberFormat::fixed(sum.combos, 1) + " combos";
    if (i < h.stacks.size()) info += "   stack " + std::to_string(h.stacks[i]);
    if (sum.ev) info += "   EV " + NumberFormat::fixed(*sum.ev, 2);
    info += "\n";
  }
  info += "strategy @ it " + std::to_string(s->node().iteration) + "    query " +
          NumberFormat::fixed(s->latency_ms, 1) + " ms";
  w.set_node_info(to_ss(info));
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

void SpotController::set_hover(int cls) {
  hover_ = cls;
  const int c = pinned_ >= 0 ? pinned_ : cls;
  const auto* s = browser_->snapshot();
  std::string title;
  std::shared_ptr<slint::Model<ComboRowData>> rows;
  std::shared_ptr<slint::Model<slint::SharedString>> cols;
  if (s)
    combo_detail(s->node(), s->grid, browser_->appearance().palette, c, title, rows, cols);
  else
    rows = std::make_shared<slint::VectorModel<ComboRowData>>(),
    cols = std::make_shared<slint::VectorModel<slint::SharedString>>();
  window_->set_combo_title(to_ss(title));
  window_->set_combo_rows(rows);
  window_->set_combo_columns(cols);
}

void SpotController::measure_tick() {
  if (measuring_done_) return;
  const bool running = job_->state() == gs::api::JobState::kRunning;
  if (!probe_.running()) {
    if (running && first_grid_ && running_seen_ &&
        Clock::now() - running_since_ > std::chrono::duration<double>(opt_.measure_delay_s)) {
      window_->set_frame_probe(true);
      probe_.start();
      std::fprintf(stderr, "isolver-gui: measuring frames for %.1f s at iteration %u\n", opt_.measure_s,
                   job_->progress().iteration);
      measure_timer_.start(slint::TimerMode::SingleShot,
                           std::chrono::milliseconds(int64_t(opt_.measure_s * 1000)),
                           [this] { finish_measurement(); });
      // No frames after 300 ms: the window is not being composited; pump offscreen renders instead.
      slint::Timer::single_shot(std::chrono::milliseconds(300), [this] {
        if (measuring_done_ || probe_.frames() >= 3) return;
        std::fprintf(stderr,
                     "isolver-gui: no on-screen frames (window not composited); rendering offscreen\n");
        offscreen_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(16), [this] {
          const auto t0 = Clock::now();
          (void)window_->window().take_snapshot();
          probe_.note_offscreen(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        });
      });
    }
    return;
  }
  if (!running) finish_measurement();  // the solve ended early: report what was measured
}

void SpotController::finish_measurement() {
  if (measuring_done_) return;
  measuring_done_ = true;
  offscreen_timer_.stop();
  probe_.stop();
  window_->set_frame_probe(false);
  const auto st = probe_.stats();
  std::string text = FrameProbe::format(st);
  char extra[400];
  std::snprintf(
      extra, sizeof extra,
      "  solve: %s, backend %s, %d threads, iteration %u, %.1f ms/iteration, %d grid updates in total\n",
      std::string(gs::app::state_name(job_->state())).c_str(), job_->progress().backend.c_str(),
      job_->progress().threads, job_->progress().iteration, job_->progress().ms_per_iteration, grid_updates_);
  text += extra;
  std::fputs(text.c_str(), stdout);
  std::fflush(stdout);
  if (!opt_.report.empty()) std::ofstream(opt_.report, std::ios::app) << text;
  if (!opt_.snapshot.empty()) {
    std::string err;
    if (snapshot_window(window_->window(), opt_.snapshot, &err))
      std::fprintf(stderr, "isolver-gui: snapshot %s\n", opt_.snapshot.c_str());
    else
      std::fprintf(stderr, "isolver-gui: snapshot failed: %s\n", err.c_str());
  }
  if (opt_.auto_quit_s > 0 || opt_.measure_s > 0) quit();
}

}  // namespace isolver
