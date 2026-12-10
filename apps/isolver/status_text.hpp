// The status bar's texts (L1 shell; docs/design/gui.md §2.1 "Window chrome"). Pure C++ (no Slint, no job):
// the shell gathers the inputs from the Workspace, the JobModel and the Tree tab's estimate, and
// apps/isolver/tests checks the wording.
//
//   left   "Connected: hybrid (CPU + Apple M4 Pro), 12 threads,"  then the profile ("Balanced", a link)
//   right  "it 439 · 0.10% pot · 4.7 s · Finished"
#pragma once

#include <string>

#include "gpusolver/api/types.hpp"

namespace isolver {

struct ConnectionInput {
  std::string job_backend;       // the built job's effective backend ("hybrid", "cpu", "hybrid (stub)"); "" before Build
  int job_threads = 0;           // the built job's solver threads (0: not built)
  std::string planned_backend;   // the backend Build would use ("hybrid" / "cpu"; from the build options)
  std::string estimate_backend;  // the Tree tab estimate's description ("hybrid (CPU + Apple M4 Pro)"), may be ""
  int planned_threads = 0;       // the threads Build would use (0: unknown, left out)
};
// "Connected: <backend>[, N threads]," (the trailing comma separates the profile that follows it).
// The estimate's description names the device; it is used before Build and while the job's backend is exactly
// the planned one, so a CPU fallback at Build shows "cpu" and the stub engine "hybrid (stub)".
std::string connection_text(const ConnectionInput& in);

struct ReadoutInput {
  gs::api::JobState state = gs::api::JobState::kEmpty;
  std::string status_line;     // JobModel::status_line() ("No tree", "Building (tree)...", "Ready", "Failed: ...")
  std::string iteration;       // JobModel::Stats: "439", "1,204"
  std::string exploitability;  // "0.10% pot", "" before the first measurement
  std::string elapsed;         // "4.7 s"
  std::string phase;           // the running phase ("warming GPU"), may be ""
  bool saving = false;
};
// "it 439 · 0.10% pot · 4.7 s · Finished" while the job runs, stops or has finished (from iteration 0 on); the
// status line in the other states.
std::string solve_readout(const ReadoutInput& in);

}  // namespace isolver
