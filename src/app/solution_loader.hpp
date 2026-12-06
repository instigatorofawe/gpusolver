// C3' app core: opening a saved solution (.isol, gs.sol/1) for a browse-mode Spot window (gui.md §2.2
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

  // Starts probing `file` and then opening it. kBusy while a previous load runs.
  gs::api::Status start(const std::filesystem::path& file);
  void confirm_open();  // kNeedsConfirmation -> kOpening
  void cancel();        // kNeedsConfirmation -> kIdle
  // Applies the helper thread's progress; true when phase() changed.
  bool poll();

  Phase phase() const { return phase_; }
  bool busy() const { return phase_ == Phase::kProbing || phase_ == Phase::kOpening; }
  const std::filesystem::path& file() const { return file_; }
  const gs::api::SolutionProbe& probe() const { return probe_; }
  const SolutionRef& solution() const { return solution_; }
  const gs::api::Status& error() const { return error_; }
  // From the probed header: the solution id (D36), the spot (gs.spot/1 JSON text), the save mode name.
  std::string solution_id() const;
  std::string spot_json() const;
  // Status line: "Opening needs 1.72 GB" / "Not enough memory: needs 12.1 GB" / the error.
  std::string status_text() const;

 private:
  // Shared with the helper thread, which may outlive the loader (see the destructor).
  struct Task {
    std::mutex mu;
    gs::api::SolutionProbe probe;          // guarded by mu
    gs::api::Solution* opened = nullptr;   // guarded by mu; +1 reference until taken or released
    gs::api::Status open_status;           // guarded by mu
    bool abandoned = false;                // guarded by mu: the loader is gone, release what arrives
    std::atomic<int> done{0};              // 1: probe result ready, 2: open result ready
  };
  void run_open();
  void finish_thread();  // joins a thread that has already posted its result (never blocks for long)
  std::filesystem::path file_;
  Phase phase_ = Phase::kIdle;
  gs::api::SolutionProbe probe_;
  SolutionRef solution_;
  gs::api::Status error_;
  std::shared_ptr<Task> task_;
  std::thread thread_;
};

}  // namespace gs::app
