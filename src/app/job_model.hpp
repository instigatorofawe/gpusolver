// C3' app core: JobModel, the calculation state of one Spot window (gui.md §2.3, §3.5; D5, D34).
//
// Owns one gs::api::Job (created on the first Build). Commands never block: the engine queues them and
// their outcome shows up in the next poll(). The UI polls at 10 Hz while a job is active and 1 Hz when idle
// (poll_interval_s(); D5: a progress read costs microseconds, so it runs on the UI thread). Everything here
// is UI-thread only, except solution(), whose result may be handed to the query thread.
//
// Port of the Swift JobModel / JobStateMachine behaviour (b845c16 apps/mac SuiteCore, AppShell Workspace).
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "app/format.hpp"
#include "app/preflop.hpp"  // MetricDisplay
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/threads.hpp"

namespace gs::app {

// A +1 reference to a facade Solution, released (gs_api_solution_release) with the last copy.
using SolutionRef = std::shared_ptr<gs::api::Solution>;
SolutionRef adopt_solution(gs::api::Solution* retained);
// A +1 reference to a facade Job, released (gs_api_job_release) with the last copy (for off-UI-thread lock ops).
using JobRef = std::shared_ptr<gs::api::Job>;

// The command half of contract C8 (tests/fixtures/jobstate/transitions.json, docs/design/jobcore.md):
// kOk when the engine accepts `cmd` in state `s`, else the code it answers with.
enum class JobCommand : uint8_t { kBuild, kGo, kStop, kSetPerformance, kSave, kClose };
gs::api::Code command_result(gs::api::JobState s, JobCommand cmd);
bool solution_available(gs::api::JobState s);
std::string_view state_name(gs::api::JobState s);  // "empty", "building", ... (fixture spelling)

class JobModel {
 public:
  explicit JobModel(std::string engine_id = "hu_postflop");
  ~JobModel();  // close(): frees the arena now, then releases the job; never waits for a running save
  JobModel(const JobModel&) = delete;
  JobModel& operator=(const JobModel&) = delete;

  // ---- Commands (UI thread; non-blocking).
  gs::api::Status build(const std::string& spot_json, const gs::api::EngineOptions& options);
  // U5 (E7b / E7c): Build by restoring regrets and cumulative strategies from a Full save (.isol).
  // Reaches kReady at the saved iteration so Go continues solving on the requested backend.
  gs::api::Status build_from_file(const std::filesystem::path& file, const gs::api::EngineOptions& options);
  gs::api::Status go(const gs::api::Targets& targets);
  gs::api::Status stop();
  gs::api::Status set_performance(gs::api::Performance perf, int32_t threads);
  // U15: automatic periodic value passes while solving (Job::set_value_refresh).
  gs::api::Status set_value_refresh(const gs::api::ValueRefreshOptions& opts);
  const gs::api::ValueRefreshOptions& value_refresh() const { return value_refresh_; }
  gs::api::Status close();

  // Setup edited after the build (gui.md §2.2 "Stale tree"): Go is disabled until the next Build.
  void set_setup_edited();

  // ---- Polling.
  struct Update {
    bool state_changed = false;  // progress().state differs from the previous poll
    bool progressed = false;     // seq moved (iteration, metrics, phase, ...)
    size_t new_log_lines = 0;
    bool rebuilt = false;  // a new build reached Ready: solution() is a new object
    bool saved = false;        // a save_solution() finished successfully (last_save())
    bool save_failed = false;  // a save_solution() failed (last_error())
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
  std::string status_line(const std::vector<std::string>& seat_labels = {}) const;
  uint64_t build_generation() const { return generation_; }
  const std::string& engine_id() const { return engine_id_; }
  // The metric the status line, stats block and targets use: the engine's primary metric (primary_metric_display),
  // unless the workspace set another for this spot (UA4: a 3-way postflop job's sampled exploitability).
  MetricDisplay primary_metric() const { return primary_override_.value_or(primary_metric_display(engine_id_)); }
  void set_primary_metric(std::optional<MetricDisplay> m) { primary_override_ = std::move(m); }
  const gs::api::Status& last_error() const { return last_error_; }

  // The live Solution of the current build (same object for its life), or nullptr before Ready.
  SolutionRef solution();

  static constexpr size_t kMaxLogLines = 5000;

