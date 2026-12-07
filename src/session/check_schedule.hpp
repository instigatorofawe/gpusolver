// When to measure the exploitability next, near a target (docs/design/eng_gpu_br.md §5). Header-only, no
// dependencies: used by JobCore (src/session/job_core.cpp) and bench/solve's --check-rule predict.
//
// A best response costs about as much as an iteration, so checking after every iteration near the target (the
// old rule, poc_flop.rs's) spends a large share of the run on checks. Instead: fit log(metric) against
// log(iteration) over the checks since DCFR's last average restart (the last kWindow, extended back until they
// span kMinSpan in iterations), take the fitted slope less kSlopeZ standard errors (a noisy or short window
// predicts an earlier crossing), predict from the last check the iteration where that line reaches the target,
// and check again after a share `safety` of the predicted distance (at least 1 iteration, at most max_step),
// never past the last iteration before the next restart.
//
// The restart: with the default DcfrParams (reset_at_powers_of_4) the average strategy restarts at iteration
// indices 1, 4, 16, 64, 256, ... and the exploitability jumps right after (S1: 0.43% pot after 64 iterations,
// 3.69% after 65). Checks before the last restart do not describe the trend after it, and a check after the
// jump cannot see a crossing just before it, so the step stops at iteration 4^k (the last one before index 4^k
// runs).
//
// The trajectories are not power laws (plateaus, noise), so this is a heuristic: a check can be late. Chosen by
// replaying full exploitability trajectories (a check after every iteration; S1, R1, S2, R2, S3 QsJh2d /
// QsJh2h, Td9d6h, Ah7c2d, Kh8h3h deep; target sets 2..0.1, 1/0.5/0.3, 1..0.05 and single targets 3..0.03% pot):
// it reached every target at the same iteration as checking after every iteration, with about half the checks
// (eng_gpu_br.md §5). Measured on those spots and targets, not guaranteed.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace gs::session {

struct CheckSchedule {
  static constexpr size_t kWindow = 4;      // checks in the fit, at least ...
  static constexpr double kMinSpan = 1.2;   // ... and more until the last / first iteration >= this
  static constexpr double kSlopeZ = 1.0;    // standard errors taken off the fitted slope (3 checks or more)
  static constexpr double kSafety = 0.5;

  // A check: (iterations done, metric value), in increasing iteration order.
  using Check = std::pair<uint32_t, double>;

  // The first iteration index >= `done` at which the average restarts (a power of 4).
  static uint64_t next_restart(uint32_t done) {
    uint64_t r = 1;
    while (r < done) r *= 4;
    return r;
  }

  // The iteration at which the (pessimistic) fit over `checks` reaches `target`, or -1 if there is no
  // decreasing trend (fewer than 2 positive checks after the last restart before iteration `done`, or a slope
  // >= 0 after the standard-error margin). Can be +infinity for a nearly flat trend.
  static double crossing(std::span<const Check> checks, uint32_t done, double target) {
    if (!(target > 0) || done == 0) return -1;
    const uint32_t last = done - 1;  // index of the last iteration run
    uint32_t restart = 0;
    for (uint64_t r = 1; r <= last; r *= 4) restart = uint32_t(r);
    const size_t n = checks.size();
    size_t first = n;
    while (first > 0 && checks[first - 1].first > restart && checks[first - 1].second > 0 &&
           (n - first < kWindow || double(checks[n - 1].first) < kMinSpan * double(checks[first].first)))
      --first;
    const size_t k = n - first;
    if (k < 2) return -1;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (size_t i = first; i < n; ++i) {
      const double x = std::log(double(checks[i].first)), y = std::log(checks[i].second);
      sx += x;
      sy += y;
      sxx += x * x;
      sxy += x * y;
    }
    const double den = double(k) * sxx - sx * sx;
    if (!(std::fabs(den) > 0)) return -1;
    double b = (double(k) * sxy - sx * sy) / den;
    const double a = (sy - b * sx) / double(k);
    if (k < 3) return b < 0 ? std::exp((std::log(target) - a) / b) : -1;
    double rss = 0;
    for (size_t i = first; i < n; ++i) {
      const double r = std::log(checks[i].second) - a - b * std::log(double(checks[i].first));
      rss += r * r;
    }
    b -= kSlopeZ * std::sqrt(rss / double(k - 2) / (sxx - sx * sx / double(k)));
    if (!(b < 0)) return -1;
    // From the last check (the line through it with the steeper slope).
    return std::exp(std::log(double(checks[n - 1].first)) + (std::log(target) - std::log(checks[n - 1].second)) / b);
  }

  // Iterations to run before the next check, in [1, max_step], after `done` iterations: a share `safety` of the
  // predicted distance to `target`; 1 when there is no trend or 2 or fewer iterations are predicted to be left;
  // at most up to iteration 4^k, the last before the next restart (none when `done` is that iteration).
  static uint32_t step(std::span<const Check> checks, uint32_t done, double target, double safety = kSafety,
                       uint32_t max_step = 10) {
    const double cross = crossing(checks, done, target);
    const double left = cross - double(done);
    uint32_t s = 1;
    // In double: a flat fit predicts a crossing far away, even infinity.
    if (cross >= 0 && left > 2)
      s = uint32_t(std::clamp(std::floor(safety * left), 1.0, double(std::max<uint32_t>(max_step, 1))));
    const uint64_t r = next_restart(done);
    if (done < r) s = uint32_t(std::min<uint64_t>(s, r - done));
    return s;
  }
};

}  // namespace gs::session
