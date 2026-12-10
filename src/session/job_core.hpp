// JobCore: the worker behind gs::api::Job and live gs::api::Solution, contract C8 (docs/design/jobcore.md).
//
// UI-agnostic (the CLI and the UPI interpreter use it too). One worker thread per job owns the SolveBackend
// (tree, solver, arena). The worker loop:
//   wait for a command, a query or a batch to run
//   -> apply pending commands (build, value-pass request, performance)
//   -> drain ALL pending queries (each one answered between batches)
//   -> if Running: one batch of k iterations, k = max(1, round(batch_ms / ms_per_iteration))
//   -> drain the queries that arrived during the batch (E7c: before the check, so a query waits at most for
//      the batch, not for the batch plus a best response; queries never change the solver state, so results
//      do not change)
//   -> measure the primary metric on schedule, check the targets, publish progress
// Commands never block (except save, which runs on the worker). State transitions follow job_state.hpp.
//
// Lifetime: the facade holds a shared_ptr; the worker thread holds another until it exits, so the last
// release on any thread only signals shutdown and never joins from that thread.
//
// W0 implements the loop with a simple exploitability schedule; E1 refines it (QoS, runtime thread
// changes, the bench/solve check rule, hybrid -> cpu fallback) without changing this interface.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "session/job_state.hpp"
#include "session/progress_board.hpp"
#include "session/query_queue.hpp"
#include "session/solve_backend.hpp"
#include "session/value_refresh.hpp"

namespace gs::session {

struct JobCoreOptions {
  double batch_ms = 120;         // target batch duration (gui.md §3.6)
  uint32_t check_every = 10;     // measure the primary metric every N iterations ...
  double fine_ratio = 1.5;       // ... and after every batch once metric <= fine_ratio x target,
  double measure_budget = 0.1;   // ... while measuring has taken at most this share of the run time,
  bool predict_checks = true;    // ... and (near the target) once the predicted next check is due: a share of
                                 // the iterations a fit of the measurements predicts to the target
                                 // (check_schedule.hpp; a time-sized batch ends there; false: after every
                                 // batch, the rule before docs/design/eng_gpu_br.md)
  size_t max_trace_points = 4096;
  // Deterministic mode (fixture dumps, tests; never set by the app):
  uint32_t fixed_batch = 0;               // > 0: every batch is exactly this many iterations (no batch_ms sizing)
  double simulated_ms_per_iteration = 0;  // > 0: time comes from the iteration count, not the clock
                                          // (elapsed = iterations x this, build time 0 s)
  // Optional monotonic clock in seconds (default empty -> steady_clock); tests inject a fake clock to verify
  // time-budgeted scheduling (e.g. automatic in-run value refresh, E2b) without sleeping.
  std::function<double()> clock_seconds;
  // Tests only: runs on the publishing thread with the state the board is about to take (under the job's
  // lock), so a test can delay a publisher and check that states still reach the board in order.
  std::function<void(api::JobState)> on_publish_state;
};

class JobCore : public std::enable_shared_from_this<JobCore> {
 public:
  // Starts the worker thread. Returns nullptr with `out` set when the engine id is unknown.
  static std::shared_ptr<JobCore> create(const std::string& engine_id, BackendFactory factory, api::Status& out,
                                         JobCoreOptions opts = {});
  ~JobCore();
  JobCore(const JobCore&) = delete;
  JobCore& operator=(const JobCore&) = delete;

  // ---- Commands (any thread; never block)
  // `prepare` (optional, E7c) runs on the worker before the backend is built and may complete or fail the
  // request (Job::build_from_file reads the file there, so its errors reach Progress::error like any build's).
  api::Status build(std::string spot_json, api::EngineOptions options, PrepareFn prepare = {}) noexcept;
  api::Status go(api::Targets targets) noexcept;
  api::Status stop() noexcept;
  api::Status set_performance(api::Performance perf, int32_t threads) noexcept;
  api::Status close() noexcept;
  // The facade's last reference is gone: the worker frees the backend and exits on its own thread.
  void shutdown() noexcept;
  // Value-pass request (Refresh, ⇧⌘R): one pass at the next batch boundary (or now when quiet).
  api::Status request_value_pass() noexcept;
  // Automatic in-run value refresh (v0.2, E2b; gui.md §3.6): applied between batches.
  api::Status set_value_refresh(const api::ValueRefreshOptions& opts) noexcept;
  // Save hook (E7a): blocking, runs on the worker; Stopped / Finished only. generation != 0 (a live Solution's
  // save, E7c): kStale unless that build is still current.
  api::SaveResult save(const std::string& file, api::SaveMode mode, uint64_t generation = 0) noexcept;
  // Node locking (E10; gui_contracts.md §4.13): a gs.locks/1 document checked (apply = false; any state with a
  // tree, between batches) or applied (Ready / Stopped / Finished; kBusy while Building, Running or Stopping,
  // kInvalidArgument without a tree, kStale when closed). Blocking: runs on the worker. An applied change
  // re-measures the metrics at once (the locked game's) and restarts the check schedule.
  api::LockResult locks(const std::string& locks_json, bool apply) noexcept;
  std::string locks_json() noexcept;  // the document in effect ("" = none or no tree)

