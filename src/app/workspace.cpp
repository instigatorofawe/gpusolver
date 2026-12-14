#include "app/workspace.hpp"

#include "app/preflop.hpp"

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
#include "app/plo_browser.hpp"
#include "app/spot_estimate.hpp"
#include "app/spot_setup.hpp"
#include "app/three_way.hpp"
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

// UA1: the engine options that continue a blueprint whose gs.abs/1 file the user found (Find Abstraction File): the
// file's own abstraction block (id, fingerprint) with that file as its file_hint. Continuing replaces the saved
// options' whole "abstraction" object with a given one, so the block is complete. Unchanged without a block.
std::string with_abstraction_file(const std::string& engine_json, const std::string& header_json,
                                  const std::string& file) {
  json eo = json::parse(engine_json.empty() ? "{}" : engine_json, nullptr, false);
  const json h = json::parse(header_json, nullptr, false);
  if (!eo.is_object() || !h.is_object()) return engine_json;
  const auto hab = h.find("abstraction");
  if (hab == h.end() || !hab->is_object()) return engine_json;
  json ab = json::object();
  for (const char* k : {"id", "fingerprint"})
    if (const auto it = hab->find(k); it != hab->end() && it->is_string()) ab[k] = *it;
  ab["file_hint"] = file;
  eo["abstraction"] = std::move(ab);
  return eo.dump();
}

constexpr const char* kIsoEditLabel = "Disable Isomorphism for Node Lock";

bool has_solve(JobState s) { return s == JobState::kStopped || s == JobState::kFinished; }

// Only an .ispot is written back in place: a spot opened from a bare gs.spot/2 .json keeps its schema for
// other tools, so Save asks for an .ispot (as the Swift app's writableContentTypes [.ispot]).
bool saves_in_place(const DocumentModel& d) { return !d.untitled() && d.file().extension() == ".ispot"; }

constexpr std::string_view kStrategyData[] = {"view.data:strategy", "view.data:strategy_ev",
                                              "view.data:strategy_react", "view.data:compare"};
