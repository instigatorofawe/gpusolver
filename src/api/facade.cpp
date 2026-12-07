// gs::api facade: Job and Solution over session::JobCore (C1 over C8; Store: store_api.cpp). Every entry point is noexcept
// and catches everything. The backend factory (registry.cpp) decides which engine runs behind a job: the HU
// engine for "hu_postflop", the synthetic stub (src/api/stub) for the test ids.
#include <atomic>
#include <fstream>
#include <mutex>
#include <new>
#include <stdexcept>

#include "api/internal.hpp"
#include "gsol/json.hpp"
#include "gpusolver/api/engine.hpp"
#include "session/job_core.hpp"
#include "session/query_queue.hpp"

namespace gs::api {

namespace {
template <class F>
Status guarded(F&& f) noexcept {
  try {
    return f();
  } catch (const std::bad_alloc&) {
    return {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::invalid_argument& e) {
    return {Code::kInvalidArgument, e.what(), ""};
  } catch (const std::exception& e) {
    return {Code::kInternal, e.what(), ""};
  } catch (...) {
    return {Code::kInternal, "unknown error", ""};
  }
}
std::string code_message(Code c) {
  switch (c) {
    case Code::kCancelled: return "cancelled";
    case Code::kStale: return "solution is stale (rebuilt or closed)";
    case Code::kInternal: return "internal error";
    default: return std::string(session::code_name(c));
  }
}
}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Job
// ---------------------------------------------------------------------------------------------------------
struct Job::Impl {
  std::atomic<int32_t> rc{1};
  std::shared_ptr<session::JobCore> core;
  std::mutex mu;
  Solution* live = nullptr;  // cached live Solution of generation live_gen (holds one reference)
  uint64_t live_gen = 0;
};

struct Solution::Impl {
  std::atomic<int32_t> rc{1};
  // Live view of a job ...
  std::shared_ptr<session::JobCore> core;
  uint64_t generation = 0;
  // ... or a loaded solution, served inline on the caller's thread.
  std::unique_ptr<session::SolveBackend> backend;
  session::QueryQueue queue;
  std::string spot, provenance;
  Capabilities caps;

