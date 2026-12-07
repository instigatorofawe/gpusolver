// gs::api facade: Job, Solution and Store over session::JobCore (C1 over C8). Every entry point is noexcept
// and catches everything. The backend factory (registry.cpp) decides which engine runs behind a job: the HU
// engine for "hu_postflop", the synthetic stub (src/api/stub) for the test ids.
#include <atomic>
#include <fstream>
#include <mutex>
#include <new>
#include <stdexcept>

#include "api/internal.hpp"
#include "api/v02_queries.hpp"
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
  std::string engine_id;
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
  // E9 outlines: true when the spot's own template tree is the solve's tree (the HU engine, live or loaded),
  // so outline() reads it without the worker; false for the W0 stub (composed through the backend).
  bool spot_tree_outline = false;
  std::mutex tree_mu;
  std::shared_ptr<const detail::SpotTree> tree;  // built on the first outline()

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
    j->impl_->engine_id = engine_id;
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
Status Job::build_from_file(const std::string&, const EngineOptions&) noexcept {
  return {Code::kUnsupported, "continuing a Full save is v0.2 (E7b)", ""};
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
      s->impl_->spot_tree_outline = impl_->engine_id == "hu_postflop";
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
  Capabilities c = impl_->core ? impl_->core->capabilities() : impl_->caps;
  c.runouts = true;  // E9: runouts() works over every backend (v02_queries.cpp)
  return c;
}