constexpr std::array<std::pair<std::string_view, ViewMode>, 7> kModes = {{
    {"view.mode.strategy", ViewMode::kStrategy},
    {"view.mode.strategy_ev", ViewMode::kStrategyEv},
    {"view.mode.ev", ViewMode::kEv},
    {"view.mode.equity", ViewMode::kEquity},
    {"view.mode.eqr", ViewMode::kEqr},
    {"view.mode.range", ViewMode::kRange},
    {"view.mode.compare_ev", ViewMode::kCompareEv},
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

// MC7: the seat of a VIEW column entry "view.grid.seat:<N>" (views.cpp, N > 2 seats), else nullopt.
std::optional<int> grid_seat_of(std::string_view id) {
  constexpr std::string_view kPrefix = "view.grid.seat:";
  if (!id.starts_with(kPrefix) || id.size() == kPrefix.size() || id.size() > kPrefix.size() + 2)
    return std::nullopt;
  int n = 0;
  for (const char c : id.substr(kPrefix.size())) {
    if (c < '0' || c > '9') return std::nullopt;
    n = n * 10 + (c - '0');
  }
  return n < 10 ? std::optional<int>(n) : std::nullopt;
}

}  // namespace

bool is_window_command(std::string_view id) {
  if (id.starts_with("view.data:")) return true;  // L2: the data buttons (data_buttons), not catalog entries
  if (grid_seat_of(id)) return true;  // MC7: the VIEW column's seat entries (disabled as View ▸ Grid Player)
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
  job_ = new_job(job_engine_id());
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
  a.cell_fill = settings.appearance.cell_fill;
  a.normalize_weights = settings.appearance.normalize_weights;
  a.frequency_mode = settings.data.frequency_mode;
  a.bucket_edges = settings.data.bucket_edges;
  browser_->set_appearance(a);
  browser_->set_line_memory(settings.data.line_memory);
  browser_->set_custom_groups(settings.data.explorer.custom);  // U7: the filter's custom groups
  sync_value_refresh();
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

Status Workspace::open_solution(const std::filesystem::path& file, std::optional<gs::api::SolutionProbe> probed) {
  Status st = loader_.start(file, std::move(probed));
  if (!st.ok()) {
    set_status(st, "Open");
    return st;
  }
  browse_mode_ = true;
  solution_file_ = file;
  abstraction_file_.clear();  // a found abstraction file belongs to the solution it was found for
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

std::optional<ExactLink> Workspace::exact_link() const {
  if (exact_link_) return exact_link_;
  const SolutionRef& s = browser_->source();
  if (!s) return std::nullopt;
  if (provenance_source_ != s.get()) {
    provenance_source_ = s.get();
    provenance_link_ = derived_from_of(s->provenance_json());
    if (!parse_exact_link(provenance_link_)) provenance_link_.clear();
  }
  if (provenance_link_.empty()) return std::nullopt;
  ExactLink l;
  l.derived_from_json = provenance_link_;
  l.link_json = provenance_link_;
  if (const auto info = parse_exact_link(provenance_link_)) l.suit_map = info->suit_map;
  return l;
}

void Workspace::forget_blueprint(const Workspace* blueprint) {
  if (exact_link_ && exact_link_->blueprint == blueprint) exact_link_->blueprint = nullptr;
}

Outcome Workspace::build_and_go() {
  go_when_ready_ = true;
  Outcome o = perform("tree.build");
  if (!o.status.ok() || (o.kind != Outcome::Kind::kDone && o.kind != Outcome::Kind::kPrompt)) go_when_ready_ = false;
  return o;
}

Outcome Workspace::continue_and_go() {
  go_when_ready_ = true;
  Outcome o = continue_solution();
  if (!o.status.ok() || (o.kind != Outcome::Kind::kDone && o.kind != Outcome::Kind::kPrompt)) go_when_ready_ = false;
  return o;
}

Outcome Workspace::continue_solution() {
  if (!can_continue_solution()) return kind(Outcome::Kind::kDisabled);
  return continue_from_file(solution_file_);
}

Outcome Workspace::continue_from_file(const std::filesystem::path& file_in, std::string known_spot_json,
                                      bool confirmed_memory) {
  // Copy before mutating solution_file_ (continue_solution() passes solution_file_ by reference).
  const std::filesystem::path file = file_in;
  if (job_->saving() || loader_.saving()) {
    Status st{Code::kBusy, "a solution save is running", ""};
    set_status(st, "Continue");
    return done(st);
  }
  // Never inherit an unrelated default spot when continuing a file from Library / CLI: take the known
  // spot_json (from browse loader or Library detail) if available, otherwise sync from job_->solution()->spot_json()
  // off the UI thread once Job::build_from_file finishes restoring in tick().
  std::string spot_json = !known_spot_json.empty() ? std::move(known_spot_json)
                          : browse_mode_           ? loader_.spot_json()
                                                   : std::string();
  // UA1: the abstraction file found for the browsed blueprint goes on with it (empty for any other file).
  const bool same_solution = browse_mode_ && file == solution_file_;
  const std::string found_abs = same_solution ? abstraction_file_.string() : std::string();
  const std::string found_header = found_abs.empty()                   ? std::string()
                                   : !loader_.probe().header_json.empty() ? loader_.probe().header_json
                                                                        : gs::api::probe_solution(file.string()).header_json;
  // Memory preflight (gui.md §3.7: "the same preflight thresholds as Build apply"), before anything is
  // unloaded so a refusal or Cancel keeps the browse view. The browse arena is freed before the training arena
  // is allocated, so it counts as available.
  if (!confirmed_memory) {
    const gs::api::SolutionProbe probe = gs::api::probe_solution(file.string());
    if (probe.status.ok() && probe.open_bytes > 0) {
      uint64_t available = 0;
      if (!spot_json.empty())
        if (const auto est = preflight_estimate(spot_json, engine_options()); est && est->status.ok())
          available = est->bytes_available;
      MemoryCheck mc = MemoryCheck::kOk;
      int pct = 0;
      if (available > 0) {
        available += browse_mode_ ? arena_bytes() : 0;
        mc = check_memory(probe.open_bytes, available, settings_.solver.memory_warning);
        pct = int(std::lround(100.0 * double(probe.open_bytes) / double(available)));
      } else if (!probe.fits_ram) {
        mc = MemoryCheck::kWarn;  // no available-memory figure: the probe's own fit check
      }
      const std::string name = file.filename().string();
      if (mc == MemoryCheck::kExceeds) {
        Status st{Code::kOutOfMemory,
                  "continuing needs " + NumberFormat::bytes(probe.open_bytes) + " (" + std::to_string(pct) +
                      "% of the " + NumberFormat::bytes(available) +
                      " available memory, over the 95% limit). Close other windows and try again.",
                  ""};
        set_status(st, "Continue");
        return done(st);
      }
      if (mc == MemoryCheck::kWarn) {
        Prompt p;
        p.kind = Prompt::Kind::kBuildLargeMemory;
        p.title = "Continuing “" + name + "” needs " + NumberFormat::bytes(probe.open_bytes) +
                  (pct > 0 ? " (" + std::to_string(pct) + "% of available memory)." : ".");
        p.message = "Continue Solving restores the whole solver state, which uses most of the available memory "
                    "and may slow down your computer. Close other windows to reduce it.";
        p.buttons = {Answer::kCancel, Answer::kOpenAnyway};
        pending_ = Pending::kContinueMemory;
        pending_continue_file_ = file;
        pending_continue_spot_ = std::move(spot_json);
        Outcome o = kind(Outcome::Kind::kPrompt);
        o.prompt = std::move(p);
        return o;
      }
    }
  }
  remember_ui_state();
  const std::string keep_path = browser_->path();
  const std::string keep_view = browser_->view().encode();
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
  if (!same_solution) abstraction_file_.clear();
  const bool spot_known = !spot_json.empty();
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
  // The continued file's spot picks the engine, as for Build (MC7: a saved preflop or blueprint Full file continues
  // on the preflop engine; the window's job was made for the spot it showed before).
  if (const std::string eng = job_engine_id(); spot_known && job_->engine_id() != eng) {
    job_->close();
    job_ = new_job(eng);
    sync_value_refresh();
  }
  gs::api::EngineOptions opts = engine_options();
  if (!found_abs.empty()) opts.engine_json = with_abstraction_file(opts.engine_json, found_header, found_abs);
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
  // Only Finished solves park (gui.md §3.7): a Stopped one may still be continued with Go, and the Standard
  // park cache would drop its regrets.
  return job_->state() == JobState::kFinished && job_->solution() != nullptr;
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
  // Live finished job: reuse an existing saved file synchronously when up to date.
  std::error_code ec;
  if (job_->solution_saved() && job_->last_save() && job_->last_save()->status.ok() &&
      std::filesystem::exists(job_->last_save()->file, ec)) {
    std::filesystem::path target = job_->last_save()->file;
    const std::string sol_id = job_->last_save()->solution_id;
    browser_->set_source(nullptr);
    job_->close();
    job_ = new_job(job_engine_id());
    sync_value_refresh();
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
  // UA1: the abstraction file found for this window's blueprint (else the reload would lose its postflop again).
  Status st = loader_.start(parked_file_, std::nullopt, abstraction_file_.string());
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
  sync_value_refresh();
  if (t == Tab::kBrowser && !browse_mode_ && browser_->source() && !browser_->loading() &&
      (job_->progress().iteration != shown_iteration_ ||
       job_->progress().values_iteration != shown_values_iteration_)) {
    shown_iteration_ = job_->progress().iteration;
    shown_values_iteration_ = job_->progress().values_iteration;
    browser_->invalidate_cache();
    browser_->refresh();
  }
}

void Workspace::set_active_layout(ActiveBrowserLayout layout) {
  active_layout_ = layout;
  sync_value_refresh();
}

void Workspace::set_panels(const Panels& p) { set_panels_for(active_layout_, p); }

void Workspace::set_panels_for(ActiveBrowserLayout layout, const Panels& p) {
  if (layout == ActiveBrowserLayout::kSmall)
    small_panels_ = p;
  else
    panels_ = p;
  sync_value_refresh();
}

void Workspace::sync_value_refresh() {
  const ViewMode m = browser_->view().mode;
  const bool value_visible = m == ViewMode::kEv || m == ViewMode::kStrategyEv || m == ViewMode::kEqr ||
                             m == ViewMode::kCompareEv || (panels().node && settings_.data.graph.ev);
  const bool want = !browse_mode_ && settings_.data.auto_refresh_values && tab() == Tab::kBrowser && value_visible;
  // Compare against the job's own setting, not a cached flag: job_ is replaced on parking and on an engine
  // switch, and a fresh JobModel starts with refresh off.
  if (want == job_->value_refresh().enabled) return;
  gs::api::ValueRefreshOptions opts;
  opts.enabled = want;
  job_->set_value_refresh(opts);
}

void Workspace::sync_prefetch() {
  browser_->set_prefetch_enabled(browse_mode_ || !job_->is_solving());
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
  // view.double_grid is gated on Feature::kDoubleGrid via Command::available() above (U8).
  // view.grid.seat:<N> is MC7's N-seat VIEW column entry (also view.grid.actor / oop / ip).
  if (id.starts_with("view.tab.") || id.starts_with("view.mode.") || id == "view.double_grid" ||
      id == "view.grid.actor" || id == "view.grid.oop" || id == "view.grid.ip" ||
      (grid_seat_of(id) && *grid_seat_of(id) < seat_count()) ||
      id.starts_with("view.units") || id.starts_with("view.freq.") || id.starts_with("view.panel.") ||
      id.starts_with("view.cell.") || id == "view.folded_hands")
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
  // UA1: the flop of a preflop-rooted tree (unified_app.md §3.3, §3.4).
  if (id == "nav.random_flop" || id == "nav.last_flop") {
    const BrowserSnapshot* s = browser_->snapshot();
    const bool flop_here = source && browser_->flop_root().has_value() && s &&
                           (!browser_->at_flop_root() || s->node().flags.postflop_available);
    return flop_here && (id == "nav.random_flop" || browser_->last_flop().has_value());
  }
  // ---- end U4a
  if (id.starts_with("nav.")) return false;
  if (id == "file.find_abstraction") {  // UA1: a browsed blueprint whose abstraction file was not found
    const BrowserSnapshot* s = browser_->snapshot();
    return browse_mode_ && source && !loader_.busy() &&
           (!loader_.probe().abstraction_available ||
            (s && s->node().flags.postflop == gs::api::PostflopState::kAbstractionMissing));
  }
  if (id == "tree.build") return !browse_mode_ && j.can(JobCommand::kBuild);
  if (id == "tree.copy_config") return true;
  if (id == "tree.paste_config") return !browse_mode_;
  if (id == "solver.go") return !browse_mode_ && !parking_ && j.can(JobCommand::kGo) && plo_solve_block_reason().empty();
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
    if (*m == ViewMode::kCompareEv) return v.mode == ViewMode::kCompareEv;
    return v.mode == *m;
  }
  if (const Units* u = lookup(kUnitIds, id)) return v.units == *u;
  if (id == "view.double_grid") return v.is_double_grid();
  if (id == "view.freq.combo") return browser_->appearance().frequency_mode == FrequencyMode::kCombo;
  if (id == "view.freq.real") return browser_->appearance().frequency_mode == FrequencyMode::kReal;
  using K = GridSelection::Kind;
  if (id == "view.grid.actor") return v.grid.kind != K::kSeat;
  if (id == "view.grid.oop") return v.grid.kind == K::kSeat && v.grid.seat == 0;
  if (id == "view.grid.ip") return v.grid.kind == K::kSeat && v.grid.seat == 1;
  if (const auto seat = grid_seat_of(id)) return v.grid.kind == K::kSeat && v.grid.seat == *seat;
  if (id == "view.folded_hands") return settings_.data.show_folded_hands;
  const CellFill cf = browser_->appearance().effective_cell_fill();
  if (id == "view.cell.range_height") return cf == CellFill::kRangeHeight;
  if (id == "view.cell.full") return cf == CellFill::kFull;
  if (id == "view.cell.opacity") return cf == CellFill::kOpacity;
  const Panels& p = panels();
  if (id == "view.panel.node") return p.node;
  if (id == "view.panel.combo") return p.combo;
  if (id == "view.panel.dock") return p.dock;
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
    // Strategy, Strategy+EV and Compare are the actor's: they bring the grid back to the actor.
    if (*m == ViewMode::kStrategy || *m == ViewMode::kStrategyEv || *m == ViewMode::kCompareEv) {
      ViewState v = browser_->view();
      v.mode = *m;
      v.grid = {};
      browser_->set_view(v);
      sync_value_refresh();
      return done();
    }
    browser_->set_mode(*m);
    sync_value_refresh();
    return done();
  }
  if (const Units* u = lookup(kUnitIds, id)) return browser_->set_units(*u), done();
  if (id == "view.units") return browser_->cycle_units(), done();
  if (id == "view.double_grid") return browser_->toggle_double_grid(), done();
  using K = GridSelection::Kind;
  if (id == "view.grid.actor") return browser_->set_grid({K::kActor, 0}), done();
  if (id == "view.grid.oop") return browser_->set_grid({K::kSeat, 0}), done();
  if (id == "view.grid.ip") return browser_->set_grid({K::kSeat, 1}), done();
  if (const auto seat = grid_seat_of(id); seat && *seat < seat_count())
    return browser_->set_grid({K::kSeat, *seat}), done();
  if (id == "view.freq.combo" || id == "view.freq.real") {
    GridAppearance a = browser_->appearance();
    a.frequency_mode = id == "view.freq.real" ? FrequencyMode::kReal : FrequencyMode::kCombo;
    browser_->set_appearance(a);
    return done();
  }
  if (id == "view.cell.range_height" || id == "view.cell.full" || id == "view.cell.opacity") {
    GridAppearance a = browser_->appearance();
    a.cell_fill = id == "view.cell.range_height" ? CellFill::kRangeHeight
                  : id == "view.cell.opacity"    ? CellFill::kOpacity
                                                 : CellFill::kFull;
    a.fill_by_weight = *a.cell_fill != CellFill::kFull;
    browser_->set_appearance(a);
    return done();
  }
  Panels& p = active_layout_ == ActiveBrowserLayout::kSmall ? small_panels_ : panels_;
  if (id == "view.panel.node") {
    p.node = !p.node;
    sync_value_refresh();
    return done();
  }
  if (id == "view.panel.combo") return p.combo = !p.combo, done();
  if (id == "view.panel.dock") return p.dock = !p.dock, done();
  // L2: the Browser has no log pane any more; Show Log brings up the Tree tab, whose right column holds it.
  if (id == "solver.show_log") return set_tab(Tab::kTree), done();
  if (id.starts_with("view.data:")) {
    const auto v = data_view(id);
    if (!v) return done(Status{Code::kInvalidArgument, "no such data view", std::string(id)});
    browser_->set_view(*v);
    sync_value_refresh();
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
  if (id == "nav.random_flop") {  // UA1: a new draw each time (the seed only makes tests repeatable)
    if (!browser_->deal_random_flop(flop_seed_++)) return done(Status{Code::kNotFound, "no flop to deal here", ""});
    return done();
  }
  if (id == "nav.last_flop") {
    if (!browser_->deal_last_flop()) return done(Status{Code::kNotFound, "no last flop to deal here", ""});
    return done();
  }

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
  // MC7: preflop-rooted spots run on a preflop engine, whatever the HU engine override says: --preflop-engine
  // when given; else the document's engine when the registry lists it as a preflop engine for this spot (a
  // push/fold document naming pushfold_exact, while it is still a game pushfold_exact solves), unless --engine
  // forces a stub; else the default.
  // UA4: a 3-way postflop spot runs on nlhe_mccfr (MC14 abstracted) or mw3_postflop (exact 3-way CFR), whatever
  // --engine says: no stub and no HU engine solves three seats.
  if (is_three_way_spot(d.spot_json)) {
    if (d.engine && (d.engine->engine_id == "mw3_postflop" || d.engine->engine_id.starts_with("nlhe_mccfr")) &&
        engine_listed(d.engine->engine_id))
      return d.engine->engine_id;
    return "nlhe_mccfr";
  }
  // PL7a: Omaha postflop spots route to hu_postflop_omaha; Omaha preflop spots route to nlhe_mccfr.
  if (is_omaha_spot(d.spot_json)) {
    if (is_preflop_spot(d.spot_json)) {
      if (!env_.preflop_engine_id.empty()) return env_.preflop_engine_id;
      return "nlhe_mccfr";
    }
    if (env_.force_engine_id && env_.engine_id.starts_with("hu_postflop_omaha")) return env_.engine_id;
    if (d.engine && d.engine->engine_id.starts_with("hu_postflop_omaha")) return d.engine->engine_id;
    return "hu_postflop_omaha";
  }
  if (is_preflop_spot(d.spot_json)) {
    if (!env_.preflop_engine_id.empty()) return env_.preflop_engine_id;
    if (d.engine && !(env_.force_engine_id && is_stub_engine(env_.engine_id)) &&
        engine_runs_spot(d.engine->engine_id, d.spot_json))
      return d.engine->engine_id;
    return default_preflop_engine(env_.engine_id);
  }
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
  if (!browser_ || !browser_->source() || !browser_->source()->capabilities().runouts) return false;
  if (three_way()) return false;  // UA4: runouts are heads-up reports
  if (!preflop()) return true;  // heads-up documents: the capability, as before UA1
  const BrowserSnapshot* s = browser_->snapshot();
  return s && s->node().flags.runouts;
}

std::string Workspace::runouts_disabled_reason() const {
  if (supports_runouts()) return "";
  if (!browser_ || !browser_->source()) return "No solution loaded.";
  const auto caps = browser_->source()->capabilities();
  const BrowserSnapshot* s = browser_->snapshot();
  if (omaha()) {
    static const gs::api::NodeView kEmptyNode;
    return plo_runouts_disabled_reason(&caps, s ? s->node() : kEmptyNode);
  }
  if (three_way()) return "Runouts are not available in a 3-way solve (heads-up pots only).";
  if (!caps.runouts) return "This engine does not support runouts.";
  return "Runouts are not available at this node.";
}

Status Workspace::reopen_with_abstraction(const std::filesystem::path& file) {
  if (!browse_mode_ || solution_file_.empty()) return {Code::kInvalidArgument, "no opened solution", ""};
  if (loader_.busy()) return {Code::kBusy, "the solution is still opening", ""};
  if (parked_ || parking_) return {Code::kBusy, "the window is parked: focus it to reload the solution first", ""};
  // The node shown now is where the reopened solution comes back (UiStateStore's last path, kOpen below).
  remember_ui_state();
  abstraction_file_ = file;
  const gs::api::SolutionProbe probe = loader_.probe();
  // Free the browse arena before the reopen allocates another (no double memory; the loader's memory check counts
  // it as free), and leave nothing to browse meanwhile.
  browser_->set_source(nullptr);
  loader_.unload();
  Status st = loader_.start(solution_file_, probe.status.ok() ? std::optional(probe) : std::nullopt, file.string());
  if (!st.ok()) set_status(st, "Find Abstraction File");
  return st;
}

std::string Workspace::active_spot_json() const {
  if (browse_mode_) {
    std::string s = loader_.spot_json();
    if (!s.empty()) return s;
  }
  return document_.doc().spot_json;
}

bool Workspace::preflop() const { return is_preflop_spot(active_spot_json()); }

bool Workspace::three_way() const { return is_three_way_spot(active_spot_json()); }

bool Workspace::omaha() const { return is_omaha_spot(active_spot_json()); }

std::unique_ptr<JobModel> Workspace::new_job(std::string engine_id) const {
  auto j = std::make_unique<JobModel>(engine_id);
  // UA4: a three-way postflop job's primary metric is % pot (sampled for nlhe_mccfr, exact for mw3_postflop),
  // not the blueprint's average positive regret that nlhe_mccfr lists.
  if (three_way()) j->set_primary_metric(three_way_metric_display(engine_id));
  return j;
}

int Workspace::seat_count() const {
  const int n = spot_seat_count(active_spot_json());
  return n > 0 ? n : 2;
}

std::optional<gs::api::Capabilities> Workspace::capabilities() const {
  if (const SolutionRef& s = browser_->source()) return s->capabilities();
  return std::nullopt;
}

gs::api::SaveMode Workspace::supported_save_mode(gs::api::SaveMode wanted) const {
  // The default save mode (Settings ▸ Files) may be one this engine cannot write (pushfold_exact has no Full):
  // fall back to Standard rather than fail the save.
  const auto caps = capabilities();
  if (!caps || (caps->save_modes & (1u << uint32_t(wanted))) != 0) return wanted;
  return gs::api::SaveMode::kStandard;
}

gs::api::EngineOptions Workspace::engine_options() const {
  if (preflop() || three_way() || omaha()) {  // UA4: 3-way -> nlhe_mccfr; PL7a: Omaha -> hu_postflop_omaha / nlhe_mccfr
    // MC7 / PL7a: preflop, 3-way and Omaha engines take their own options: the document's block only, never the
    // NLHE HU settings' backend / isomorphism keys, and no --backend override.
    gs::api::EngineOptions fallback;
    fallback.engine_json = "{}";
    fallback.threads = settings_.engine_options().threads;
    gs::api::EngineOptions o = document_.doc().engine_options(fallback);
    o.perf = perf_;
    if (env_.adjust_options) {
      gs::api::EngineOptions a = o;
      env_.adjust_options(a);
      o.threads = a.threads;
      o.perf = a.perf;
    }
    o.engine_id = job_engine_id();
    return o;
  }
  gs::api::EngineOptions o = document_.doc().engine_options(settings_.engine_options());
  o.perf = perf_;
  if (env_.adjust_options) env_.adjust_options(o);
  if (env_.force_engine_id) o.engine_id = env_.engine_id;
  return o;
}

gs::api::Targets Workspace::go_targets() const {
  gs::api::Targets fallback = settings_.targets();
  if (preflop()) fallback = gs::api::Targets{0, 0, 0, -1};  // nlhe_mccfr: no target metric (mccfr.md §7)
  if (three_way())
    fallback = job_engine_id() == "mw3_postflop" ? gs::api::Targets{0.5, 0, 0, -1}  // exact 3-way: % pot target
                                                 : gs::api::Targets{0, 0, 120, -1};  // UA4: sampled, stop by time
  gs::api::Targets t = document_.doc().effective_targets(fallback);
  if (env_.adjust_targets) env_.adjust_targets(t);
  if (preflop() && t.target_metric > 0 && primary_metric_display(job_engine_id()).exploitability)
    t.target_metric = 0;  // never an HU exploitability target on a preflop engine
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

std::string Workspace::plo_solve_block_reason() const {
  if (preflop()) return {};
  const std::string& spot = document_.doc().spot_json;
  uint64_t est_bytes = 0, avail_bytes = 0;
  const auto opts = build_options();
  if (has_cached_estimate(spot, opts) && cached_est_->status.ok()) {
    est_bytes = estimate_host_bytes(*cached_est_);
    avail_bytes = cached_est_->bytes_available;
  }
  return plo_exact_solve_block_reason(spot, est_bytes, avail_bytes);
}

std::optional<gs::api::Estimate> Workspace::preflight_estimate(const std::string& spot_json,
                                                               const gs::api::EngineOptions& opts) const {
  if (env_.preflight_estimate) return env_.preflight_estimate(spot_json, opts);
  const std::string eng = job_engine_id();
  if (is_stub_engine(eng)) return std::nullopt;
  if (preflop() && !engine_listed(eng)) return std::nullopt;  // no estimate before the engine is registered (MC6)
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
  // The spot now needs another engine while the old engine's job is still saving: wait for the save (building
  // on the old job would run the spot on the wrong engine).
  if (job_->engine_id() != job_engine_id() && job_->saving()) {
    Status st{Code::kBusy, "the solution is still being saved; Build again when the save has finished", ""};
    set_status(st, "Build");
    return done(st);
  }
  const std::string& spot_json = document_.doc().spot_json;
  const gs::api::EngineOptions opts = engine_options();
  // Validate spot fields before allocating or discarding a previous solve (gui.md §2.3). Preflop spots: the
  // rule layer's diagnostics (MC7; preflop_diagnostics drops the HU engine's refusal).
  if (!spot_json.empty()) {
    const bool pf = preflop();
    const std::vector<gs::api::Diagnostic> diags =
        pf ? preflop_diagnostics(spot_json) : gs::api::check_spot(spot_json).diagnostics;
    for (const auto& d : diags) {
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
    if (est->status.ok()) note_estimate(spot_json, opts, *est);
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
  abstraction_file_.clear();  // a new build takes its abstraction from the document's engine options
  sync_spot_from_solution_ = false;
  // MC7: the spot's shape picks the engine; a document whose engine changed gets a new job (the old one, its
  // arena and its Solution go; the browser keeps showing the old solution until the new build is Ready).
  if (const std::string eng = job_engine_id(); job_->engine_id() != eng) {
    job_->close();
    job_ = new_job(eng);
    sync_value_refresh();  // the new job starts with refresh off; build() pushes the setting
  }
  job_->set_primary_metric(three_way() ? std::optional(three_way_metric_display(job_->engine_id())) : std::nullopt);  // UA4
  Status st = job_->build(spot_json, opts);
  if (st.ok()) {
    built_spot_revision_ = document_.spot_revision();
    finished_seen_ = false;
    shown_iteration_ = 0;
    shown_values_iteration_ = 0;
    status_ = std::move(est_warning);
  } else {
    set_status(st, "Build");
  }
  return done(st);
}

Outcome Workspace::go() {
  if (const std::string block = plo_solve_block_reason(); !block.empty()) {
    const Status st{Code::kInvalidArgument, block, ""};
    set_status(st, "Go");
    return done(st);
  }
  Status st = job_->go(go_targets());
  set_status(st, "Go");
  if (st.ok()) {
    finished_seen_ = false;
    browser_->set_prefetch_enabled(false);
    sync_value_refresh();
  }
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
  if (s.appearance.cell_fill != before.appearance.cell_fill) {
    a.cell_fill = s.appearance.cell_fill;
    a.fill_by_weight = s.appearance.cell_fill != CellFill::kFull;
  } else if (s.appearance.fill_by_weight != before.appearance.fill_by_weight) {
    a.fill_by_weight = s.appearance.fill_by_weight;
    a.cell_fill = s.appearance.fill_by_weight ? CellFill::kRangeHeight : CellFill::kFull;
  }
  if (s.appearance.normalize_weights != before.appearance.normalize_weights)
    a.normalize_weights = s.appearance.normalize_weights;
  if (s.data.frequency_mode != before.data.frequency_mode) a.frequency_mode = s.data.frequency_mode;
  if (s.data.bucket_edges != before.data.bucket_edges) a.bucket_edges = s.data.bucket_edges;
  const bool appearance_changed = !(a.palette.preset == old.palette.preset && a.palette.shading == old.palette.shading &&
                                    a.palette.overrides == old.palette.overrides && a.palette.heat == old.palette.heat &&
                                    a.band_order == old.band_order && a.fill_by_weight == old.fill_by_weight &&
                                    a.effective_cell_fill() == old.effective_cell_fill() &&
                                    a.normalize_weights == old.normalize_weights &&
                                    a.frequency_mode == old.frequency_mode && a.bucket_edges == old.bucket_edges);
  if (appearance_changed) browser_->set_appearance(a);
  browser_->set_line_memory(s.data.line_memory);
  browser_->set_custom_groups(s.data.explorer.custom);  // U7: a no-op unless they changed
  sync_value_refresh();
  return appearance_changed || before.data.explorer != s.data.explorer || before.data.graph != s.data.graph ||
         before.data.show_folded_hands != s.data.show_folded_hands || before.data.node_id != s.data.node_id ||
         before.data.line_memory != s.data.line_memory ||
         before.data.auto_refresh_values != s.data.auto_refresh_values ||
         before.appearance.heat_palette != s.appearance.heat_palette ||
         before.appearance.four_colour_deck != s.appearance.four_colour_deck ||
         before.appearance.action_numbers != s.appearance.action_numbers ||
         before.appearance.browser_layout != s.appearance.browser_layout;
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
      // The park cache is a Standard file: say so when another mode was asked for (Settings ▸ Files default).
      status_ = "Saved " + file.filename().string() +
                (pending_save_mode_ != gs::api::SaveMode::kStandard ? " as Standard (a parked solve keeps strategies only)"
                                                                     : "");
      if (env_.on_file_used) env_.on_file_used(file);
      return continue_pending();
    }
    pending_solution_path_ = file;
    // Stop and Save: the save starts once the solve has stopped (tick()).
    if (job_->state() == JobState::kStopping || job_->state() == JobState::kRunning) return done();
    pending_solution_path_.clear();
    Status st = job_->save_solution(file, supported_save_mode(pending_save_mode_));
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
  pending_reapply_locks_json_.clear();
  pending_continue_file_.clear();
  pending_continue_spot_.clear();
  undo_iso_edit();  // Rebuild Without Isomorphism cancelled: its engine edit goes too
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
        return finish_iso_rebuild(std::move(o));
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
        return finish_iso_rebuild(std::move(o));
      }
    case Pending::kBuildMemory:
      if (a == Answer::kBuildAnyway) return finish_iso_rebuild(build(true, true));
      return finish_iso_rebuild(done());
    case Pending::kContinueMemory: {
      const std::filesystem::path f = std::move(pending_continue_file_);
      std::string spot = std::move(pending_continue_spot_);
      pending_continue_file_.clear();
      pending_continue_spot_.clear();
      if (a == Answer::kOpenAnyway) return continue_from_file(f, std::move(spot), true);
      return done();
    }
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
  sync_prefetch();
  browser_->set_source(s, path.empty() ? "-" : path);
  shown_iteration_ = 0;
  shown_values_iteration_ = 0;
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
    shown_values_iteration_ = job_->progress().values_iteration;
    if (!continued_from_.empty()) {
      const std::string name = continued_from_.filename().string();
      continued_from_.clear();
      status_ = "Restored " + name + " at iteration " + NumberFormat::thousands(job_->progress().iteration) +
                " (" + job_->progress().backend + ") — press Go to continue";
    }
    locks_doc_ = {};
    unlocked_values_.reset();  // MC18: the values before the locks belong to the old tree
    locked_since_build_ = false;
    reapply_offer_.reset();
    // Compare Nodes' Before snapshot belongs to the old tree (its path may not exist in the new one).
    compare_before_.reset();
    compare_after_.reset();
    capture_after_next_ = false;
    if (!pending_reapply_locks_json_.empty()) {
      const std::string doc_to_apply = std::move(pending_reapply_locks_json_);
      pending_reapply_locks_json_.clear();
      const gs::api::LockResult lr = apply_locks(doc_to_apply);
      t.locks_changed = true;
      if (lr.applied) {
        status_ = "Rebuilt without isomorphism and applied " + std::to_string(lr.locks) + " lock(s)";
      } else {
        set_status(lr.status, "Re-apply locks");
      }
    } else {
      // If the build itself restored locks (e.g. build_from_file on a locked Full save), sync them immediately.
      sync_locks_from_source();
      if (!locks_doc_.empty()) {
        t.locks_changed = true;
      } else if (!saved_locks_json_.empty()) {
        const gs::api::LockResult chk = job_->check_locks(saved_locks_json_);
        const auto parsed = parse_locks_json(saved_locks_json_);
        if (parsed && !parsed->locks.empty()) {
          ReapplyOffer offer;
          offer.total_locks = int(parsed->locks.size());
          for (const auto& e : chk.errors) {
            if (e.lock >= 0 && size_t(e.lock) < parsed->locks.size()) {
              offer.bad_indices.push_back(e.lock);
              offer.vanished_paths.push_back(parsed->locks[size_t(e.lock)].path + ": " + e.status.message);
            }
          }
          std::sort(offer.bad_indices.begin(), offer.bad_indices.end());
          offer.bad_indices.erase(std::unique(offer.bad_indices.begin(), offer.bad_indices.end()),
                                  offer.bad_indices.end());

          // Inspect suit-isomorphism conflicts on the remaining structurally valid locks.
          const LockDoc remaining = remove_lock_entries(*parsed, offer.bad_indices);
          if (!remaining.empty()) {
            const gs::api::LockResult rem_chk =
                offer.bad_indices.empty() ? chk : job_->check_locks(format_locks_json(remaining));
            if (!rem_chk.conflicts.empty() && !rem_chk.status.ok()) {
              LockDoc cls_doc = remaining;
              cls_doc.isomorphism = "apply_to_class";
              const gs::api::LockResult cls_chk = job_->check_locks(format_locks_json(cls_doc));
              if (cls_chk.status.ok() && cls_chk.errors.empty()) {
                offer.use_apply_to_class = true;
                for (const auto& c : rem_chk.conflicts)
                  offer.conflict_paths.push_back(c.path + " (" + c.reason + ")");
              } else {
                std::vector<int32_t> orig_indices;
                for (size_t i = 0; i < parsed->locks.size(); ++i) {
                  if (std::find(offer.bad_indices.begin(), offer.bad_indices.end(), int32_t(i)) ==
                      offer.bad_indices.end())
                    orig_indices.push_back(int32_t(i));
                }
                for (const auto& c : rem_chk.conflicts) {
                  if (c.lock >= 0 && size_t(c.lock) < orig_indices.size())
                    offer.bad_indices.push_back(orig_indices[size_t(c.lock)]);
                  offer.vanished_paths.push_back(c.path + ": suit isomorphism conflict (" + c.reason + ")");
                }
                std::sort(offer.bad_indices.begin(), offer.bad_indices.end());
                offer.bad_indices.erase(std::unique(offer.bad_indices.begin(), offer.bad_indices.end()),
                                        offer.bad_indices.end());
              }
            }
          }

          offer.valid_locks = std::max(0, offer.total_locks - int(offer.bad_indices.size()));
          offer.message = "The rebuild dropped " + std::to_string(offer.total_locks) + " lock(s).";
          if (!offer.vanished_paths.empty()) {
            offer.message += " " + std::to_string(offer.vanished_paths.size()) + " no longer fit:";
            for (const auto& vp : offer.vanished_paths) offer.message += "\n  • " + vp;
          }
          if (!offer.conflict_paths.empty()) {
            offer.message += "\nSuit-isomorphism conflicts (will apply to whole class):";
            for (const auto& cp : offer.conflict_paths) offer.message += "\n  • " + cp;
          }
          if (offer.valid_locks > 0)
            offer.message += "\nRe-apply " + std::to_string(offer.valid_locks) + " compatible lock(s)?";
          else
            offer.message += "\nNone of the previous locks match the new tree.";
          reapply_offer_ = std::move(offer);
          t.reapply_offer = true;
        }
      }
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
  if (t.job.state_changed) {
    sync_prefetch();
    sync_value_refresh();
  }
  if (t.job.state_changed && state == JobState::kFailed) {
    const Status& err = job_->progress().error;
    if (err.code == Code::kOutOfMemory) {
      status_ = "Build: " + describe(err) + " (close other windows or reduce bet sizes)";
    } else if (!err.ok()) {
      set_status(err, job_->progress().iteration > 0 ? "Solve" : "Build");
    }
  }

  // Live grid feed while solving (D5) + auto-refresh values (U15): re-query the current node when the
  // iteration or values_iteration moved and the previous query has been answered, at most once per tick
  // (<= 10 Hz). Invalidate NodeCache so cached entries from an earlier iteration are not served.
  const bool live = state == JobState::kRunning || state == JobState::kStopping || has_solve(state);
  const bool browser_needed = tab() == Tab::kBrowser || !browser_->snapshot() || has_solve(state);
  const auto& prog = job_->progress();
  if (!browse_mode_ && live && browser_needed && browser_->source() && !browser_->loading() &&
      (prog.iteration != shown_iteration_ || prog.values_iteration != shown_values_iteration_)) {
    // If a manual Refresh (nav.refresh) already fetched fresh values at the current iteration while stopped,
    // sync shown_values_iteration_ instead of invalidating the freshly populated cache and re-querying.
    const auto* snap = browser_->snapshot();
    if (prog.iteration == shown_iteration_ && snap && !snap->node().values_stale &&
        snap->node().iteration == prog.iteration && snap->node().values_iteration >= prog.values_iteration) {
      shown_values_iteration_ = prog.values_iteration;
    } else {
      shown_iteration_ = prog.iteration;
      shown_values_iteration_ = prog.values_iteration;
      browser_->invalidate_cache();
      browser_->refresh();
    }
  }

  // Stop and Save: save once stopped.
  if (!pending_solution_path_.empty() && has_solve(state) && !job_->saving()) {
    const auto file = pending_solution_path_;
    pending_solution_path_.clear();
    Status st = job_->save_solution(file, supported_save_mode(pending_save_mode_));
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

  // UA2: Go once a Build (or Continue) the window started for an exact solve is Ready; a failed build drops it.
  if (go_when_ready_ && state == JobState::kFailed) go_when_ready_ = false;
  if (go_when_ready_ && state == JobState::kReady && pending_ == Pending::kNone && !reapply_offer_ &&
      can("solver.go")) {
    go_when_ready_ = false;
    t.next = go();
  }

  // Autosave a finished solve (Settings ▸ Files, off by default: D25; always for an exact solve, UA2).
  if (state == JobState::kFinished && !finished_seen_) {
    finished_seen_ = true;
    if ((settings_.files.autosave_solution || exact_autosave_) && !job_->solution_saved() &&
        !env_.library_root.empty() && !job_->saving()) {
      ensure_library(env_.library_root);
      Status st = job_->save_solution(proposed_solution(), supported_save_mode(settings_.files.default_save_mode));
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
      job_ = new_job(job_engine_id());
      sync_value_refresh();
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
          compare_before_.reset();
          compare_after_.reset();
          capture_after_next_ = false;
          attach_source(loader_.solution(), last);
          sync_locks_from_source();
          t.locks_changed = true;
          set_tab(Tab::kBrowser);
          status_.clear();
          if (env_.on_file_used) env_.on_file_used(solution_file_);
        } else {
          // Reloaded a parked live solve (browse-only cache; spot document stays editable).
          parked_reloaded_ = true;
          attach_source(loader_.solution(), document_.doc().last_path);
          sync_locks_from_source();
          t.locks_changed = true;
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

// ---------------------------------------------------------------------------------------------------------
// U11: Node locking, rebuild re-apply, and Compare Nodes
// ---------------------------------------------------------------------------------------------------------

void Workspace::resolve_lock_entry_paths(LockDoc& doc, const gs::api::LockResult* hint) const {
  if (doc.isomorphism != "apply_to_class" || doc.locks.empty()) return;
  if (hint) {
    for (const auto& c : hint->conflicts) {
      if (c.solved_path.empty()) continue;
      for (auto& e : doc.locks) {
        if (e.lock && !e.all_runouts && e.path == c.path && e.resolved_path.empty()) e.resolved_path = c.solved_path;
      }
    }
  }
  const auto& src = browser_->source();
  if (!src || (!browse_mode_ && job_->is_solving())) return;
  for (auto& e : doc.locks) {
    if (!e.lock || e.all_runouts || !path_has_deal_step(e.path) || !e.resolved_path.empty()) continue;
    gs::api::NodeQuery q;
    q.path = e.path;
    q.fields = 0;
    q.allow_stale_values = true;
    q.with_line = false;
    const gs::api::NodeView nv = src->node(q);
    if (nv.status.ok() && !nv.resolved_path.empty()) e.resolved_path = nv.resolved_path;
  }
}

void Workspace::sync_locks_from_source(const gs::api::LockResult* hint) {
  // A reloaded parked solve has a fresh, empty job: its locks are in the reloaded cache file.
  const bool from_file = browse_mode_ || parked_reloaded_;
  std::string raw;
  if (!from_file) {
    raw = job_->get_locks();
  } else if (const auto& src = browser_->source()) {
    raw = src->locks_json();
  }
  locks_doc_ = parse_locks_json(raw).value_or(LockDoc{});
  resolve_lock_entry_paths(locks_doc_, hint);
  if (!from_file && !locks_doc_.empty()) saved_locks_json_ = raw;
  if (!locks_doc_.empty()) locked_since_build_ = true;  // a continued locked file: its profile is a locked one
}

std::string Workspace::locks_json() const {
  if (!browse_mode_ && !parked_reloaded_) return job_->get_locks();
  if (const auto& src = browser_->source()) return src->locks_json();
  return {};
}

std::string Workspace::lock_read_only_reason() const {
  if (browse_mode_) return "Read-only: opened solution files cannot be locked. Use Edit Spot as New or a live solve.";
  if (parked_reloaded_ || parked_) return "Read-only: this solve was reloaded to save memory. Build to solve again to lock.";
  const auto& src = browser_->source();
  if (src && !src->capabilities().node_locking) {
    // MC18: preflop spots lock on nlhe_mccfr only (push / fold presets run on pushfold_exact by default).
    if (preflop() && engine_id() != "nlhe_mccfr")
      return "Node locking needs the nlhe_mccfr engine; this solve runs on " + engine_id() + ".";
    return "Read-only: this engine does not support node locking.";
  }
  return {};
}

bool Workspace::can_lock_nodes() const {
  if (browse_mode_ || parked_reloaded_ || parked_) return false;
  const auto& src = browser_->source();
  return src && src->capabilities().node_locking;
}

Workspace::NodeLockAccess Workspace::node_lock_access(const gs::api::NodeView& node) const {
  NodeLockAccess a;
  if (node.header.kind != gs::api::NodeKind::kDecision || !node.status.ok()) {
    a.reason = "Node Locking requires a decision node";
    return a;
  }
  if (three_way()) {  // UA4: locks are for heads-up pots and preflop nodes
    a.enabled = summarize_node_locks(locks_doc_, node).any_locked;
    a.reason = "Read-only: node locking is not available in a 3-way solve (heads-up pots and preflop nodes only).";
    return a;
  }
  if (omaha()) {  // PL7b (plo_ui.md §4.8, §8): capability-gated node locking for PLO documents
    const auto caps = capabilities();
    a.enabled = false;
    a.editable = false;
    a.reason = plo_node_lock_disabled_reason(caps ? &*caps : nullptr, node);
    return a;
  }
  if (!preflop()) {  // heads-up documents: the capability (ua1.md §2.7 question 3)
    a.enabled = true;
    a.editable = can_lock_nodes();
    if (!a.editable) a.reason = lock_read_only_reason();
    return a;
  }
  if (node.flags.locks && can_lock_nodes()) {
    a.enabled = a.editable = true;
    return a;
  }
  // Not lockable here: show the locks in effect read-only where they hold rows of this node.
  a.enabled = summarize_node_locks(locks_doc_, node).any_locked;
  if (node.flags.abstracted)
    a.reason = "Read-only: card-bucket (postflop) nodes of a blueprint cannot be locked.";
  else if (std::string r = lock_read_only_reason(); !r.empty())
    a.reason = std::move(r);
  else
    a.reason = "Read-only: this node cannot be locked.";
  return a;
}

void Workspace::remember_unlocked_values() {
  // Only a profile that no lock has touched since the build gives "before the locks" values (see the header).
  if (locked_since_build_ || !locks_doc_.empty() || unlocked_values_) return;
  UnlockedValues u;
  bool any = false;
  for (int s = 0; s < std::max(2, seat_count()); ++s) {
    const std::string id = "ev_seat" + std::to_string(s);
    u.ev.push_back(job_->metric(id));
    if (u.ev.back() && !any) u.iteration = job_->metric_iteration(id).value_or(job_->progress().iteration);
    any = any || u.ev.back().has_value();
  }
  if (any) unlocked_values_ = std::move(u);
}

void Workspace::forget_unapplied_unlocked_values() {
  if (!locked_since_build_ && locks_doc_.empty()) unlocked_values_.reset();
}

gs::api::LockResult Workspace::check_locks(const std::string& json_doc) {
  return job_->check_locks(json_doc);
}

gs::api::LockResult Workspace::apply_locks(const std::string& json_doc, const gs::api::NodeView* before_snapshot) {
  remember_unlocked_values();
  const gs::api::LockResult r = job_->apply_locks(json_doc);
  const std::string raw = r.applied ? job_->get_locks() : std::string{};
  on_locks_applied(r, raw, before_snapshot, false);
  return r;
}

void Workspace::on_locks_applied(const gs::api::LockResult& r, const std::string& applied_locks_json,
                                 const gs::api::NodeView* before_snapshot, bool notify_job) {
  if (before_snapshot && r.applied) {
    compare_before_ = *before_snapshot;
    compare_after_.reset();
    capture_after_next_ = true;
  }
  if (notify_job) job_->note_locks_applied(r);
  if (r.applied) {
    ++locks_generation_;
    locks_doc_ = parse_locks_json(applied_locks_json).value_or(LockDoc{});
    resolve_lock_entry_paths(locks_doc_, &r);
    if (locks_doc_.empty())
      saved_locks_json_.clear();
    else if (!browse_mode_)
      saved_locks_json_ = applied_locks_json;
    reapply_offer_.reset();
    // v02_e10_integration.md §6 item 12: values_iteration does not move on a lock change, so invalidate
    // NodeCache and re-query now.
    browser_->invalidate_cache();
    browser_->refresh(false);
    if (r.rows > 0 && r.unlocked_rows > 0)
      status_ = "Applied " + std::to_string(r.rows) + " locked and " + std::to_string(r.unlocked_rows) +
                " unlocked strategy rows";
    else if (r.rows > 0)
      status_ = "Locked " + std::to_string(r.locks) + " node(s) (" + std::to_string(r.rows) + " rows)";
    else if (r.unlocked_rows > 0)
      status_ = "Updated strategy without locking (" + std::to_string(r.unlocked_rows) + " rows)";
    else
      status_ = "Cleared node locks";
  } else {
    capture_after_next_ = false;
    set_status(r.status, "Node Locking");
  }
  if (!locks_doc_.empty()) locked_since_build_ = true;
  forget_unapplied_unlocked_values();  // nothing ever locked on this build (a first apply that failed or locked nothing)
}

Status Workspace::clear_locks() {
  const Status st = job_->clear_locks();
  on_locks_cleared(st, false);
  return st;
}

void Workspace::on_locks_cleared(const Status& st, bool notify_job) {
  if (notify_job) job_->note_locks_cleared(st);
  if (st.ok()) {
    ++locks_generation_;
    locks_doc_ = {};
    // MC18: the baseline stays. The cleared profile still holds what the lock taught the other seats, so it is
    // not an unlocked one; the next apply compares against the values from before the first lock.
    saved_locks_json_.clear();
    reapply_offer_.reset();
    browser_->invalidate_cache();
    browser_->refresh(false);
    status_ = "Cleared all node locks";
  } else {
    set_status(st, "Clear Locks");
  }
}

Outcome Workspace::rebuild_without_isomorphism(const std::string& pending_locks_json) {
  SpotDocument::Engine e = document_.doc().engine.value_or(SpotDocument::Engine{});
  if (!document_.doc().engine) {
    e.engine_id = job_engine_id();
    e.threads = settings_.solver.threads;
    e.perf = perf_;
    e.options_json = settings_.engine_options().engine_json;
  }
  json o = json::parse(e.options_json.empty() ? "{}" : e.options_json, nullptr, false);
  if (!o.is_object()) o = json::object();
  o["isomorphism"] = false;
  e.options_json = o.dump();
  // The edit is undone again when the rebuild is cancelled or refused (finish_iso_rebuild / cancel_pending).
  iso_edit_pending_ = document_.update(kIsoEditLabel, [&](SpotDocument& d) { d.engine = e; });
  pending_reapply_locks_json_ = pending_locks_json;
  // An unsaved solve asks first (Save / Cancel / Discard and Rebuild), as Build does.
  pending_ = Pending::kRebuild;
  Outcome res = build(false, false);
  if (res.kind != Outcome::Kind::kPrompt) pending_ = Pending::kNone;
  return finish_iso_rebuild(std::move(res));
}

Outcome Workspace::finish_iso_rebuild(Outcome o) {
  if (o.kind == Outcome::Kind::kPrompt || o.kind == Outcome::Kind::kNeedsPath) return o;  // still asking
  if (!o.status.ok()) {
    undo_iso_edit();
    pending_reapply_locks_json_.clear();
  }
  iso_edit_pending_ = false;
  return o;
}

void Workspace::undo_iso_edit() {
  // Only while the edit is still the last step (nothing else can be edited while the question is up).
  if (iso_edit_pending_ && document_.undo_stack().undo_title() == "Undo " + std::string(kIsoEditLabel)) {
    document_.undo();
    document_.undo_stack().drop_redo();
  }
  iso_edit_pending_ = false;
}

gs::api::LockResult Workspace::accept_reapply_locks() {
  gs::api::LockResult r;
  if (!reapply_offer_) {
    r.status = {Code::kInvalidArgument, "no pending locks to re-apply", ""};
    return r;
  }
  const auto parsed = parse_locks_json(saved_locks_json_);
  const auto bad = reapply_offer_->bad_indices;
  const bool apply_class = reapply_offer_->use_apply_to_class;
  reapply_offer_.reset();
  if (!parsed) {
    saved_locks_json_.clear();
    return r;
  }
  LockDoc cleaned = remove_lock_entries(*parsed, bad);
  if (cleaned.empty()) {
    saved_locks_json_.clear();
    status_ = "No compatible locks remained to re-apply";
    return r;
  }
  if (apply_class) cleaned.isomorphism = "apply_to_class";
  return apply_locks(format_locks_json(cleaned));
}

void Workspace::discard_reapply_locks() {
  reapply_offer_.reset();
  saved_locks_json_.clear();
}

void Workspace::capture_compare_after_if_matching(const gs::api::NodeView& v) {
  if (!compare_before_) return;
  if (v.header.path == compare_before_->header.path) {
    if (capture_after_next_ || !compare_after_ || v.iteration >= compare_after_->iteration) {
      compare_after_ = v;
      capture_after_next_ = false;
    }
  }
}

}  // namespace gs::app
