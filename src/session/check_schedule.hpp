// When to measure the exploitability next, near a target (docs/design/eng_gpu_br.md §5). Header-only, no
// dependencies: used by JobCore (src/session/job_core.cpp) and bench/solve's --check-rule predict.
//
// A best response costs about as much as an iteration, so checking after every iteration near the target (the
// old rule, poc_flop.rs's) spends a large share of the run on checks. Instead: fit log(metric) against
// log(iteration) over the checks since DCFR's last average restart, twice: the last kWindow checks (they see a
// recent change of pace) and the same extended back until they span kMinSpan in iterations (less noise). In
// each, take the fitted slope less kSlopeZ standard errors (a noisy window predicts an earlier crossing) and
// predict from the last check where that line reaches the target; take the earlier prediction, and check again
// after a share `safety` of the predicted distance (at least 1 iteration, at most max_step), never past the
// last iteration before the next restart.
//
// The restart: with the default DcfrParams (reset_at_powers_of_4) the average strategy restarts at iteration
// indices 1, 4, 16, 64, 256, ... and the exploitability jumps right after (S1: 0.43% pot after 64 iterations,
// 3.69% after 65). Checks before the last restart do not describe the trend after it, and a check after the
// jump cannot see a crossing just before it, so the step stops at iteration 4^k (the last one before index 4^k
// runs).
//
// The trajectories are not power laws (plateaus, noise, faster stretches), so this is a heuristic: a check can
// be late. Chosen by replaying full exploitability trajectories (a check after every iteration) of 17 runs: S1,
// R1, S2, R2, S3 QsJh2d / QsJh2h, Td9d6h, Ah7c2d, Kh8h3h deep on `cpu`, S2, R2, S3 QsJh2d, Td9d6h, Ah7c2d,
// Kh8h3h deep, Ks7d2c, 9h8h7c on CUDA hybrid; target sets 2..0.1, 1/0.5/0.3, 1..0.05 and single targets
// 3..0.03% pot (466 crossings): it reached every target at the same iteration as checking after every
// iteration, with about half the checks (eng_gpu_br.md §5). Measured on those runs and targets, not guaranteed.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace gs::session {

struct CheckSchedule {
  static constexpr size_t kWindow = 4;      // checks in the near fit; the wide fit adds older ones ...
  static constexpr double kMinSpan = 1.2;   // ... until the last / first iteration >= this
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

  // The iteration at which the trend of `checks` reaches `target`, or -1 if there is no decreasing trend (fewer
  // than 2 positive checks after the last restart before iteration `done`, or slopes >= 0 after the
  // standard-error margin). Two fits: the last kWindow checks (they follow a recent change of pace) and the same
  // extended back until they span kMinSpan (less noise); the earlier crossing counts. Can be +infinity for a
  // nearly flat trend.
  static double crossing(std::span<const Check> checks, uint32_t done, double target) {
    if (!(target > 0) || done == 0) return -1;
    const uint32_t last = done - 1;  // index of the last iteration run
    uint32_t restart = 0;
    for (uint64_t r = 1; r <= last; r *= 4) restart = uint32_t(r);
    const size_t n = checks.size();
    auto usable = [&](size_t i) { return checks[i].first > restart && checks[i].second > 0; };
    size_t first = n;
    while (first > 0 && usable(first - 1) && n - first < kWindow) --first;
    const double near = fit_crossing(checks.subspan(first), target);
    while (first > 0 && usable(first - 1) && double(checks[n - 1].first) < kMinSpan * double(checks[first].first))
      --first;
    const double wide = n - first > kWindow ? fit_crossing(checks.subspan(first), target) : near;
    if (near < 0) return wide;
    return wide < 0 ? near : std::min(near, wide);
  }

  // Least squares of log(metric) on log(iteration) over `w` (2 checks at least, positive metrics): where the
  // line reaches `target`, or -1 if it does not decrease. With 3 or more checks the slope less kSlopeZ
  // standard errors, through the last check.
  static double fit_crossing(std::span<const Check> w, double target) {
    const size_t k = w.size();
    if (k < 2) return -1;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (const Check& c : w) {
      const double x = std::log(double(c.first)), y = std::log(c.second);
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
    for (const Check& c : w) {
      const double r = std::log(c.second) - a - b * std::log(double(c.first));
      rss += r * r;
    }
    b -= kSlopeZ * std::sqrt(rss / double(k - 2) / (sxx - sx * sx / double(k)));
    if (!(b < 0)) return -1;
    return std::exp(std::log(double(w[k - 1].first)) + (std::log(target) - std::log(w[k - 1].second)) / b);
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
