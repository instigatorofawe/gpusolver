#include "app/workspace.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <nlohmann/json.hpp>

#include "app/commands.hpp"
#include "app/errors.hpp"
#include "app/file_io.hpp"
#include "app/grid_model.hpp"
#include "app/node_path.hpp"
#include "app/spot_estimate.hpp"
#include "app/views.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/threads.hpp"

namespace gs::app {

using gs::api::Code;
using gs::api::JobState;
using gs::api::Performance;
using gs::api::Status;
using nlohmann::json;

std::string_view answer_title(Answer a) {
  switch (a) {
    case Answer::kSave:
      return "Save…";
    case Answer::kStopAndSave:
      return "Stop and Save…";
    case Answer::kDiscard:
      return "Discard";
    case Answer::kCancel:
      return "Cancel";
    case Answer::kOpenAnyway:
      return "Open Anyway";
    case Answer::kBuildAnyway:
      return "Build Anyway";
  }
  return "";
}

namespace {

Outcome done(Status st = {}) {
  Outcome o;
  o.status = std::move(st);
  return o;
}
Outcome kind(Outcome::Kind k) {
  Outcome o;
  o.kind = k;
  return o;
}

bool has_solve(JobState s) { return s == JobState::kStopped || s == JobState::kFinished; }

// Only an .ispot is written back in place: a spot opened from a bare gs.spot/2 .json keeps its schema for
// other tools, so Save asks for an .ispot (as the Swift app's writableContentTypes [.ispot]).
bool saves_in_place(const DocumentModel& d) { return !d.untitled() && d.file().extension() == ".ispot"; }

constexpr std::string_view kStrategyData[] = {"view.data:strategy", "view.data:strategy_ev"};
constexpr std::array<std::pair<std::string_view, ViewMode>, 5> kModes = {{
    {"view.mode.strategy", ViewMode::kStrategy},
    {"view.mode.strategy_ev", ViewMode::kStrategyEv},
    {"view.mode.ev", ViewMode::kEv},
    {"view.mode.equity", ViewMode::kEquity},
    {"view.mode.range", ViewMode::kRange},
}};
constexpr std::array<std::pair<std::string_view, Units>, 3> kUnitIds = {{
    {"view.units.chips", Units::kChips},
    {"view.units.pct", Units::kPotPercent},
    {"view.units.bb", Units::kBigBlinds},
}};
constexpr std::array<std::pair<std::string_view, Performance>, 3> kPerfIds = {{
    {"solver.perf.background", Performance::kBackground},
    {"solver.perf.balanced", Performance::kBalanced},
    {"solver.perf.max", Performance::kMax},
}};
constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kBackendIds = {{
    {"solver.backend.hybrid", "hybrid"},
    {"solver.backend.cpu", "cpu"},
}};

template <class T, size_t N>
const T* lookup(const std::array<std::pair<std::string_view, T>, N>& table, std::string_view id) {
  for (const auto& [k, v] : table)
    if (k == id) return &v;
  return nullptr;
}

}  // namespace

bool is_window_command(std::string_view id) {
  if (id.starts_with("view.data:")) return true;  // L2: the data buttons (data_buttons), not catalog entries
  if (!find_command(id)) return false;
  return !(id.starts_with("app.") || id.starts_with("help.") || id == "file.new" || id == "file.open" ||
         id == kOpenRecentId || id == kTemplatesId || id == kLoadRangeId || id == "file.save_range_as" ||
         id == "edit.cut" || id == "edit.copy" || id == "edit.paste" || id == "edit.select_all" ||
         id == "tree.copy_config" || id == "tree.paste_config" || id == "nav.clear" || id == "browser.escape" ||
         id == "nav.go_to_node" || id == "nav.choose_card" || id == "file.edit_as_new" ||
           id == "view.folded_hands");
}

Workspace::Workspace(WorkspaceEnv env, const Settings& settings, SpotDocument doc, std::filesystem::path file)
    : env_(std::move(env)),
      settings_(settings),
      document_(doc.spot_json.empty() ? default_spot_document() : std::move(doc), std::move(file)),
      perf_(settings.solver.perf) {
  const SpotDocument& d = document_.doc();
  if (d.engine) perf_ = d.engine->perf;
  job_ = std::make_unique<JobModel>(job_engine_id());
  browser_ = std::make_unique<BrowserModel>(env_.post_to_ui);
  ViewState v = d.view.empty() ? ViewState{} : ViewState::decode(d.view);
  if (d.view.empty()) v.units = settings.data.units;
  // gui.md §2.14 (deviation register, tabs): a spot opens on Tree building (nothing to browse before
  // Build), a solution on Browser (open_solution). The document's view keeps its mode, grid and units; the
  // window's own last tab comes back through AppModel's UI state.
  v.tab = Tab::kTree;
  browser_->set_view(v);
  GridAppearance a = browser_->appearance();
  a.palette = settings.action_palette();
  a.band_order = settings.appearance.band_order;
  a.fill_by_weight = settings.appearance.fill_by_weight;
  browser_->set_appearance(a);
  browser_->set_custom_groups(settings.data.explorer.custom);  // U7: the filter's custom groups
  document_.on_changed = [this](bool spot_changed) {
    if (spot_changed && document_.spot_revision() != built_spot_revision_) job_->set_setup_edited();
  };
}

Workspace::~Workspace() {
  document_.on_changed = nullptr;
  cancel_parking();
  browser_.reset();  // cancels its query before the solution goes
  loader_.unload();
  job_.reset();
  cleanup_parked_cache();
}

void Workspace::cancel_parking() {
  if (park_thread_.joinable()) {
    if (park_task_) {
      std::lock_guard lk(park_task_->mu);
      park_task_->abandoned = true;
    }
    park_thread_.detach();
    park_task_.reset();
  }
  parking_ = false;
}

void Workspace::cleanup_parked_cache() {
  if (parked_is_cache_ && !parked_file_.empty()) {
    std::error_code ec;
    std::filesystem::remove(parked_file_, ec);
  }
  parked_is_cache_ = false;
  parked_file_.clear();
}

// ---------------------------------------------------------------------------------------------------------
// Browse mode
// ---------------------------------------------------------------------------------------------------------

Status Workspace::open_solution(const std::filesystem::path& file) {
  Status st = loader_.start(file);
  if (!st.ok()) {
    set_status(st, "Open");
    return st;
  }
  browse_mode_ = true;
  solution_file_ = file;
  set_tab(Tab::kBrowser);  // show the open progress / failure panel right away (gui.md §2.2)
  return st;
}

std::string Workspace::solution_id() const {
  if (browse_mode_) return loader_.solution_id();
  if (parked_reloaded_) return !parked_solution_id_.empty() ? parked_solution_id_ : loader_.solution_id();
  if (parked_) return parked_solution_id_;
  const auto& s = job_->last_save();
  return s && s->status.ok() && job_->solution_saved() ? s->solution_id : std::string();
}

bool Workspace::can_continue_solution() const {
  return browse_mode_ && loader_.phase() == SolutionLoader::Phase::kOpen && loader_.resumable() && !loader_.saving();
}

Outcome Workspace::continue_solution() {
  if (!can_continue_solution()) return kind(Outcome::Kind::kDisabled);
  return continue_from_file(solution_file_);
}

Outcome Workspace::continue_from_file(const std::filesystem::path& file_in, std::string known_spot_json) {
  // Copy before mutating solution_file_ (continue_solution() passes solution_file_ by reference).
  const std::filesystem::path file = file_in;
  if (job_->saving() || loader_.saving()) {
    Status st{Code::kBusy, "a solution save is running", ""};
    set_status(st, "Continue");
    return done(st);
  }
  remember_ui_state();
  const std::string keep_path = browser_->path();
  const std::string keep_view = browser_->view().encode();
  // Never inherit an unrelated default spot when continuing a file from Library / CLI: take the known
  // spot_json (from browse loader or Library detail) if available, otherwise sync from job_->solution()->spot_json()
  // off the UI thread once Job::build_from_file finishes restoring in tick().
  std::string spot_json = !known_spot_json.empty() ? std::move(known_spot_json)
                          : browse_mode_           ? loader_.spot_json()
                                                   : std::string();
  // Free the browse-only arena before allocating the training arena (no double memory).
  cancel_parking();
  browser_->set_source(nullptr);
  loader_.unload();
  cleanup_parked_cache();
  parked_ = false;
  parked_reloaded_ = false;
  parked_unsaved_ = false;
  parked_bytes_ = 0;
  parked_status_line_.clear();
  parked_solution_id_.clear();
  browse_mode_ = false;
  solution_file_.clear();
  continued_from_ = file;
  if (!spot_json.empty()) {
    sync_spot_from_solution_ = false;
    SpotDocument d;
    d.spot_json = std::move(spot_json);
    d.name = file.stem().string();
    d.last_path = keep_path.empty() ? "-" : keep_path;
    d.view = keep_view;
    document_.reset(std::move(d));
  } else {
    sync_spot_from_solution_ = true;
    document_.set_ui_state(keep_path.empty() ? "-" : keep_path, keep_view);
  }
  const gs::api::EngineOptions opts = engine_options();
  requested_backend_ = "hybrid";
  if (const json eo = json::parse(opts.engine_json.empty() ? "{}" : opts.engine_json, nullptr, false); eo.is_object())
    if (const auto it = eo.find("backend"); it != eo.end() && it->is_string()) requested_backend_ = *it;
  Status st = job_->build_from_file(file, opts);
  if (st.ok()) {
    built_spot_revision_ = document_.spot_revision();
    finished_seen_ = false;
    shown_iteration_ = 0;
    status_ = "Restoring " + file.filename().string() + "...";
  } else {
    sync_spot_from_solution_ = false;
    set_status(st, "Continue");
  }
  return done(st);
}

uint64_t Workspace::arena_bytes() const {
  if (parked_) return 0;
  if (browse_mode_ || parked_reloaded_) {
    if (loader_.solution()) return loader_.solution()->memory_bytes();
    return 0;
  }
  if (loader_.solution()) return loader_.solution()->memory_bytes();
  return job_->progress().memory_bytes;
}

bool Workspace::can_park() const {
  if (parked_ || parking_ || has_pending() || saving_solution()) return false;
  if (browse_mode_ || parked_reloaded_)
    return loader_.phase() == SolutionLoader::Phase::kOpen && loader_.solution() != nullptr;
  const JobState s = job_->state();
  return (s == JobState::kStopped || s == JobState::kFinished) && job_->solution() != nullptr;
}

Status Workspace::park(const std::filesystem::path& cache_dir) {
  if (!can_park()) return {Code::kBusy, "window cannot be parked right now", ""};
  const uint64_t prev_bytes = arena_bytes();
  remember_ui_state();
  if (browse_mode_) {
    browser_->set_source(nullptr);
    loader_.unload();
    parked_file_ = solution_file_;
    parked_is_cache_ = false;
    parked_bytes_ = prev_bytes;
    parked_ = true;
    status_ = "Parked to save memory — focus this window to reload";
    return {};
  }
  // Reloaded parked live solve: reuse its existing cache / saved file without rewriting it.
  if (parked_reloaded_) {
    std::error_code ec;
    if (parked_file_.empty() || !std::filesystem::exists(parked_file_, ec))
      return {Code::kNotFound, "parked cache file is missing", ""};
    browser_->set_source(nullptr);
    loader_.unload();
    parked_reloaded_ = false;
    parked_bytes_ = prev_bytes;
    parked_ = true;
    status_ = "Parked to save memory — focus this window to reload";
    return {};
  }
  // Live finished / stopped job: reuse an existing saved file synchronously when up to date.
  std::error_code ec;
  if (job_->solution_saved() && job_->last_save() && job_->last_save()->status.ok() &&
      std::filesystem::exists(job_->last_save()->file, ec)) {
    std::filesystem::path target = job_->last_save()->file;
    const std::string sol_id = job_->last_save()->solution_id;
    browser_->set_source(nullptr);
    job_->close();
    job_ = std::make_unique<JobModel>(job_engine_id());
    parked_file_ = std::move(target);
    parked_is_cache_ = false;
    parked_unsaved_ = false;
    parked_status_line_.clear();
    parked_solution_id_ = sol_id;
    parked_bytes_ = prev_bytes;
    parked_ = true;
    status_ = "Parked to save memory — focus this window to reload";
    return {};
  }
  // Unsaved live solve: write Standard cache off the UI thread (gui_contracts.md §4.10), then close job_ in tick().
  if (cache_dir.empty()) return {Code::kInvalidArgument, "no cache directory for parking", ""};
  const SolutionRef sol = job_->solution();
  if (!sol) return {Code::kInvalidArgument, "no live solution to park", ""};
  const std::string stem = sanitize_file_name("parked-" + document_.display_name());
  auto task = std::make_shared<ParkTask>();
  task->prev_bytes = prev_bytes;
  task->unsaved = job_->has_unsaved_solve();
  task->status_line = job_->status_line();
  park_task_ = task;
  parking_ = true;
  status_ = "Parking to save memory...";
  park_thread_ = std::thread([task, sol, cache_dir, stem] {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    std::error_code dir_ec;
    std::filesystem::create_directories(cache_dir, dir_ec);
    gs::api::SaveResult r;
    std::filesystem::path target;
    if (dir_ec) {
      r.status = {Code::kIo, "cannot create park cache: " + dir_ec.message(), ""};
    } else {
      target = unique_path(cache_dir, stem, ".isol");
      r = sol->save(target.string(), gs::api::SaveMode::kStandard);
    }
    bool drop_file = false;
    {
      std::lock_guard lk(task->mu);
      task->target = target;
      task->result = std::move(r);
      drop_file = task->abandoned || !task->result.status.ok();
    }
    if (drop_file && !target.empty()) {
      std::error_code rm_ec;
      std::filesystem::remove(target, rm_ec);
    }
    task->done.store(true, std::memory_order_release);
  });
  return {};
}

Status Workspace::unpark() {
  if (parking_) {
    // User focused the window before async parking finished: cancel park and keep live job intact!
    cancel_parking();
    status_.clear();
    return {};
  }
  if (!parked_) return {};
  if (parked_file_.empty()) {
    parked_ = false;
    return {Code::kNotFound, "no parked file to reload", ""};
  }
  Status st = loader_.start(parked_file_);
  if (!st.ok()) {
    set_status(st, "Reload");
    return st;
  }
  parked_ = false;
  status_ = "Reloading parked solution...";
  return {};
}

SpotDocument Workspace::spot_as_new() const {
  SpotDocument d;
  d.spot_json = document_.doc().spot_json;
  d.name = document_.doc().name;
  d.engine = document_.doc().engine;
  d.targets = document_.doc().targets;
  return d;
}

// ---------------------------------------------------------------------------------------------------------
// Window state
// ---------------------------------------------------------------------------------------------------------

void Workspace::set_tab(Tab t) {
  ViewState v = browser_->view();
  v.tab = t;
  browser_->set_view(v);
  if (t == Tab::kBrowser && !browse_mode_ && browser_->source() && !browser_->loading() &&
      job_->progress().iteration != shown_iteration_) {
    shown_iteration_ = job_->progress().iteration;
    browser_->refresh();
  }
}

std::string Workspace::window_title() const {
  if (browse_mode_) return solution_file_.filename().string();
  return document_.window_title();
}

// ---------------------------------------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------------------------------------

bool Workspace::can(std::string_view id) const {
  if (id == "browser.escape") id = "nav.clear";
  const Command* c = find_command(id);
  if (c && !c->available()) return false;
  if (c && c->bare_key && text_input_active_) return false;  // U1-4
  const JobModel& j = *job_;
  const bool source = browser_->source() != nullptr;
  if (id == "file.save") return !browse_mode_;
  if (id == "file.save_as") return true;
  if (id == "file.save_solution")
    return (browse_mode_ || parked_reloaded_)
               ? (loader_.phase() == SolutionLoader::Phase::kOpen && loader_.solution() != nullptr && !loader_.saving())
               : (j.can(JobCommand::kSave) && has_solve(j.state()) && !parking_);
  if (id == "file.edit_as_new")
    return (!browse_mode_ || loader_.phase() == SolutionLoader::Phase::kOpen) && !document_.doc().spot_json.empty();
  if (id == "file.close") return true;
  if (id == "edit.undo") return !text_input_active_ && document_.undo_stack().can_undo();
  if (id == "edit.redo") return !text_input_active_ && document_.undo_stack().can_redo();
  // view.grid* is gated on Feature::kDoubleGrid via Command::available() above (U8).
  if (id.starts_with("view.tab.") || id.starts_with("view.mode.") || id.starts_with("view.grid") ||
      id.starts_with("view.units") || id.starts_with("view.panel.") || id.starts_with("view.cell.") ||
      id == "view.folded_hands")
    return true;
  if (id.starts_with("view.data:")) return data_view(id).has_value();
  if (id == "view.zoom_in") return zoom_ < 3;
  if (id == "view.zoom_out") return zoom_ > -3;
  if (id == "nav.back") return source && browser_->can_back();
  if (id == "nav.forward") return source && browser_->can_forward();
  if (id == "nav.up") return source && browser_->path() != "-";
  if (id == "nav.action") return source && settings_.shortcuts.number_keys_take_actions;
  if (id == "nav.root" || id == "nav.refresh" || id == "nav.go_to_node") return source;
  if (id == "nav.clear") return true;
  // ---- S2 U4a: card navigation (BrowserModel; card_nav.hpp).
  if (const auto mv = card_move_for(id)) return source && browser_->can_move_card(mv->first, mv->second);
  if (id == "nav.choose_card") return browser_->can_choose_card();  // the shell opens the picker
  // ---- end U4a
  if (id.starts_with("nav.")) return false;
  if (id == "tree.build") return !browse_mode_ && j.can(JobCommand::kBuild);
  if (id == "tree.copy_config") return true;
  if (id == "tree.paste_config") return !browse_mode_;
  if (id == "solver.go") return !browse_mode_ && !parking_ && j.can(JobCommand::kGo);
  if (id == "solver.stop") return !browse_mode_ && j.can(JobCommand::kStop);
  if (id == "solver.reset")
    return !browse_mode_ && j.can(JobCommand::kBuild) && (has_solve(j.state()) || j.state() == JobState::kReady);
  if (id.starts_with("solver.perf.") || id.starts_with("solver.backend.")) return !browse_mode_;
  if (id == "solver.show_log") return true;
  return false;
}

bool Workspace::is_on(std::string_view id) const {
  const ViewState& v = browser_->view();
  if (id == "view.tab.tree") return v.tab == Tab::kTree;
  if (id == "view.tab.browser") return v.tab == Tab::kBrowser;
  if (const ViewMode* m = lookup(kModes, id)) {
    // The strategy views show the actor (as their data buttons do).
    if (*m == ViewMode::kStrategy || *m == ViewMode::kStrategyEv)
      return data_view_on(kStrategyData[*m == ViewMode::kStrategyEv ? 1 : 0]);
    return v.mode == *m;
  }
  if (const Units* u = lookup(kUnitIds, id)) return v.units == *u;
  using K = GridSelection::Kind;
  if (id == "view.grid.actor") return v.grid.kind != K::kSeat;
  if (id == "view.grid.oop") return v.grid.kind == K::kSeat && v.grid.seat == 0;
  if (id == "view.grid.ip") return v.grid.kind == K::kSeat && v.grid.seat == 1;
  if (id == "view.folded_hands") return settings_.data.show_folded_hands;
  if (id == "view.cell.range_height") return browser_->appearance().fill_by_weight;
  if (id == "view.cell.full") return !browser_->appearance().fill_by_weight;
  if (id == "view.panel.node") return panels_.node;
  if (id == "view.panel.combo") return panels_.combo;
  if (id == "view.panel.dock") return panels_.dock;
  if (id == "solver.show_log") return false;  // L2: a plain command (the log lives on the Tree tab)
  if (id.starts_with("view.data:")) return data_view_on(id);
  if (const Performance* p = lookup(kPerfIds, id)) return perf_ == *p;
  if (const std::string_view* b = lookup(kBackendIds, id)) {
    const json o = json::parse(engine_options().engine_json, nullptr, false);
    const std::string cur = o.is_object() && o.contains("backend") && o["backend"].is_string()
                                ? o["backend"].get<std::string>()
                                : settings_.solver.backend;
    return cur == *b;
  }
  return false;
}

Outcome Workspace::perform(std::string_view id) {
  if (!is_window_command(id)) return kind(Outcome::Kind::kUnhandled);
  if (!can(id)) return kind(Outcome::Kind::kDisabled);

  if (id == "file.close") return close(false);
  if (id == "file.save")
    return !saves_in_place(document_) ? ask_save_spot(Pending::kNone) : done([&] {
      Status st = document_.save();
      set_status(st, "Save");
      if (st.ok() && env_.on_file_used) env_.on_file_used(document_.file());
      return st;
    }());
  if (id == "file.save_as") return ask_save_spot(Pending::kNone);
  if (id == "file.save_solution") return ask_save_solution(Pending::kNone);
  if (id == "edit.undo") return done(document_.undo() ? Status{} : Status{Code::kInvalidArgument, "nothing to undo", ""});
  if (id == "edit.redo") return done(document_.redo() ? Status{} : Status{Code::kInvalidArgument, "nothing to redo", ""});

  if (id == "view.tab.tree") return set_tab(Tab::kTree), done();
  if (id == "view.tab.browser") return set_tab(Tab::kBrowser), done();
  if (const ViewMode* m = lookup(kModes, id)) {
    // Strategy and Strategy+EV are the actor's (Pio; the data buttons): they bring the grid back to the
    // actor.
    if (*m == ViewMode::kStrategy || *m == ViewMode::kStrategyEv) {
      ViewState v = browser_->view();
      v.mode = *m;
      v.grid = {};
      browser_->set_view(v);
      return done();
    }
    return browser_->set_mode(*m), done();
  }
  if (const Units* u = lookup(kUnitIds, id)) return browser_->set_units(*u), done();
  if (id == "view.units") return browser_->cycle_units(), done();
  if (id == "view.grid_player") return browser_->cycle_grid(), done();
  using K = GridSelection::Kind;
  if (id == "view.grid.actor") return browser_->set_grid({K::kActor, 0}), done();
  if (id == "view.grid.oop") return browser_->set_grid({K::kSeat, 0}), done();
  if (id == "view.grid.ip") return browser_->set_grid({K::kSeat, 1}), done();
  if (id == "view.cell.range_height" || id == "view.cell.full") {
    GridAppearance a = browser_->appearance();
    a.fill_by_weight = id == "view.cell.range_height";
    browser_->set_appearance(a);
    return done();
  }
  if (id == "view.panel.node") return panels_.node = !panels_.node, done();
  if (id == "view.panel.combo") return panels_.combo = !panels_.combo, done();
  if (id == "view.panel.dock") return panels_.dock = !panels_.dock, done();
  // L2: the Browser has no log pane any more; Show Log brings up the Tree tab, whose right column holds it.
  if (id == "solver.show_log") return set_tab(Tab::kTree), done();
  if (id.starts_with("view.data:")) {
    const auto v = data_view(id);
    if (!v) return done(Status{Code::kInvalidArgument, "no such data view", std::string(id)});
    browser_->set_view(*v);
    return done();
  }
  if (id == "view.zoom_in") return ++zoom_, done();
  if (id == "view.zoom_out") return --zoom_, done();

  if (id == "nav.back") return browser_->back(), done();
  if (id == "nav.forward") return browser_->forward(), done();
  if (id == "nav.up") return browser_->up(), done();
  if (id == "nav.root") return browser_->root(), done();
  if (id == "nav.refresh") return browser_->refresh(true), done();
  if (id == "nav.action") return take_action_key(1);
  if (const auto mv = card_move_for(id)) return browser_->move_card(mv->first, mv->second), done();  // S2 U4a

  if (id == "tree.build" || id == "solver.reset") {
    pending_ = id == "tree.build" ? Pending::kRebuild : Pending::kReset;
    Outcome o = build(false, false);
    if (o.kind != Outcome::Kind::kPrompt) pending_ = Pending::kNone;
    return o;
  }
  if (id == "solver.go") return go();
  if (id == "solver.stop") {
    Status st = job_->stop();
    set_status(st, "Stop");
    return done(st);
  }
  if (const Performance* p = lookup(kPerfIds, id)) {
    perf_ = *p;
    Status st;
    if (job_->state() != JobState::kEmpty) st = job_->set_performance(*p, engine_options().threads);
    set_status(st, "Performance");
    return done(st);
  }
  if (const std::string_view* b = lookup(kBackendIds, id)) {
    set_backend(std::string(*b));
    return done();
  }
  return kind(Outcome::Kind::kUnhandled);
}

Outcome Workspace::take_action_key(int n) {
  // U1-4, and Settings ▸ Shortcuts "Number keys 1-9 take actions".
  if (text_input_active_ || !settings_.shortcuts.number_keys_take_actions) return kind(Outcome::Kind::kDisabled);
  const BrowserSnapshot* s = browser_->snapshot();
  if (!s || n < 1) return kind(Outcome::Kind::kDisabled);
  const auto& actions = s->node().header.actions;
  const auto order = band_permutation(actions, browser_->appearance().band_order);
  if (size_t(n) > order.size()) return kind(Outcome::Kind::kDisabled);
  browser_->take_action(order[size_t(n - 1)]);
  return done();
}

// ---------------------------------------------------------------------------------------------------------
// Build / Go
// ---------------------------------------------------------------------------------------------------------

std::string Workspace::job_engine_id() const {
  const SpotDocument& d = document_.doc();
  return d.engine && !env_.force_engine_id ? d.engine->engine_id : env_.engine_id;
}

bool Workspace::supports_tree_editing() const {
  const std::string target = estimate_engine_id(job_engine_id());
  for (const auto& e : gs::api::engines()) {
    if (e.id == target) return e.caps.tree_editing;
  }
  return false;
}

bool Workspace::supports_runouts() const {
  return browser_ && browser_->source() && browser_->source()->capabilities().runouts;
}

gs::api::EngineOptions Workspace::engine_options() const {
  gs::api::EngineOptions o = document_.doc().engine_options(settings_.engine_options());
  o.perf = perf_;
  if (env_.adjust_options) env_.adjust_options(o);
  if (env_.force_engine_id) o.engine_id = env_.engine_id;
  return o;
}

gs::api::Targets Workspace::go_targets() const {
  gs::api::Targets t = document_.doc().effective_targets(settings_.targets());
  if (env_.adjust_targets) env_.adjust_targets(t);
  return t;
}

std::optional<ViewState> Workspace::data_view(std::string_view id) const {
  const BrowserSnapshot* snap = browser_->snapshot();
  const size_t seats = snap ? snap->node().seats.size() : 0;
  return data_button_view(browser_->view(), id, seats);
}

bool Workspace::data_view_on(std::string_view id) const {
  const BrowserSnapshot* snap = browser_->snapshot();
  return data_button_on(browser_->view(), id, snap ? snap->node().header.actor : -1,
                        snap ? snap->node().seats.size() : 0);
}

std::string Workspace::encode_panels(const Panels& p) {
  std::string s;
  for (const auto& [on, name] :
       {std::pair{p.node, "node"}, {p.combo, "combo"}, {p.dock, "dock"}, {p.log, "log"}})
    if (on) s += (s.empty() ? "" : ",") + std::string(name);
  return s.empty() ? "none" : s;
}

Workspace::Panels Workspace::decode_panels(std::string_view s) {
  if (s.empty()) return Panels{};
  Panels p{false, false, false, false};
  size_t start = 0;
  while (start <= s.size()) {
    const size_t comma = s.find(',', start);
    const std::string_view t =
        s.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
    p.node |= t == "node";
    p.combo |= t == "combo";
    p.dock |= t == "dock";
    p.log |= t == "log";
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  return p;
}

Prompt Workspace::rebuild_prompt() const {
  Prompt p;
  p.kind = Prompt::Kind::kRebuildUnsaved;
  const bool reset = pending_ == Pending::kReset;
  const std::string line = job_->has_unsaved_solve() ? job_->status_line() : parked_status_line_;
  p.title = "Save the solve of “" + document_.display_name() + "” before " + (reset ? "resetting" : "rebuilding") + "?";
  p.message = "The current solution (" + (line.empty() ? std::string("parked") : line) + ") is not saved. " +
              (reset ? "Resetting" : "Building the tree again") + " discards it.";
  p.buttons = {Answer::kSave, Answer::kCancel, Answer::kDiscard};
  p.discard_title = reset ? "Discard and Reset" : "Discard and Rebuild";
  return p;
}

void Workspace::note_estimate(const std::string& spot_json, const gs::api::EngineOptions& opts,
                              const gs::api::Estimate& est) {
  cached_est_key_ = estimate_cache_key(spot_json, opts);
  cached_est_ = est;
}

bool Workspace::has_cached_estimate(const std::string& spot_json, const gs::api::EngineOptions& opts) const {
  return cached_est_.has_value() && cached_est_key_ == estimate_cache_key(spot_json, opts);
}

std::optional<gs::api::Estimate> Workspace::preflight_estimate(const std::string& spot_json,
                                                               const gs::api::EngineOptions& opts) const {
  if (env_.preflight_estimate) return env_.preflight_estimate(spot_json, opts);
  const std::string eng = job_engine_id();
  if (eng.starts_with("hu_postflop_stub") || eng.starts_with("hu_postflop_fixtures")) return std::nullopt;
  const std::string key = estimate_cache_key(spot_json, opts);
  if (cached_est_ && cached_est_key_ == key) return *cached_est_;
  gs::api::EngineOptions eo = opts;
  eo.engine_id = estimate_engine_id(eo.engine_id);
  return gs::api::estimate(spot_json, eo);
}

Outcome Workspace::build(bool confirmed_unsaved, bool confirmed_memory) {
  if (!confirmed_unsaved && (job_->has_unsaved_solve() || parked_unsaved_)) {
    Outcome o = kind(Outcome::Kind::kPrompt);
    o.prompt = rebuild_prompt();
    return o;
  }
  const std::string& spot_json = document_.doc().spot_json;
  const gs::api::EngineOptions opts = engine_options();
  // Validate spot fields before allocating or discarding a previous solve (gui.md §2.3).
  if (!spot_json.empty()) {
    const gs::api::SpotCheck chk = gs::api::check_spot(spot_json);
    for (const auto& d : chk.diagnostics) {
      if (d.severity >= 2) {
        Status st{Code::kInvalidArgument, d.message, d.pointer};
        set_status(st, "Build");
        return done(st);
      }
    }
  }
  // Memory preflight (gui.md §3.7): > 95% of available RAM is refused; > memory_warning (default 70%)
  // asks for confirmation before allocating. If the estimate itself fails (e.g. an engine option that
  // spot::estimate does not recognize, such as gpu_fraction), warn and let Build proceed.
  std::string est_warning;
  if (const auto est = preflight_estimate(spot_json, opts)) {
    if (!est->status.ok()) {
      est_warning = "Warning: memory estimate failed (" + describe(est->status) + ")";
    } else {
      const uint64_t host_bytes = estimate_host_bytes(*est);
      const MemoryCheck mc = check_memory(host_bytes, est->bytes_available, settings_.solver.memory_warning);
      if (mc != MemoryCheck::kOk) {
        bool iso_on = true;
        if (const json d = json::parse(est->details_json.empty() ? "{}" : est->details_json, nullptr, false);
            d.is_object() && d.contains("isomorphism") && d["isomorphism"].is_boolean()) {
          iso_on = d["isomorphism"].get<bool>();
        } else if (const json eo = json::parse(opts.engine_json.empty() ? "{}" : opts.engine_json, nullptr, false);
                   eo.is_object() && eo.contains("isomorphism") && eo["isomorphism"].is_boolean()) {
          iso_on = eo["isomorphism"].get<bool>();
        }
        const std::string hints = iso_on ? "Close other windows or use fewer bet sizes"
                                         : "Close other windows, use fewer bet sizes, or enable isomorphism";
        const int pct = est->bytes_available > 0
                            ? int(std::lround(100.0 * double(host_bytes) / double(est->bytes_available)))
                            : 0;
        if (mc == MemoryCheck::kExceeds) {
          const std::string reason =
              host_bytes > est->bytes_available
                  ? "tree needs " + NumberFormat::bytes(host_bytes) + ", which exceeds the " +
                        NumberFormat::bytes(est->bytes_available) + " available memory. "
                  : "tree needs " + NumberFormat::bytes(host_bytes) + " (" + std::to_string(pct) + "% of the " +
                        NumberFormat::bytes(est->bytes_available) + " available memory, over the 95% limit). ";
          Status st{Code::kOutOfMemory, reason + hints + ".", ""};
          set_status(st, "Build");
          return done(st);
        }
        if (mc == MemoryCheck::kWarn && !confirmed_memory) {
          Prompt p;
          p.kind = Prompt::Kind::kBuildLargeMemory;
          p.title = "“" + document_.display_name() + "” needs " + NumberFormat::bytes(host_bytes) + " (" +
                    std::to_string(pct) + "% of available memory).";
          p.message = "Building this tree uses most of the " + NumberFormat::bytes(est->bytes_available) +
                      " available memory and may slow down your computer. " + hints + " to reduce it.";
          p.buttons = {Answer::kCancel, Answer::kBuildAnyway};
          pending_ = Pending::kBuildMemory;
          Outcome o = kind(Outcome::Kind::kPrompt);
          o.prompt = std::move(p);
          return o;
        }
      }
    }
  }
  requested_backend_ = "hybrid";
  if (const json eo = json::parse(opts.engine_json.empty() ? "{}" : opts.engine_json, nullptr, false); eo.is_object())
    if (const auto it = eo.find("backend"); it != eo.end() && it->is_string()) requested_backend_ = *it;
  cancel_parking();
  if (loader_.phase() != SolutionLoader::Phase::kIdle && !browse_mode_) {
    browser_->set_source(nullptr);
    loader_.unload();
    cleanup_parked_cache();
  }
  parked_ = false;
  parked_reloaded_ = false;
  parked_unsaved_ = false;
  parked_bytes_ = 0;
  parked_status_line_.clear();
  parked_solution_id_.clear();
  continued_from_.clear();
  sync_spot_from_solution_ = false;
  Status st = job_->build(spot_json, opts);
  if (st.ok()) {
    built_spot_revision_ = document_.spot_revision();
    finished_seen_ = false;
    shown_iteration_ = 0;
    status_ = std::move(est_warning);
  } else {
    set_status(st, "Build");
  }
  return done(st);
}

Outcome Workspace::go() {
  Status st = job_->go(go_targets());
  set_status(st, "Go");
  if (st.ok()) finished_seen_ = false;
  return done(st);
}

void Workspace::set_backend(const std::string& backend) {
  const SpotDocument& cur = document_.doc();
  SpotDocument::Engine e = cur.engine.value_or(SpotDocument::Engine{});
  if (!cur.engine) {
    e.engine_id = env_.engine_id;
    e.threads = settings_.solver.threads;
    e.perf = perf_;
    e.options_json = settings_.engine_options().engine_json;
  }
  json o = json::parse(e.options_json, nullptr, false);
  if (!o.is_object()) o = json::object();
  if (o.value("backend", std::string()) == backend && cur.engine) return;
  o["backend"] = backend;
  e.options_json = o.dump();
  if (document_.update("Change Backend", [&](SpotDocument& d) { d.engine = e; }) &&
      job_->state() != JobState::kEmpty)
    job_->set_setup_edited();  // the backend is chosen at Build (gui.md §2.2 "Stale tree")
}

bool Workspace::edit_spot(const std::string& label, const std::string& new_spot_json) {
  return document_.update(label, [&](SpotDocument& d) { d.spot_json = new_spot_json; });
}

bool Workspace::apply_settings(const Settings& s) {
  const Settings before = settings_;
  settings_ = s;
  // Settings ▸ Files ▸ library root: proposed save paths and solution autosave follow it. Only a change
  // moves it, so a window created with an explicit root (WorkspaceEnv) keeps it otherwise.
  if (s.library_root_path() != before.library_root_path()) env_.library_root = s.library_root_path();
  GridAppearance a = browser_->appearance();
  const GridAppearance old = a;
  a.palette = s.action_palette();
  a.band_order = s.appearance.band_order;
  // Cell fill is a per-window View choice; a Settings change of it applies to every window.
  if (s.appearance.fill_by_weight != before.appearance.fill_by_weight)
    a.fill_by_weight = s.appearance.fill_by_weight;
  const bool appearance_changed = !(a.palette.preset == old.palette.preset && a.palette.shading == old.palette.shading &&
                                    a.palette.overrides == old.palette.overrides && a.palette.heat == old.palette.heat &&
                                    a.band_order == old.band_order &&
                                    a.fill_by_weight == old.fill_by_weight);
  if (appearance_changed) browser_->set_appearance(a);
  browser_->set_custom_groups(s.data.explorer.custom);  // U7: a no-op unless they changed
  return appearance_changed || before.data.explorer != s.data.explorer || before.data.graph != s.data.graph || before.data.show_folded_hands != s.data.show_folded_hands ||
         before.data.node_id != s.data.node_id || before.appearance.heat_palette != s.appearance.heat_palette ||
         before.appearance.four_colour_deck != s.appearance.four_colour_deck ||
         before.appearance.action_numbers != s.appearance.action_numbers;
}

// ---------------------------------------------------------------------------------------------------------
// Saving
// ---------------------------------------------------------------------------------------------------------

std::filesystem::path Workspace::proposed_solution() const {
  const std::string stem = browse_mode_ ? solution_file_.stem().string() : document_.display_name();
  if (env_.library_root.empty()) return stem + ".isol";
  return proposed_solution_path(env_.library_root, stem);
}

std::filesystem::path Workspace::proposed_spot() const {
  if (saves_in_place(document_)) return document_.file();
  if (!document_.untitled())
    return document_.file().parent_path() / (document_.file().stem().string() + ".ispot");
  if (env_.library_root.empty()) return document_.display_name() + ".ispot";
  return proposed_spot_path(env_.library_root, document_.display_name());
}

Outcome Workspace::perform_save_solution(gs::api::SaveMode mode) {
  if (!can("file.save_solution")) return kind(Outcome::Kind::kDisabled);
  return ask_save_solution(Pending::kNone, mode);
}

Outcome Workspace::ask_save_solution(Pending then, std::optional<gs::api::SaveMode> mode) {
  Outcome o = kind(Outcome::Kind::kNeedsPath);
  o.save_kind = SaveKind::kSolution;
  o.proposed = proposed_solution();
  pending_save_ = SaveKind::kSolution;
  pending_save_mode_ = mode.value_or(settings_.files.default_save_mode);
  after_save_ = then;
  return o;
}

Outcome Workspace::ask_save_spot(Pending then) {
  Outcome o = kind(Outcome::Kind::kNeedsPath);
  o.save_kind = SaveKind::kSpot;
  o.proposed = proposed_spot();
  pending_save_ = SaveKind::kSpot;
  after_save_ = then;
  return o;
}

Outcome Workspace::save_to(const std::filesystem::path& file) {
  const SaveKind k = pending_save_;
  pending_save_ = SaveKind::kNone;
  if (k == SaveKind::kSpot) {
    Status st = document_.save_as(file);
    set_status(st, "Save");
    if (!st.ok()) {
      after_save_ = Pending::kNone;
      return done(st);
    }
    if (env_.on_file_used) env_.on_file_used(file);
    return continue_pending();
  }
  if (k == SaveKind::kSolution) {
    if (browse_mode_ || parked_reloaded_) {
      Status st = loader_.save_as(file, pending_save_mode_);
      set_status(st, "Save Solution");
      if (!st.ok()) after_save_ = Pending::kNone;
      return done(st);
    }
    if (parked_ && !parked_file_.empty()) {
      std::error_code ec;
      std::filesystem::copy_file(parked_file_, file, std::filesystem::copy_options::overwrite_existing, ec);
      if (ec) {
        Status st{Code::kIo, "cannot save parked solution: " + ec.message(), ""};
        set_status(st, "Save Solution");
        after_save_ = Pending::kNone;
        return done(st);
      }
      parked_unsaved_ = false;
      status_ = "Saved " + file.filename().string();
      if (env_.on_file_used) env_.on_file_used(file);
      return continue_pending();
    }
    pending_solution_path_ = file;
    // Stop and Save: the save starts once the solve has stopped (tick()).
    if (job_->state() == JobState::kStopping || job_->state() == JobState::kRunning) return done();
    pending_solution_path_.clear();
    Status st = job_->save_solution(file, pending_save_mode_);
    set_status(st, "Save Solution");
    if (!st.ok()) after_save_ = Pending::kNone;
    return done(st);  // finishes in tick(); then continue_pending()
  }
  return kind(Outcome::Kind::kDisabled);
}

void Workspace::record_saved_solution(const gs::api::SaveResult& r) {
  SavedSolution s;
  s.file = r.file;
  s.solution_id = r.solution_id;
  s.mode = job_->last_save_mode();
  if (const auto m = job_->metric("exploitability_pct")) s.metric = *m;
  document_.add_solution(s);
  if (env_.on_file_used) env_.on_file_used(r.file);
}

void Workspace::cancel_pending() {
  pending_ = Pending::kNone;
  after_save_ = Pending::kNone;
  pending_save_ = SaveKind::kNone;
  pending_solution_path_.clear();
  if (loader_.phase() == SolutionLoader::Phase::kNeedsConfirmation) loader_.cancel();
}

Outcome Workspace::continue_pending() {
  const Pending p = after_save_;
  after_save_ = Pending::kNone;
  switch (p) {
    case Pending::kRebuild:
    case Pending::kReset:
      pending_ = p;
      {
        Outcome o = build(true, false);
        if (o.kind != Outcome::Kind::kPrompt) pending_ = Pending::kNone;
        return o;
      }
    case Pending::kClose:
      return close(false);  // asks the next question if one remains (e.g. unsaved spot edits)
    default:
      return done();
  }
}

// ---------------------------------------------------------------------------------------------------------
// Prompts
// ---------------------------------------------------------------------------------------------------------

Outcome Workspace::answer(Answer a) {
  const Pending p = pending_;
  pending_ = Pending::kNone;
  if (p == Pending::kNone) return kind(Outcome::Kind::kDisabled);
  if (a == Answer::kCancel) {
    cancel_pending();
    return done();
  }
  switch (p) {
    case Pending::kRebuild:
    case Pending::kReset:
      if (a == Answer::kSave) return ask_save_solution(p);
      pending_ = p;
      {
        Outcome o = build(true, false);
        if (o.kind != Outcome::Kind::kPrompt) pending_ = Pending::kNone;
        return o;
      }
    case Pending::kBuildMemory:
      if (a == Answer::kBuildAnyway) return build(true, true);
      return done();
    case Pending::kClose: {
      if (a == Answer::kDiscard) return close(true);
      const auto q = close_prompt();
      if (!q) return close(true);
      if (a == Answer::kStopAndSave) {
        job_->stop();
        return ask_save_solution(Pending::kClose);
      }
      if (job_->saving() && job_->has_unsaved_solve()) {
        after_save_ = Pending::kClose;  // wait for the running save, then close (tick())
        return done();
      }
      if (loader_.saving() && parked_unsaved_) {
        after_save_ = Pending::kClose;
        return done();
      }
      if (q->kind == Prompt::Kind::kCloseUnsaved && (job_->has_unsaved_solve() || parked_unsaved_))
        return ask_save_solution(Pending::kClose);
      if (!saves_in_place(document_)) return ask_save_spot(Pending::kClose);
      Status st = document_.save();
      set_status(st, "Save");
      if (!st.ok()) return done(st);
      return close(false);
    }
    case Pending::kOpenLarge:
      if (a == Answer::kOpenAnyway) loader_.confirm_open();
      return done();
    default:
      return done();
  }
}

std::optional<Prompt> Workspace::close_prompt() const {
  const std::string name = document_.display_name();
  if (job_->is_solving()) {
    Prompt p;
    p.kind = Prompt::Kind::kCloseRunning;
    p.title = "“" + name + "” is still solving.";
    p.message = "Closing stops the solve and discards it unless you save it.";
    p.buttons = {Answer::kStopAndSave, Answer::kCancel, Answer::kDiscard};
    p.discard_title = "Discard";
    return p;
  }
  if (job_->has_unsaved_solve() || parked_unsaved_) {
    Prompt p;
    p.kind = Prompt::Kind::kCloseUnsaved;
    if (job_->saving() || loader_.saving()) {
      // A Save Solution is still writing: Save… waits for it and then closes; Discard closes now.
      p.title = "“" + name + "” is still saving its solution.";
      p.message = "Save… waits for the save to finish, then closes. Discard closes now; the file may be "
                  "left unwritten.";
    } else {
      const std::string line = job_->has_unsaved_solve() ? job_->status_line() : parked_status_line_;
      p.title = "Save the solve of “" + name + "” before closing?";
      p.message = "The solution (" + (line.empty() ? std::string("parked") : line) + ") is not saved and will be lost.";
    }
    p.buttons = {Answer::kSave, Answer::kCancel, Answer::kDiscard};
    p.discard_title = "Discard";
    return p;
  }
  if (!browse_mode_ && document_.edited()) {
    Prompt p;
    p.kind = Prompt::Kind::kCloseUnsaved;
    p.title = "Save the changes to “" + name + "” before closing?";
    p.message = "Your changes to the spot will be lost if you don't save them.";
    p.buttons = {Answer::kSave, Answer::kCancel, Answer::kDiscard};
    p.discard_title = "Don't Save";
    return p;
  }
  return std::nullopt;
}

Outcome Workspace::request_close() { return perform("file.close"); }

Outcome Workspace::close(bool confirmed) {
  if (!confirmed) {
    if (auto q = close_prompt()) {
      pending_ = Pending::kClose;
      Outcome o = kind(Outcome::Kind::kPrompt);
      o.prompt = std::move(*q);
      return o;
    }
  }
  pending_ = Pending::kNone;
  cancel_parking();
  remember_ui_state();
  browser_->set_source(nullptr);
  job_->close();
  if (confirmed && document_.edited()) document_.discard_recovery();  // "Don't Save": no recovery copy
  return kind(Outcome::Kind::kClose);
}

// ---------------------------------------------------------------------------------------------------------
// Timer
// ---------------------------------------------------------------------------------------------------------

void Workspace::attach_source(const SolutionRef& s, const std::string& path) {
  browser_->set_source(s, path.empty() ? "-" : path);
  shown_iteration_ = 0;
}

Workspace::Tick Workspace::tick(std::chrono::steady_clock::time_point now) {
  Tick t;
  t.job = job_->poll();
  if (t.job.rebuilt) {
    if (sync_spot_from_solution_) {
      sync_spot_from_solution_ = false;
      if (const SolutionRef sol = job_->solution()) {
        const std::string sj = sol->spot_json();
        if (!sj.empty()) {
          SpotDocument d;
          d.spot_json = sj;
          d.name = continued_from_.empty() ? document_.doc().name : continued_from_.stem().string();
          d.last_path = document_.doc().last_path;
          d.view = document_.doc().view;
          document_.reset(std::move(d));
          built_spot_revision_ = document_.spot_revision();
        }
      }
    }
    attach_source(job_->solution(), document_.doc().last_path);
    shown_iteration_ = job_->progress().iteration;
    if (!continued_from_.empty()) {
      const std::string name = continued_from_.filename().string();
      continued_from_.clear();
      status_ = "Restored " + name + " at iteration " + NumberFormat::thousands(job_->progress().iteration) +
                " (" + job_->progress().backend + ") — press Go to continue";
    }
    // Notice when hybrid was requested and the engine fell back to cpu (no GPU / buffer limit / failure).
    if (requested_backend_ == "hybrid" && job_->progress().backend == "cpu") {
      std::string reason;
      const auto& log = job_->log();
      for (auto it = log.rbegin(); it != log.rend(); ++it) {
        if (it->find("hybrid unavailable") != std::string::npos ||
            it->find("Automatic backend:") != std::string::npos) {
          reason = *it;
          if (!reason.empty()) reason[0] = char(std::toupper(static_cast<unsigned char>(reason[0])));
          break;
        }
      }
      status_ = reason.empty() ? "Hybrid backend unavailable; fell back to cpu" : reason;
    }
  }
  const JobState state = job_->state();
  if (t.job.state_changed && state == JobState::kFailed) {
    const Status& err = job_->progress().error;
    if (err.code == Code::kOutOfMemory) {
      status_ = "Build: " + describe(err) + " (close other windows or reduce bet sizes)";
    } else if (!err.ok()) {
      set_status(err, job_->progress().iteration > 0 ? "Solve" : "Build");
    }
  }

  // Live grid feed while solving (D5): re-query the current node when the iteration moved and the previous
  // query has been answered, at most once per tick (the window's 100 ms poll: <= 10 Hz). Skip while the
  // Browser tab is hidden (Tab::kTree) once the initial snapshot is populated; switching to Browser
  // (set_tab) or a solve stopping / finishing refreshes at once.
  const bool live = state == JobState::kRunning || state == JobState::kStopping || has_solve(state);
  const bool browser_needed = tab() == Tab::kBrowser || !browser_->snapshot() || has_solve(state);
  if (!browse_mode_ && live && browser_needed && browser_->source() && !browser_->loading() &&
      job_->progress().iteration != shown_iteration_) {
    shown_iteration_ = job_->progress().iteration;
    browser_->refresh();
  }

  // Stop and Save: save once stopped.
  if (!pending_solution_path_.empty() && has_solve(state) && !job_->saving()) {
    const auto file = pending_solution_path_;
    pending_solution_path_.clear();
    Status st = job_->save_solution(file, pending_save_mode_);
    set_status(st, "Save Solution");
    if (!st.ok()) after_save_ = Pending::kNone;
  }
  if (t.job.saved && job_->last_save()) {
    record_saved_solution(*job_->last_save());
    status_ = "Saved " + std::filesystem::path(job_->last_save()->file).filename().string();
    if (after_save_ != Pending::kNone) {
      Outcome o = continue_pending();
      if (o.kind == Outcome::Kind::kPrompt) t.prompt = o.prompt;
      t.close = o.kind == Outcome::Kind::kClose;
      t.next = o;
    }
  }
  if (t.job.save_failed) {
    set_status(job_->last_error(), "Save Solution");
    after_save_ = Pending::kNone;
  }

  // Autosave a finished solve (Settings ▸ Files, off by default: D25).
  if (state == JobState::kFinished && !finished_seen_) {
    finished_seen_ = true;
    if (settings_.files.autosave_solution && !job_->solution_saved() && !env_.library_root.empty() &&
        !job_->saving()) {
      ensure_library(env_.library_root);
      Status st = job_->save_solution(proposed_solution(), settings_.files.default_save_mode);
      t.solution_autosaved = st.ok();
      set_status(st, "Autosave");
    }
  }

  // Async live-solve parking completion (M5): finish closing job_ once the Standard cache is on disk.
  if (parking_ && park_thread_.joinable() && park_task_ && park_task_->done.load(std::memory_order_acquire)) {
    park_thread_.join();
    gs::api::SaveResult r;
    std::filesystem::path target;
    uint64_t prev_bytes = 0;
    bool unsaved = false;
    std::string status_line;
    {
      std::lock_guard lk(park_task_->mu);
      r = std::move(park_task_->result);
      target = std::move(park_task_->target);
      prev_bytes = park_task_->prev_bytes;
      unsaved = park_task_->unsaved;
      status_line = std::move(park_task_->status_line);
    }
    park_task_.reset();
    parking_ = false;
    t.park_changed = true;
    if (r.status.ok()) {
      browser_->set_source(nullptr);
      job_->close();
      job_ = std::make_unique<JobModel>(job_engine_id());
      parked_file_ = std::move(target);
      parked_is_cache_ = true;
      parked_bytes_ = prev_bytes;
      parked_reloaded_ = false;
      parked_unsaved_ = unsaved;
      parked_status_line_ = std::move(status_line);
      parked_solution_id_.clear();
      parked_ = true;
      status_ = "Parked to save memory — focus this window to reload";
    } else {
      set_status(r.status, "Park");
    }
  }

  // Browse mode (and Save As / parked reload): the .isol loader.
  const auto su = loader_.poll_save();
  if (su.saved && loader_.last_save()) {
    t.loader_saved = true;
    const auto& r = *loader_.last_save();
    status_ = "Saved " + std::filesystem::path(r.file).filename().string();
    if (parked_reloaded_) {
      parked_unsaved_ = false;
      parked_solution_id_ = r.solution_id;
      SavedSolution s;
      s.file = r.file;
      s.solution_id = r.solution_id;
      s.mode = loader_.last_save_mode();
      document_.add_solution(s);
    }
    if (env_.on_file_used) env_.on_file_used(r.file);
    if (after_save_ != Pending::kNone) {
      Outcome o = continue_pending();
      if (o.kind == Outcome::Kind::kPrompt) t.prompt = o.prompt;
      t.close = o.kind == Outcome::Kind::kClose;
      t.next = o;
    }
  } else if (su.failed) {
    t.loader_save_failed = true;
    set_status(loader_.error(), "Save Solution");
    after_save_ = Pending::kNone;
  }
  if (loader_.poll()) {
    t.loader_changed = true;
    switch (loader_.phase()) {
      case SolutionLoader::Phase::kOpening:
        status_ = loader_.status_text();
        break;
      case SolutionLoader::Phase::kNeedsConfirmation: {
        Prompt p;
        p.kind = Prompt::Kind::kOpenLarge;
        const std::string fname =
            browse_mode_ ? solution_file_.filename().string() : parked_file_.filename().string();
        p.title = "“" + fname + "” may not fit in memory.";
        p.message = loader_.status_text() + ". Opening it may slow down your computer.";
        p.buttons = {Answer::kCancel, Answer::kOpenAnyway};
        pending_ = Pending::kOpenLarge;
        t.prompt = p;
        break;
      }
      case SolutionLoader::Phase::kOpen: {
        parked_bytes_ = 0;
        if (browse_mode_) {
          SpotDocument d;
          d.spot_json = loader_.spot_json();
          d.name = solution_file_.stem().string();
          // The view and node a document remembered for this solution come back through UiStateStore.
          const std::string last = document_.doc().last_path;
          const std::string view = document_.doc().view;
          document_.reset(std::move(d));
          document_.set_ui_state(last, view);
          attach_source(loader_.solution(), last);
          set_tab(Tab::kBrowser);
          status_.clear();
          if (env_.on_file_used) env_.on_file_used(solution_file_);
        } else {
          // Reloaded a parked live solve (browse-only cache; spot document stays editable).
          parked_reloaded_ = true;
          attach_source(loader_.solution(), document_.doc().last_path);
          status_ = "Reloaded parked solution (Build to solve again)";
        }
        break;
      }
      case SolutionLoader::Phase::kFailed:
        parked_bytes_ = 0;
        status_ = loader_.status_text();
        break;
      default:
        break;
    }
  }

  // Crash-recovery copy of unsaved spot edits.
  if (settings_.files.autosave_documents && !env_.recovery_dir.empty() && !browse_mode_ &&
      document_.autosave_due(now, std::chrono::seconds(settings_.files.autosave_interval_s))) {
    t.autosaved = document_.autosave(env_.recovery_dir, now).ok();
  }
  return t;
}

void Workspace::set_status(const Status& st, const std::string& what) {
  if (st.ok())
    status_.clear();
  else
    status_ = what + ": " + describe(st);
}

void Workspace::remember_ui_state() { document_.set_ui_state(browser_->path(), browser_->view().encode()); }

std::string Workspace::favorite_title() const {
  return document_.display_name() + "  " + display_node_id(browser_->path(), NodeIdForm::kCanonical);
}

}  // namespace gs::app
