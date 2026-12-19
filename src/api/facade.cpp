// gs::api facade: Job and Solution over session::JobCore (C1 over C8; Store: store_api.cpp). Every entry point is noexcept
// and catches everything. The backend factory (registry.cpp) decides which engine runs behind a job: the HU
// engine for "hu_postflop", the synthetic stub (src/api/stub) for the test ids.
#include <array>
#include <atomic>
#include <fstream>
#include <mutex>
#include <new>
#include <stdexcept>

#include "api/flop_eval.hpp"
#include "api/internal.hpp"
#include "mccfr_engine/preflop_backend.hpp"
#include "api/v02_queries.hpp"
#include "gsol/hu_solution.hpp"
#include "gsol/json.hpp"
#include "gpusolver/api/engine.hpp"
#include "session/job_core.hpp"
#include "session/query_queue.hpp"
#include "session/uuid.hpp"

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
// UA1 (gui_contracts.md §4.15): the solution's capabilities bound every per-node flag, so a backend reports what
// the node itself allows and the instance's capabilities decide in one place.
void bound_flags(NodeFlags& f, const Capabilities& c) {
  f.abstracted = f.abstracted && c.card_abstraction;
  f.runouts = f.runouts && c.runouts;
  f.locks = f.locks && c.node_locking;
  f.tree_edit = f.tree_edit && c.tree_editing;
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
  std::string spot;
  // Facts of an opened file; a save over the file itself changes them (Solution::save), so meta_mu guards them.
  mutable std::mutex meta_mu;
  std::string provenance;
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
// Continuing a Full save (E7b, E7c; gui_contracts.md §4.5): a Build whose engine options name the file
// ("_resume_file", read by the HU backend); the file's spot is the build's spot. The command only enqueues the
// Build (C8 table codes); the header is read on the worker (BuildRequest::prepare), so every refusal reaches
// Progress::error with its code, like any failed build: kIo (cannot read), kFormat (not a gs.sol/2 file, no
// spot), kUnsupported (not a Full save), kInvalidArgument (engine options).
Status Job::build_from_file(const std::string& file, const EngineOptions& o) noexcept {
  return guarded([&]() -> Status {
    session::PrepareFn prepare = [file](session::BuildRequest& req) {
      using session::BuildError;
      detail::SolHeader h;
      const Status st = detail::read_sol_header(file, h);
      if (!st.ok()) throw BuildError(st.code, st.message);
      solfile::json::Value header;
      try {
        header = solfile::json::parse(h.header_json);
      } catch (const solfile::json::ParseError& e) {
        throw BuildError(Code::kFormat, std::string("gs.sol: header is not JSON: ") + e.what());
      }
      const solfile::json::Value* mode = header.is_object() ? header.find("save_mode") : nullptr;
      const std::string m = mode && mode->is_string() ? mode->as_string() : std::string("standard");
      if (m != "full")
        throw BuildError(Code::kUnsupported, "only Full saves can continue solving (this file is " + m + ")");
      const solfile::json::Value* spot = header.find("spot");
      if (!spot || !spot->is_object()) throw BuildError(Code::kFormat, "gs.sol: header has no spot");
      solfile::json::Value eo = solfile::json::Value::object();
      if (!req.options.engine_json.empty()) {
        try {
          eo = solfile::json::parse(req.options.engine_json);
        } catch (const solfile::json::ParseError& e) {
          throw BuildError(Code::kInvalidArgument, std::string("engine options: ") + e.what());
        }
        if (!eo.is_object()) throw BuildError(Code::kInvalidArgument, "engine options: a JSON object is required");
      }
      eo.set("_resume_file", solfile::json::Value::string(file));
      req.options.engine_json = solfile::json::canonical(eo);
      req.spot_json = solfile::json::canonical(*spot);
    };
    return impl_->core->build(std::string(), o, std::move(prepare));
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
Status Job::set_value_refresh(const ValueRefreshOptions& o) noexcept {
  return guarded([&] { return impl_->core->set_value_refresh(o); });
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

// Node locking (E10; gui_contracts.md §4.13): JobCore runs the document on the worker.
Status Job::set_locks(const std::string& locks_json) noexcept {
  try {
    return apply_locks(locks_json).status;
  } catch (...) {
    return {Code::kInternal, "set_locks failed", ""};
  }
}
LockResult Job::check_locks(const std::string& locks_json) noexcept {
  try {
    return impl_->core->locks(locks_json, false);
  } catch (...) {
    LockResult r;
    r.status = {Code::kInternal, "check_locks failed", ""};
    return r;
  }
}
LockResult Job::apply_locks(const std::string& locks_json) noexcept {
  try {
    return impl_->core->locks(locks_json, true);
  } catch (...) {
    LockResult r;
    r.status = {Code::kInternal, "apply_locks failed", ""};
    return r;
  }
}
Status Job::clear_locks() noexcept {
  try {
    return apply_locks(R"({"schema":"gs.locks/1","locks":[]})").status;
  } catch (...) {
    return {Code::kInternal, "clear_locks failed", ""};
  }
}
std::string Job::get_locks() noexcept {
  try {
    return impl_->core->locks_json();
  } catch (...) {
    return {};
  }
}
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
    if (impl_->core) return impl_->core->provenance_json();
    std::lock_guard<std::mutex> lk(impl_->meta_mu);
    return impl_->provenance;
  } catch (...) {
    return {};
  }
}
Capabilities Solution::capabilities() const noexcept {
  Capabilities c;
  if (impl_->core) {
    c = impl_->core->capabilities();
  } else {
    std::lock_guard<std::mutex> lk(impl_->meta_mu);
    c = impl_->caps;
  }
  // E9: runouts() works over every heads-up postflop backend (v02_queries.cpp). Preflop engines keep their
  // own value: mccfr.md §7 lists runouts() as unsupported for them (mc7.md §8, merge note 10); so do
  // standalone three-way postflop spots (MC14: max_seats 3, runout reports are heads-up). PL4b: hold'em only
  // (the runout report reads 1,326-combo node views; a PLO solution's variants do not list nlhe). PL7e
  // (pl7e.md §3): also exact heads-up postflop solutions with hand tables (hu_postflop_omaha), whose report is
  // built from range-level views and query_hands; the PLO4 blueprint (card abstraction, sampled) keeps it off.
  if (!c.preflop && c.max_seats <= 2 && (detail::holdem_variant(c) || detail::hand_space_runouts(c))) c.runouts = true;
  if (impl_->spot_tree_outline) c.tree_editing = true;  // E8: HU solutions support tree edits
  return c;
}

HandSpace Solution::hand_space() const noexcept {
  HandSpace hs;  // default: nlhe, 2, 1326, "combo"
  try {
    const Capabilities c = capabilities();
    std::string var;
    if (c.variants.size() == 1) {
      var = c.variants[0];
    } else {
      const std::string sp = spot_json();
      const std::string raw = detail::json_raw_value(sp, "variant");
      if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"')
        var = raw.substr(1, raw.size() - 2);
    }
    if (var == "plo4") return {"plo4", 4, 270725u, "colex"};
    if (var == "plo5") return {"plo5", 5, 2598960u, "colex"};
    if (var == "plo6") return {"plo6", 6, 20358520u, "colex"};
  } catch (...) {
  }
  return hs;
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
    if (r.status.ok()) {
      bound_flags(r.node.flags, capabilities());
      r.node.hand_space = hand_space();
    }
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
    if (r.status.ok()) {
      bound_flags(r.flags, capabilities());
      r.hand_space = hand_space();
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

// PL6w (pl6.md §10): hand tables, a query like node().
HandTablePage Solution::query_hands(const HandTableQuery& q) const noexcept {
  HandTablePage r;
  try {
    const Code c = impl_->run(q.epoch, [&](session::SolveBackend& b) {
      try {
        r = b.query_hands(q);
      } catch (const std::bad_alloc&) {
        r = HandTablePage{};
        r.status = {Code::kOutOfMemory, "out of memory", q.path};
      } catch (const std::exception& e) {
        r = HandTablePage{};
        r.status = {Code::kInternal, e.what(), q.path};
      }
    });
    if (c != Code::kOk) {
      r = HandTablePage{};
      r.status = {c, code_message(c), q.path};
    }
  } catch (...) {
    r = HandTablePage{};
    r.status = {Code::kInternal, "query_hands failed", q.path};
  }
  return r;
}

Code detail::SolutionAccess::run(Solution& sol, uint64_t epoch,
                                 const std::function<void(session::SolveBackend&)>& fn) noexcept {
  if (!sol.impl_) return Code::kStale;
  return sol.impl_->run(epoch, fn);
}

HandRow Solution::hand_row(const std::string& path, int32_t combo) noexcept {
  return hand_row(path, combo, false);
}

HandRow Solution::hand_row(const std::string& path, int32_t combo, bool want_values) noexcept {
  HandRow r;
  try {
    r.path = path;
    r.combo = combo;
    if (!impl_) {
      r.status = {Code::kStale, code_message(Code::kStale), path};
      return r;
    }
    const Code c = impl_->run(0, [&](session::SolveBackend& b) {
      try {
        r = b.hand_row(path, combo, want_values);
      } catch (const std::bad_alloc&) {
        r = HandRow{};
        r.path = path;
        r.combo = combo;
        r.status = {Code::kOutOfMemory, "out of memory", path};
      } catch (const std::invalid_argument& e) {
        r = HandRow{};
        r.path = path;
        r.combo = combo;
        r.status = {Code::kInvalidArgument, e.what(), path};
      } catch (const std::exception& e) {
        r = HandRow{};
        r.path = path;
        r.combo = combo;
        r.status = {Code::kInternal, e.what(), path};
      } catch (...) {
        r = HandRow{};
        r.path = path;
        r.combo = combo;
        r.status = {Code::kInternal, "hand_row failed", path};
      }
    });
    if (c != Code::kOk) {
      r = HandRow{};
      r.path = path;
      r.combo = combo;
      r.status = {c, code_message(c), path};
    }
  } catch (const std::bad_alloc&) {
    r = HandRow{};
    r.combo = combo;
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    r = HandRow{};
    r.combo = combo;
    r.status = {Code::kInternal, e.what(), ""};
  } catch (...) {
    r = HandRow{};
    r.combo = combo;
    r.status = {Code::kInternal, "hand_row failed", ""};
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
    // Loaded HU solution (m4): reuse the backend's already-loaded stored ActionTree and Navigator directly
    // (no second file open, no duplicate tree build, no race with save-over-self).
    if (!impl_->core && impl_->backend) {
      if (auto o = solfile::loaded_outline(*impl_->backend, from_path, depth)) return *o;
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
        const std::string tp = impl_->core ? impl_->core->tree_provenance_json() : std::string();
        // A rebuild accepted between the check above and the read bumps the generation (monotonic) and may
        // already have cleared or replaced the core's spot text: check again, so the text is known to belong
        // to impl_->generation, and never cache a tree built from another generation's (or an empty) spot.
        if (!live_ok()) return failed_outline(from_path, {Code::kStale, code_message(Code::kStale), from_path});
        Status st;
        std::shared_ptr<const detail::SpotTree> built = detail::spot_tree(spot, st, tp);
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
    // MC21a: a preflop-rooted spot's outline is its rules tree with tree.edits applied (describe_tree's).
    if (detail::preflop_rooted_spot(spot_json)) return detail::describe_preflop(spot_json, from_path, depth).outline;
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

TreeDescription describe_tree(const std::string& spot_json, const std::string& from_path, int32_t depth) noexcept {
  TreeDescription d;
  try {
    return detail::describe_tree_impl(spot_json, from_path, depth);
  } catch (const std::bad_alloc&) {
    d.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::invalid_argument& e) {
    d.status = {Code::kInvalidArgument, e.what(), ""};
  } catch (const std::exception& e) {
    d.status = {Code::kInternal, e.what(), ""};
  } catch (...) {
    d.status = {Code::kInternal, "describe_tree failed", ""};
  }
  d.outline.status = d.status;
  return d;
}

TreeDescription describe_tree(const std::string& spot_json) noexcept { return describe_tree(spot_json, "-", -1); }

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

// MC11 (gui_contracts.md §4.16): projection, a query like node().
Projection Solution::project(const ProjectQuery& q) noexcept {
  Projection r;
  try {
    const Code c = impl_->run(0, [&](session::SolveBackend& b) {
      try {
        r = b.project(q);
      } catch (const std::bad_alloc&) {
        r = Projection{};
        r.status = {Code::kOutOfMemory, "out of memory", q.path};
      } catch (const std::exception& e) {
        r = Projection{};
        r.status = {Code::kInternal, e.what(), q.path};
      }
    });
    if (c != Code::kOk) {
      r = Projection{};
      r.status = {c, code_message(c), q.path};
    }
  } catch (...) {
    r = Projection{};
    r.status = {Code::kInternal, "project failed", q.path};
  }
  return r;
}
Projection Solution::project(const std::string& path) noexcept {
  ProjectQuery q;
  try {
    q.path = path;
  } catch (...) {
    Projection r;
    r.status = {Code::kOutOfMemory, "out of memory", ""};
    return r;
  }
  return project(q);
}

// MC11 (preflop_scope.md §5.6): the backend is held only to copy the projection and the abstract strategy; the
// exact solve and the measurements run on the caller's thread (src/api/flop_eval.cpp).
FlopEval Solution::evaluate_flop(const FlopEvalQuery& q) noexcept {
  FlopEval r;
  try {
    ProjectQuery pq;
    pq.path = q.path;
    Projection proj;
    std::shared_ptr<const session::AbstractRootPolicy> pol;
    Status ps;
    const Code c = impl_->run(0, [&](session::SolveBackend& b) {
      try {
        proj = b.project(pq);
        if (proj.status.ok()) pol = b.abstract_policy(proj.root_path, ps);
      } catch (const std::bad_alloc&) {
        ps = {Code::kOutOfMemory, "out of memory", q.path};
      } catch (const std::exception& e) {
        ps = {Code::kInternal, e.what(), q.path};
      }
    });
    if (c != Code::kOk) {
      r.status = {c, code_message(c), q.path};
      return r;
    }
    if (!proj.status.ok()) {
      r.status = proj.status;
      return r;
    }
    if (!pol) {
      r.status = ps.ok() ? Status{Code::kUnsupported, "no abstract postflop strategy", q.path} : ps;
      return r;
    }
    if (!proj.projected_path.empty() && proj.projected_path != "-") {
      r.status = {Code::kInvalidArgument, "evaluate the flop decision: " + proj.root_path, q.path};
      return r;
    }
    r = detail::evaluate_flop(proj, *pol, q);
  } catch (const std::bad_alloc&) {
    r = FlopEval{};
    r.status = {Code::kOutOfMemory, "out of memory", q.path};
  } catch (const std::invalid_argument& e) {
    r = FlopEval{};
    r.status = {Code::kInvalidArgument, e.what(), q.path};
  } catch (const std::exception& e) {
    r = FlopEval{};
    r.status = {Code::kInternal, e.what(), q.path};
  } catch (...) {
    r = FlopEval{};
    r.status = {Code::kInternal, "evaluate_flop failed", q.path};
  }
  return r;
}

// MC12a (docs/design/mc12a.md): the backend is held only to copy the strategy into the evaluator (lbr_runner); the
// deals are played on the caller's thread.
LbrReport Solution::lbr(const LbrQuery& q) noexcept {
  LbrReport r;
  try {
    session::SolveBackend::LbrRunner run;
    Status st;
    const Code c = impl_->run(0, [&](session::SolveBackend& b) {
      try {
        run = b.lbr_runner(q, st);
      } catch (const std::bad_alloc&) {
        st = {Code::kOutOfMemory, "out of memory", q.path};
      } catch (const std::exception& e) {
        st = {Code::kInternal, e.what(), q.path};
      }
    });
    if (c != Code::kOk) {
      r.status = {c, code_message(c), q.path};
      return r;
    }
    if (!run) {
      r.status = st.ok() ? Status{Code::kUnsupported, "no local best response for this solution", q.path} : st;
      return r;
    }
    r = run(q);
  } catch (const std::bad_alloc&) {
    r = LbrReport{};
    r.status = {Code::kOutOfMemory, "out of memory", q.path};
  } catch (const std::invalid_argument& e) {
    r = LbrReport{};
    r.status = {Code::kInvalidArgument, e.what(), q.path};
  } catch (const std::exception& e) {
    r = LbrReport{};
    r.status = {Code::kInternal, e.what(), q.path};
  } catch (...) {
    r = LbrReport{};
    r.status = {Code::kInternal, "lbr failed", q.path};
  }
  return r;
}

// MC12b (docs/design/mc12b.md §2, §4): each backend is held only to copy its strategy (policy_snapshot); the match is
// played on the caller's thread.
H2hReport Solution::head_to_head(const Solution& opponent, const H2hQuery& q) noexcept {
  H2hReport r;
  try {
    std::array<std::shared_ptr<const session::PolicySnapshot>, 2> snap;
    const std::array<Impl*, 2> sides{impl_, opponent.impl_};
    for (int k = 0; k < 2; ++k) {
      Status st;
      const Code c = sides[size_t(k)]->run(0, [&](session::SolveBackend& b) {
        try {
          snap[size_t(k)] = b.policy_snapshot(st);
        } catch (const std::bad_alloc&) {
          st = {Code::kOutOfMemory, "out of memory", ""};
        } catch (const std::exception& e) {
          st = {Code::kInternal, e.what(), ""};
        }
      });
      if (c != Code::kOk) {
        r.status = {c, code_message(c), ""};
        return r;
      }
      if (!snap[size_t(k)]) {
        r.status = st.ok() ? Status{Code::kUnsupported, "no head-to-head for this solution", ""} : st;
        if (k == 1) r.status.message = "opponent: " + r.status.message;
        return r;
      }
    }
    r = snap[0]->head_to_head(*snap[1], q);
  } catch (const std::bad_alloc&) {
    r = H2hReport{};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::invalid_argument& e) {
    r = H2hReport{};
    r.status = {Code::kInvalidArgument, e.what(), ""};
  } catch (const std::exception& e) {
    r = H2hReport{};
    r.status = {Code::kInternal, e.what(), ""};
  } catch (...) {
    r = H2hReport{};
    r.status = {Code::kInternal, "head_to_head failed", ""};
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
// E7c (gui_contracts.md §4.10): Save As. A live view saves through its job (Job::save's rules, kStale once the
// job was rebuilt or closed); a loaded solution re-saves on the caller's thread through its backend with a new
// SolutionID (the backend records the opened file's as provenance.parent_solution_id).
SaveResult Solution::save(const std::string& file, SaveMode mode) noexcept {
  SaveResult r;
  try {
    if (impl_->core) return impl_->core->save(file, mode, impl_->generation);
    session::SaveContext ctx;
    ctx.solution_id = session::make_uuid_v7();
    const Code c = impl_->run(0, [&](session::SolveBackend& b) {
      r = b.save(file, mode, ctx);
      // Saved over the opened file itself: the backend now describes the new file (its provenance, and a
      // Standard save over a Full file is no longer resumable nor saves as Full). A save never makes an opened
      // solution resumable, so resumable only drops.
      if (r.status.ok()) {
        Capabilities caps = b.capabilities();
        std::string prov = b.provenance_json();
        std::lock_guard<std::mutex> lk(impl_->meta_mu);
        caps.resumable = caps.resumable && impl_->caps.resumable;
        impl_->caps = caps;
        impl_->provenance = std::move(prov);
      }
    });
    if (c != Code::kOk) {
      r = SaveResult{};
      r.status = {c, "save failed: " + code_message(c), ""};
    }
  } catch (const std::bad_alloc&) {
    r = SaveResult{};
    r.status = {Code::kOutOfMemory, "out of memory while saving", ""};
  } catch (const std::exception& e) {
    r = SaveResult{};
    r.status = {Code::kInternal, e.what(), ""};
  } catch (...) {
    r = SaveResult{};
    r.status = {Code::kInternal, "save failed", ""};
  }
  return r;
}

std::string Solution::locks_json() noexcept {
  try {
    std::string out;
    impl_->run(0, [&](session::SolveBackend& b) { out = b.locks_json(); });
    return out;
  } catch (...) {
    return {};
  }
}

uint64_t Solution::memory_bytes() const noexcept {
  try {
    return impl_->backend ? impl_->backend->memory_bytes() : 0;
  } catch (...) {
    return 0;
  }
}

Solution* solution_open(const std::string& file, int32_t load_mode, Status& out) noexcept {
  OpenOptions o;
  o.load_mode = load_mode;
  return solution_open(file, o, out);
}

Solution* solution_open(const std::string& file, const OpenOptions& options, Status& out) noexcept {
  const int32_t load_mode = options.load_mode;
  out = {};
  try {
    if (mccfr_engine::is_pfref_file(file)) {  // MC6: an exact push/fold reference opens like a solution
      auto backend = mccfr_engine::open_pfref_solution(file, out);
      if (!backend) return nullptr;
      Solution* s = new Solution();
      s->impl_->spot = backend->spot_json();
      s->impl_->provenance = backend->provenance_json();
      s->impl_->caps = backend->capabilities();
      s->impl_->caps.resumable = false;
      s->impl_->backend = std::move(backend);
      s->impl_->queue.set_inline(true);
      s->impl_->spot_tree_outline = false;
      return s;
    }
    detail::SolHeader h;
    out = detail::read_sol_header(file, h);
    if (!out.ok()) return nullptr;
    // kLoadBrowseOnly (gui_contracts.md §4.5, E7b): the HU loader allocates no regret region; the stub opens as
    // kLoadDefault (the flag is a hint).
    if (load_mode != kLoadDefault && load_mode != kLoadBrowseOnly) {
      out = {Code::kUnsupported, "load_mode " + std::to_string(load_mode) + " is not supported", ""};
      return nullptr;
    }
    auto backend = detail::open_backend(h, out, load_mode == kLoadBrowseOnly, options.abstraction_file);
    if (!backend) return nullptr;
    // PL5: a PLO file's outline is composed through its backend (spot_outline is hold'em only, pl4.md §11.3).
    const bool use_spot_tree =
        !detail::is_stub_file(h) && !detail::is_preflop_file(h) && !detail::is_omaha_file(h) && !detail::is_mw3_file(h);
    Solution* s = new Solution();
    s->impl_->spot = backend->spot_json();
    s->impl_->provenance = backend->provenance_json();
    s->impl_->caps = backend->capabilities();
    // resumable: only a Full file continues (Job::build_from_file); Standard files never do (gui.md §2.2).
    if (detail::json_raw_value(h.header_json, "save_mode") != "\"full\"") s->impl_->caps.resumable = false;
    s->impl_->backend = std::move(backend);
    s->impl_->queue.set_inline(true);
    s->impl_->spot_tree_outline = use_spot_tree;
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
    if (str("game") == "nlhe_blueprint" || str("game") == "nlhe_postflop3")
      p.abstraction_available = mccfr_engine::abstraction_available(h.header_json, file);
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
