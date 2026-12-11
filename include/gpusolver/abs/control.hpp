// UA7 (docs/design/ua7.md §2.1): progress and cancel of an abstraction build (build.hpp) for a caller on another
// thread, the app's background build. The pipeline reads the control of its own thread (ControlScope): each
// parallel chunk returns at once once `cancel` is set, and the loop then throws BuildCancelled on the calling thread
// after the pool has joined. Nothing is computed differently: tables, fingerprint and file bytes do not depend on
// whether a control is attached.
#pragma once

#include <atomic>
#include <cstdint>
#include <stdexcept>

namespace gs::cardabs {

// The phases of build_abstraction, in the order they run (k-means of a street: k-means++, Lloyd, the final
// assignment of every point to the sampled centres; a street that is not sampled skips the last). kWrite is the
// caller's (the file is written outside build_abstraction).
enum class BuildPhase : int32_t {
  kRiverStrength = 0,
  kOchs,
  kRiverFeatures,
  kRiverInit,
  kRiverLloyd,
  kRiverAssign,
  kTurnFeatures,
  kFlopFeatures,
  kChecks,
  kTurnInit,
  kTurnLloyd,
  kTurnAssign,
  kFlopInit,
  kFlopLloyd,
  kFlopAssign,
  kWrite,
  kCount
};
inline constexpr int kBuildPhaseCount = int(BuildPhase::kCount);
const char* build_phase_name(BuildPhase p);  // "river hand strength", ..., "writing the file"

// Every member is optional (nullptr: not used). The build writes `phase` and `fraction` (of that phase, 0..1, from
// the pool's threads too: relaxed stores, so read them as a progress display, not as a synchronisation point).
struct BuildControl {
  const std::atomic<bool>* cancel = nullptr;
  std::atomic<int32_t>* phase = nullptr;
  std::atomic<double>* fraction = nullptr;
};

class BuildCancelled : public std::runtime_error {
 public:
  BuildCancelled() : std::runtime_error("abstraction build cancelled") {}
};

// Makes `control` the calling thread's for the scope's lifetime (nested scopes restore the outer one). k-means
// reports its sub-phases (k-means++, Lloyd, final assignment) as `kmeans_base`, +1, +2 when kmeans_base is one of
// kRiverInit, kTurnInit, kFlopInit; with BuildPhase::kCount (the default) it reports none (the OCHS clustering, a
// test's k-means), and only `cancel` applies.
class ControlScope {
 public:
  explicit ControlScope(const BuildControl* control, BuildPhase kmeans_base = BuildPhase::kCount);
  ~ControlScope();
  ControlScope(const ControlScope&) = delete;
  ControlScope& operator=(const ControlScope&) = delete;

 private:
  const BuildControl* prev_control_;
  int32_t prev_base_;
};

// The calling thread's control (nullptr: none) and k-means phase base (-1: none).
const BuildControl* current_control();
int32_t current_kmeans_base();
// Throws BuildCancelled when `c` asks to cancel.
inline bool cancel_requested(const BuildControl* c) {
  return c && c->cancel && c->cancel->load(std::memory_order_relaxed);
}
inline void throw_if_cancelled(const BuildControl* c) {
  if (cancel_requested(c)) throw BuildCancelled();
}
inline void report_phase(const BuildControl* c, BuildPhase p) {
  if (!c) return;
  if (c->fraction) c->fraction->store(0.0, std::memory_order_relaxed);
  if (c->phase) c->phase->store(int32_t(p), std::memory_order_relaxed);
}
inline void report_fraction(const BuildControl* c, double f) {
  if (c && c->fraction) c->fraction->store(f < 0 ? 0 : f > 1 ? 1 : f, std::memory_order_relaxed);
}

}  // namespace gs::cardabs
