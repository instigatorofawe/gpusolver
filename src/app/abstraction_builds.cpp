#include "app/abstraction_builds.hpp"

#include <algorithm>

#include "gpusolver/api/engine.hpp"

namespace gs::app {

using Clock = std::chrono::steady_clock;

BuildProgress build_progress(const std::vector<double>& phase_seconds, int32_t phase, double phase_fraction,
                             double elapsed_s) {
  BuildProgress p;
  double total = 0, done = 0;
  for (double s : phase_seconds) total += std::max(0.0, s);
  if (total <= 0) return p;
  for (int32_t i = 0; i < int32_t(phase_seconds.size()); ++i) {
    const double s = std::max(0.0, phase_seconds[size_t(i)]);
    if (i < phase)
      done += s;
    else if (i == phase)
      done += s * std::clamp(phase_fraction, 0.0, 1.0);
  }
  p.fraction = std::clamp(done / total, 0.0, 1.0);
  const double remaining_model = total - done;
  // The model's remaining time, corrected by the measured pace once there is enough of it (ua7.md §3.2).
  if (phase < 0)
    p.eta_s = total;
  else if (p.fraction >= 0.02 && elapsed_s >= 10 && done > 0)
    p.eta_s = remaining_model * (elapsed_s / done);
  else
    p.eta_s = remaining_model;
  return p;
}

struct AbstractionBuilds::Task {
  AbstractionTaskSnapshot snap;  // guarded by AbstractionBuilds::mu_ (the worker writes under it)
  gs::api::AbstractionBuildControl control;
  std::vector<double> phase_seconds;
  Clock::time_point started;
  double max_fraction = 0;
};

AbstractionBuilds::AbstractionBuilds()
    : runner_([](const gs::api::AbstractionBuildSpec& s, gs::api::AbstractionBuildControl& c,
                 gs::api::AbstractionFileInfo& o) { return gs::api::build_abstraction(s, c, o); }),
      importer_([](const std::string& p, const std::string& d, gs::api::AbstractionFileInfo& o) {
        return gs::api::import_abstraction_file(p, d, o);
      }) {}

AbstractionBuilds::~AbstractionBuilds() {
  cancel();
  if (worker_.joinable()) worker_.join();
}

void AbstractionBuilds::set_runner(Runner r) { runner_ = std::move(r); }
void AbstractionBuilds::set_importer(Importer i) { importer_ = std::move(i); }

bool AbstractionBuilds::busy() const {
  std::lock_guard<std::mutex> lock(mu_);
  return task_ && task_->snap.running();
}

void AbstractionBuilds::finish_worker() {
  // The previous worker has ended (its task is not running): join it before reusing the thread object.
  if (worker_.joinable()) worker_.join();
}

uint64_t AbstractionBuilds::start(const gs::api::AbstractionBuildSpec& spec_in, const std::string& name,
                                  std::string* error) {
  gs::api::AbstractionBuildSpec spec = spec_in;
  if (test_tables_) spec.test_tables = true;
  if (const gs::api::Status st = gs::api::check_abstraction_spec(spec); !st.ok()) {
    if (error) *error = st.message;
    return 0;
  }
  if (busy()) {
    if (error) *error = "A card abstraction build is running: one at a time.";
    return 0;
  }
  finish_worker();
  auto t = std::make_shared<Task>();
  t->snap.kind = AbstractionTaskKind::kBuild;
  t->snap.state = AbstractionTaskState::kRunning;
  t->snap.name = name;
  t->snap.spec = spec;
  t->snap.preset = gs::api::abstraction_spec_preset(spec);
  for (const auto& p : gs::api::abstraction_presets())
    if (p.id == t->snap.preset && !spec.test_tables) t->snap.expected_fingerprint = p.fingerprint;
  const gs::api::AbstractionBuildEstimate est = gs::api::estimate_abstraction_build(spec);
  // Test tables walk every phase alike.
  const size_t nph = gs::api::abstraction_build_phases().size();
  t->phase_seconds = spec.test_tables ? std::vector<double>(nph, 2.0 / double(nph)) : est.phase_seconds;
  t->snap.estimate_s = spec.test_tables ? 2.0 : est.seconds;
  t->snap.eta_s = t->snap.estimate_s;
  t->started = Clock::now();
  {
    std::lock_guard<std::mutex> lock(mu_);
    t->snap.id = next_id_++;
    task_ = t;
  }
  ++revision_;
  Runner run = runner_;
  worker_ = std::thread([this, t, run] {
    gs::api::AbstractionFileInfo info;
    const gs::api::Status st = run(t->snap.spec, t->control, info);
    {
      std::lock_guard<std::mutex> lock(mu_);
      t->snap.status = st;
      t->snap.result = info;
      t->snap.elapsed_s = std::chrono::duration<double>(Clock::now() - t->started).count();
      t->snap.state = st.ok() ? AbstractionTaskState::kDone
                              : st.code == gs::api::Code::kCancelled ? AbstractionTaskState::kCancelled
                                                                     : AbstractionTaskState::kFailed;
      if (st.ok()) {
        t->snap.fraction = 1.0;
        t->snap.phase_fraction = 1.0;
      }
      t->snap.eta_s = 0;
      ended_.push_back(t->snap);
      while (ended_.size() > 32) ended_.pop_front();
    }
    ++revision_;
  });
  return t->snap.id;
}

uint64_t AbstractionBuilds::import_file(const std::string& path, const std::string& dir, std::string* error) {
  if (busy()) {
    if (error) *error = "A card abstraction task is running: one at a time.";
    return 0;
  }
  finish_worker();
  auto t = std::make_shared<Task>();
  t->snap.kind = AbstractionTaskKind::kImport;
  t->snap.state = AbstractionTaskState::kRunning;
  t->snap.import_path = path;
  t->snap.name = path;
  t->started = Clock::now();
  {
    std::lock_guard<std::mutex> lock(mu_);
    t->snap.id = next_id_++;
    task_ = t;
  }
  ++revision_;
  Importer imp = importer_;
  worker_ = std::thread([this, t, imp, path, dir] {
    gs::api::AbstractionFileInfo info;
    const gs::api::Status st = imp(path, dir, info);
    {
      std::lock_guard<std::mutex> lock(mu_);
      t->snap.status = st;
      t->snap.result = info;
      t->snap.elapsed_s = std::chrono::duration<double>(Clock::now() - t->started).count();
      t->snap.state = st.ok() ? AbstractionTaskState::kDone : AbstractionTaskState::kFailed;
      t->snap.fraction = st.ok() ? 1.0 : 0.0;
      ended_.push_back(t->snap);
      while (ended_.size() > 32) ended_.pop_front();
    }
    ++revision_;
  });
  return t->snap.id;
}

bool AbstractionBuilds::cancel() {
  std::lock_guard<std::mutex> lock(mu_);
  if (!task_ || !task_->snap.running() || task_->snap.kind != AbstractionTaskKind::kBuild) return false;
  task_->control.cancel = true;
  task_->snap.state = AbstractionTaskState::kCancelling;
  return true;
}

AbstractionTaskSnapshot AbstractionBuilds::snapshot() const {
  std::lock_guard<std::mutex> lock(mu_);
  if (!task_) return {};
  Task& t = *task_;
  if (t.snap.running()) {
    const auto phases = gs::api::abstraction_build_phases();
    t.snap.elapsed_s = std::chrono::duration<double>(Clock::now() - t.started).count();
    if (t.snap.kind == AbstractionTaskKind::kBuild) {
      t.snap.phase = t.control.phase.load(std::memory_order_relaxed);
      t.snap.phase_fraction = t.control.fraction.load(std::memory_order_relaxed);
      t.snap.phase_name = t.snap.phase >= 0 && size_t(t.snap.phase) < phases.size() ? phases[size_t(t.snap.phase)] : "";
      const BuildProgress p = build_progress(t.phase_seconds, t.snap.phase, t.snap.phase_fraction, t.snap.elapsed_s);
      t.max_fraction = std::max(t.max_fraction, p.fraction);
      t.snap.fraction = t.max_fraction;
      t.snap.eta_s = p.eta_s;
    }
  }
  return t.snap;
}

std::optional<AbstractionTaskSnapshot> AbstractionBuilds::finished(uint64_t id) const {
  std::lock_guard<std::mutex> lock(mu_);
  for (const AbstractionTaskSnapshot& s : ended_)
    if (s.id == id) return s;
  return std::nullopt;
}

std::vector<AbstractionTaskSnapshot> AbstractionBuilds::finished_since(uint64_t after_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<AbstractionTaskSnapshot> v;
  for (const AbstractionTaskSnapshot& s : ended_)
    if (s.id > after_id) v.push_back(s);
  return v;
}

void AbstractionBuilds::wait() {
  while (busy()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  if (worker_.joinable()) worker_.join();
}

}  // namespace gs::app
