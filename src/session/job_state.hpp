// Job calculation state machine: contract C8 (docs/design/jobcore.md, gui.md §2.3, D34).
//
// One pure transition function shared by the C++ worker (JobCore) and mirrored by Swift's JobModel (U3);
// both are checked against the same table, tests/fixtures/jobstate/transitions.json.
//
// Events are either commands (issued by the facade on any thread) or worker events (issued by the worker
// thread when something it was doing completes). A transition either moves to `next` with code kOk, or
// rejects the event with the state unchanged:
//   kBusy            the state is transient (Building, Stopping) or Running for a command that needs a
//                    quiet solver; retry later
//   kInvalidArgument the command makes no sense in this stable state (Go with no tree)
//   kStale           the job is closed
//   kInternal        a worker event that cannot happen in this state (a JobCore bug)
// Idempotent commands (Stop when not running, Go when running, Close when closed) return kOk and keep
// the state.
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "gpusolver/api/types.hpp"

namespace gs::session {

using api::JobState;

enum class JobEvent : uint8_t {
  // Commands
  kBuild,           // Job::build
  kGo,              // Job::go
  kStop,            // Job::stop
  kSetPerformance,  // Job::set_performance (applied between batches; never changes the state)
  kSave,            // Job::save (runs on the worker; never changes the state)
  kClose,           // Job::close
  // Worker events
  kBuilt,           // tree built, solver constructed, arena allocated: "Build tree OK!"
  kBuildFailed,     // parse / validation / allocation failure during Building
  kLimitReached,    // target metric, max iterations or max seconds reached while Running
  kMemoryPressure,  // critical memory pressure while Running (stops like a user Stop)
  kStopDone,        // the value pass after a Stop (or memory pressure) completed
  kFinishDone,      // the value pass after kLimitReached completed
  kError,           // exception or engine failure while Building / Running / Stopping
};
inline constexpr int kNumJobStates = 9;
inline constexpr int kNumJobEvents = 13;

struct Transition {
  JobState next;
  api::Code code;  // kOk = accepted (next may equal the current state for idempotent commands)
  bool accepted() const { return code == api::Code::kOk; }
};

constexpr Transition transition(JobState s, JobEvent e) {
  using S = JobState;
  using E = JobEvent;
  using C = api::Code;
  const auto ok = [](S n) { return Transition{n, C::kOk}; };
  const auto no = [s](C c) { return Transition{s, c}; };
  if (s == S::kClosed) return e == E::kClose ? ok(s) : no(e <= E::kClose ? C::kStale : C::kInternal);
  const bool transient = s == S::kBuilding || s == S::kStopping;
  switch (e) {
    case E::kBuild:
      if (transient || s == S::kRunning) return no(C::kBusy);
      return ok(S::kBuilding);  // Empty, Ready, Stopped, Finished, Failed
    case E::kGo:
      if (transient) return no(C::kBusy);
      if (s == S::kRunning) return ok(s);
      if (s == S::kEmpty || s == S::kFailed) return no(C::kInvalidArgument);
      return ok(S::kRunning);  // Ready, Stopped, Finished
    case E::kStop:
      if (s == S::kBuilding) return no(C::kBusy);  // build cancellation is deferred (gui.md §4 E1)
      if (s == S::kRunning) return ok(S::kStopping);
      return ok(s);  // already quiet
    case E::kSetPerformance:
      return ok(s);
    case E::kSave:
      if (transient || s == S::kRunning) return no(C::kBusy);
      if (s == S::kStopped || s == S::kFinished) return ok(s);
      return no(C::kInvalidArgument);  // Empty, Ready (unsolved), Failed
    case E::kClose:
      return ok(S::kClosed);
    case E::kBuilt:
      return s == S::kBuilding ? ok(S::kReady) : no(C::kInternal);
    case E::kBuildFailed:
      return s == S::kBuilding ? ok(S::kFailed) : no(C::kInternal);
    case E::kLimitReached:
    case E::kMemoryPressure:
      return s == S::kRunning ? ok(S::kStopping) : no(C::kInternal);
    case E::kStopDone:
      return s == S::kStopping ? ok(S::kStopped) : no(C::kInternal);
    case E::kFinishDone:
      return s == S::kStopping ? ok(S::kFinished) : no(C::kInternal);
    case E::kError:
      return (transient || s == S::kRunning) ? ok(S::kFailed) : no(C::kInternal);
  }
  return no(C::kInternal);
}

// Job::solution() is non-null exactly in these states (gui.md §2.3).
constexpr bool solution_available(JobState s) {
  return s == JobState::kReady || s == JobState::kRunning || s == JobState::kStopping || s == JobState::kStopped ||
         s == JobState::kFinished;
}

// Names used by the shared fixture and the log.
constexpr std::array<std::string_view, kNumJobStates> kJobStateNames = {
    "empty", "building", "ready", "running", "stopping", "stopped", "finished", "failed", "closed"};
constexpr std::array<std::string_view, kNumJobEvents> kJobEventNames = {
    "build",         "go",             "stop",      "set_performance", "save",       "close", "built",
    "build_failed",  "limit_reached",  "memory_pressure", "stop_done", "finish_done", "error"};
constexpr std::string_view name(JobState s) { return kJobStateNames[size_t(s)]; }
constexpr std::string_view name(JobEvent e) { return kJobEventNames[size_t(e)]; }
std::string_view code_name(api::Code c);  // "ok", "busy", ... (fixture spelling)

}  // namespace gs::session
