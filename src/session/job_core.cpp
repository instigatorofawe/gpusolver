#include "session/job_core.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <thread>
#include <utility>

#include "gpusolver/thread_pool.hpp"
#include "session/check_schedule.hpp"
#include "session/uuid.hpp"

namespace gs::session {

namespace {
using Clock = std::chrono::steady_clock;

std::string fmt_bytes(uint64_t b) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.2f GB", double(b) / 1e9);
  return buf;
}
const api::Metric* find_metric(const api::MetricVec& v, const std::string& id) {
  for (const auto& m : v)
    if (m.id == id) return &m;
  return nullptr;
}
// The metric checked against Targets::target_metric: seat N's best-response gain ("gain_pct_seat<N>") when
// target_seat is a seat (>= 0; 0 / 1 heads-up, up to n_seats - 1 for an N-seat engine, MC18) and the backend
// reports it, otherwise the primary metric.
const api::Metric* stop_metric(const api::MetricVec& v, const std::string& primary, int32_t target_seat) {
  if (target_seat >= 0)
    if (const api::Metric* m = find_metric(v, "gain_pct_seat" + std::to_string(target_seat))) return m;
  return find_metric(v, primary);
}
// The measurement as a log line: Pio's wording when the engine reports exploitability in chips and % pot
// (HU), the primary metric otherwise.
std::string metric_line(double elapsed, uint32_t it, const api::MetricVec& m, const std::string& primary,
                        double value) {
  char buf[256];
  const api::Metric* chips = find_metric(m, "exploitability_chips");
  const api::Metric* pct = find_metric(m, "exploitability_pct");
  if (chips && pct) {
    int n = std::snprintf(buf, sizeof buf, "t=%6.1f s  it %5u   exploitable for %.3f chips (%.2f%% pot)", elapsed, it,
                          chips->value, pct->value);
    const api::Metric* e0 = find_metric(m, "ev_seat0");
    const api::Metric* e1 = find_metric(m, "ev_seat1");
    if (e0 && e1 && n > 0 && size_t(n) < sizeof buf)
      std::snprintf(buf + n, sizeof buf - size_t(n), "   EV %.2f / %.2f @ it %u", e0->value, e1->value,
                    e0->at_iteration);
  } else {
    std::snprintf(buf, sizeof buf, "t=%6.1f s  it %5u   %s %.4g", elapsed, it, primary.c_str(), value);
  }
  return buf;
}
std::string results_line(double elapsed, const api::MetricVec& m) {
  const api::Metric* e0 = find_metric(m, "ev_seat0");
  const api::Metric* e1 = find_metric(m, "ev_seat1");
  const api::Metric* m0 = find_metric(m, "mes_seat0");
  const api::Metric* m1 = find_metric(m, "mes_seat1");
  const api::Metric* chips = find_metric(m, "exploitability_chips");
  const api::Metric* pct = find_metric(m, "exploitability_pct");
  if (!e0 || !e1 || !m0 || !m1 || !chips || !pct) return {};
  char buf[256];
  std::snprintf(buf, sizeof buf,
                "Results: %.1f s | EV seat0 %.2f | EV seat1 %.2f | MES seat0 %.2f | MES seat1 %.2f | exploitable for "
                "%.3f chips (%.2f%% pot)",
                elapsed, e0->value, e1->value, m0->value, m1->value, chips->value, pct->value);
  return buf;
}
}  // namespace

std::string_view code_name(api::Code c) {
  switch (c) {
    case api::Code::kOk: return "ok";
    case api::Code::kInvalidArgument: return "invalid_argument";
    case api::Code::kParseError: return "parse_error";
    case api::Code::kOutOfMemory: return "out_of_memory";
    case api::Code::kMetalUnavailable: return "metal_unavailable";
    case api::Code::kNotFound: return "not_found";
    case api::Code::kBusy: return "busy";
    case api::Code::kStale: return "stale";
    case api::Code::kCancelled: return "cancelled";
    case api::Code::kUnsupported: return "unsupported";
    case api::Code::kIo: return "io";
    case api::Code::kFormat: return "format";
    case api::Code::kInternal: return "internal";
  }
  return "internal";
}

std::shared_ptr<JobCore> JobCore::create(const std::string& engine_id, BackendFactory factory, api::Status& out,
                                         JobCoreOptions opts) {
  out = {};
  try {
    // Probe the factory once so an unknown engine id fails at creation, not at the first build.
    if (!factory) {
      out = {api::Code::kInvalidArgument, "no backend factory", ""};
      return nullptr;
    }
    api::Status probe;
    if (!factory(engine_id, probe)) {
      out = probe.ok() ? api::Status{api::Code::kNotFound, "unknown engine id: " + engine_id, ""} : probe;
      return nullptr;
    }
    std::shared_ptr<JobCore> core(new JobCore(std::move(factory), engine_id, opts));
    core->queries_.set_notify([raw = core.get()] { raw->wake(); });
    start_thread_at_base_priority([raw = core.get(), core] { raw->worker_main(core); }).detach();
    return core;
  } catch (const std::bad_alloc&) {
    out = {api::Code::kOutOfMemory, "out of memory creating the job", ""};
  } catch (const std::exception& e) {
    out = {api::Code::kInternal, e.what(), ""};
  } catch (...) {
    out = {api::Code::kInternal, "unknown error creating the job", ""};
  }
  return nullptr;
}

JobCore::JobCore(BackendFactory factory, std::string engine_id, JobCoreOptions opts)
    : factory_(std::move(factory)), engine_id_(std::move(engine_id)), opts_(opts) {}

JobCore::~JobCore() { queries_.close(api::Code::kStale); }

