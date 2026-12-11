// C3' app core, UA7 (docs/design/ua7.md §2.4, §3.2-§3.4): the app's background abstraction tasks. One build (or
// import) at a time, on a thread of its own, owned by the app (AppModel), not by a window: a build goes on when the
// window that started it closes. The UI thread polls snapshot() on its timers (never blocks: the worker publishes
// under a mutex held for a copy) and sets cancel(). Ended tasks stay readable by id (finished()), so a window that
// waits on one sees how it ended at its next poll.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/api/abstractions.hpp"

namespace gs::app {

enum class AbstractionTaskKind : uint8_t { kBuild, kImport };
enum class AbstractionTaskState : uint8_t { kNone, kRunning, kCancelling, kDone, kFailed, kCancelled };

struct AbstractionTaskSnapshot {
  uint64_t id = 0;  // 0: no task yet
  AbstractionTaskKind kind = AbstractionTaskKind::kBuild;
  AbstractionTaskState state = AbstractionTaskState::kNone;
  std::string name;                       // what the library will call it
  gs::api::AbstractionBuildSpec spec;     // a build's
  std::string preset;                     // the spec's preset id, "" for a custom build
  std::string expected_fingerprint;       // a preset's (known before it is built), else ""
  std::string import_path;                // an import's source file
  int32_t phase = -1;                     // gs::api::abstraction_build_phases() index
  std::string phase_name;
  double phase_fraction = 0;
  double fraction = 0;                    // overall, 0..1, never goes back
  double elapsed_s = 0;
  double eta_s = -1;                      // -1: unknown (imports; before the first progress)
  double estimate_s = 0;                  // the model's total at the start
  gs::api::Status status;                 // how it ended
  gs::api::AbstractionFileInfo result;    // the file, when done
  bool running() const { return state == AbstractionTaskState::kRunning || state == AbstractionTaskState::kCancelling; }
  bool ended() const {
    return state == AbstractionTaskState::kDone || state == AbstractionTaskState::kFailed ||
           state == AbstractionTaskState::kCancelled;
  }
};

// The overall fraction and ETA of a build (ua7.md §3.2): `phase_seconds` the model's per phase, `phase` / `fraction`
// the build's, `elapsed_s` the wall time so far. Pure (tests).
struct BuildProgress {
  double fraction = 0;
  double eta_s = -1;
};
BuildProgress build_progress(const std::vector<double>& phase_seconds, int32_t phase, double phase_fraction,
                             double elapsed_s);

class AbstractionBuilds {
 public:
  using Runner = std::function<gs::api::Status(const gs::api::AbstractionBuildSpec&, gs::api::AbstractionBuildControl&,
                                               gs::api::AbstractionFileInfo&)>;
  using Importer =
      std::function<gs::api::Status(const std::string& path, const std::string& dir, gs::api::AbstractionFileInfo&)>;

  AbstractionBuilds();
  ~AbstractionBuilds();  // cancels a running build and joins
  AbstractionBuilds(const AbstractionBuilds&) = delete;
  AbstractionBuilds& operator=(const AbstractionBuilds&) = delete;

  void set_runner(Runner r);      // tests; default gs::api::build_abstraction
  void set_importer(Importer i);  // tests; default gs::api::import_abstraction_file
  // The GUI gate: every build uses test tables (AbstractionBuildSpec::test_tables, ua7.md §4.4).
  void set_test_tables(bool on) { test_tables_ = on; }
  bool test_tables() const { return test_tables_; }

  // Starts a build; 0 with `error` when a task runs (one at a time) or the spec is refused.
  uint64_t start(const gs::api::AbstractionBuildSpec& spec, const std::string& name, std::string* error = nullptr);
  // Starts an import of `path` into `dir` ("" = the cache); 0 with `error` when a task runs.
  uint64_t import_file(const std::string& path, const std::string& dir, std::string* error = nullptr);
  bool cancel();  // the running build (imports run to the end: a second or two); false when none runs
  bool busy() const;

  AbstractionTaskSnapshot snapshot() const;                     // the running task, else the last one
  std::optional<AbstractionTaskSnapshot> finished(uint64_t id) const;  // an ended task (the last 32 are kept)
  std::vector<AbstractionTaskSnapshot> finished_since(uint64_t after_id) const;  // ended tasks with id > after_id
  uint64_t revision() const { return revision_.load(); }        // moves when a task starts or ends
  void wait();  // tests: until no task runs

 private:
  void finish_worker();
  struct Task;
  mutable std::mutex mu_;
  std::shared_ptr<Task> task_;  // running or last
  std::deque<AbstractionTaskSnapshot> ended_;
  std::thread worker_;
  Runner runner_;
  Importer importer_;
  bool test_tables_ = false;
  uint64_t next_id_ = 1;
  std::atomic<uint64_t> revision_{0};
};

}  // namespace gs::app
