// Automatic in-run value refresh schedule (v0.2, E2b; gui.md §3.6, gui_contracts.md §4.12).
// Header-only, no engine dependencies: used by JobCore (src/session/job_core.cpp) and directly unit-tested
// under a fake clock (tests/api/test_api_e2b.cpp).
//
// Policy (gui.md §3.6): while a solve is running and a value view is visible (`options.enabled`), run a value
// pass between batches when:
//   1. the last value pass is stale (it > last_pass_it) and older than `min_interval_s` of solve+refresh time
//      OR at least `min_iteration_fraction` of the current iteration count has elapsed since the last pass; and
//   2. the projected share of this pass (plus any unpaid deficit from an underestimated pass) against solve
//      time accrued while refresh has been enabled since the last pass does not exceed `options.max_time_share`
//      (<= 10% by default, decoupled from JobCore's `measure_budget` so each budget bounds only its own work;
//      near the target, combined worst-case overhead is bounded by measure_budget + max_time_share, ~18.2% at
//      10% + 10%). Surplus solve time is not banked across passes or disabled periods, so every window of N
//      passes stays within `max_time_share`; and
//   3. G-QoS / check-schedule guards hold: the solve is not stopping/warming, we are not stacking a heavy pass
//      onto a sub-check_every measurement batch, no predicted check is due on the next batch, and if a user
//      query is waiting we defer unless values have aged past 2x min_interval_s (or 2x min_iteration_fraction
//      when the time trigger is off) so continuous queries cannot starve refresh.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "gpusolver/api/types.hpp"

namespace gs::session {

struct ValueRefreshState {
  double solve_s = 0;          // cumulative iterate() time in this build
  double enabled_solve_s = 0;  // cumulative iterate() time while refresh was enabled in this build
  double refresh_s = 0;        // cumulative automatic value_pass() time in this build
  double budget_solve_s = 0;   // enabled solve time accrued since the last auto pass / enable
  double budget_debt_s = 0;    // unpaid auto-pass time carried from an underestimated pass
  double est_pass_s = 0;       // EMA of observed automatic value_pass() durations (0 = none measured yet)
  double last_pass_s = 0;      // solve_s + refresh_s at the last pass (automatic or external)
  uint32_t last_pass_it = 0;   // values_iteration at the last pass
  uint32_t auto_passes = 0;    // count of automatic passes executed in this build
};

// Validates ValueRefreshOptions for Job::set_value_refresh / JobCore::set_value_refresh.
inline api::Status validate_value_refresh(const api::ValueRefreshOptions& opts) {
  if (!std::isfinite(opts.min_interval_s) || opts.min_interval_s < 0)
    return {api::Code::kInvalidArgument, "min_interval_s must be finite and >= 0", ""};
  if (!std::isfinite(opts.min_iteration_fraction) || opts.min_iteration_fraction < 0)
    return {api::Code::kInvalidArgument, "min_iteration_fraction must be finite and >= 0", ""};
  if (!std::isfinite(opts.max_time_share) || opts.max_time_share < 0 || opts.max_time_share > 1.0)
    return {api::Code::kInvalidArgument, "max_time_share must be finite and in [0, 1]", ""};
  return {};
}

class ValueRefreshSchedule {
 public:
  // Initial estimate before the first automatic pass is timed: measured 1.2-1.5 iterations on cpu/hybrid.
  static constexpr double kFirstPassIterEstimate = 1.5;

  void set_options(const api::ValueRefreshOptions& opts) {
    if (!opts_.enabled && opts.enabled) {
      st_.budget_solve_s = 0.0;  // do not carry solve-time credit from before refresh was enabled
    }
    opts_ = opts;
  }
  const api::ValueRefreshOptions& options() const { return opts_; }
  const ValueRefreshState& state() const { return st_; }

  // Resets per-build run counters while preserving the caller's configured options.
  void reset_run(uint32_t initial_values_it = 0) {
    st_ = {};
    st_.last_pass_it = initial_values_it;
  }

  void record_solve(double dt_s) {
    if (dt_s > 0 && std::isfinite(dt_s)) {
      st_.solve_s += dt_s;
      if (opts_.enabled) {
        st_.enabled_solve_s += dt_s;
        st_.budget_solve_s += dt_s;
      }
    }
  }

  // Records a non-automatic pass (explicit Refresh, allow_stale_values = false, Stop / Finish) so the age
  // window resets without charging the automatic pass budget.
  void observe_external_pass(uint32_t values_it) {
    if (values_it > st_.last_pass_it) {
      st_.last_pass_it = values_it;
      st_.last_pass_s = st_.solve_s + st_.refresh_s;
    }
  }

