// gs::api engine facade: contract C1 v1 (docs/design/gui.md §3.3).
//
// Three reference types (Job, Solution, Store) imported into Swift as SWIFT_SHARED_REFERENCE classes with
// GLOBAL retain/release functions (namespaced ones are not found by the importer). Each has a private
// constructor and befriends its factories, so nothing else can construct one. Every function is noexcept:
// a C++ exception reaching Swift aborts the process, so each body catches everything and returns a Status.
// Nothing returns pointers or spans into engine memory, and C++ never calls back into Swift.
#pragma once

#if __has_include(<swift/bridging>)
#include <swift/bridging>
#else
#define SWIFT_SHARED_REFERENCE(retain, release)
#define SWIFT_RETURNS_RETAINED
#define SWIFT_UNCHECKED_SENDABLE
#endif

#include "gpusolver/api/types.hpp"

namespace gs::api {
class Job;
class Solution;
class Store;
}  // namespace gs::api

// Retain/release must be at global scope (verified, research_swiftui_tech.md §1.1). Thread-safe.
void gs_api_job_retain(gs::api::Job*) noexcept;
void gs_api_job_release(gs::api::Job*) noexcept;
void gs_api_solution_retain(gs::api::Solution*) noexcept;
void gs_api_solution_release(gs::api::Solution*) noexcept;
void gs_api_store_retain(gs::api::Store*) noexcept;
void gs_api_store_release(gs::api::Store*) noexcept;

namespace gs::api {

EngineInfoVec engines() noexcept;                                                 // registry: ["hu_postflop"]
Estimate estimate(const std::string& spot_json, const EngineOptions&) noexcept;  // tens of ms worst case

// Factories. Each returns a +1 reference (released by Swift's ARC, or by gs_api_*_release in C++), or
// nullptr with `out` describing why.
Job* job_create(const std::string& engine_id, Status& out) noexcept SWIFT_RETURNS_RETAINED;
Solution* solution_open(const std::string& file, int32_t load_mode, Status& out) noexcept SWIFT_RETURNS_RETAINED;
Store* store_open(const std::string& library_root, Status& out) noexcept SWIFT_RETURNS_RETAINED;  // v0.2

// One spot, one worker thread, owns the arena (pimpl; the worker co-owns Impl, so the last release on any
// thread only signals stop and never joins from that thread).
class SWIFT_SHARED_REFERENCE(gs_api_job_retain, gs_api_job_release) SWIFT_UNCHECKED_SENDABLE Job {
 public:
  // Commands never block: they enqueue to the worker; outcomes appear in progress().
  // A command that is not legal in the current state returns the C8 table code (kBusy, kInvalidArgument or
  // kStale; docs/design/jobcore.md §2).
  Status build(const std::string& spot_json, const EngineOptions&) noexcept;
  // Empty/Ready/Stopped/Finished/Failed -> kBuilding (phases "tree", "allocating") -> kReady / kFailed.
  // Build constructs the solver AND allocates the arena (D34). A rebuild makes the old Solution kStale.
  Status go(const Targets&) noexcept;  // kReady/kStopped/kFinished -> kRunning (Pio "Go");
                                       // phase "warming GPU" until the first hybrid batch completes
  Status stop() noexcept;              // stop at the next batch boundary; resumable (Pio "Stop");
                                       // the worker then runs one value pass (E2) before kStopped
  Status set_performance(Performance, int32_t threads) noexcept;  // applied between batches
  Status close() noexcept;  // free the arena now (does not wait for Swift's release)
  Progress progress(uint64_t log_cursor) const noexcept;  // atomic snapshot, microseconds
  Progress wait_progress(uint64_t after_seq, int32_t timeout_ms, uint64_t log_cursor) const noexcept;  // v0.3
  Solution* solution() noexcept SWIFT_RETURNS_RETAINED;
  // kReady..kFinished: the live Solution (same object for the life of this build).
  // kEmpty / kBuilding / kFailed / kClosed: nullptr (Swift: nil).
  SaveResult save(const std::string& file, SaveMode) noexcept;
  // v0.1: kStandard only, when Stopped/Finished; runs on the worker; blocking, seconds. v0.2: kFull.
  Status set_locks(const std::string& locks_json) noexcept;  // v0.3
  std::string command(const std::string& upi_line) noexcept;  // v0.3, UPI-like
  ~Job();

