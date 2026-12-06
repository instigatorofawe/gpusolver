// C3' app core: JobModel, the calculation state of one Spot window (gui.md §2.3, §3.5; D5, D34).
//
// Owns one gs::api::Job (created on the first Build). Commands never block: the engine queues them and
// their outcome shows up in the next poll(). The UI polls at 10 Hz while a job is active and 1 Hz when idle
// (poll_interval_s(); D5: a progress read costs microseconds, so it runs on the UI thread). Everything here
// is UI-thread only, except solution(), whose result may be handed to the query thread.
//
// Port of the Swift JobModel / JobStateMachine behaviour (b845c16 apps/mac SuiteCore, AppShell Workspace).
#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "app/format.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::app {

// A +1 reference to a facade Solution, released (gs_api_solution_release) with the last copy.
using SolutionRef = std::shared_ptr<gs::api::Solution>;
SolutionRef adopt_solution(gs::api::Solution* retained);

// The command half of contract C8 (tests/fixtures/jobstate/transitions.json, docs/design/jobcore.md):
// kOk when the engine accepts `cmd` in state `s`, else the code it answers with.
enum class JobCommand : uint8_t { kBuild, kGo, kStop, kSetPerformance, kSave, kClose };
gs::api::Code command_result(gs::api::JobState s, JobCommand cmd);
bool solution_available(gs::api::JobState s);
std::string_view state_name(gs::api::JobState s);  // "empty", "building", ... (fixture spelling)

class JobModel {
 public:
  explicit JobModel(std::string engine_id = "hu_postflop");
  ~JobModel();  // close(): frees the arena now, then releases the job
  JobModel(const JobModel&) = delete;
  JobModel& operator=(const JobModel&) = delete;

  // ---- Commands (UI thread; non-blocking).
  gs::api::Status build(const std::string& spot_json, const gs::api::EngineOptions& options);
  gs::api::Status go(const gs::api::Targets& targets);
  gs::api::Status stop();
  gs::api::Status set_performance(gs::api::Performance perf, int32_t threads);
  gs::api::Status close();

  // Setup edited after the build (gui.md §2.2 "Stale tree"): Go is disabled until the next Build.
  void set_setup_edited();

  // ---- Polling.
  struct Update {
    bool state_changed = false;  // progress().state differs from the previous poll
    bool progressed = false;     // seq moved (iteration, metrics, phase, ...)
    size_t new_log_lines = 0;
    bool rebuilt = false;  // a new build reached Ready: solution() is a new object
  };
  Update poll();
  double poll_interval_s() const;  // 0.1 while building / running / stopping, 1.0 otherwise

  // ---- Read model (as of the last poll).
  const gs::api::Progress& progress() const { return progress_; }
  gs::api::JobState state() const { return progress_.state; }
  bool stale() const { return stale_; }
  bool can(JobCommand cmd) const;  // C8 + UI rules (Go needs a fresh tree; Build needs a spot)
  const std::deque<std::string>& log() const { return log_; }
  std::optional<double> metric(std::string_view id) const;
  std::optional<uint32_t> metric_iteration(std::string_view id) const;
  // Toolbar readout: "it 412 | 0.27% pot | 31.4 s" (gui.md §2.3), or the phase / state.
  std::string status_line() const;
  uint64_t build_generation() const { return generation_; }
  const std::string& engine_id() const { return engine_id_; }
  const gs::api::Status& last_error() const { return last_error_; }

  // The live Solution of the current build (same object for its life), or nullptr before Ready.
  SolutionRef solution();

  static constexpr size_t kMaxLogLines = 5000;

 private:
  gs::api::Status command(JobCommand cmd, gs::api::Status st);
  std::string engine_id_;
  gs::api::Job* job_ = nullptr;
  gs::api::Progress progress_;
  std::deque<std::string> log_;
  uint64_t log_cursor_ = 0, seq_ = 0, generation_ = 0;
  bool stale_ = false, has_spot_ = false, awaiting_build_ = false;
  SolutionRef solution_;
  gs::api::Status last_error_;
};

}  // namespace gs::app