  // Records an automatic pass that completed at `values_it` taking `pass_dt_s` seconds.
  void record_auto_pass(uint32_t values_it, double pass_dt_s) {
    const double dt = (pass_dt_s > 0 && std::isfinite(pass_dt_s)) ? pass_dt_s : 0.0;
    st_.refresh_s += dt;
    if (dt > 0) st_.est_pass_s = st_.est_pass_s > 0 ? 0.7 * st_.est_pass_s + 0.3 * dt : dt;
    const double b = effective_budget();
    if (b >= 1.0) {
      st_.budget_debt_s = 0.0;
    } else if (b > 0.0) {
      // Pay down debt + this pass using enabled solve time since the last pass; drop any surplus credit so
      // long quiet periods cannot bank bursts, while carrying any deficit (underestimated pass) forward.
      const double earned_refresh = st_.budget_solve_s * (b / (1.0 - b));
      st_.budget_debt_s = std::max(0.0, st_.budget_debt_s + dt - earned_refresh);
    }
    st_.budget_solve_s = 0.0;
    st_.last_pass_it = values_it;
    st_.last_pass_s = st_.solve_s + st_.refresh_s;
    ++st_.auto_passes;
  }

  // Effective maximum share of solve + refresh time: bounded by options.max_time_share alone (decoupled from
  // JobCoreOptions::measure_budget).
  double effective_budget() const {
    if (!(opts_.max_time_share > 0) || !std::isfinite(opts_.max_time_share)) return 0.0;
    return std::clamp(opts_.max_time_share, 0.0, 1.0);
  }

  // Cumulative share of enabled solve + automatic pass time spent in automatic passes in this build.
  double time_share() const {
    const double denom = st_.enabled_solve_s + st_.refresh_s;
    return denom > 0 ? st_.refresh_s / denom : 0.0;
  }

  // True when an automatic value pass should run now (between batches).
  //   it                current solver iteration
  //   values_it         backend's current values_iteration()
  //   ms_per_iter       measured ms/iteration (seeds first pass at kFirstPassIterEstimate iterations)
  //   defer_for_measure true when measure() ran on a sub-check_every batch (avoid stacking BR + value pass)
  //   stopping          true when the solve is stopping / hit a target (finish_stop runs a pass anyway)
  //   near_check        true when the predicted check schedule expects a check on the next batch
  //   query_pending     true when a user query is waiting; deferred unless age >= 2x min_interval_s
  bool should_refresh(uint32_t it, uint32_t values_it, double ms_per_iter, bool defer_for_measure, bool stopping,
                      bool near_check, bool query_pending = false) const {
    if (!opts_.enabled || it == 0 || defer_for_measure || stopping || near_check) return false;
    const uint32_t ref_it = std::max(values_it, st_.last_pass_it);
    if (it <= ref_it) return false;

    const double budget = effective_budget();
    if (!(budget > 0)) return false;

    // Trigger (§3.6): older than min_interval_s OR min_iteration_fraction of iterations.
    const double now_s = st_.solve_s + st_.refresh_s;
    const double age_s = now_s - st_.last_pass_s;
    const uint32_t age_it = it - ref_it;
    const bool has_time = opts_.min_interval_s > 0 && std::isfinite(opts_.min_interval_s);
    const bool has_iter = opts_.min_iteration_fraction > 0 && std::isfinite(opts_.min_iteration_fraction);
    const bool time_due = has_time && age_s + 1e-12 * std::max(1.0, opts_.min_interval_s) >= opts_.min_interval_s;
    const bool iter_due = has_iter && double(age_it) + 1e-12 >= opts_.min_iteration_fraction * double(it);
    if (!time_due && !iter_due) return false;

    // Defer when a user query is pending unless values have aged past 2x min_interval_s (or 2x
    // min_iteration_fraction when the time trigger is off) so continuous queries cannot starve refresh.
    if (query_pending) {
      const bool overdue =
          has_time ? (age_s + 1e-12 * std::max(1.0, 2.0 * opts_.min_interval_s) >= 2.0 * opts_.min_interval_s)
                   : (has_iter && double(age_it) + 1e-12 >= 2.0 * opts_.min_iteration_fraction * double(it));
      if (!overdue) return false;
    }

    // G-QoS time budget: projected share of this pass (plus any unpaid deficit) against enabled solve time
    // accrued since the last pass <= max_time_share.
    const double est = st_.est_pass_s > 0 ? st_.est_pass_s
                                          : (ms_per_iter > 0 ? kFirstPassIterEstimate * ms_per_iter / 1000.0 : 0.0);
    const double need_refresh = st_.budget_debt_s + est;
    const double denom = st_.budget_solve_s + need_refresh;
    if (!(denom > 0)) return false;
    return need_refresh <= budget * denom + 1e-12;
  }

 private:
  api::ValueRefreshOptions opts_;
  ValueRefreshState st_;
};

}  // namespace gs::session
