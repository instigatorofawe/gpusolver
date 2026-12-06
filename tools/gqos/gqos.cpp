#include "gqos.hpp"

#include <pthread.h>
#include <sys/qos.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>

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

// Simulated UI thread: user-interactive, a frame every 16.67 ms with `work_ms` of busy work.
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
  }
  std::vector<double> intervals() {
    std::lock_guard lk(mu_);
    return iv_;
  }

 private:
  void loop() {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    const auto frame = std::chrono::microseconds(16667);
    auto next = Clock::now() + frame;
    auto last = Clock::now();
    volatile double sink = 0;
    while (!stop_) {
      std::this_thread::sleep_until(next);
      const auto now = Clock::now();
      {
        std::lock_guard lk(mu_);
        iv_.push_back(std::chrono::duration<double, std::milli>(now - last).count());
      }
      last = now;
      const auto w0 = Clock::now();
      while (std::chrono::duration<double, std::milli>(Clock::now() - w0).count() < work_ms_) sink = sink + 1.0;
      next += frame;
      if (next < Clock::now()) next = Clock::now() + frame;  // missed frames: like a display link, skip
    }
  }
  const double work_ms_;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  std::vector<double> iv_;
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
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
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

// Iterations / s between the first and the last batch boundary in [now, now + window).
std::pair<double, uint32_t> throughput(const std::shared_ptr<session::JobCore>& job, double window_s) {
  const auto t0 = Clock::now();
  uint32_t last = job->progress(UINT64_MAX).iteration;
  bool have_a = false;
  Clock::time_point ta, tb;
  uint32_t ia = 0, ib = 0;
  while (seconds_since(t0) < window_s) {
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
  job->go(t);
  std::unique_ptr<UiProbe> ui;
  std::unique_ptr<QueryLoad> ql;
  if (o.ui_probe) ui = std::make_unique<UiProbe>(o.ui_work_ms);
  if (o.queries) ql = std::make_unique<QueryLoad>(job, o.query_period_s, paths);

  for (int r = 0; r < o.rounds; ++r)
    for (size_t c = 0; c < o.configs.size(); ++c) {
      const Config& cf = o.configs[c];
      job->set_performance(cf.perf, cf.threads);
      std::this_thread::sleep_for(std::chrono::duration<double>(o.warmup_s));
      if (ui) ui->reset();
      if (ql) ql->reset();
      Run run;
      run.config = int(c);
      run.round = r;
      std::tie(run.it_per_s, run.iterations) = throughput(job, o.window_s);
      if (ui) {
        const auto iv = ui->intervals();
        run.frame_p95_ms = percentile(iv, 0.95);
        run.frame_max_ms = iv.empty() ? 0 : *std::max_element(iv.begin(), iv.end());
      }
      if (ql) {
        const auto lat = ql->latencies();
        run.queries = int(lat.size());
        run.query_p95_ms = percentile(lat, 0.95);
        run.query_max_ms = lat.empty() ? 0 : *std::max_element(lat.begin(), lat.end());
      }
      char buf[256];
      std::snprintf(buf, sizeof buf, "round %d  %-22s %8.3f it/s  frame p95 %6.2f ms  query p95 %7.1f ms (%d)", r,
                    cf.name.c_str(), run.it_per_s, run.frame_p95_ms, run.query_p95_ms, run.queries);
      say(buf);
      rep.runs.push_back(run);
    }
  ql.reset();
  ui.reset();
  job->stop();
  wait_state(job, api::JobState::kStopped, 600);
  job->close();

  for (size_t c = 0; c < o.configs.size(); ++c) {
    Summary s;
    s.config = o.configs[c];
    std::vector<double> ips, fp, qp;
    for (const Run& r : rep.runs)
      if (r.config == int(c)) {
        ips.push_back(r.it_per_s);
        fp.push_back(r.frame_p95_ms);
        qp.push_back(r.query_p95_ms);
        s.frame_max_ms = std::max(s.frame_max_ms, r.frame_max_ms);
        s.query_max_ms = std::max(s.query_max_ms, r.query_max_ms);
      }
    s.ips_median = median(ips);
    s.ips_min = *std::min_element(ips.begin(), ips.end());
    s.ips_max = *std::max_element(ips.begin(), ips.end());
    s.frame_p95_median_ms = median(fp);
    s.query_p95_median_ms = median(qp);
    rep.summary.push_back(s);
  }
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
  char buf[320];
  std::snprintf(buf, sizeof buf, "%-22s %8s %24s %16s %12s %16s %12s\n", "config", "threads", "it/s median [min, max]",
                "frame p95 (med)", "frame max", "query p95 (med)", "query max");
  s += buf;
  for (const Summary& m : summary) {
    std::snprintf(buf, sizeof buf, "%-22s %8s %8.3f [%6.3f, %6.3f] %13.2f ms %9.2f ms %13.1f ms %9.1f ms\n",
                  m.config.name.c_str(), m.config.threads ? std::to_string(m.config.threads).c_str() : "all",
                  m.ips_median, m.ips_min, m.ips_max, m.frame_p95_median_ms, m.frame_max_ms, m.query_p95_median_ms,
                  m.query_max_ms);
    s += buf;
  }
  std::snprintf(buf, sizeof buf,
                "default / max (all cores)                 %.3f   (gate: >= 0.97, frame p95 <= 20 ms)\n"
                "QoS cost (n-1 user-initiated / interactive) %.3f\n"
                "thread cost (n-1 / all, user-interactive)   %.3f   (information)\n",
                default_vs_max, qos_cost, thread_cost);
  s += buf;
  return s;
}

}  // namespace gs::gqos
