// Thin adapters for app-core behaviour the shell needs but src/app (on main) does not have yet. s1/core
// extends src/app in parallel; the integrator moves these into the app core or deletes them
// (docs/design/gui_s1_shell.md, open issues).
#pragma once

#include <concepts>
#include <filesystem>
#include <optional>

#include "app/job_model.hpp"
#include "gpusolver/api/engine.hpp"

namespace isolver {

namespace detail {
// s1/core's asynchronous save (src/app/job_model.hpp on s1/core): JobModel::save_solution(file, mode) starts
// Job::save on the model's own helper thread (which holds its own job reference) and the outcome arrives in a
// later poll() as Update::saved / save_failed, with the result in last_save(). Detected at compile time, so
// this file needs no edit when that API lands; the shell never calls JobModel off the UI thread.
template <class J>
concept HasAsyncSave = requires(J& j, const J& cj, const std::filesystem::path& f, const typename J::Update& u) {
  { j.save_solution(f, gs::api::SaveMode::kStandard) } -> std::same_as<gs::api::Status>;
  { u.saved } -> std::convertible_to<bool>;
  { u.save_failed } -> std::convertible_to<bool>;
  { cj.last_save() } -> std::convertible_to<const std::optional<gs::api::SaveResult>&>;
};
}  // namespace detail

inline constexpr bool kCanSaveSolution = detail::HasAsyncSave<gs::app::JobModel>;

// File ▸ Save Solution... (v0.1: Standard): starts the save; non-blocking, UI thread.
template <class J = gs::app::JobModel>
gs::api::Status start_save_solution(J& job, const std::filesystem::path& file) {
  if constexpr (detail::HasAsyncSave<J>) {
    return job.save_solution(file, gs::api::SaveMode::kStandard);
  } else {
    (void)job;
    (void)file;
    return {gs::api::Code::kUnsupported,
            "Save Solution needs JobModel::save_solution in the app core (src/app); not on main yet", ""};
  }
}

// After job.poll() returned `u`: the outcome of a save started by start_save_solution, or nullopt while it
// runs (and always without the app-core API).
template <class J = gs::app::JobModel>
std::optional<gs::api::SaveResult> finished_save(const J& job, const typename J::Update& u) {
  if constexpr (detail::HasAsyncSave<J>) {
    if (u.saved || u.save_failed) {
      if (job.last_save()) return *job.last_save();
      gs::api::SaveResult r;
      r.status = job.last_error();
      return r;
    }
  } else {
    (void)job;
    (void)u;
  }
  return std::nullopt;
}

}  // namespace isolver
