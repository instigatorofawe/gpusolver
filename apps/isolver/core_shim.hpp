// Thin adapters for app-core behaviour the shell needs but src/app (on main) does not have yet. s1/core
// extends src/app in parallel; the integrator moves these into the app core or deletes them
// (docs/design/gui_s1_shell.md, open issues).
#pragma once

#include <string>
#include <utility>

#include "app/job_model.hpp"
#include "gpusolver/api/engine.hpp"

namespace isolver {

namespace detail {
// JobModel::save(file, mode) once the app core has it (gs::api::Job::save behind JobModel, D33). Detected
// at compile time, so this file needs no edit when s1/core adds it with that signature.
template <class J>
concept HasSave = requires(J& j, const std::string& f) { j.save(f, gs::api::SaveMode::kStandard); };

template <class J>
gs::api::SaveResult save_standard(J& job, const std::string& file) {
  if constexpr (HasSave<J>) {
    auto r = job.save(file, gs::api::SaveMode::kStandard);
    if constexpr (std::is_same_v<std::decay_t<decltype(r)>, gs::api::SaveResult>) {
      return r;
    } else {  // a Status
      gs::api::SaveResult out;
      out.status = r;
      out.file = file;
      return out;
    }
  } else {
    gs::api::SaveResult out;
    out.status = {gs::api::Code::kUnsupported,
                  "Save Solution needs JobModel::save in the app core (src/app); not on main yet", ""};
    return out;
  }
}
}  // namespace detail

// File ▸ Save Solution... (v0.1: Standard). gs::api::Job::save blocks for seconds on the worker; the
// caller runs this off the UI thread.
inline gs::api::SaveResult save_solution(gs::app::JobModel& job, const std::string& file) {
  return detail::save_standard(job, file);
}
inline constexpr bool kCanSaveSolution = detail::HasSave<gs::app::JobModel>;

}  // namespace isolver