NavResult Solution::navigate(const NodeQuery& q) noexcept {
  NavResult r;
  try {
    const Code c = impl_->run(q.epoch, [&](session::SolveBackend& b) {
      r = b.navigate(q);
      // E9: line_freq for a backend that does not compute it (the HU navigator does), same round trip.
      if ((q.fields & kLineFreq) && r.status.ok() && r.node.header.line_freq < 0) detail::fill_line_freq(b, q.path, r);
    });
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
    const Code c = impl_->run(q.epoch, [&](session::SolveBackend& b) {
      r = b.node(q);
      if ((q.fields & kLineFreq) && r.status.ok() && r.header.line_freq < 0) detail::fill_line_freq(b, q.path, r);
    });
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

// E9 (gui_contracts.md §4.3): one worker round trip (live and running: at the next batch boundary), composed
// from the backend's own queries (v02_queries.cpp); the watermark is checked before and between cards.
RunoutReport Solution::runouts(const RunoutQuery& q) noexcept {
  RunoutReport r;
  try {
    r.template_path = q.path_template;
    auto cancelled = [&]() noexcept { return q.epoch != 0 && q.epoch < cancel_watermark(); };
    if (cancelled()) {
      r.status = {Code::kCancelled, code_message(Code::kCancelled), q.path_template};
      return r;
    }
    Status err;
    const Code c = impl_->run(q.epoch, [&](session::SolveBackend& b) {
      try {
        r = detail::runout_report(b, q, cancelled);
      } catch (const std::bad_alloc&) {
        err = {Code::kOutOfMemory, "out of memory", q.path_template};
      } catch (const std::exception& e) {
        err = {Code::kInternal, e.what(), q.path_template};
      }
    });
    if (c != Code::kOk) err = {c, code_message(c), q.path_template};
    if (!err.ok()) {
      r = RunoutReport{};
      r.template_path = q.path_template;
      r.status = std::move(err);
    }
  } catch (const std::bad_alloc&) {
    r = RunoutReport{};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    r = RunoutReport{};
    r.status = {Code::kInternal, "runouts failed", ""};
  }
  return r;
}

namespace {
TreeOutline failed_outline(const std::string& from_path, Status st) noexcept {
  TreeOutline r;
  r.status.code = st.code;
  try {
    r.status = std::move(st);
    r.from_path = from_path;
  } catch (...) {
  }
  return r;
}
}  // namespace

// E9 (gui_contracts.md §4.4): the HU engine's outline is the spot's template tree, read on the caller's thread
// (no worker round trip, so it never waits for a batch); the stub's is composed through its backend.
TreeOutline Solution::outline(const std::string& from_path, int32_t depth) noexcept {
  try {
    if (!impl_->spot_tree_outline) {
      TreeOutline r;
      const Code c = impl_->run(0, [&](session::SolveBackend& b) { r = detail::compose_outline(b, from_path, depth); });
      if (c != Code::kOk) return failed_outline(from_path, {c, code_message(c), from_path});
      return r;
    }
    auto live_ok = [&] {
      return !impl_->core ||
             (impl_->core->generation() == impl_->generation && session::solution_available(impl_->core->state()));
    };
    std::shared_ptr<const detail::SpotTree> t;
    {
      std::lock_guard lk(impl_->tree_mu);
      if (!impl_->tree) {
        if (!live_ok()) return failed_outline(from_path, {Code::kStale, code_message(Code::kStale), from_path});
        const std::string spot = spot_json();
        // A rebuild accepted between the check above and the read bumps the generation (monotonic) and may
        // already have cleared or replaced the core's spot text: check again, so the text is known to belong
        // to impl_->generation, and never cache a tree built from another generation's (or an empty) spot.
        if (!live_ok()) return failed_outline(from_path, {Code::kStale, code_message(Code::kStale), from_path});
        Status st;
        std::shared_ptr<const detail::SpotTree> built = detail::spot_tree(spot, st);
        if (!built) return failed_outline(from_path, st);
        impl_->tree = std::move(built);
      }
      t = impl_->tree;
    }
    if (!live_ok()) return failed_outline(from_path, {Code::kStale, code_message(Code::kStale), from_path});
    return t->nav->outline(from_path, depth);
  } catch (const std::bad_alloc&) {
    return failed_outline(from_path, {Code::kOutOfMemory, "out of memory", ""});
  } catch (const std::exception& e) {
    return failed_outline(from_path, {Code::kInternal, e.what(), ""});
  } catch (...) {
    return failed_outline(from_path, {Code::kInternal, "outline failed", ""});
  }
}

TreeOutline spot_outline(const std::string& spot_json, const std::string& from_path, int32_t depth) noexcept {
  try {
    Status st;
    const std::shared_ptr<const detail::SpotTree> t = detail::spot_tree(spot_json, st);
    if (!t) return failed_outline(from_path, st);
    return t->nav->outline(from_path, depth);
  } catch (const std::bad_alloc&) {
    return failed_outline(from_path, {Code::kOutOfMemory, "out of memory", ""});
  } catch (const std::invalid_argument& e) {
    return failed_outline(from_path, {Code::kInvalidArgument, e.what(), ""});
  } catch (const std::exception& e) {
    return failed_outline(from_path, {Code::kInternal, e.what(), ""});
  } catch (...) {
    return failed_outline(from_path, {Code::kInternal, "spot_outline failed", ""});
  }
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
    // kLoadBrowseOnly is a hint (gui_contracts.md §4.5): until E7b shrinks the arena it opens as kLoadDefault.
    if (load_mode != kLoadDefault && load_mode != kLoadBrowseOnly) {
      out = {Code::kUnsupported, "load_mode " + std::to_string(load_mode) + " is not supported", ""};
      return nullptr;
    }
    auto backend = detail::open_backend(h, out);
    if (!backend) return nullptr;
    Solution* s = new Solution();
    s->impl_->spot = backend->spot_json();
    s->impl_->provenance = backend->provenance_json();
    s->impl_->caps = backend->capabilities();
    s->impl_->caps.resumable = false;  // Standard files cannot be continued (gui.md §2.2)
    s->impl_->backend = std::move(backend);
    s->impl_->queue.set_inline(true);
    s->impl_->spot_tree_outline = !detail::is_stub_file(h);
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
    // W1: browse-only costs the full arena until E7b (gui_contracts.md §4.5).
    p.browse_bytes = p.open_bytes;
    p.browse_fits_ram = p.fits_ram;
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

// ---------------------------------------------------------------------------------------------------------
// Store (v0.2, C11): opens, then every operation is kUnsupported until E7b (W1 contract stubs).
// ---------------------------------------------------------------------------------------------------------
struct Store::Impl {
  std::atomic<int32_t> rc{1};
  std::string root;
};
Store::Store() : impl_(new Impl) {}
Store::~Store() { delete impl_; }

namespace {
constexpr const char* kStoreUnsupported = "the library index is v0.2 (E7b)";
// gs.store.list/1 with no records and status kUnsupported (schemas/gs.store.v1.json).
std::string unsupported_list() {
  return std::string(R"({"records":[],"schema":"gs.store.list/1","status":{"code":"unsupported","location":"",)") +
         R"("message":")" + kStoreUnsupported + R"("},"total":0})";
}
}  // namespace

Store* store_open(const std::string& library_root, Status& out) noexcept {
  try {
    out = {};
    Store* s = new Store();
    s->impl_->root = library_root;
    return s;
  } catch (...) {
    out = {Code::kOutOfMemory, "store_open failed", ""};
    return nullptr;
  }
}
std::string Store::list_json(const std::string&) noexcept {
  try {
    return unsupported_list();
  } catch (...) {
    return {};
  }
}
std::string Store::get_json(const std::string&) noexcept {
  try {
    return unsupported_list();
  } catch (...) {
    return {};
  }
}
std::string Store::tags_json() noexcept {
  try {
    return std::string(R"({"schema":"gs.store.tags/1","status":{"code":"unsupported","location":"","message":")") +
           kStoreUnsupported + R"("},"tags":[]})";
  } catch (...) {
    return {};
  }
}
std::string Store::library_root() const noexcept {
  try {
    return impl_->root;
  } catch (...) {
    return {};
  }
}
StoreScan Store::scan(const std::string&) noexcept {
  StoreScan r;
  r.status.code = Code::kUnsupported;
  try {
    r.status.message = kStoreUnsupported;
  } catch (...) {
  }
  return r;
}
Status Store::add_file(const std::string& path) noexcept { return scan(path).status; }
Status Store::rescan() noexcept { return scan("").status; }
Status Store::set_tags(const std::string&, const StringVec&) noexcept {
  return {Code::kUnsupported, kStoreUnsupported, ""};
}
Status Store::remove(const std::string&, bool) noexcept { return {Code::kUnsupported, kStoreUnsupported, ""}; }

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
void gs_api_store_retain(gs::api::Store* s) noexcept {
  if (s) s->impl_->rc.fetch_add(1, std::memory_order_relaxed);
}
void gs_api_store_release(gs::api::Store* s) noexcept {
  if (s && s->impl_->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) delete s;
}