  // ---- Progress
  api::Progress progress(uint64_t log_cursor) const noexcept;
  api::Progress wait_progress(uint64_t after_seq, int32_t timeout_ms, uint64_t log_cursor) const noexcept;
  api::JobState state() const noexcept;

  // ---- Queries (the live Solution facade)
  // Build generation: incremented by every accepted Build; a live Solution created at generation g answers
  // kStale once the generation moves on or the job closes.
  uint64_t generation() const noexcept;
  // Runs fn(backend) on the worker between batches. kStale if `generation` is not current or no solution is
  // available, kCancelled below the watermark, kInternal if fn threw.
  api::Code query(uint64_t generation, uint64_t epoch, const std::function<void(SolveBackend&)>& fn) noexcept;
  void cancel_before(uint64_t epoch) noexcept { queries_.cancel_before(epoch); }
  bool queries_pending() const noexcept { return queries_.has_pending(); }  // tests: a query waits for the worker
  uint64_t cancel_watermark() const noexcept { return queries_.watermark(); }

  // Immutable facts of the current build (empty before the first successful build).
  std::string spot_json() const noexcept;
  std::string provenance_json() const noexcept;
  std::string tree_provenance_json() const noexcept;
  api::Capabilities capabilities() const noexcept;

 private:
  JobCore(BackendFactory factory, std::string engine_id, JobCoreOptions opts);
  api::Status command(JobEvent e, const std::function<void()>& on_accept) noexcept;
  bool worker_event(JobEvent e) noexcept;  // false if rejected (state moved on, e.g. closed)
  void worker_main(std::shared_ptr<JobCore> self) noexcept;
  void do_build() noexcept;
  void run_batch() noexcept;
  void finish_stop(bool finished) noexcept;
  // MC6 autosave (SolveBackend::checkpoint): due every checkpoint_every_s() of run time, or `force` (run end).
  void maybe_checkpoint(bool force) noexcept;
  void publish_state() noexcept;
  void wake() noexcept;

  const BackendFactory factory_;
  const std::string engine_id_;
  const JobCoreOptions opts_;

  mutable std::mutex mu_;  // state, pending command data, backend pointer swap
  std::condition_variable cv_;
  JobState state_ = JobState::kEmpty;
  uint64_t generation_ = 0;
  bool shutdown_ = false;
  bool build_pending_ = false;
  bool value_pass_pending_ = false;
  bool perf_pending_ = false;
  bool value_refresh_pending_ = false;
  bool stop_finished_ = false;  // the current Stopping ends in Finished (limit reached) not Stopped
  std::string stop_reason_;
  BuildRequest build_req_;
  api::Targets targets_;
  api::Performance perf_ = api::Performance::kBalanced;
  int32_t threads_ = 0;
  api::ValueRefreshOptions value_refresh_opts_;
  std::string spot_json_, provenance_json_, tree_provenance_json_;
  api::Capabilities caps_;

  std::unique_ptr<SolveBackend> backend_;  // touched by the worker only (and by queries it runs)
  QueryQueue queries_;
  ProgressBoard board_;

  // Run bookkeeping (worker only)
  double run_elapsed_s_ = 0;         // solve time across Go / Stop cycles
  double checkpoint_at_s_ = 0;       // run_elapsed_s_ of the last autosave (MC6)
  uint32_t checkpoint_it_ = 0;       // iteration of the last autosave
  double ms_per_iteration_ = 0;
  double measure_s_ = 0;             // time spent in measure() (included in run_elapsed_s_)
  uint32_t last_measured_it_ = 0;
  bool first_batch_ = true;          // the next batch is this build's first (GPU warm-up, also after a continue)
  uint32_t next_fine_it_ = 0;        // predict_checks: the next measurement near the target, not before this
  double next_fine_target_ = 0;      // ... computed for this target (a new Go's target measures at once)
  std::vector<std::pair<uint32_t, double>> checks_;  // (iteration, primary metric) of this build's measurements
  uint32_t values_it_published_ = 0;
  uint64_t memory_published_ = 0;
  std::optional<double> last_metric_;
  api::MetricVec last_metrics_;    // latest measurement's metrics (re-seeds last_metric_ if target_seat changes)
  int32_t last_metric_seat_ = -1;  // target_seat that last_metric_ and checks_ correspond to
  std::string go_log_;               // "Go: ..." line for the next first batch
  ValueRefreshSchedule value_refresh_;
  double external_pass_s_ = 0;  // manual Refresh and query-triggered value_pass() time while Running
  double now_seconds() const noexcept;
  bool check_max_seconds() noexcept;
  void maybe_auto_value_pass(uint32_t it, uint32_t batch_k, bool ran_measure, bool warming, bool stopping,
                             bool near_check, bool simulated) noexcept;
  void publish_values_iteration(bool elapsed_changed = false) noexcept;
  void publish_memory() noexcept;  // Progress.memory_bytes when the backend's bytes changed
  double eta_seconds(double target) const noexcept;
};

}  // namespace gs::session