void JobCore::wake() noexcept {
  { std::lock_guard lk(mu_); }
  cv_.notify_all();
}

void JobCore::publish_state() noexcept {
  // The board takes the state under mu_, so it sees the transitions in the order they happened. Reading
  // state_ under mu_ and updating the board after unlocking let a publisher preempted in between overwrite a
  // later state with its stale one: a Build's command thread published kBuilding after the worker had
  // already failed the build and published kFailed, and Progress showed kBuilding for good (jobcore.md §6).
  // Lock order: mu_, then the board's lock (the board never calls back into JobCore).
  std::lock_guard lk(mu_);
  const JobState s = state_;
  if (opts_.on_publish_state) {
    try {
      opts_.on_publish_state(s);
    } catch (...) {
    }
  }
  board_.update([&](api::Progress& p) {
    p.state = s;
    if (s == JobState::kStopped || s == JobState::kFinished) p.stop_reason = stop_reason_;
    if (s != JobState::kBuilding && s != JobState::kRunning) p.phase.clear();
  });
}

api::Status JobCore::command(JobEvent e, const std::function<void()>& on_accept) noexcept {
  try {
    {
      std::lock_guard lk(mu_);
      if (shutdown_) return {api::Code::kStale, "job released", ""};
      const Transition t = transition(state_, e);
      if (!t.accepted()) {
        return {t.code,
                std::string(name(e)) + " is not possible while " + std::string(name(state_)), ""};
      }
      state_ = t.next;
      if (on_accept) on_accept();
    }
    cv_.notify_all();
    publish_state();
    return {};
  } catch (const std::exception& ex) {
    return {api::Code::kInternal, ex.what(), ""};
  } catch (...) {
    return {api::Code::kInternal, "unknown error", ""};
  }
}

bool JobCore::worker_event(JobEvent e) noexcept {
  bool ok;
  {
    std::lock_guard lk(mu_);
    const Transition t = transition(state_, e);
    ok = t.accepted();
    if (ok) state_ = t.next;
  }
  if (ok) publish_state();
  return ok;
}

api::Status JobCore::build(std::string spot_json, api::EngineOptions options, PrepareFn prepare) noexcept {
  return command(JobEvent::kBuild, [&] {
    perf_ = options.perf;  // the build's options are the latest performance intent
    threads_ = options.threads;
    build_req_ = BuildRequest{std::move(spot_json), std::move(options), std::move(prepare)};
    build_pending_ = true;
    ++generation_;  // every Solution of the previous build is stale from now on
  });
}

api::Status JobCore::go(api::Targets targets) noexcept {
  return command(JobEvent::kGo, [&] {
    targets_ = targets;
    stop_reason_.clear();
    char buf[160];
    int n = std::snprintf(buf, sizeof buf, "Go: target %.4g", targets.target_metric);
    if (targets.max_iterations > 0 && n > 0)
      n += std::snprintf(buf + n, sizeof buf - size_t(n), ", max %u iterations", targets.max_iterations);
    if (targets.max_seconds > 0 && n > 0)
      n += std::snprintf(buf + n, sizeof buf - size_t(n), ", max %g s", targets.max_seconds);
    if (targets.target_seat >= 0 && n > 0 && n < int(sizeof buf))
      std::snprintf(buf + n, sizeof buf - size_t(n), ", seat %d's gain", int(targets.target_seat));
    go_log_ = buf;
  });
}

api::Status JobCore::stop() noexcept {
  return command(JobEvent::kStop, [&] {
    if (state_ == JobState::kStopping && stop_reason_.empty()) {
      stop_finished_ = false;
      stop_reason_ = "user";
    }
  });
}

api::Status JobCore::set_performance(api::Performance perf, int32_t threads) noexcept {
  return command(JobEvent::kSetPerformance, [&] {
    perf_ = perf;
    threads_ = threads;
    perf_pending_ = true;
  });
}

api::Status JobCore::close() noexcept {
  api::Status st = command(JobEvent::kClose, nullptr);
  if (st.ok()) queries_.close(api::Code::kStale);  // answer waiting queries now; the worker frees the arena
  return st;
}

api::Status JobCore::request_value_pass() noexcept {
  {
    std::lock_guard lk(mu_);
    if (state_ == JobState::kClosed || shutdown_) return {api::Code::kStale, "job closed", ""};
    if (!solution_available(state_)) return {api::Code::kInvalidArgument, "no tree built", ""};
    value_pass_pending_ = true;
  }
  cv_.notify_all();
  return {};
}

api::Status JobCore::set_value_refresh(const api::ValueRefreshOptions& opts) noexcept {
  const api::Status valid = validate_value_refresh(opts);
  if (!valid.ok()) return valid;
  {
    std::lock_guard lk(mu_);
    if (state_ == JobState::kClosed || shutdown_) return {api::Code::kStale, "job closed", ""};
    value_refresh_opts_ = opts;
    value_refresh_pending_ = true;
  }
  cv_.notify_all();
  return {};
}

api::SaveResult JobCore::save(const std::string& file, api::SaveMode mode, uint64_t generation) noexcept {
  api::SaveResult r;
  try {
    uint64_t gen;
    {
      std::lock_guard lk(mu_);
      if (generation != 0 && (generation != generation_ || state_ == JobState::kClosed || shutdown_)) {
        r.status = {api::Code::kStale, "solution is stale (rebuilt or closed)", ""};
        return r;
      }
      const Transition t = transition(state_, JobEvent::kSave);
      if (!t.accepted()) {
        r.status = {t.code, "save is not possible while " + std::string(name(state_)), ""};
        return r;
      }
      gen = generation_;
    }
    SaveContext ctx;
    ctx.progress = board_.snapshot(UINT64_MAX);
    ctx.solution_id = make_uuid_v7();
    const api::Code c = query(gen, 0, [&](SolveBackend& b) { r = b.save(file, mode, ctx); });
    if (c != api::Code::kOk) r.status = {c, "save failed: " + std::string(code_name(c)), ""};
  } catch (const std::exception& e) {
    r.status = {api::Code::kInternal, e.what(), ""};
  } catch (...) {
    r.status = {api::Code::kInternal, "unknown error", ""};
  }
  return r;
}

