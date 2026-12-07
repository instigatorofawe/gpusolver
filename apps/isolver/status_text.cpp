#include "status_text.hpp"

#include <cctype>
#include <string_view>

#include "app/job_model.hpp"

namespace isolver {

namespace {

std::string first_word(std::string_view s) {
  const size_t e = s.find_first_of(" (");
  return std::string(s.substr(0, e));
}

}  // namespace

std::string connection_text(const ConnectionInput& in) {
  std::string backend = !in.job_backend.empty() ? in.job_backend : in.planned_backend;
  // The estimate describes the planned backend's device. A built job that names itself otherwise (a CPU
  // fallback, a stub or another engine) is shown as it names itself.
  const bool as_planned = in.job_backend.empty() || in.job_backend == in.planned_backend;
  if (!in.estimate_backend.empty() && as_planned &&
      (backend.empty() || first_word(in.estimate_backend) == first_word(backend)))
    backend = in.estimate_backend;
  if (backend.empty()) backend = "engine";
  std::string s = "Connected: " + backend;
  const int threads = in.job_threads > 0 ? in.job_threads : in.planned_threads;
  if (threads > 0) s += ", " + std::to_string(threads) + (threads == 1 ? " thread" : " threads");
  return s + ",";
}

std::string solve_readout(const ReadoutInput& in) {
  using gs::api::JobState;
  switch (in.state) {
    case JobState::kEmpty:
    case JobState::kBuilding:
    case JobState::kReady:
    case JobState::kFailed:
    case JobState::kClosed:
      return in.status_line + (in.saving ? " · saving" : "");
    default:
      break;
  }
  std::string s = "it " + (in.iteration.empty() ? std::string("0") : in.iteration);
  if (!in.exploitability.empty()) s += " · " + in.exploitability;
  if (!in.elapsed.empty()) s += " · " + in.elapsed;
  std::string name(gs::app::state_name(in.state));
  if (!name.empty()) name[0] = char(std::toupper(static_cast<unsigned char>(name[0])));
  if (in.state == JobState::kRunning && !in.phase.empty()) name += " (" + in.phase + ")";
  s += " · " + name;
  if (in.saving) s += " · saving";
  return s;
}

}  // namespace isolver
