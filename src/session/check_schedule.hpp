// When to measure the exploitability next, near a target (docs/design/eng_gpu_br.md §5). Header-only, no
// dependencies: used by JobCore (src/session/job_core.cpp) and bench/solve's --check-rule predict.
//
// A best response costs about as much as an iteration, so checking after every iteration near the target (the
// old rule, poc_flop.rs's) spends a large share of the run on checks. Instead: fit log(metric) against
// log(iteration) over the last kWindow checks since DCFR's last average restart, predict the iteration where
// the fit reaches the target, and check again after a share `safety` of the predicted distance (at least 1
// iteration). The distance shrinks geometrically, so a target is reached with a few checks, and a prediction
// that is late by less than 1 / safety cannot overshoot it.
//
// The restart: with the default DcfrParams (reset_at_powers_of_4) the average strategy restarts at iteration
// indices 1, 4, 16, 64, 256, ... and the exploitability jumps right after; checks before the last restart do
// not describe the trend after it.
//
// Chosen from full exploitability trajectories (a check after every iteration; S1, S2, S3 QsJh2d / QsJh2h, R2,
// targets down to 0.02% pot): window 4 and safety 0.5 reached every target at the same iteration as checking
// after every iteration, with 35-72% fewer checks (eng_gpu_br.md §5).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace gs::session {

struct CheckSchedule {
  static constexpr size_t kWindow = 4;
  static constexpr double kSafety = 0.5;

  // A check: (iterations done, metric value), in increasing iteration order.
  using Check = std::pair<uint32_t, double>;

  // The iteration at which the fit over `checks` reaches `target`, or -1 if there is no decreasing trend
  // (fewer than 2 positive checks after the last restart before iteration `done`, or a slope >= 0). Can be
  // +infinity for a nearly flat trend.
  static double crossing(std::span<const Check> checks, uint32_t done, double target) {
    if (!(target > 0) || done == 0) return -1;
    const uint32_t last = done - 1;  // index of the last iteration run
    uint32_t restart = 0;
    for (uint64_t r = 1; r <= last; r *= 4) restart = uint32_t(r);
    size_t first = checks.size();
    while (first > 0 && checks[first - 1].first > restart && checks[first - 1].second > 0 &&
           checks.size() - first < kWindow)
      --first;
    const size_t k = checks.size() - first;
    if (k < 2) return -1;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (size_t i = first; i < checks.size(); ++i) {
      const double x = std::log(double(checks[i].first)), y = std::log(checks[i].second);
      sx += x;
      sy += y;
      sxx += x * x;
      sxy += x * y;
    }
    const double den = double(k) * sxx - sx * sx;
    if (!(std::fabs(den) > 0)) return -1;
    const double b = (double(k) * sxy - sx * sy) / den, a = (sy - b * sx) / double(k);
    if (!(b < 0)) return -1;
    return std::exp((std::log(target) - a) / b);
  }

  // Iterations to run before the next check, in [1, max_step], after `done` iterations: a share `safety` of the
  // predicted distance to `target`; 1 when there is no trend or 2 or fewer iterations are predicted to be left.
  static uint32_t step(std::span<const Check> checks, uint32_t done, double target, double safety = kSafety,
                       uint32_t max_step = 10) {
    const double cross = crossing(checks, done, target);
    const double left = cross - double(done);
    if (cross < 0 || !(left > 2)) return 1;
    // In double: a flat fit predicts a crossing far away, even infinity.
    return uint32_t(std::clamp(std::floor(safety * left), 1.0, double(std::max<uint32_t>(max_step, 1))));
  }
};

}  // namespace gs::session