  Code run(uint64_t epoch, const std::function<void(session::SolveBackend&)>& fn) noexcept {
    if (core) return core->query(generation, epoch, fn);
    if (!backend) return Code::kStale;
    return queue.submit(epoch, [&] { fn(*backend); });
  }
};

Job::Job() : impl_(new Impl) {}
Job::~Job() {
  if (impl_->live) gs_api_solution_release(impl_->live);
  if (impl_->core) impl_->core->shutdown();
  delete impl_;
}

Job* job_create(const std::string& engine_id, Status& out) noexcept {
  out = {};
  try {
    auto core = session::JobCore::create(engine_id, detail::backend_factory(), out, detail::job_options(engine_id));
    if (!core) return nullptr;
    Job* j = new Job();
    j->impl_->core = std::move(core);
    return j;
  } catch (const std::bad_alloc&) {
    out = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    out = {Code::kInternal, "job_create failed", ""};
  }
  return nullptr;
}

Status Job::build(const std::string& spot_json, const EngineOptions& o) noexcept {
  return guarded([&] { return impl_->core->build(spot_json, o); });
}
// Continuing a Full save (E7b, gui_contracts.md §4.5): a Build whose engine options name the file
// ("_resume_file", read by the HU backend); the file's spot is the build's spot. The header is checked here,
// so a file that is not a Full save (or not a gs.sol/1 file) answers at once and the job keeps its state.
Status Job::build_from_file(const std::string& file, const EngineOptions& o) noexcept {
  return guarded([&]() -> Status {
    detail::SolHeader h;
    Status st = detail::read_sol_header(file, h);
    if (!st.ok()) return st;
    solfile::json::Value header;
    try {
      header = solfile::json::parse(h.header_json);
    } catch (const solfile::json::ParseError& e) {
      return {Code::kFormat, std::string("gs.sol: header is not JSON: ") + e.what(), ""};
    }
    const solfile::json::Value* mode = header.find("save_mode");
    const std::string m = mode && mode->is_string() ? mode->as_string() : std::string("standard");
    if (m != "full")
      return {Code::kUnsupported, "only Full saves can continue solving (this file is " + m + ")", ""};
    const solfile::json::Value* spot = header.find("spot");
    if (!spot || !spot->is_object()) return {Code::kFormat, "gs.sol: header has no spot", ""};
    solfile::json::Value eo = solfile::json::Value::object();
    if (!o.engine_json.empty()) {
      try {
        eo = solfile::json::parse(o.engine_json);
      } catch (const solfile::json::ParseError& e) {
        return {Code::kInvalidArgument, std::string("engine options: ") + e.what(), ""};
      }
      if (!eo.is_object()) return {Code::kInvalidArgument, "engine options: a JSON object is required", ""};
    }
    eo.set("_resume_file", solfile::json::Value::string(file));
    EngineOptions opts = o;
    opts.engine_json = solfile::json::canonical(eo);
    return impl_->core->build(solfile::json::canonical(*spot), opts);
  });
}
Status Job::go(const Targets& t) noexcept {
  return guarded([&] { return impl_->core->go(t); });
}
Status Job::stop() noexcept {
  return guarded([&] { return impl_->core->stop(); });
}
Status Job::set_performance(Performance p, int32_t threads) noexcept {
  return guarded([&] { return impl_->core->set_performance(p, threads); });
}
Status Job::close() noexcept {
  return guarded([&] { return impl_->core->close(); });
}
Progress Job::progress(uint64_t log_cursor) const noexcept { return impl_->core->progress(log_cursor); }
Progress Job::wait_progress(uint64_t after_seq, int32_t timeout_ms, uint64_t log_cursor) const noexcept {
  return impl_->core->wait_progress(after_seq, timeout_ms, log_cursor);
}

Solution* Job::solution() noexcept {
  try {
    if (!session::solution_available(impl_->core->state())) return nullptr;
    const uint64_t gen = impl_->core->generation();
    std::lock_guard lk(impl_->mu);
    if (!impl_->live || impl_->live_gen != gen) {
      if (impl_->live) gs_api_solution_release(impl_->live);
      impl_->live = nullptr;
      Solution* s = new Solution();
      s->impl_->core = impl_->core;
      s->impl_->generation = gen;
      impl_->live = s;
      impl_->live_gen = gen;
    }
    gs_api_solution_retain(impl_->live);  // +1 for the caller
    return impl_->live;
  } catch (...) {
    return nullptr;
  }
}

SaveResult Job::save(const std::string& file, SaveMode mode) noexcept { return impl_->core->save(file, mode); }

Status Job::set_locks(const std::string&) noexcept { return {Code::kUnsupported, "node locking is v0.3", ""}; }
std::string Job::command(const std::string&) noexcept {
  try {
    return "error: the UPI interpreter is v0.3";
  } catch (...) {
    return {};
  }
}

// ---------------------------------------------------------------------------------------------------------
// Solution
// ---------------------------------------------------------------------------------------------------------
Solution::Solution() : impl_(new Impl) {}
Solution::~Solution() { delete impl_; }

std::string Solution::spot_json() const noexcept {
  try {
    return impl_->core ? impl_->core->spot_json() : impl_->spot;
  } catch (...) {
    return {};
  }
}
std::string Solution::provenance_json() const noexcept {
  try {
    return impl_->core ? impl_->core->provenance_json() : impl_->provenance;
  } catch (...) {
    return {};
  }
}
Capabilities Solution::capabilities() const noexcept {
  return impl_->core ? impl_->core->capabilities() : impl_->caps;
}

NavResult Solution::navigate(const NodeQuery& q) noexcept {
  NavResult r;
  try {
    const Code c = impl_->run(q.epoch, [&](session::SolveBackend& b) { r = b.navigate(q); });
    if (c != Code::kOk) r = NavResult{{c, code_message(c), q.path}, {}, {}};
    r.node.status = r.status;
  } catch (...) {
    r.status = {Code::kInternal, "navigate failed", q.path};
  }
  return r;
}

LineResult Solution::line(const std::string& path) noexcept {
  LineResult r;
  try {
    const Code c = impl_->run(0, [&](session::SolveBackend& b) { r = b.line(path); });
    if (c != Code::kOk) r = LineResult{{c, code_message(c), path}, {}};
  } catch (...) {
    r.status = {Code::kInternal, "line failed", path};
  }
  return r;
}

NodeView Solution::node(const NodeQuery& q) noexcept {
  NodeView r;
  try {
    const Code c = impl_->run(q.epoch, [&](session::SolveBackend& b) { r = b.node(q); });
    if (c != Code::kOk) {
      r = NodeView{};
      r.status = {c, code_message(c), q.path};
    }
  } catch (...) {
    r.status = {Code::kInternal, "node failed", q.path};
  }
  return r;
}

ChanceView Solution::chance(const std::string& path) noexcept {
  ChanceView r;
  try {
    const Code c = impl_->run(0, [&](session::SolveBackend& b) { r = b.chance(path); });
    if (c != Code::kOk) {
      r = ChanceView{};
      r.status = {c, code_message(c), path};
    }
  } catch (...) {
    r.status = {Code::kInternal, "chance failed", path};
  }
  return r;
}

RunoutReport Solution::runouts(const std::string& path_template, uint32_t fields) noexcept {
  RunoutQuery q;
  try {
    q.path_template = path_template;
  } catch (...) {
    RunoutReport r;
    r.status.code = Code::kOutOfMemory;
    return r;
  }
  q.fields = fields;
  return runouts(q);
}

// W1 contract stub: E9 answers through the worker (one round trip, the watermark as navigate).
RunoutReport Solution::runouts(const RunoutQuery& q) noexcept {
  RunoutReport r;
  try {
    r.template_path = q.path_template;
    if (q.epoch != 0 && q.epoch < cancel_watermark()) {
      r.status = {Code::kCancelled, code_message(Code::kCancelled), q.path_template};
      return r;
    }
    r.status = {Code::kUnsupported, "runout reports are v0.2 (E9)", ""};
  } catch (...) {
    r.status.code = Code::kInternal;
  }
  return r;
}

namespace {
TreeOutline unsupported_outline(const std::string& from_path) noexcept {
  TreeOutline r;
  r.status.code = Code::kUnsupported;
  try {
    r.from_path = from_path;
    r.status.message = "tree outline is v0.2 (E9)";
  } catch (...) {
  }
  return r;
}
}  // namespace

TreeOutline Solution::outline(const std::string& from_path, int32_t) noexcept {
  return unsupported_outline(from_path);
}

TreeOutline spot_outline(const std::string&, const std::string& from_path, int32_t) noexcept {
  return unsupported_outline(from_path);
}

std::string Solution::canonical_path(const std::string& any_form, Status& out) noexcept {
  std::string r;
  try {
    out = {};
    const Code c = impl_->run(0, [&](session::SolveBackend& b) { r = b.canonical_path(any_form, out); });
    if (c != Code::kOk) out = {c, code_message(c), any_form};
  } catch (...) {
    out = {Code::kInternal, "canonical_path failed", ""};
    r.clear();
  }
  return r;
}

void Solution::cancel_before(uint64_t epoch) noexcept {
  if (impl_->core) impl_->core->cancel_before(epoch);
  else impl_->queue.cancel_before(epoch);
}
uint64_t Solution::cancel_watermark() const noexcept {
  return impl_->core ? impl_->core->cancel_watermark() : impl_->queue.watermark();
}
uint64_t Solution::memory_bytes() const noexcept {
  try {
    return impl_->backend ? impl_->backend->memory_bytes() : 0;
  } catch (...) {
    return 0;
  }
}

Solution* solution_open(const std::string& file, int32_t load_mode, Status& out) noexcept {
  out = {};
  try {
    detail::SolHeader h;
    out = detail::read_sol_header(file, h);
    if (!out.ok()) return nullptr;
    // kLoadBrowseOnly (gui_contracts.md §4.5, E7b): the HU loader allocates no regret region; the stub opens as
    // kLoadDefault (the flag is a hint).
    if (load_mode != kLoadDefault && load_mode != kLoadBrowseOnly) {
      out = {Code::kUnsupported, "load_mode " + std::to_string(load_mode) + " is not supported", ""};
      return nullptr;
    }
    auto backend = detail::open_backend(h, out, load_mode == kLoadBrowseOnly);
    if (!backend) return nullptr;
    Solution* s = new Solution();
    s->impl_->spot = backend->spot_json();
    s->impl_->provenance = backend->provenance_json();
    s->impl_->caps = backend->capabilities();
    // resumable: only a Full file continues (Job::build_from_file); Standard files never do (gui.md §2.2).
    if (detail::json_raw_value(h.header_json, "save_mode") != "\"full\"") s->impl_->caps.resumable = false;
    s->impl_->backend = std::move(backend);
    s->impl_->queue.set_inline(true);
    return s;
  } catch (const std::bad_alloc&) {
    out = {Code::kOutOfMemory, "out of memory opening " + file, ""};
  } catch (const std::exception& e) {
    out = {Code::kFormat, e.what(), ""};
  } catch (...) {
    out = {Code::kInternal, "solution_open failed", ""};
  }
  return nullptr;
}

SolutionProbe probe_solution(const std::string& file) noexcept {
  SolutionProbe p;
  try {
    detail::SolHeader h;
    p.status = detail::read_sol_header(file, h);
    if (!p.status.ok()) return p;
    p.header_json = h.header_json;
    p.open_bytes = detail::open_bytes_estimate(h);
    p.fits_ram = p.open_bytes < uint64_t(0.7 * double(detail::physical_memory()));
    // E7b: the arena without the regret region (gui_contracts.md §4.5).
    p.browse_bytes = detail::open_bytes_estimate(h, true);
    p.browse_fits_ram = p.browse_bytes < uint64_t(0.7 * double(detail::physical_memory()));
    auto str = [&](const char* key) {
      std::string v = detail::json_raw_value(h.header_json, key);
      return v.size() >= 2 && v.front() == '"' && v.back() == '"' ? v.substr(1, v.size() - 2) : std::string();
    };
    p.solution_id = str("solution_id");
    p.save_mode = str("save_mode");
    p.resumable = p.save_mode == "full";
  } catch (const std::bad_alloc&) {
    p.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {  // the stored spot or tree cannot be rebuilt (E7a)
    p.status = {Code::kFormat, e.what(), ""};
    p.open_bytes = 0;
  } catch (...) {
    p.status = {Code::kInternal, "probe failed", ""};
  }
  return p;
}

}  // namespace gs::api

// ---------------------------------------------------------------------------------------------------------
// Retain / release (global scope, see engine.hpp)
// ---------------------------------------------------------------------------------------------------------
void gs_api_job_retain(gs::api::Job* j) noexcept {
  if (j) j->impl_->rc.fetch_add(1, std::memory_order_relaxed);
}
void gs_api_job_release(gs::api::Job* j) noexcept {
  if (j && j->impl_->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) delete j;
}
void gs_api_solution_retain(gs::api::Solution* s) noexcept {
  if (s) s->impl_->rc.fetch_add(1, std::memory_order_relaxed);
}
void gs_api_solution_release(gs::api::Solution* s) noexcept {
  if (s && s->impl_->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) delete s;
}