api::LockResult JobCore::locks(const std::string& doc, bool apply) noexcept {
  api::LockResult r;
  try {
    uint64_t gen;
    {
      std::lock_guard lk(mu_);
      if (state_ == JobState::kClosed || shutdown_) {
        r.status = {api::Code::kStale, "job closed", ""};
        return r;
      }
      if (state_ == JobState::kBuilding || (apply && (state_ == JobState::kRunning || state_ == JobState::kStopping))) {
        r.status = {api::Code::kBusy, "locks cannot change while " + std::string(name(state_)), ""};
        return r;
      }
      if (!solution_available(state_)) {
        r.status = {api::Code::kInvalidArgument, "no tree built", ""};
        return r;
      }
      gen = generation_;
    }
    const api::Code c = query(gen, 0, [&](SolveBackend& b) {
      if (apply) {
        std::lock_guard lk(mu_);  // a Go accepted meanwhile: the run owns the solver now
        if (state_ == JobState::kRunning || state_ == JobState::kStopping) {
          r.status = {api::Code::kBusy, "locks cannot change while " + std::string(name(state_)), ""};
          return;
        }
      }
      r = b.set_locks(doc, apply);
      if (!apply || !r.applied) return;
      // The locked game is another game: its metrics are measured now and the check schedule starts over.
      int32_t target_seat;
      {
        std::lock_guard lk(mu_);
        target_seat = targets_.target_seat;
      }
      checks_.clear();
      next_fine_it_ = 0;
      next_fine_target_ = 0;
      last_metric_.reset();
      last_metrics_.clear();
      last_metric_seat_ = target_seat;
      const uint32_t it = b.iteration();
      api::MetricVec metrics;
      if (it > 0) {
        metrics = b.measure();
        last_measured_it_ = it;
        last_metrics_ = metrics;
        if (const api::Metric* m = stop_metric(metrics, b.primary_metric(), target_seat)) last_metric_ = m->value;
      }
      const uint32_t vit = b.values_iteration();
      values_it_published_ = vit;
      board_.update([&](api::Progress& p) {
        if (it > 0) p.metrics = metrics;
        p.values_iteration = vit;
        p.eta_s = -1;
      });
      char buf[192];
      if (r.locks == 0 || (r.rows == 0 && r.unlocked_rows == 0))
        std::snprintf(buf, sizeof buf, "Locks cleared");
      else if (r.rows == 0)
        std::snprintf(buf, sizeof buf, "Set strategy on %lld row(s) across %lld instance(s) (unlocked)",
                      (long long)r.unlocked_rows, (long long)r.instances);
      else if (r.unlocked_rows == 0)
        std::snprintf(buf, sizeof buf, "Locked %d node(s): %lld instance(s), %lld rows", int(r.locks),
                      (long long)r.instances, (long long)r.rows);
      else
        std::snprintf(buf, sizeof buf, "Locked %lld row(s) and set %lld unlocked row(s) across %lld instance(s)",
                      (long long)r.rows, (long long)r.unlocked_rows, (long long)r.instances);
      board_.append_log(buf);
    });
    if (c != api::Code::kOk) r.status = {c, "locks failed: " + std::string(code_name(c)), ""};
  } catch (const std::exception& e) {
    r.status = {api::Code::kInternal, e.what(), ""};
  } catch (...) {
    r.status = {api::Code::kInternal, "unknown error", ""};
  }
  return r;
}

std::string JobCore::locks_json() noexcept {
  try {
    std::string out;
    uint64_t gen;
    {
      std::lock_guard lk(mu_);
      if (state_ == JobState::kClosed || shutdown_ || !solution_available(state_)) return {};
      gen = generation_;
    }
    query(gen, 0, [&](SolveBackend& b) { out = b.locks_json(); });
    return out;
  } catch (...) {
    return {};
  }
}

api::Progress JobCore::progress(uint64_t log_cursor) const noexcept { return board_.snapshot(log_cursor); }

api::Progress JobCore::wait_progress(uint64_t after_seq, int32_t timeout_ms, uint64_t log_cursor) const noexcept {
  return board_.wait(after_seq, timeout_ms, log_cursor);
}

api::JobState JobCore::state() const noexcept {
  std::lock_guard lk(mu_);
  return state_;
}

uint64_t JobCore::generation() const noexcept {
  std::lock_guard lk(mu_);
  return generation_;
}

api::Code JobCore::query(uint64_t gen, uint64_t epoch, const std::function<void(SolveBackend&)>& fn) noexcept {
  {
    std::lock_guard lk(mu_);
    if (shutdown_ || state_ == JobState::kClosed || gen != generation_ || !solution_available(state_))
      return api::Code::kStale;
  }
  bool stale = false;
  const api::Code c = queries_.submit(epoch, [&] {
    {
      std::lock_guard lk(mu_);  // re-check on the worker: a rebuild may have been accepted meanwhile
      stale = gen != generation_ || state_ == JobState::kClosed || !backend_;
    }
    if (!stale) fn(*backend_);
  });
  return (c == api::Code::kOk && stale) ? api::Code::kStale : c;
}

