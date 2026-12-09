// C3' app core: opening a saved solution (.isol, gs.sol/2) for a browse-mode Spot window (gui.md §2.2
// "Browse mode", "Opening costs memory", D24, §3.7). Port of Workspace.openSolution() (b845c16).
//
// probe_solution() reads the header (milliseconds); solution_open() rebuilds the solver and loads the
// strategies (seconds, a full arena in v0.1). Both run on a helper thread at the query class
// (threads.hpp); the UI polls (with the JobModel's timer). A file that does not fit in RAM stops at
// kNeedsConfirmation until confirm_open() (gui.md §3.7: warning and confirmation). UI thread only.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "app/job_model.hpp"  // SolutionRef
#include "gpusolver/api/engine.hpp"

namespace gs::app {

class SolutionLoader {
 public:
  enum class Phase : uint8_t {
    kIdle,
    kProbing,             // reading the header
    kNeedsConfirmation,   // probe().fits_ram is false: confirm_open() or cancel()
    kOpening,             // solution_open() running
    kOpen,                // solution() is ready
    kFailed,              // error()
  };

  SolutionLoader();
  // Never waits: a probe or open still running is abandoned (its thread finishes on its own and releases
  // what it opened), so closing a window during a long open does not block the UI thread.
  ~SolutionLoader();
  SolutionLoader(const SolutionLoader&) = delete;
  SolutionLoader& operator=(const SolutionLoader&) = delete;

  // Starts probing `file` and then opening it (browse-only mode, E7b). kBusy while a previous load runs.
  // With `probed` (the header read by the caller, MC7b) the probe step is skipped: probe() and spot_json()
  // answer at once, and the open (or the confirmation, or the failure) follows as after a probe.
  // `abstraction_file` (UA1): a blueprint's gs.abs/1 file, tried instead of its header's (gs::api::OpenOptions).
  gs::api::Status start(const std::filesystem::path& file,
                        std::optional<gs::api::SolutionProbe> probed = std::nullopt,
                        std::string abstraction_file = {});
  const std::string& abstraction_file() const { return abstraction_file_; }
  void confirm_open();  // kNeedsConfirmation -> kOpening
  void cancel();        // kNeedsConfirmation -> kIdle
  // Releases the opened Solution (frees its arena) and returns to kIdle (used by Continue Solving and parking).
  void unload();
  // Applies the helper thread's progress; true when phase() changed.
  bool poll();

  // U5 (E7c): Save As of an opened solution via Solution::save on a helper thread.
  gs::api::Status save_as(const std::filesystem::path& file, gs::api::SaveMode mode);
  struct SaveUpdate {
    bool saved = false;
    bool failed = false;
  };
  SaveUpdate poll_save();
  bool saving() const { return save_thread_.joinable(); }
  const std::optional<gs::api::SaveResult>& last_save() const { return last_save_; }
  gs::api::SaveMode last_save_mode() const { return last_save_mode_; }

  Phase phase() const { return phase_; }
  bool busy() const { return phase_ == Phase::kProbing || phase_ == Phase::kOpening; }
  const std::filesystem::path& file() const { return file_; }
  const gs::api::SolutionProbe& probe() const { return probe_; }
  const SolutionRef& solution() const { return solution_; }
  const gs::api::Status& error() const { return error_; }
  // Effective memory and fit check for kLoadBrowseOnly (falls back to open_bytes when browse_bytes is 0).
  uint64_t effective_bytes() const { return probe_.browse_bytes > 0 ? probe_.browse_bytes : probe_.open_bytes; }
  bool effective_fits_ram() const { return probe_.browse_bytes > 0 ? probe_.browse_fits_ram : probe_.fits_ram; }
  bool resumable() const;
  uint32_t save_modes() const;
  // From the probed header: the solution id (D36), the spot (gs.spot/2 JSON text), the save mode name.
  std::string solution_id() const;
  std::string spot_json() const;
  // Status line: "Opening needs 1.72 GB" / "Not enough memory: needs 12.1 GB" / the error.
  std::string status_text() const;

 private:
  // Shared with the helper thread, which may outlive the loader (see the destructor).
  struct Task {
    std::mutex mu;
    gs::api::SolutionProbe probe;         // guarded by mu
    gs::api::Solution* opened = nullptr;  // guarded by mu; +1 reference until taken or released
    gs::api::Status open_status;          // guarded by mu
    bool abandoned = false;               // guarded by mu: the loader is gone, release what arrives
    std::atomic<int> done{0};             // 1: probe result ready, 2: open result ready
  };
  void run_open();
  void after_probe();  // the probe result in probe_: kFailed, kNeedsConfirmation or the open
  void finish_thread();  // joins a thread that has already posted its result (never blocks for long)
  void abandon_save();
  std::filesystem::path file_;
  std::string abstraction_file_;
  Phase phase_ = Phase::kIdle;
  bool announce_ = false;  // start() with a probe changed the phase itself: the next poll() reports it
  gs::api::SolutionProbe probe_;
  SolutionRef solution_;
  gs::api::Status error_;
  std::shared_ptr<Task> task_;
  std::thread thread_;
  struct SaveTask {
    std::mutex mu;
    gs::api::SaveResult result;
    std::atomic<bool> done{false};
  };
  std::shared_ptr<SaveTask> save_task_;
  std::thread save_thread_;
  std::optional<gs::api::SaveResult> last_save_;
  gs::api::SaveMode last_save_mode_ = gs::api::SaveMode::kStandard;
};

}  // namespace gs::app