 private:
  Job();
  struct Impl;
  Impl* impl_;
  friend Job* job_create(const std::string&, Status&) noexcept;
  friend void ::gs_api_job_retain(Job*) noexcept;
  friend void ::gs_api_job_release(Job*) noexcept;
};

// Live (from a Job) or loaded (file / store). Same query API for both, and later for the database.
class SWIFT_SHARED_REFERENCE(gs_api_solution_retain, gs_api_solution_release) SWIFT_UNCHECKED_SENDABLE Solution {
 public:
  std::string spot_json() const noexcept;
  std::string provenance_json() const noexcept;
  Capabilities capabilities() const noexcept;
  // Queries. Live + running: served by the worker at the next batch boundary; all pending queries are
  // drained together there, so a caller waits at most one batch (S3 ~0.12 s, S4 ~0.3 s) plus a value pass
  // only if it asked for one (allow_stale_values = false). Stopped or loaded: microseconds to milliseconds.
  // Blocking; call off the main thread.
  NavResult navigate(const NodeQuery&) noexcept;  // line headers + node view in ONE round trip (D35)
  LineResult line(const std::string& path) noexcept;
  NodeView node(const NodeQuery&) noexcept;
  ChanceView chance(const std::string& path) noexcept;
  RunoutReport runouts(const std::string& path_template, uint32_t fields) noexcept;  // "X/B18/C/D*/X", v0.2
  TreeOutline outline(const std::string& from_path, int32_t depth) noexcept;         // v0.2
  std::string canonical_path(const std::string& any_form, Status& out) noexcept;   // Pio id / path / link
  // Cancellation watermark (monotonic: a lower value is ignored). Every query whose epoch < watermark
  // returns kCancelled immediately: one already waiting in the worker queue is woken and answered at once,
  // one submitted later is answered without being queued. epoch 0 = never cancelled. Thread-safe, µs.
  void cancel_before(uint64_t epoch) noexcept;
  uint64_t cancel_watermark() const noexcept;
  uint64_t memory_bytes() const noexcept;  // arena held by this Solution (0 for a live view)
  ~Solution();

 private:
  Solution();
  struct Impl;
  Impl* impl_;
  friend class Job;
  friend Solution* solution_open(const std::string&, int32_t, Status&) noexcept;
  friend void ::gs_api_solution_retain(Solution*) noexcept;
  friend void ::gs_api_solution_release(Solution*) noexcept;
};

// v0.1: Standard files; rebuilds the solver and bulk-loads strategies, so it allocates the full arena
// (E7a, gui.md §3.7). Call probe_solution first for the memory preflight. load_mode: 0 = default.
struct SolutionProbe {
  Status status;
  std::string header_json;
  uint64_t open_bytes = 0;
  bool fits_ram = false;
};
SolutionProbe probe_solution(const std::string& file) noexcept;  // reads the JSON header only, ms

// v0.2: index over library folders (SQLite cache; files are the source of truth).
class SWIFT_SHARED_REFERENCE(gs_api_store_retain, gs_api_store_release) SWIFT_UNCHECKED_SENDABLE Store {
 public:
  std::string list_json(const std::string& query_json) noexcept;  // records as JSON
  Status add_file(const std::string& path) noexcept;               // index an existing .isol
  Status rescan() noexcept;                                        // rebuild index from folders
  Status set_tags(const std::string& solution_id, const StringVec& tags) noexcept;
  Status remove(const std::string& solution_id, bool delete_file) noexcept;
  ~Store();

 private:
  Store();
  struct Impl;
  Impl* impl_;
  friend Store* store_open(const std::string&, Status&) noexcept;
  friend void ::gs_api_store_retain(Store*) noexcept;
  friend void ::gs_api_store_release(Store*) noexcept;
};

}  // namespace gs::api