std::string JobCore::spot_json() const noexcept {
  std::lock_guard lk(mu_);
  try {
    return spot_json_;
  } catch (...) {
    return {};
  }
}
std::string JobCore::provenance_json() const noexcept {
  std::lock_guard lk(mu_);
  try {
    return provenance_json_;
  } catch (...) {
    return {};
  }
}
std::string JobCore::tree_provenance_json() const noexcept {
  std::lock_guard lk(mu_);
  try {
    return tree_provenance_json_;
  } catch (...) {
    return {};
  }
}
api::Capabilities JobCore::capabilities() const noexcept {
  std::lock_guard lk(mu_);
  return caps_;
}

void JobCore::do_build() noexcept {
  BuildRequest req;
  {
    std::lock_guard lk(mu_);
    req = std::move(build_req_);
    build_pending_ = false;
    spot_json_.clear();
    provenance_json_.clear();
    tree_provenance_json_.clear();
  }
  backend_.reset();  // free the previous arena before allocating the next
  run_elapsed_s_ = 0;
  checkpoint_at_s_ = 0;
  checkpoint_it_ = 0;
  ms_per_iteration_ = 0;
  measure_s_ = 0;
  last_measured_it_ = 0;
  first_batch_ = true;
  next_fine_it_ = 0;
  next_fine_target_ = 0;
  checks_.clear();
  values_it_published_ = 0;
  value_refresh_.reset_run();
  external_pass_s_ = 0;
  last_metric_.reset();
  last_metrics_.clear();
  last_metric_seat_ = -1;
  board_.update([](api::Progress& p) {
    const auto seq = p.seq;
    const auto state = p.state;
    p = api::Progress{};
    p.seq = seq;
    p.state = state;
    p.phase = "tree";
  });
  try {
    if (req.prepare) {  // Job::build_from_file: the file's header, read here (E7c)
      PrepareFn prepare = std::move(req.prepare);
      prepare(req);
    }
    api::Status st;
    std::unique_ptr<SolveBackend> b = factory_(engine_id_, st);
    if (!b)
      throw BuildError(st.ok() ? api::Code::kNotFound : st.code, st.message.empty() ? "unknown engine" : st.message);
    // The backend may hand the build to another (SolveBackend::route; nlhe_mccfr: a three-way postflop spot).
    if (std::unique_ptr<SolveBackend> routed = b->route(req)) b = std::move(routed);
    const double t0 = now_seconds();
    b->build(
        req, [this](const std::string& phase) { board_.update([&](api::Progress& p) { p.phase = phase; }); },
        [this](const std::string& line) { board_.append_log(line); });
    api::Performance perf;
    int32_t threads;
    {
      std::lock_guard lk(mu_);
      perf = perf_;
      threads = threads_;
      perf_pending_ = false;
    }
    if (threads == 0 && req.options.threads != 0) threads = req.options.threads;
    b->set_performance(perf, threads);
    const double secs = opts_.simulated_ms_per_iteration > 0 ? 0.0 : std::max(0.0, now_seconds() - t0);
    {
      std::lock_guard lk(mu_);
      spot_json_ = b->spot_json();
      provenance_json_ = b->provenance_json();
      tree_provenance_json_ = b->tree_provenance_json();
      caps_ = b->capabilities();
    }
    const uint64_t mem = b->memory_bytes();
    const std::string backend = b->backend_name();
    const int32_t nthreads = b->threads();
    // 0 for a new tree; a continued Full save (Job::build_from_file, E7b) starts at the saved iteration, so the
    // Ready progress shows it before the first batch. Checks and the predicted schedule (check_schedule.hpp)
    // use this absolute counter too: the average restarts at 4^k of it, and the first batch of a continuation
    // measures (last_measured_it_ is 0), so it reports where the file stands.
    const uint32_t built_it = b->iteration();
    backend_ = std::move(b);
    char buf[160];
    std::snprintf(buf, sizeof buf, "Allocated %s (%s, %d threads) in %.1f s", fmt_bytes(mem).c_str(),
                  backend.c_str(), int(nthreads), secs);
    board_.append_log(buf);
    memory_published_ = mem;
    board_.update([&](api::Progress& p) {
      p.memory_bytes = mem;
      p.backend = backend;
      p.threads = nthreads;
      p.perf = perf;
      p.iteration = built_it;
      p.phase.clear();
    });
    if (worker_event(JobEvent::kBuilt)) {
      board_.append_log("Build tree OK!");
    } else {
      backend_.reset();  // closed while building
    }
  } catch (const std::bad_alloc&) {
    backend_.reset();
    board_.update([](api::Progress& p) { p.error = {api::Code::kOutOfMemory, "out of memory during build", ""}; });
    board_.append_log("Build failed: out of memory");
    worker_event(JobEvent::kBuildFailed);
  } catch (const std::exception& e) {
    backend_.reset();
    // Typed codes (E7c): BuildError carries its own; a wrong spot or option is std::invalid_argument; anything
    // else is the engine's fault.
    api::Code code = api::Code::kInternal;
    if (const auto* be = dynamic_cast<const BuildError*>(&e)) code = be->code();
    else if (dynamic_cast<const std::invalid_argument*>(&e)) code = api::Code::kInvalidArgument;
    const std::string msg = e.what();
    board_.update([&](api::Progress& p) { p.error = {code, msg, ""}; });
    board_.append_log("Build failed: " + msg);
    worker_event(JobEvent::kBuildFailed);
  } catch (...) {
    backend_.reset();
    board_.update([](api::Progress& p) { p.error = {api::Code::kInternal, "unknown build error", ""}; });
    board_.append_log("Build failed: unknown error");
    worker_event(JobEvent::kBuildFailed);
  }
}

