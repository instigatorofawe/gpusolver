#include "gqos.hpp"

#if defined(__APPLE__)
#include <mach/mach_time.h>
#else
#include <cerrno>
#include <ctime>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "gpusolver/thread_pool.hpp"
#include "session/hu_backend.hpp"
#include "session/job_core.hpp"

namespace gs::gqos {

namespace {

using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

double percentile(std::vector<double> v, double q) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  const size_t i = std::min(v.size() - 1, size_t(std::ceil(q * double(v.size()))) - (q > 0 ? 1 : 0));
  return v[i];
}
double median(std::vector<double> v) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  const size_t n = v.size();
  return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// The tightest user-space timer: an absolute monotonic deadline in nanoseconds. macOS: mach_wait_until on
// mach_absolute_time. Linux: clock_nanosleep(TIMER_ABSTIME) on CLOCK_MONOTONIC.
#if defined(__APPLE__)
struct DeadlineTimer {
  mach_timebase_info_data_t tb{};
  DeadlineTimer() { mach_timebase_info(&tb); }
  uint64_t now_ns() const { return mach_absolute_time() * tb.numer / tb.denom; }
  void sleep_until_ns(uint64_t t) const { mach_wait_until(t * tb.denom / tb.numer); }
};
#else
struct DeadlineTimer {
  uint64_t now_ns() const {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000u + uint64_t(ts.tv_nsec);
  }
  void sleep_until_ns(uint64_t t) const {
    timespec ts;
    ts.tv_sec = time_t(t / 1000000000u);
    ts.tv_nsec = long(t % 1000000000u);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
  }
};
#endif

// Simulated UI thread: user-interactive (Linux: the base nice value), a frame deadline every 16.67 ms
// (DeadlineTimer) with `work_ms` of busy work per frame. Records, per frame, the wake-to-wake interval and
// the lateness of the wake-up against its deadline.
class UiProbe {
 public:
  UiProbe(double work_ms) : work_ms_(work_ms), t_([this] { loop(); }) {}
  ~UiProbe() {
    stop_ = true;
    t_.join();
  }
  void reset() {
    std::lock_guard lk(mu_);
    iv_.clear();
    late_.clear();
  }
  std::vector<double> intervals() {
    std::lock_guard lk(mu_);
    return iv_;
  }
  std::vector<double> lateness() {
    std::lock_guard lk(mu_);
    return late_;
  }

 private:
  void loop() {
    set_current_thread_qos(ThreadQos::kUserInteractive);
    const DeadlineTimer timer;
    const auto to_ms = [](uint64_t ns) { return double(ns) / 1e6; };
    const uint64_t frame = 16667000;
    uint64_t next = timer.now_ns() + frame;
    uint64_t last = timer.now_ns();
    volatile double sink = 0;
    while (!stop_) {
      timer.sleep_until_ns(next);
      const uint64_t now = timer.now_ns();
      {
        std::lock_guard lk(mu_);
        iv_.push_back(to_ms(now - last));
        late_.push_back(now > next ? to_ms(now - next) : 0.0);
      }
      last = now;
      const auto w0 = Clock::now();
      while (std::chrono::duration<double, std::milli>(Clock::now() - w0).count() < work_ms_) sink = sink + 1.0;
      next += frame;
      const uint64_t t = timer.now_ns();
      if (next < t) next = t + frame;  // missed frames: like a display link, skip
    }
  }
  const double work_ms_;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  std::vector<double> iv_, late_;
  std::thread t_;
};

// Navigation load: one NodeView query per period from a user-initiated thread.
class QueryLoad {
 public:
  QueryLoad(std::shared_ptr<session::JobCore> job, double period_s, std::vector<std::string> paths)
      : job_(std::move(job)), period_(period_s), paths_(std::move(paths)), t_([this] { loop(); }) {}
  ~QueryLoad() {
    stop_ = true;
    t_.join();
  }
  void reset() {
    std::lock_guard lk(mu_);
    lat_.clear();
  }
  std::vector<double> latencies() {
    std::lock_guard lk(mu_);
    return lat_;
  }

