// C3' app core, S2 U3: the Tree block of Tab 1 (gui.md §2.3 "Tree block", Pio's memory feedback while
// editing): gs::api::estimate runs on every valid edit, debounced 150 ms, on a worker thread (it takes tens
// of milliseconds on large trees), latest wins. present_estimate() formats the result: decisions and boards
// per street, the fp32 arena, the available RAM, the GPU buffer check for `hybrid` and the time to target
// once the engine reports a per-iteration cost. Red when the arena needs more than the memory warning
// fraction of the available RAM (Settings ▸ Solver, default 70%) or exceeds the GPU buffer under hybrid.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "app/query_worker.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::app {

struct EstimateRow {
  std::string label, value;
  bool warn = false;
  bool operator==(const EstimateRow&) const = default;
};

struct EstimateView {
  enum class State : uint8_t { kNone, kPending, kOk, kWarning, kError };
  State state = State::kNone;
  std::string headline;  // "1.72 GB, fits" / "too large for this machine" / the engine's error
  std::vector<EstimateRow> rows;
  std::vector<std::string> warnings;  // the engine's, verbatim
  bool red() const { return state == State::kWarning || state == State::kError; }
  bool operator==(const EstimateView&) const = default;
};

// Memory preflight classification (gui.md §3.7):
//   > 95% of available RAM           -> kExceeds (Build refused)
//   > warn_fraction and <= 95%       -> kWarn (warning and confirmation before Build; default 70%)
//   <= warn_fraction (or avail == 0) -> kOk
inline constexpr double kMemoryRefuseFraction = 0.95;
enum class MemoryCheck : uint8_t { kOk, kWarn, kExceeds };
MemoryCheck check_memory(uint64_t bytes, uint64_t available, double warn_fraction);

// Total host-side bytes reported by an estimate: starts from e.bytes (arena), incorporates gpu.host_bytes
// (or gpu.host_pinned_bytes) for resident GPU staging buffers, plus tree_bytes / value_bytes if reported.
uint64_t estimate_host_bytes(const gs::api::Estimate& e);

// `memory_warning`: the fraction of the available RAM above which the block turns red (Settings).
// `targets` (optional): the stop target, for the time-to-target line when the engine reports a cost.
EstimateView present_estimate(const gs::api::Estimate& e, double memory_warning, const gs::api::Targets* targets = nullptr);

// The engine id the estimate is asked for: the HU test engines (hu_postflop_stub, ...) build the same tree,
// so they are estimated as hu_postflop (the stub engine has no estimate of its own); other ids, hu_postflop_omaha
// included, are their own.
std::string estimate_engine_id(const std::string& engine_id);

// Canonical cache key for an estimate request (normalized with estimate_engine_id).
std::string estimate_cache_key(const std::string& spot_json, const gs::api::EngineOptions& options);

// Debounced, latest-wins estimates on a worker thread; results come back on the UI thread through the
// poster. UI thread only (except the worker).
class EstimateWorker {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds kDebounce{150};

  explicit EstimateWorker(UiPoster post);
  ~EstimateWorker();  // drops the pending request; a running estimate finishes and its answer is dropped
  EstimateWorker(const EstimateWorker&) = delete;
  EstimateWorker& operator=(const EstimateWorker&) = delete;

  // Asks for an estimate of (spot, options) once `kDebounce` has passed without another request.
  void request(std::string spot_json, gs::api::EngineOptions options, Clock::time_point now = Clock::now());
  // Submits the waiting request when its quiet time is over (call from the UI timer). Returns whether it did.
  bool tick(Clock::time_point now = Clock::now());
  bool waiting() const { return has_request_; }  // a request has not been submitted yet
  bool running() const;                          // a submitted request has not answered yet
  uint64_t answered() const { return answered_; }  // number of results delivered
  // Called on the UI thread with each delivered result and the (spot, options) that produced it.
  std::function<void(const std::string& spot_json, const gs::api::EngineOptions& options, const gs::api::Estimate&)>
      on_result;

 private:
  struct Shared;
  std::shared_ptr<Shared> shared_;
  UiPoster post_;
  std::unique_ptr<QueryWorker> worker_;
  bool has_request_ = false;
  std::string spot_;
  gs::api::EngineOptions options_;
  Clock::time_point requested_at_{};
  uint64_t submitted_ = 0, answered_ = 0;
};

}  // namespace gs::app
