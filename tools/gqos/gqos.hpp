// G-QoS measurement harness (gui.md §3.6, gate G-QoS; run for real in I1 on S4 with the app's frame probe).
//
// One JobCore + HuBackend solves the spot continuously. The harness switches performance configurations
// between batches (JobCore::set_performance, i.e. ThreadPool::set_qos / Solver::set_num_threads, so no
// rebuild and no arena reallocation) and, for every configuration, round-robin over >= 3 rounds
// (interleaved A/B), waits `warmup_s`, then measures over `window_s`:
//   - throughput: iterations / s between the first and the last batch boundary inside the window (extended,
//     up to 25 x, until it holds two boundaries and a query completed: a loaded machine can stretch a batch);
//   - a simulated UI: a user-interactive thread on a 60 Hz deadline (mach_wait_until on macOS,
//     clock_nanosleep(TIMER_ABSTIME) on Linux) doing `ui_work_ms` of work per frame; reports the lateness of
//     each wake-up against its deadline (p95 / max) and the p95 frame interval. Timer jitter alone gives a
//     few ms of lateness and ~20 ms interval p95 on a busy machine, so every report carries an `idle`
//     baseline row (same probe, solver stopped) and the configurations are judged against it. This probe
//     only ranks configurations; the G-QoS frame gate is the app's frame probe (iSolver --perf);
//   - navigation latency: one query per `query_period_s` from a user-initiated thread (the app's
//     solverkit.query queue), a NodeView of the root or one of its children without a value refresh;
//     reports p95 and max end to end (wait for the batch boundary + the query).
// QoS classes are gs::set_current_thread_qos's: Apple QoS on macOS, per-thread nice values on Linux
// (gpusolver/thread_pool.hpp; user-interactive = the base nice, user-initiated = base + 3).
// The report gives per-configuration median / min / max and the ratios the gate uses:
//   default_vs_max   = Default (all cores, user-initiated) / all cores user-interactive   (gate: >= 0.97)
//   qos_cost         = (N-1) user-initiated / (N-1) user-interactive                     (record)
//   thread_cost      = (N-1) / N, both user-interactive                                   (information)
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::gqos {

struct Config {
  std::string name;
  api::Performance perf = api::Performance::kBalanced;
  int threads = 0;  // 0 = all cores
};

// Default, Max, (N-1) user-initiated, (N-1) user-interactive; Background only when asked.
std::vector<Config> default_configs(bool with_background = false);

struct Options {
  std::string spot_json;
  std::string engine_json = R"({"backend":"hybrid"})";
  std::vector<Config> configs = default_configs();
  bool idle_baseline = true;  // per round: the probe (and queries) with the solver stopped, before the configs
  int rounds = 3;
  double warmup_s = 2.0;
  double window_s = 10.0;
  bool measure_exploitability = false;  // false: pure iteration throughput (no best responses in the window)
  bool ui_probe = true;
  double ui_work_ms = 1.0;
  bool queries = true;
  double query_period_s = 1.0;
  std::function<void(const std::string&)> log;  // progress lines (optional)
};

struct Run {
  int config = 0, round = 0;
  double it_per_s = 0;
  uint32_t iterations = 0;  // in the window
  double frame_p95_ms = 0, frame_max_ms = 0;            // wake-to-wake interval
  double frame_late_p95_ms = 0, frame_late_max_ms = 0;  // wake-up lateness against the frame deadline
  double query_p95_ms = 0, query_max_ms = 0;
  int queries = 0;
};

struct Summary {
  Config config;
  double ips_median = 0, ips_min = 0, ips_max = 0;
  double frame_p95_median_ms = 0, frame_max_ms = 0;
  double frame_late_p95_median_ms = 0, frame_late_max_ms = 0;
  double query_p95_median_ms = 0, query_max_ms = 0;
};

struct Report {
  std::string backend;
  int hardware_threads = 0;
  std::vector<Run> runs;
  std::vector<Summary> summary;
  std::vector<Run> idle_runs;  // the baseline (config = -1), one per round when Options::idle_baseline
  Summary idle;                // its summary (ips 0); config.name "idle (no solve)"
  // NaN when the configurations are not part of the run.
  double default_vs_max = 0, qos_cost = 0, thread_cost = 0;
  std::string to_text() const;
};

// Throws std::runtime_error when the build fails.
Report run(const Options& opts);

}  // namespace gs::gqos
