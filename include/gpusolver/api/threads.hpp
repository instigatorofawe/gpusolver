// gs::api thread priorities: the G-QoS part of contract C1 (docs/design/gui.md §3.6, R3.1; additive, S1).
//
// The solver runs one level below the UI thread. Its priority is a job-level option that already exists:
// EngineOptions::perf at Build and Job::set_performance() between batches. The HU engine maps the profile
// to the class of its worker thread (the pool's participant 0) and of every pool worker:
//
//   Performance   solver class      macOS QoS          Linux (per-thread nice above the process's base)
//   kMax          kInteractive      user-interactive   base nice, SCHED_OTHER
//   kBalanced     kUserInitiated    user-initiated     base + 3, SCHED_OTHER
//   kBackground   kUtility          utility            base + 10, SCHED_BATCH
//
// The UI thread is kInteractive (macOS main thread: user-interactive; Linux: the base nice). The app's
// query thread (C3' QueryWorker) and its file threads take kUserInitiated, as the revision-2 design's
// "solverkit.query" queue did; on macOS a std::thread otherwise starts at QOS_CLASS_DEFAULT, below a
// Balanced solve, and its share of a node query (building the grid) waited behind the solver's workers.
//
// These functions let the app core set and inspect classes without platform headers. Linux has no QoS: the
// classes are nice values in the same order (gpusolver/thread_pool.hpp), so a Balanced solve is below the UI
// thread there too. A thread can be moved to a lower class at any time, but back up only with CAP_SYS_NICE
// or an RLIMIT_NICE allowance: without them set_current_thread_class() returns false for a higher class and
// the thread keeps its class (current_thread_class() reports it). The solver therefore raises a job by
// moving its work to fresh threads started at the base priority (start_thread_at_base_priority in
// gpusolver/thread_pool.hpp; multiplatform.md §3), so a solve switched from Background to Max does run at
// Max. Windows: not implemented yet (multiplatform.md P5);
// set_current_thread_class() returns false and schedules_below() false.
#pragma once

#include <cstdint>
#include <string>

#include "gpusolver/api/types.hpp"

namespace gs::api {

// Same order as gs::ThreadQos (gpusolver/thread_pool.hpp): kInteractive is the highest.
enum class ThreadClass : uint8_t { kInteractive, kUserInitiated, kDefault, kUtility, kBackground };

// "user-interactive", "user-initiated", "default", "utility", "background".
std::string thread_class_name(ThreadClass c) noexcept;

// The class of the solver's threads (job worker and pool) under `perf` (the HU engine's mapping).
ThreadClass solver_thread_class(Performance perf) noexcept;

// The class of the UI thread and of the app's query / file threads (gui.md §3.6).
inline constexpr ThreadClass kUiThreadClass = ThreadClass::kInteractive;
inline constexpr ThreadClass kQueryThreadClass = ThreadClass::kUserInitiated;

// Sets the calling thread's class; false if the platform refused or does not implement it.
bool set_current_thread_class(ThreadClass c) noexcept;
// The calling thread's class: macOS reads the QoS from the OS; Linux reports the class last set through
// this API (or the engine's own set_current_thread_qos) on the thread. False when unknown.
bool current_thread_class(ThreadClass& out) noexcept;

// True when the platform's scheduler runs a thread of class `lower` below one of class `higher`: the class
// order on macOS (QoS) and Linux (nice values); Windows (not implemented) never.
bool schedules_below(ThreadClass lower, ThreadClass higher) noexcept;

}  // namespace gs::api