void JobCore::run_batch() noexcept {
  try {
    api::Targets tg;
    {
      std::lock_guard lk(mu_);
      tg = targets_;
    }
    if (tg.target_seat != last_metric_seat_) {
      checks_.clear();
      next_fine_it_ = 0;
      next_fine_target_ = 0;
      last_metric_seat_ = tg.target_seat;
      last_metric_.reset();
      if (const api::Metric* m = stop_metric(last_metrics_, backend_->primary_metric(), tg.target_seat))
        last_metric_ = m->value;
    }
    const uint32_t it0 = backend_->iteration();
    uint32_t k = opts_.fixed_batch > 0     ? opts_.fixed_batch
                 : ms_per_iteration_ > 0 ? uint32_t(std::max(1.0, std::round(opts_.batch_ms / ms_per_iteration_)))
                                         : 1;
    // Near the target, a time-sized batch ends at the predicted check (check_schedule.hpp), so the check is not
    // late by the rest of the batch, nor after an average restart that hides the crossing.
    if (opts_.predict_checks && opts_.fixed_batch == 0 && last_metric_ &&
        *last_metric_ <= opts_.fine_ratio * tg.target_metric && tg.target_metric == next_fine_target_ &&
        next_fine_it_ > it0)
      k = std::min(k, next_fine_it_ - it0);
    if (tg.max_iterations > 0) k = std::min(k, tg.max_iterations > it0 ? tg.max_iterations - it0 : 1u);
    {
      std::string go;
      {
        std::lock_guard lk(mu_);
        go.swap(go_log_);
      }
      if (!go.empty()) board_.append_log(go);
    }
    // The first batch of this build warms the GPU (pipelines, first-touch of the shards): also after a
    // continuation, which starts at the saved iteration, not 0.
    const bool warming = first_batch_ && backend_->needs_warmup();
    first_batch_ = false;
    // A running phase: the GUI's readout reserves room for each (gs::app::live::kRunningPhases, app_ua6 tests).
    if (warming) board_.update([](api::Progress& p) { p.phase = "warming GPU"; });  // one log line, at the end
    const bool simulated = opts_.simulated_ms_per_iteration > 0;
    const double t0 = now_seconds();
    backend_->iterate(k);
    const double dt = simulated ? opts_.simulated_ms_per_iteration * k / 1000.0
                                : std::max(0.0, now_seconds() - t0);
    run_elapsed_s_ += dt;
    value_refresh_.record_solve(dt);
    if (warming) {
      char buf[64];
      std::snprintf(buf, sizeof buf, "Warming GPU... done in %.1f s", dt);
      board_.append_log(buf);
    }
    const double ms = dt * 1000.0 / k;
    ms_per_iteration_ = ms_per_iteration_ > 0 && !warming ? 0.7 * ms_per_iteration_ + 0.3 * ms : ms;
    const uint32_t it = backend_->iteration();
    // Queries that arrived during the batch are answered now, before a check (a best response: ~220 ms on S4)
    // can delay them further (gui_s3b.md, Failures 2). Queries never change the solver state, so the iterations
    // and the check's numbers stay bitwise the same.
    // A query with allow_stale_values = false may run a value pass here: as in the worker loop's drain (E2b),
    // its time is wall time of the run (elapsed_s, max_seconds), stays out of the measurement base, and resets
    // the automatic refresh's staleness window without charging its budget.
    const uint32_t vit_before_drain = backend_->values_iteration();
    const double t_drain0 = simulated ? 0.0 : now_seconds();
    queries_.drain();
    const uint32_t vit_after_drain = backend_->values_iteration();
    const bool drain_pass = vit_after_drain > vit_before_drain;
    if (drain_pass) {
      if (!simulated) {
        const double pass_dt = std::max(0.0, now_seconds() - t_drain0);
        run_elapsed_s_ += pass_dt;
        external_pass_s_ += pass_dt;
      }
      value_refresh_.observe_external_pass(vit_after_drain);
      values_it_published_ = vit_after_drain;
    }

    // Exploitability schedule (bench/solve's check rule with a time budget): every check_every iterations;
    // near the target (metric <= fine_ratio x target) after a batch, as long as measuring has taken at most
    // measure_budget of the run time, so a best response (~1 iteration of work) never dominates the solve, and
    // (predict_checks) once the iteration predicted from the measurements so far is reached
    // (check_schedule.hpp: a share of the predicted distance to the target; every batch without a trend).
    const bool fine = last_metric_ && *last_metric_ <= opts_.fine_ratio * tg.target_metric;
    const double measure_base_s =
        std::max(0.0, run_elapsed_s_ - value_refresh_.state().refresh_s - external_pass_s_);
    const bool in_budget = simulated || measure_s_ <= opts_.measure_budget * measure_base_s;
    const bool due = !opts_.predict_checks || it >= next_fine_it_ || tg.target_metric != next_fine_target_;
    const bool at_cap = tg.max_iterations > 0 && it >= tg.max_iterations;
    const bool timed_out = tg.max_seconds > 0 && run_elapsed_s_ >= tg.max_seconds;
    const bool measure =
        (fine && in_budget && due) || at_cap || timed_out || it - last_measured_it_ >= opts_.check_every;
    api::MetricVec metrics;
    std::string reason;
    if (measure) {
      const double tm = now_seconds();
      metrics = backend_->measure();
      if (!simulated) {
        const double ms_s = std::max(0.0, now_seconds() - tm);
        measure_s_ += ms_s;
        run_elapsed_s_ += ms_s;  // wall time of the run: the UI's clock and the max_seconds limit
      }
      last_measured_it_ = it;
      last_metrics_ = metrics;
      last_metric_seat_ = tg.target_seat;
      // The stop metric: the primary one, or one seat's best-response gain (Targets::target_seat, E10: the
      // unlocked seat of a locked solve) when the backend reports it.
      const api::Metric* m = stop_metric(metrics, backend_->primary_metric(), tg.target_seat);
      if (m) {
        last_metric_ = m->value;
        if (m->value <= tg.target_metric) reason = "accuracy reached";
        if (checks_.empty() || checks_.back().first < it) checks_.push_back({it, m->value});
        next_fine_target_ = tg.target_metric;
        next_fine_it_ = it + CheckSchedule::step(checks_, it, tg.target_metric, CheckSchedule::kSafety,
                                                 std::max<uint32_t>(opts_.check_every, 1));
      }
    }
    if (reason.empty() && at_cap) reason = "max iterations";
    if (reason.empty() && timed_out) reason = "max seconds";
    maybe_checkpoint(false);

    const double elapsed = run_elapsed_s_;
    const double msit = ms_per_iteration_;
    const double eta = eta_seconds(tg.target_metric);
    const double auto_share = value_refresh_.time_share();
    const auto publish = [&](api::Progress& p) {
      p.iteration = it;
      p.elapsed_s = elapsed;
      p.ms_per_iteration = msit;
      p.eta_s = eta;
      p.auto_value_pass_share = auto_share;
      if (drain_pass) p.values_iteration = vit_after_drain;
      if (warming) p.phase.clear();
      if (measure) {
        for (auto& m : metrics)
          if (m.at_iteration == 0) m.at_iteration = it;
        p.metrics = metrics;
        if (last_metric_ && p.trace_value.size() < opts_.max_trace_points) {
          p.trace_iteration.push_back(float(it));
          p.trace_seconds.push_back(float(elapsed));
          p.trace_value.push_back(float(*last_metric_));
        }
      }
    };
    // The measurement's log line goes out with the numbers it reports (one seq), so a reader that sees the
    // iteration also sees its line (C7 fixtures are byte-reproducible).
    if (measure && last_metric_)
      board_.update(publish, metric_line(elapsed, it, metrics, backend_->primary_metric(), *last_metric_));
    else
      board_.update(publish);
    if (!reason.empty()) {
      bool accepted = false;
      {
        std::lock_guard lk(mu_);
        const Transition t = transition(state_, JobEvent::kLimitReached);
        if (t.accepted()) {
          state_ = t.next;
          stop_finished_ = true;
          stop_reason_ = reason;
          accepted = true;
        }
      }
      if (accepted) publish_state();
    }
    // Recompute near-check state AFTER measure() so an auto pass never lands immediately before a predicted
    // check on the next batch (including the first batch that enters the fine zone).
    const bool fine_now = last_metric_ && *last_metric_ <= opts_.fine_ratio * tg.target_metric;
    const double measure_base_now =
        std::max(0.0, run_elapsed_s_ - value_refresh_.state().refresh_s - external_pass_s_);
    const bool in_budget_now = simulated || measure_s_ <= opts_.measure_budget * measure_base_now;
    const uint32_t next_k = opts_.fixed_batch > 0 ? opts_.fixed_batch
                            : ms_per_iteration_ > 0
                                ? uint32_t(std::max(1.0, std::round(opts_.batch_ms / ms_per_iteration_)))
                                : 1;
    const bool near_check = opts_.predict_checks && fine_now && in_budget_now &&
                            (tg.target_metric != next_fine_target_ || next_fine_it_ <= it + next_k);
    maybe_auto_value_pass(it, k, measure, warming, !reason.empty(), near_check, simulated);
  } catch (const std::exception& e) {
    const std::string msg = e.what();
    board_.update([&](api::Progress& p) { p.error = {api::Code::kInternal, msg, ""}; });
    board_.append_log("Solve failed: " + msg);
    worker_event(JobEvent::kError);
  } catch (...) {
    board_.update([](api::Progress& p) { p.error = {api::Code::kInternal, "unknown solve error", ""}; });
    board_.append_log("Solve failed: unknown error");
    worker_event(JobEvent::kError);
  }
}

