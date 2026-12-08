#include "app/job_model.hpp"

#include "app/preflop.hpp"

#include <array>
#include <cmath>
#include <nlohmann/json.hpp>

namespace gs::app {

namespace {

std::vector<std::string> extract_seat_labels(const std::string& spot_json) {
  std::vector<std::string> out;
  if (spot_json.empty()) return out;
  const auto j = nlohmann::json::parse(spot_json, nullptr, false);
  if (!j.is_object()) return out;
  const auto it = j.find("seats");
  if (it == j.end() || !it->is_array()) return out;
  for (size_t i = 0; i < it->size(); ++i) {
    const auto& s = (*it)[i];
    std::string lbl;
    if (s.is_object()) {
      lbl = s.value("role", std::string());
      if (lbl.empty()) lbl = s.value("id", std::string());
    }
    if (lbl.empty()) lbl = "Seat " + std::to_string(i);
    out.push_back(std::move(lbl));
  }
  return out;
}

std::string seat_label_at(const std::vector<std::string>& override_labels,
                          const std::vector<std::string>& stored_labels, size_t idx) {
  if (idx < override_labels.size() && !override_labels[idx].empty()) return override_labels[idx];
  if (idx < stored_labels.size() && !stored_labels[idx].empty()) return stored_labels[idx];
  return "Seat " + std::to_string(idx);
}

}  // namespace

using gs::api::Code;
using gs::api::JobState;
using gs::api::Status;

SolutionRef adopt_solution(gs::api::Solution* retained) {
  if (!retained) return nullptr;
  return SolutionRef(retained, [](gs::api::Solution* s) { gs_api_solution_release(s); });
}

Code command_result(JobState s, JobCommand cmd) {
  if (s == JobState::kClosed) return cmd == JobCommand::kClose ? Code::kOk : Code::kStale;
  const bool transient = s == JobState::kBuilding || s == JobState::kStopping;
  switch (cmd) {
    case JobCommand::kBuild:
      return transient || s == JobState::kRunning ? Code::kBusy : Code::kOk;
    case JobCommand::kGo:
      if (transient) return Code::kBusy;
      if (s == JobState::kEmpty || s == JobState::kFailed) return Code::kInvalidArgument;
      return Code::kOk;
    case JobCommand::kStop:
      return s == JobState::kBuilding ? Code::kBusy : Code::kOk;
    case JobCommand::kSetPerformance:
      return Code::kOk;
    case JobCommand::kSave:
      if (transient || s == JobState::kRunning) return Code::kBusy;
      return s == JobState::kStopped || s == JobState::kFinished ? Code::kOk : Code::kInvalidArgument;
    case JobCommand::kClose:
      return Code::kOk;
  }
  return Code::kInternal;
}

bool solution_available(JobState s) {
  return s == JobState::kReady || s == JobState::kRunning || s == JobState::kStopping ||
         s == JobState::kStopped || s == JobState::kFinished;
}

std::string_view state_name(JobState s) {
  static constexpr std::array<std::string_view, 9> kNames = {
      "empty", "building", "ready", "running", "stopping", "stopped", "finished", "failed", "closed"};
  return size_t(s) < kNames.size() ? kNames[size_t(s)] : "?";
}

JobModel::JobModel(std::string engine_id) : engine_id_(std::move(engine_id)) {}

JobModel::~JobModel() {
  abandon_save();
  solution_.reset();
  if (job_) {
    job_->close();
    gs_api_job_release(job_);
  }
}

Status JobModel::command(JobCommand, Status st) {
  if (!st.ok()) last_error_ = st;
  return st;
}

void JobModel::abandon_save() {
  // The thread owns a job reference and the shared task, so it may finish on its own (close() makes a save
  // that has not reached the worker answer kStale at once).
  if (save_thread_.joinable()) save_thread_.detach();
  save_task_.reset();
}

Status JobModel::build(const std::string& spot_json, const gs::api::EngineOptions& options) {
  if (saving()) return command(JobCommand::kBuild, {Code::kBusy, "a solution save is running", ""});
  if (!job_) {
    Status st;
    job_ = gs::api::job_create(engine_id_, st);
    if (!job_) return command(JobCommand::kBuild, st);
  }
  Status st = job_->build(spot_json, options);
  if (st.ok()) {
    job_->set_value_refresh(value_refresh_);
    seat_labels_ = extract_seat_labels(spot_json);
    perf_ = options.perf;
    saved_ = false;
    ++solve_generation_;
    has_spot_ = true;
    stale_ = false;
    awaiting_build_ = true;
    solution_.reset();  // the old Solution answers kStale from now on (C1)
  }
  return command(JobCommand::kBuild, st);
}

Status JobModel::build_from_file(const std::filesystem::path& file, const gs::api::EngineOptions& options) {
  if (saving()) return command(JobCommand::kBuild, {Code::kBusy, "a solution save is running", ""});
  if (!job_) {
    Status st;
    job_ = gs::api::job_create(engine_id_, st);
    if (!job_) return command(JobCommand::kBuild, st);
  }
  Status st = job_->build_from_file(file.string(), options);
  if (st.ok()) {
    job_->set_value_refresh(value_refresh_);
    perf_ = options.perf;
    saved_ = false;
    ++solve_generation_;
    has_spot_ = true;
    stale_ = false;
    awaiting_build_ = true;
    solution_.reset();
  }
  return command(JobCommand::kBuild, st);
}

Status JobModel::go(const gs::api::Targets& targets) {
  if (!job_) return command(JobCommand::kGo, {Code::kInvalidArgument, "build the tree first", ""});
  if (stale_)
    return command(JobCommand::kGo, {Code::kStale, "setup changed since the tree was built: rebuild", ""});
  if (saving()) return command(JobCommand::kGo, {Code::kBusy, "a solution save is running", ""});
  Status st = job_->go(targets);
  if (st.ok()) {
    saved_ = false;  // the solve moves on: the saved file no longer matches it
    ++solve_generation_;
  }
  return command(JobCommand::kGo, st);
}

Status JobModel::stop() {
  if (!job_) return {};
  return command(JobCommand::kStop, job_->stop());
}

Status JobModel::set_performance(gs::api::Performance perf, int32_t threads) {
  perf_ = perf;
  if (!job_) return {};
  return command(JobCommand::kSetPerformance, job_->set_performance(perf, threads));
}

Status JobModel::set_value_refresh(const gs::api::ValueRefreshOptions& opts) {
  value_refresh_ = opts;
  if (!job_) return {};
  return job_->set_value_refresh(opts);
}

Status JobModel::close() {
  abandon_save();  // never blocks the UI thread (the save may take seconds)
  solution_.reset();
  if (!job_) return {};
  return command(JobCommand::kClose, job_->close());
}

void JobModel::set_setup_edited() {
  if (has_spot_) stale_ = true;
}

JobModel::Update JobModel::poll() {
  Update u;
  finish_save(u);
  if (!job_) return u;
  gs::api::Progress p = job_->progress(log_cursor_);
  u.state_changed = p.state != progress_.state;
  u.progressed = p.seq != seq_;
  seq_ = p.seq;
  log_cursor_ = p.log_cursor;
  for (auto& line : p.log) {
    log_.push_back(std::move(line));
    ++u.new_log_lines;
  }
  while (log_.size() > kMaxLogLines) log_.pop_front();
  p.log.clear();
  if (awaiting_build_ && (p.state == JobState::kReady || p.state == JobState::kFailed)) {
    awaiting_build_ = false;
    if (p.state == JobState::kReady) {
      ++generation_;
      u.rebuilt = true;
    }
  }
  if (!solution_available(p.state)) solution_.reset();
  if (p.state == JobState::kFailed && !p.error.ok()) last_error_ = p.error;
  progress_ = std::move(p);
  return u;
}

double JobModel::poll_interval_s() const {
  const JobState s = progress_.state;
  return awaiting_build_ || s == JobState::kBuilding || s == JobState::kRunning || s == JobState::kStopping
             ? 0.1
             : 1.0;
}

bool JobModel::can(JobCommand cmd) const {
  const JobState s = job_ ? progress_.state : JobState::kEmpty;
  if (command_result(s, cmd) != Code::kOk) return false;
  switch (cmd) {
    case JobCommand::kGo:
      return job_ && !stale_ && s != JobState::kRunning && !saving();
    case JobCommand::kStop:
      return s == JobState::kRunning;
    case JobCommand::kBuild:
      return !saving();
    case JobCommand::kSave:
      return job_ != nullptr && !saving();
    case JobCommand::kSetPerformance:
      return job_ != nullptr;
    case JobCommand::kClose:
      return job_ != nullptr && s != JobState::kClosed;
  }
  return false;
}

std::optional<double> JobModel::metric(std::string_view id) const {
  for (const auto& m : progress_.metrics)
    if (m.id == id) return m.value;
  return std::nullopt;
}

std::optional<uint32_t> JobModel::metric_iteration(std::string_view id) const {
  for (const auto& m : progress_.metrics)
    if (m.id == id) return m.at_iteration;
  return std::nullopt;
}

std::string JobModel::status_line(const std::vector<std::string>& seat_labels) const {
  const auto& p = progress_;
  switch (p.state) {
    case JobState::kEmpty:
      return "No tree";
    case JobState::kBuilding:
      return p.phase.empty() ? "Building..." : "Building (" + p.phase + ")...";
    case JobState::kReady:
      return p.iteration > 0 ? "Ready (it " + std::to_string(p.iteration) + ")" : "Ready";
    case JobState::kFailed:
      return "Failed: " + p.error.message;
    case JobState::kClosed:
      return "Closed";
    default:
      break;
  }
  std::string s = "it " + std::to_string(p.iteration);
  // The engine's primary metric in its unit (MC7: "12.3 mbb/hand" for the MCCFR engines, "0.27% pot" HU).
  const MetricDisplay md = primary_metric_display(engine_id_);
  if (const auto v = metric(md.id)) s += " | " + format_metric(md, *v);
  const auto g0 = metric("gain_pct_seat0");
  const auto g1 = metric("gain_pct_seat1");
  if (g0 || g1) {
    s += " (";
    if (g0) s += seat_label_at(seat_labels, seat_labels_, 0) + " " + NumberFormat::fixed(*g0, 2) + "%";
    if (g0 && g1) s += " / ";
    if (g1) s += seat_label_at(seat_labels, seat_labels_, 1) + " " + NumberFormat::fixed(*g1, 2) + "%";
    s += ")";
  }
  s += " | " + NumberFormat::seconds(p.elapsed_s);
  if (p.state == JobState::kRunning && !p.phase.empty()) s += " | " + p.phase;
  if (p.state == JobState::kStopping) s += " | stopping";
  if (p.state == JobState::kStopped) s += " | stopped";
  if (p.state == JobState::kFinished) s += " | finished";
  return s;
}

Status JobModel::save_solution(const std::filesystem::path& file, gs::api::SaveMode mode) {
  if (!job_) return command(JobCommand::kSave, {Code::kInvalidArgument, "nothing to save: build and solve first", ""});
  if (saving()) return {Code::kBusy, "a save is already running", ""};
  if (const Code c = command_result(progress_.state, JobCommand::kSave); c != Code::kOk)
    return command(JobCommand::kSave,
                   {c, c == Code::kBusy ? "stop the solve before saving" : "nothing solved to save", ""});
  gs::api::Job* job = job_;
  gs_api_job_retain(job);  // the helper thread's own reference
  save_task_ = std::make_shared<SaveTask>();
  save_generation_ = solve_generation_;
  last_save_mode_ = mode;
  save_thread_ = std::thread([task = save_task_, job, path = file.string(), mode] {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    gs::api::SaveResult r = job->save(path, mode);
    gs_api_job_release(job);
    {
      std::lock_guard lk(task->mu);
      task->result = std::move(r);
    }
    task->done.store(true, std::memory_order_release);
  });
  return {};
}

void JobModel::finish_save(Update& u) {
  if (!save_thread_.joinable() || !save_task_ || !save_task_->done.load(std::memory_order_acquire)) return;
  save_thread_.join();
  gs::api::SaveResult r;
  {
    std::lock_guard lk(save_task_->mu);
    r = std::move(save_task_->result);
  }
  save_task_.reset();
  if (r.status.ok()) {
    // Only the solve the save started from counts as saved (Build / Go answer kBusy meanwhile; this guards
    // the invariant anyway).
    saved_ = save_generation_ == solve_generation_;
    u.saved = true;
    log_.push_back("Saved " + r.file + " (" + NumberFormat::bytes(r.bytes) + ")");
    ++u.new_log_lines;
  } else {
    last_error_ = r.status;
    u.save_failed = true;
  }
  last_save_ = std::move(r);
}

bool JobModel::has_unsaved_solve() const {
  const JobState s = progress_.state;
  return job_ && !saved_ && (s == JobState::kStopped || s == JobState::kFinished);
}

bool JobModel::is_solving() const {
  const JobState s = progress_.state;
  return job_ && (s == JobState::kRunning || s == JobState::kStopping);
}

bool JobModel::solver_below_ui() const {
  return gs::api::schedules_below(solver_thread_class(), gs::api::kUiThreadClass);
}

JobModel::Stats JobModel::stats(const std::vector<std::string>& seat_labels) const {
  const auto& p = progress_;
  Stats st;
  if (p.state == JobState::kEmpty) return st;
  st.iteration = NumberFormat::thousands(p.iteration);
  st.elapsed = NumberFormat::seconds(p.elapsed_s);
  if (p.ms_per_iteration > 0) st.it_per_s = NumberFormat::fixed(1000.0 / p.ms_per_iteration, 1) + " it/s";
  if (const auto pct = metric("exploitability_pct")) st.exploitability = NumberFormat::fixed(*pct, 2) + "% pot";
  if (const auto ch = metric("exploitability_chips")) st.exploitability_chips = NumberFormat::fixed(*ch, 3) + " chips";
  if (const auto at = metric_iteration("exploitability_pct")) st.measured_at = "@ it " + std::to_string(*at);
  const MetricDisplay md = primary_metric_display(engine_id_);
  st.primary_label = md.label;
  if (const auto v = metric(md.id)) {
    st.primary = format_metric(md, *v);
    if (const auto at = metric_iteration(md.id)) st.measured_at = "@ it " + std::to_string(*at);
  }
  if (const auto v = metric("samples")) st.samples = NumberFormat::thousands(int64_t(*v));
  if (p.eta_s >= 0 && p.state == JobState::kRunning) st.eta = NumberFormat::seconds(p.eta_s);
  if (p.memory_bytes) st.memory = NumberFormat::bytes(p.memory_bytes);
  st.backend = p.backend;
  if (p.threads > 0) st.threads = std::to_string(p.threads);
  static constexpr std::array<const char*, 3> kProfiles = {"Background", "Balanced", "Max"};
  st.profile = kProfiles[size_t(p.perf) < 3 ? size_t(p.perf) : 1];
  st.stop_reason = p.stop_reason;
  if (p.values_iteration > 0) st.values_at = "values @ it " + std::to_string(p.values_iteration);
  const auto g0 = metric("gain_pct_seat0");
  const auto g1 = metric("gain_pct_seat1");
  if (g0 || g1) {
    if (g0) st.gains += seat_label_at(seat_labels, seat_labels_, 0) + " " + NumberFormat::fixed(*g0, 2) + "% pot";
    if (g0 && g1) st.gains += "  ·  ";
    if (g1) st.gains += seat_label_at(seat_labels, seat_labels_, 1) + " " + NumberFormat::fixed(*g1, 2) + "% pot";
  }
  return st;
}

JobRef JobModel::job_handle() const {
  if (!job_) return nullptr;
  gs_api_job_retain(job_);
  return JobRef(job_, [](gs::api::Job* j) { gs_api_job_release(j); });
}

gs::api::LockResult JobModel::check_locks(const std::string& locks_json) {
  gs::api::LockResult r;
  if (!job_) {
    r.status = {Code::kInvalidArgument, "build the tree first", ""};
    return r;
  }
  return job_->check_locks(locks_json);
}

gs::api::LockResult JobModel::apply_locks(const std::string& locks_json) {
  gs::api::LockResult r;
  if (!job_) {
    r.status = {Code::kInvalidArgument, "build the tree first", ""};
    return r;
  }
  if (saving()) {
    r.status = {Code::kBusy, "a solution save is running", ""};
    return r;
  }
  r = job_->apply_locks(locks_json);
  note_locks_applied(r);
  return r;
}

void JobModel::note_locks_applied(const gs::api::LockResult& r) {
  if (r.applied) {
    saved_ = false;
    ++solve_generation_;
    poll();
  } else if (!r.status.ok()) {
    last_error_ = r.status;
  }
}

Status JobModel::clear_locks() {
  if (!job_) return {Code::kInvalidArgument, "build the tree first", ""};
  if (saving()) return {Code::kBusy, "a solution save is running", ""};
  Status st = job_->clear_locks();
  note_locks_cleared(st);
  return st;
}

void JobModel::note_locks_cleared(const Status& st) {
  if (st.ok()) {
    saved_ = false;
    ++solve_generation_;
    poll();
  } else {
    last_error_ = st;
  }
}

std::string JobModel::get_locks() {
  if (!job_) return {};
  return job_->get_locks();
}

std::vector<std::pair<float, float>> JobModel::trace() const {
  const auto& p = progress_;
  const size_t n = std::min(p.trace_seconds.size(), p.trace_value.size());
  std::vector<std::pair<float, float>> out;
  out.reserve(n);
  for (size_t i = 0; i < n; ++i)
    if (std::isfinite(p.trace_value[i])) out.emplace_back(p.trace_seconds[i], p.trace_value[i]);
  return out;
}

SolutionRef JobModel::solution() {
  if (!job_ || awaiting_build_ || !solution_available(progress_.state)) return nullptr;
  if (!solution_) solution_ = adopt_solution(job_->solution());
  return solution_;
}

}  // namespace gs::app
