#include "app/job_model.hpp"

#include <array>

namespace gs::app {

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

Status JobModel::build(const std::string& spot_json, const gs::api::EngineOptions& options) {
  if (!job_) {
    Status st;
    job_ = gs::api::job_create(engine_id_, st);
    if (!job_) return command(JobCommand::kBuild, st);
  }
  Status st = job_->build(spot_json, options);
  if (st.ok()) {
    has_spot_ = true;
    stale_ = false;
    awaiting_build_ = true;
    solution_.reset();  // the old Solution answers kStale from now on (C1)
  }
  return command(JobCommand::kBuild, st);
}

Status JobModel::go(const gs::api::Targets& targets) {
  if (!job_) return command(JobCommand::kGo, {Code::kInvalidArgument, "build the tree first", ""});
  if (stale_)
    return command(JobCommand::kGo, {Code::kStale, "setup changed since the tree was built: rebuild", ""});
  return command(JobCommand::kGo, job_->go(targets));
}

Status JobModel::stop() {
  if (!job_) return {};
  return command(JobCommand::kStop, job_->stop());
}

Status JobModel::set_performance(gs::api::Performance perf, int32_t threads) {
  if (!job_) return {};
  return command(JobCommand::kSetPerformance, job_->set_performance(perf, threads));
}

Status JobModel::close() {
  solution_.reset();
  if (!job_) return {};
  return command(JobCommand::kClose, job_->close());
}

void JobModel::set_setup_edited() {
  if (has_spot_) stale_ = true;
}

JobModel::Update JobModel::poll() {
  Update u;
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
      return job_ && !stale_ && s != JobState::kRunning;
    case JobCommand::kStop:
      return s == JobState::kRunning;
    case JobCommand::kBuild:
      return true;
    case JobCommand::kSave:
      return job_ != nullptr;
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

std::string JobModel::status_line() const {
  const auto& p = progress_;
  switch (p.state) {
    case JobState::kEmpty:
      return "No tree";
    case JobState::kBuilding:
      return p.phase.empty() ? "Building..." : "Building (" + p.phase + ")...";
    case JobState::kReady:
      return "Ready";
    case JobState::kFailed:
      return "Failed: " + p.error.message;
    case JobState::kClosed:
      return "Closed";
    default:
      break;
  }
  std::string s = "it " + std::to_string(p.iteration);
  if (const auto pct = metric("exploitability_pct")) s += " | " + NumberFormat::fixed(*pct, 2) + "% pot";
  s += " | " + NumberFormat::seconds(p.elapsed_s);
  if (p.state == JobState::kRunning && !p.phase.empty()) s += " | " + p.phase;
  if (p.state == JobState::kStopping) s += " | stopping";
  if (p.state == JobState::kStopped) s += " | stopped";
  if (p.state == JobState::kFinished) s += " | finished";
  return s;
}

SolutionRef JobModel::solution() {
  if (!job_ || awaiting_build_ || !solution_available(progress_.state)) return nullptr;
  if (!solution_) solution_ = adopt_solution(job_->solution());
  return solution_;
}

}  // namespace gs::app