void JobCore::finish_stop(bool finished) noexcept {
  try {
    const uint32_t it = backend_->iteration();
    // The value pass first, so the final metrics carry the EVs of this iteration (MES / exploitability come
    // from a best response the backend may have cached for this iteration).
    backend_->value_pass();
    publish_memory();
    const uint32_t vit = backend_->values_iteration();
    values_it_published_ = vit;
    value_refresh_.observe_external_pass(vit);
    int32_t target_seat;
    {
      std::lock_guard lk(mu_);
      target_seat = targets_.target_seat;
    }
    api::MetricVec metrics;
    if (it > 0) {
      metrics = backend_->measure();
      last_measured_it_ = it;
      last_metrics_ = metrics;
      last_metric_seat_ = target_seat;
      last_metric_.reset();
      if (const api::Metric* m = stop_metric(metrics, backend_->primary_metric(), target_seat)) last_metric_ = m->value;
    }
    board_.update([&](api::Progress& p) {
      p.values_iteration = vit;
      p.eta_s = -1;
      if (!metrics.empty()) {
        for (auto& m : metrics)
          if (m.at_iteration == 0) m.at_iteration = it;
        p.metrics = metrics;
      }
    });
    std::string reason;
    {
      std::lock_guard lk(mu_);
      reason = stop_reason_;
    }
    maybe_checkpoint(true);
    if (worker_event(finished ? JobEvent::kFinishDone : JobEvent::kStopDone)) {
      board_.append_log((finished ? "Finished: " : "Stopped: ") + (reason.empty() ? std::string("user") : reason) +
                        ".");
      if (const std::string r = results_line(run_elapsed_s_, metrics); !r.empty()) board_.append_log(r);
    }
  } catch (const std::exception& e) {
    const std::string msg = e.what();
    board_.update([&](api::Progress& p) { p.error = {api::Code::kInternal, msg, ""}; });
    worker_event(JobEvent::kError);
  } catch (...) {
    worker_event(JobEvent::kError);
  }
}