 private:
  void loop() {
    set_current_thread_qos(ThreadQos::kUserInitiated);
    uint64_t epoch = 0;
    size_t k = 0;
    while (!stop_) {
      const auto t0 = Clock::now();
      api::NodeQuery q;
      q.path = paths_[k++ % paths_.size()];
      q.fields = api::kStrategy | api::kReach;
      q.allow_stale_values = true;
      api::NodeView v;
      const api::Code c =
          job_->query(job_->generation(), ++epoch, [&](session::SolveBackend& b) { v = b.node(q); });
      const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
      if (c == api::Code::kOk && v.status.ok()) {
        std::lock_guard lk(mu_);
        lat_.push_back(ms);
      }
      const auto until = t0 + std::chrono::duration<double>(period_);
      while (!stop_ && Clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  std::shared_ptr<session::JobCore> job_;
  const double period_;
  const std::vector<std::string> paths_;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  std::vector<double> lat_;
  std::thread t_;
};

bool wait_state(const std::shared_ptr<session::JobCore>& job, api::JobState s, double timeout_s) {
  const auto t0 = Clock::now();
  while (seconds_since(t0) < timeout_s) {
    const api::Progress p = job->progress(UINT64_MAX);
    if (p.state == s) return true;
    if (p.state == api::JobState::kFailed) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

// Iterations / s between the first and the last batch boundary in [now, now + window). The rate needs two
// boundaries (the iteration count only moves at one): when the window saw fewer, or `enough` (the query load
// recorded a query; queries also run at boundaries) is still false, it is extended until they happen, up to
// kMaxWindowExtension x window. A loaded machine (parallel ctest, a shared CI VM) can stretch a batch past a
// short window; the rate over the longer window is still the rate.
constexpr double kMaxWindowExtension = 25;
std::pair<double, uint32_t> throughput(const std::shared_ptr<session::JobCore>& job, double window_s,
                                       const std::function<bool()>& enough) {
  const auto t0 = Clock::now();
  uint32_t last = job->progress(UINT64_MAX).iteration;
  bool have_a = false;
  Clock::time_point ta, tb;
  uint32_t ia = 0, ib = 0;
  for (;;) {
    const double el = seconds_since(t0);
    if (el >= window_s && ((have_a && ib != ia && enough()) || el >= kMaxWindowExtension * window_s)) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const uint32_t it = job->progress(UINT64_MAX).iteration;
    if (it == last) continue;
    last = it;
    if (!have_a) {
      have_a = true;
      ta = Clock::now();
      ia = it;
    }
    tb = Clock::now();
    ib = it;
  }
  if (!have_a || ib == ia) return {0.0, 0};
  return {double(ib - ia) / std::chrono::duration<double>(tb - ta).count(), ib - ia};
}

}  // namespace

std::vector<Config> default_configs(bool with_background) {
  const int n = int(std::max(1u, std::thread::hardware_concurrency()));
  std::vector<Config> c = {{"default", api::Performance::kBalanced, 0},
                           {"max", api::Performance::kMax, 0},
                           {"n-1 user-initiated", api::Performance::kBalanced, std::max(1, n - 1)},
                           {"n-1 user-interactive", api::Performance::kMax, std::max(1, n - 1)}};
  if (with_background) c.push_back({"background", api::Performance::kBackground, 0});
  return c;
}

Report run(const Options& o) {
  if (o.configs.empty() || o.rounds < 1) throw std::invalid_argument("gqos: no configurations");
  auto say = [&](const std::string& s) {
    if (o.log) o.log(s);
  };
  session::JobCoreOptions jo;
  if (!o.measure_exploitability) jo.check_every = UINT32_MAX;
  api::Status st;
  auto job = session::JobCore::create(
      "hu_postflop",
      [](const std::string&, api::Status&) -> std::unique_ptr<session::SolveBackend> {
        return std::make_unique<session::HuBackend>();
      },
      st, jo);
  if (!job) throw std::runtime_error("gqos: " + st.message);
  api::EngineOptions eo;
  eo.engine_json = o.engine_json;
  eo.perf = o.configs[0].perf;
  eo.threads = o.configs[0].threads;
  job->build(o.spot_json, eo);
  if (!wait_state(job, api::JobState::kReady, 600)) {
    const api::Progress p = job->progress(0);
    job->close();
    throw std::runtime_error("gqos: build failed: " + p.error.message);
  }
  Report rep;
  rep.backend = job->progress(UINT64_MAX).backend;
  rep.hardware_threads = int(std::thread::hardware_concurrency());
  say("built: backend " + rep.backend);

  // Query paths: the root and its children.
  std::vector<std::string> paths = {"-"};
  {
    api::NodeView root;
    api::NodeQuery q;
    q.path = "-";
    job->query(job->generation(), 0, [&](session::SolveBackend& b) { root = b.node(q); });
    for (const auto& a : root.header.actions) paths.push_back(a.token);
  }

  api::Targets t;
  t.target_metric = 1e-12;
  t.max_iterations = 1000000000u;
  std::unique_ptr<UiProbe> ui;
  std::unique_ptr<QueryLoad> ql;
  if (o.ui_probe) ui = std::make_unique<UiProbe>(o.ui_work_ms);
  if (o.queries) ql = std::make_unique<QueryLoad>(job, o.query_period_s, paths);

  // One measurement window: throughput (when solving), UI frames and query latencies.
  auto measure = [&](int config, int round, bool solving, const std::string& name) {
    std::this_thread::sleep_for(std::chrono::duration<double>(o.warmup_s));
    if (ui) ui->reset();
    if (ql) ql->reset();
    Run run;
    run.config = config;
    run.round = round;
    if (solving)
      std::tie(run.it_per_s, run.iterations) =
          throughput(job, o.window_s, [&] { return !ql || !ql->latencies().empty(); });
    else
      std::this_thread::sleep_for(std::chrono::duration<double>(o.window_s));
    if (ui) {
      const auto iv = ui->intervals(), late = ui->lateness();
      run.frame_p95_ms = percentile(iv, 0.95);
      run.frame_max_ms = iv.empty() ? 0 : *std::max_element(iv.begin(), iv.end());
      run.frame_late_p95_ms = percentile(late, 0.95);
      run.frame_late_max_ms = late.empty() ? 0 : *std::max_element(late.begin(), late.end());
    }
    if (ql) {
      const auto lat = ql->latencies();
      run.queries = int(lat.size());
      run.query_p95_ms = percentile(lat, 0.95);
      run.query_max_ms = lat.empty() ? 0 : *std::max_element(lat.begin(), lat.end());
    }
    char buf[256];
    std::snprintf(buf, sizeof buf,
                  "round %d  %-22s %8.3f it/s  frame late p95 %6.2f ms  interval p95 %6.2f ms  query p95 %7.1f ms (%d)",
                  round, name.c_str(), run.it_per_s, run.frame_late_p95_ms, run.frame_p95_ms, run.query_p95_ms,
                  run.queries);
    say(buf);
    return run;
  };

  for (int r = 0; r < o.rounds; ++r) {
    if (o.idle_baseline) {
      // Baseline: the solver idle (Ready before the first Go, Stopped afterwards), same probe and queries.
      if (r > 0) {
        job->stop();
        wait_state(job, api::JobState::kStopped, 600);
      }
      rep.idle_runs.push_back(measure(-1, r, false, "idle (no solve)"));
    }
    if (r == 0 || o.idle_baseline) job->go(t);
    for (size_t c = 0; c < o.configs.size(); ++c) {
      const Config& cf = o.configs[c];
      job->set_performance(cf.perf, cf.threads);
      rep.runs.push_back(measure(int(c), r, true, cf.name));
    }
  }
  ql.reset();
  ui.reset();
  job->stop();
  wait_state(job, api::JobState::kStopped, 600);
  job->close();

  auto summarize = [&](const Config& cfg, const std::vector<Run>& runs, int c) {
    Summary s;
    s.config = cfg;
    std::vector<double> ips, fp, lp, qp;
    for (const Run& r : runs)
      if (r.config == c) {
        ips.push_back(r.it_per_s);
        fp.push_back(r.frame_p95_ms);
        lp.push_back(r.frame_late_p95_ms);
        qp.push_back(r.query_p95_ms);
        s.frame_max_ms = std::max(s.frame_max_ms, r.frame_max_ms);
        s.frame_late_max_ms = std::max(s.frame_late_max_ms, r.frame_late_max_ms);
        s.query_max_ms = std::max(s.query_max_ms, r.query_max_ms);
      }
    if (ips.empty()) return s;
    s.ips_median = median(ips);
    s.ips_min = *std::min_element(ips.begin(), ips.end());
    s.ips_max = *std::max_element(ips.begin(), ips.end());
    s.frame_p95_median_ms = median(fp);
    s.frame_late_p95_median_ms = median(lp);
    s.query_p95_median_ms = median(qp);
    return s;
  };
  for (size_t c = 0; c < o.configs.size(); ++c) rep.summary.push_back(summarize(o.configs[c], rep.runs, int(c)));
  rep.idle = summarize({"idle (no solve)", api::Performance::kBalanced, 0}, rep.idle_runs, -1);
  auto find = [&](api::Performance perf, int threads) -> const Summary* {
    for (const Summary& s : rep.summary)
      if (s.config.perf == perf && s.config.threads == threads) return &s;
    return nullptr;
  };
  auto ratio = [](const Summary* a, const Summary* b) {
    return a && b && b->ips_median > 0 ? a->ips_median / b->ips_median : std::nan("");
  };
  const int n1 = std::max(1, rep.hardware_threads - 1);
  rep.default_vs_max = ratio(find(api::Performance::kBalanced, 0), find(api::Performance::kMax, 0));
  rep.qos_cost = ratio(find(api::Performance::kBalanced, n1), find(api::Performance::kMax, n1));
  rep.thread_cost = ratio(find(api::Performance::kMax, n1), find(api::Performance::kMax, 0));
  return rep;
}

std::string Report::to_text() const {
  std::string s = "G-QoS harness: backend " + backend + ", " + std::to_string(hardware_threads) + " hardware threads, " +
                  std::to_string(runs.empty() ? 0 : runs.back().round + 1) + " interleaved rounds\n";
  char buf[400];
  std::snprintf(buf, sizeof buf, "%-22s %8s %24s %15s %12s %15s %15s %12s\n", "config", "threads",
                "it/s median [min, max]", "late p95 (med)", "late max", "interval p95", "query p95 (med)",
                "query max");
  s += buf;
  auto row = [&](const Summary& m, bool idle_row) {
    char ips[64];
    if (idle_row)
      std::snprintf(ips, sizeof ips, "%24s", "-");
    else
      std::snprintf(ips, sizeof ips, "%8.3f [%6.3f, %6.3f]", m.ips_median, m.ips_min, m.ips_max);
    std::snprintf(buf, sizeof buf, "%-22s %8s %s %12.2f ms %9.2f ms %12.2f ms %12.1f ms %9.1f ms\n",
                  m.config.name.c_str(), idle_row ? "-" : m.config.threads ? std::to_string(m.config.threads).c_str() : "all",
                  ips, m.frame_late_p95_median_ms, m.frame_late_max_ms, m.frame_p95_median_ms, m.query_p95_median_ms,
                  m.query_max_ms);
    s += buf;
  };
  if (!idle_runs.empty()) row(idle, true);
  for (const Summary& m : summary) row(m, false);
  std::snprintf(buf, sizeof buf,
                "default / max (all cores)                 %.3f   (gate: >= 0.97)\n"
                "QoS cost (n-1 user-initiated / interactive) %.3f\n"
                "thread cost (n-1 / all, user-interactive)   %.3f   (information)\n",
                default_vs_max, qos_cost, thread_cost);
  s += buf;
  s += "UI frames: simulated 60 Hz user-interactive probe (an absolute-deadline timer); compare each\n"
       "configuration's lateness with the idle row (timer jitter on a shared machine is a few ms). It only\n"
       "ranks configurations: the G-QoS frame gate (p95 <= 20 ms) is the app's frame probe (iSolver --perf).\n";
  return s;
}

}  // namespace gs::gqos
