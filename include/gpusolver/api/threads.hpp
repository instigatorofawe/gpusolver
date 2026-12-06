// gs::api thread priorities: the G-QoS part of contract C1 (docs/design/gui.md §3.6, R3.1; additive, S1).
//
// The solver runs one level below the UI thread. Its priority is a job-level option that already exists:
// EngineOptions::perf at Build and Job::set_performance() between batches. The HU engine maps the profile
// to the class of its worker thread (the pool's participant 0) and of every pool worker:
//
//   Performance   solver class      macOS QoS          Linux policy
//   kMax          kInteractive      user-interactive   SCHED_OTHER
//   kBalanced     kUserInitiated    user-initiated     SCHED_OTHER   (not below the UI thread: see below)
//   kBackground   kUtility          utility            SCHED_BATCH
//
// The UI thread is kInteractive (macOS main thread: user-interactive; Linux: SCHED_OTHER). The app's
// query thread (C3' QueryWorker) and its file threads take kUserInitiated, as the revision-2 design's
// "solverkit.query" queue did; on macOS a std::thread otherwise starts at QOS_CLASS_DEFAULT, below a
// Balanced solve, and its share of a node query (building the grid) waited behind the solver's workers.
//
// These functions let the app core set and inspect classes without platform headers. Linux has no QoS:
// only SCHED_BATCH (kUtility, kBackground) is below SCHED_OTHER, which every other class maps to, so a
// Balanced solve is NOT below the UI thread there (schedules_below() says so). Windows: not implemented
// yet (multiplatform.md P5); set_current_thread_class() returns false and schedules_below() false.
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

// True when the platform's scheduler runs a thread of class `lower` below one of class `higher`: macOS
// QoS order; Linux only SCHED_BATCH below SCHED_OTHER; Windows (not implemented) never.
bool schedules_below(ThreadClass lower, ThreadClass higher) noexcept;

}  // namespace gs::api