void JobCore::maybe_checkpoint(bool force) noexcept {
  try {
    const std::string file = backend_->checkpoint_file();
    if (file.empty()) return;
    const uint32_t it = backend_->iteration();
    if (it == checkpoint_it_) return;  // nothing new since the last one
    const double every = backend_->checkpoint_every_s();
    if (!force && (every <= 0 || run_elapsed_s_ - checkpoint_at_s_ < every)) return;
    const double t0 = now_seconds();
    const api::SaveResult r = backend_->checkpoint(file);
    const double dt = std::max(0.0, now_seconds() - t0);
    run_elapsed_s_ += dt;  // wall time of the run (the UI's clock), not iteration time
    checkpoint_at_s_ = run_elapsed_s_;
    checkpoint_it_ = it;
    char buf[96];
    if (r.status.ok())
      std::snprintf(buf, sizeof buf, "Checkpoint at iteration %u: %s in %.1f s", it, fmt_bytes(r.bytes).c_str(), dt);
    else
      std::snprintf(buf, sizeof buf, "Checkpoint at iteration %u failed: ", it);
    board_.append_log(r.status.ok() ? std::string(buf) + " (" + r.file + ")" : std::string(buf) + r.status.message);
  } catch (...) {
    board_.append_log("Checkpoint failed");
  }
}

void JobCore::worker_main(std::shared_ptr<JobCore> self) noexcept {
  bool may_hand_over = true;
  for (;;) {
    JobState s;
    bool do_build_now, do_values, do_perf;
    {
      std::unique_lock lk(mu_);
      cv_.wait(lk, [&] {
        return shutdown_ || build_pending_ || perf_pending_ || value_refresh_pending_ || queries_.has_pending() ||
               state_ == JobState::kRunning || state_ == JobState::kStopping ||
               (value_pass_pending_ && backend_) || (state_ == JobState::kClosed && backend_);
      });
      if (shutdown_) break;
      // A build or a performance change may ask for a higher class than this thread has. Linux classes are
      // nice values, which a lowered thread cannot undo (thread_pool.hpp): hand the job over to a fresh
      // thread at the base priority, which continues this loop with the request still pending.
      if ((build_pending_ || perf_pending_) && may_hand_over && current_thread_below_base_priority()) {
        lk.unlock();
        try {
          start_thread_at_base_priority([raw = this, self] { raw->worker_main(self); }).detach();
          return;
        } catch (...) {  // no new thread: carry on here at the lower class
          may_hand_over = false;
          continue;
        }
      }
      may_hand_over = true;
      s = state_;
      do_build_now = build_pending_;
      do_values = value_pass_pending_;
      value_pass_pending_ = false;
      do_perf = perf_pending_;
      perf_pending_ = false;
      if (value_refresh_pending_) {
        value_refresh_.set_options(value_refresh_opts_);
        value_refresh_pending_ = false;
      }
    }
    if (s == JobState::kClosed) {
      backend_.reset();
      continue;
    }
    if (do_build_now) {
      do_build();
      continue;
    }
    if (do_perf && backend_) {
      api::Performance perf;
      int32_t threads;
      {
        std::lock_guard lk(mu_);
        perf = perf_;
        threads = threads_;
      }
      try {
        backend_->set_performance(perf, threads);
        const int32_t n = backend_->threads();
        board_.update([&](api::Progress& p) {
          p.perf = perf;
          p.threads = n;
        });
      } catch (...) {
      }
    }
    const bool simulated = opts_.simulated_ms_per_iteration > 0;
    const uint32_t vit_before_drain = backend_ ? backend_->values_iteration() : 0;
    const double t_drain0 = (s == JobState::kRunning && !simulated && backend_) ? now_seconds() : 0.0;
    queries_.drain();
    double in_run_pass_dt = 0.0;
    if (s == JobState::kRunning && !simulated && backend_ && backend_->values_iteration() > vit_before_drain) {
      in_run_pass_dt += std::max(0.0, now_seconds() - t_drain0);
    }
    if (do_values && backend_) {
      const double tv0 = (s == JobState::kRunning && !simulated) ? now_seconds() : 0.0;
      try {
        backend_->value_pass();
        if (s == JobState::kRunning && !simulated) in_run_pass_dt += std::max(0.0, now_seconds() - tv0);
      } catch (const std::exception& e) {
        board_.append_log(std::string("Value pass failed: ") + e.what());
      } catch (...) {
        board_.append_log("Value pass failed: unknown error");
      }
    }
    if (in_run_pass_dt > 0.0) {
      run_elapsed_s_ += in_run_pass_dt;
      external_pass_s_ += in_run_pass_dt;
    }
    publish_values_iteration(in_run_pass_dt > 0.0);  // a Refresh, or a query with allow_stale_values = false, ran a pass
    publish_memory();                                // value passes and queries may have built the evaluator's tables
    if (!backend_) continue;
    if (in_run_pass_dt > 0.0 && s == JobState::kRunning && check_max_seconds()) s = JobState::kStopping;
    if (s == JobState::kRunning) {
      run_batch();
    } else if (s == JobState::kStopping) {
      bool finished;
      {
        std::lock_guard lk(mu_);
        finished = stop_finished_;
      }
      finish_stop(finished);
    }
  }
  backend_.reset();
  queries_.close(api::Code::kStale);
  self.reset();  // may destroy *this on this thread; nothing below touches members
}