  // ---- Saving (File ▸ Save Solution…, gui.md §3.8; D33 v0.1 Standard). Job::save blocks for seconds, so
  // it runs on a helper thread at the query class (threads.hpp) and its outcome arrives in poll()
  // (Update::saved / save_failed). kBusy while a save runs; the C8 code when the state does not allow it.
  // While a save runs, Build and Go answer kBusy (and can() is false), so the file always holds the solve
  // that solution_saved() vouches for. close() and the destructor do not wait for it: the helper thread
  // holds its own job reference, and Job::close() answers a save that has not started yet with kStale.
  gs::api::Status save_solution(const std::filesystem::path& file,
                                gs::api::SaveMode mode = gs::api::SaveMode::kStandard);
  bool saving() const { return save_thread_.joinable(); }
  const std::optional<gs::api::SaveResult>& last_save() const { return last_save_; }
  gs::api::SaveMode last_save_mode() const { return last_save_mode_; }

  // ---- Unsaved work (D25; U1-5): the close guard and the rebuild question use these.
  bool solution_saved() const { return saved_; }  // the solve since the last Build / Go is saved
  bool has_unsaved_solve() const;                  // Stopped / Finished and not saved
  bool is_solving() const;                         // Running / Stopping (closing would lose it too)
  bool close_needs_confirmation() const { return has_unsaved_solve() || is_solving(); }

  // ---- Node locking (U11 / E10 / E10b; gui_contracts.md §4.13).
  JobRef job_handle() const;
  gs::api::LockResult check_locks(const std::string& locks_json);
  gs::api::LockResult apply_locks(const std::string& locks_json);
  void note_locks_applied(const gs::api::LockResult& r);
  gs::api::Status clear_locks();
  void note_locks_cleared(const gs::api::Status& st);
  std::string get_locks();

  // ---- Stats block (gui.md §2.3 "Above the log, a stats block"), formatted.
  struct Stats {
    std::string iteration, elapsed, it_per_s, exploitability, exploitability_chips, measured_at, eta, memory,
        backend, threads, profile, stop_reason, values_at, gains;
    // MC7: the engine's primary metric (preflop.hpp primary_metric_display), formatted with its unit, and the
    // sampled engines' traversal count.
    std::string primary_label, primary, samples;
  };
  Stats stats(const std::vector<std::string>& seat_labels = {}) const;
  // The reported best-response gains, "SB 0.00% pot  ·  BB 0.15% pot" (gain_pct_seat<s>, any seat: MC18's N-seat
  // exact games report one per seat); "" when none is reported.
  static constexpr size_t kMaxGainSeats = 10;
  std::string gains_text(const std::vector<std::string>& seat_labels, std::string_view sep,
                         std::string_view unit) const;
  // The primary metric's trace for the sparkline (x = seconds, y = value).
  std::vector<std::pair<float, float>> trace() const;

  // ---- G-QoS (gui.md §3.6): the class the solver threads run at under the current profile, and whether
  // the platform schedules it below the UI thread (threads.hpp; false for Balanced on Linux).
  gs::api::Performance performance() const { return perf_; }
  gs::api::ThreadClass solver_thread_class() const { return gs::api::solver_thread_class(perf_); }
  bool solver_below_ui() const;

 private:
  gs::api::Status command(JobCommand cmd, gs::api::Status st);
  void finish_save(Update& u);
  std::string engine_id_;
  std::optional<MetricDisplay> primary_override_;
  gs::api::Job* job_ = nullptr;
  gs::api::Progress progress_;
  std::deque<std::string> log_;
  uint64_t log_cursor_ = 0, seq_ = 0, generation_ = 0;
  bool stale_ = false, has_spot_ = false, awaiting_build_ = false;
  SolutionRef solution_;
  gs::api::Status last_error_;
  gs::api::Performance perf_ = gs::api::Performance::kBalanced;
  bool saved_ = false;
  // Counts Builds and Gos: a save marks the solve saved only if none came after it started.
  uint64_t solve_generation_ = 0, save_generation_ = 0;
  // Shared with the helper thread, which outlives this model when the window closes during a save.
  struct SaveTask {
    std::mutex mu;
    gs::api::SaveResult result;  // guarded by mu
    std::atomic<bool> done{false};
  };
  std::shared_ptr<SaveTask> save_task_;
  std::thread save_thread_;
  void abandon_save();  // detaches a running save (close / destructor)
  std::optional<gs::api::SaveResult> last_save_;
  gs::api::SaveMode last_save_mode_ = gs::api::SaveMode::kStandard;
  std::vector<std::string> seat_labels_;
  gs::api::ValueRefreshOptions value_refresh_;
};

}  // namespace gs::app