void JobCore::publish_memory() noexcept {
  if (!backend_) return;
  try {
    const uint64_t mem = backend_->memory_bytes();
    if (mem == memory_published_) return;
    memory_published_ = mem;
    board_.update([&](api::Progress& p) { p.memory_bytes = mem; });
  } catch (...) {
  }
}

double JobCore::now_seconds() const noexcept {
  if (opts_.clock_seconds) {
    try {
      return opts_.clock_seconds();
    } catch (...) {
    }
  }
  return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

bool JobCore::check_max_seconds() noexcept {
  bool accepted = false;
  {
    std::lock_guard lk(mu_);
    if (state_ == JobState::kRunning && targets_.max_seconds > 0 && run_elapsed_s_ >= targets_.max_seconds) {
      const Transition t = transition(state_, JobEvent::kLimitReached);
      if (t.accepted()) {
        state_ = t.next;
        stop_finished_ = true;
        stop_reason_ = "max seconds";
        accepted = true;
      }
    }
  }
  if (accepted) publish_state();
  return accepted;
}

void JobCore::maybe_auto_value_pass(uint32_t it, uint32_t batch_k, bool ran_measure, bool warming, bool stopping,
                                    bool near_check, bool simulated) noexcept {
  if (!backend_ || warming || stopping) return;
  {
    std::lock_guard lk(mu_);
    if (value_refresh_pending_) {
      value_refresh_.set_options(value_refresh_opts_);
      value_refresh_pending_ = false;
    }
    if (state_ != JobState::kRunning || shutdown_ || build_pending_) return;
  }
  const bool defer_for_measure = ran_measure && batch_k < opts_.check_every;
  const bool query_pending = queries_.has_pending();
  try {
    const uint32_t cur_vit = backend_->values_iteration();
    if (!value_refresh_.should_refresh(it, cur_vit, ms_per_iteration_, defer_for_measure, stopping, near_check,
                                       query_pending))
      return;
    const double tv0 = now_seconds();
    backend_->value_pass();
    const double pass_dt =
        simulated ? opts_.simulated_ms_per_iteration / 1000.0 : std::max(0.0, now_seconds() - tv0);
    if (!simulated) run_elapsed_s_ += pass_dt;
    const uint32_t vit = backend_->values_iteration();
    value_refresh_.record_auto_pass(vit, pass_dt);
    values_it_published_ = vit;
    const double elapsed = run_elapsed_s_;
    const uint32_t auto_passes = value_refresh_.state().auto_passes;
    const double auto_pass_s = value_refresh_.state().refresh_s;
    const double auto_share = value_refresh_.time_share();
    board_.update([&](api::Progress& p) {
      p.values_iteration = vit;
      p.elapsed_s = elapsed;
      p.auto_value_passes = auto_passes;
      p.auto_value_pass_s = auto_pass_s;
      p.auto_value_pass_share = auto_share;
    });
    publish_memory();
    if (!simulated && pass_dt > 0.0) check_max_seconds();
  } catch (const std::exception& e) {
    board_.append_log(std::string("Auto value pass failed: ") + e.what());
  } catch (...) {
    board_.append_log("Auto value pass failed: unknown error");
  }
}

void JobCore::publish_values_iteration(bool elapsed_changed) noexcept {
  if (!backend_) return;
  try {
    const uint32_t vit = backend_->values_iteration();
    value_refresh_.observe_external_pass(vit);
    if (vit == values_it_published_ && !elapsed_changed) return;
    values_it_published_ = vit;
    const double elapsed = run_elapsed_s_;
    board_.update([&](api::Progress& p) {
      p.values_iteration = vit;
      if (elapsed_changed) p.elapsed_s = elapsed;
    });
  } catch (...) {
  }
}

// Seconds to the target from the primary metric's trace: a power-law fit (log metric vs log iteration) over
// the last points, as DCFR's exploitability decays roughly like it^-b. -1 while unknown.
double JobCore::eta_seconds(double target) const noexcept {
  try {
    const api::Progress p = board_.snapshot(UINT64_MAX);
    const size_t n = p.trace_value.size();
    if (n < 3 || !(target > 0) || ms_per_iteration_ <= 0) return -1;
    const size_t k = std::min<size_t>(n, 6);
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (size_t i = n - k; i < n; ++i) {
      if (!(p.trace_value[i] > 0) || !(p.trace_iteration[i] > 0)) return -1;
      const double x = std::log(double(p.trace_iteration[i])), y = std::log(double(p.trace_value[i]));
      sx += x;
      sy += y;
      sxx += x * x;
      sxy += x * y;
    }
    const double den = double(k) * sxx - sx * sx;
    if (!(std::fabs(den) > 0)) return -1;
    const double b = (double(k) * sxy - sx * sy) / den, a = (sy - b * sx) / double(k);
    if (!(b < 0)) return -1;  // not decreasing
    const double last = double(p.trace_value[n - 1]);
    if (last <= target) return 0;
    const double it_target = std::exp((std::log(target) - a) / b);
    const double it_now = double(p.trace_iteration[n - 1]);
    if (!(it_target > it_now) || it_target > 1e7) return -1;
    const double s_per_it = ms_per_iteration_ / 1000.0 * (1.0 + (run_elapsed_s_ > 0 ? measure_s_ / run_elapsed_s_ : 0));
    return (it_target - it_now) * s_per_it;
  } catch (...) {
    return -1;
  }
}

void JobCore::shutdown() noexcept {
  {
    std::lock_guard lk(mu_);
    shutdown_ = true;
  }
  cv_.notify_all();
  queries_.close(api::Code::kStale);
}

}  // namespace gs::session
