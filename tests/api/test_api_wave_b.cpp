// v0.2 wave B integration (docs/design/v02_wave_b.md): checks across E7c, E8 and E2b that each package's own
// tests cannot make alone.
// - E8 x E7c: a Full save of an edited tree (all four TreeEdit ops, suit isomorphism) continues on cpu and on
//   hybrid bitwise like the uninterrupted edited solve (E7c's rule: same backend and board split); a hybrid save
//   continues on cpu on the edited tree.
// - E8 x E7c: Solution::save (Save As) of an opened edited solution keeps the stored edited `tree` section and the
//   spot_key (which includes the canonical edits), for Standard and Full files, default and browse-only opens; a
//   Full copy continues like the original; a file whose stored tree differs from its header spot keeps the
//   stored tree.
// - E2b x E7c x E8: automatic in-run value refresh during a solve of the edited tree leaves the solver state
//   bitwise identical (cpu and hybrid), and a query posted during a batch (forcing a value pass) is answered
//   before that batch's check with refresh on.
// - E2b x E7c (JobCore): a value pass forced by a query in the batch drain E7c added counts toward elapsed_s and
//   max_seconds (E2b's accounting rule; integration fix in job_core.cpp).
// - E2b x E8 x E7c: real frequency (kMatchups) and EQR on an opened Full file of the edited tree after a
//   continuation: identities hold, and the continued file answers exactly like the never-stopped one.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "../test_framework.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gsol/gsol.hpp"
#include "gsol/json.hpp"
#include "session/hu_backend.hpp"
#include "session/job_core.hpp"
#include "session/solve_backend.hpp"
#include "spot/spot.hpp"

using namespace gs;
namespace fs = std::filesystem;

namespace {

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<api::Job, gs_api_job_release>;
using SolRef = Ref<api::Solution, gs_api_solution_release>;

// E8's small two-tone flop (8c / 8d isomorphic on the turn) with all four edit ops: a pot-size lead added at the
// root (B40), B20 removed after a check, turn bets replaced by pot (B40 at X/X/D*) and no raise after the B40
// lead. `note` is display-only (excluded from spot_key).
std::string flop_spot(bool edited, bool with_note = true) {
  std::string s =
      R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
      R"("players":[{"id":"BB","role":"OOP","stack":100},{"id":"BTN","role":"IP","stack":100}],)"
      R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
      R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
      R"("flop":[{"seat":"BB","bet":"50","raise":"3x"},{"seat":"BTN","bet":"50","raise":"3x"}],)"
      R"("turn":[{"seat":"BB","bet":"50","raise":"3x"},{"seat":"BTN","bet":"50","raise":"3x"}],)"
      R"("river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]},)"
      R"("add_allin_spr":0,"force_allin_spr":0,"merging":0,"raise_cap":[2,1,0],"cap_mode":"limit")";
  if (edited) {
    s += R"(,"edits":[{"op":"add_size","at":"-","size":"100")";
    if (with_note) s += R"(,"note":"pot lead")";
    s += R"(},{"op":"remove_action","at":"X","action":"B20"},)"
         R"({"op":"replace_sizes","at":"X/X/D*","bet":"100","streets":["turn"],"scope":"subtree"},)"
         R"({"op":"raise_cap","at":"B40","cap":0}])";
  }
  return s + "}}";
}

struct ScopedTempDir {
  fs::path dir;
  explicit ScopedTempDir(const char* prefix) {
#ifdef _WIN32
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = fs::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(pid) + "_" + std::to_string(ts));
    fs::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

std::string tmp(const std::string& name) {
  static const ScopedTempDir d("gpusolver_wave_b");
  return (d.dir / name).string();
}

api::EngineOptions opts(const char* backend, int threads) {
  api::EngineOptions o;
  o.threads = threads;
  o.engine_json = std::string(R"({"backend":")") + backend + R"(","isomorphism":true})";
  return o;
}

api::Progress wait_state(api::Job& j, api::JobState s, double seconds = 120) {
  api::Progress p;
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < seconds) {
    p = j.progress(UINT64_MAX);
    if (p.state == s || p.state == api::JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

bool run_to(api::Job& j, uint32_t iterations) {
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  if (!j.go(t).ok()) return false;
  const api::Progress p = wait_state(j, api::JobState::kFinished);
  return p.state == api::JobState::kFinished && p.iteration == iterations;
}

bool log_has(api::Job& j, const std::string& prefix) {
  for (const std::string& l : j.progress(0).log)
    if (l.rfind(prefix, 0) == 0) return true;
  return false;
}

// A new job on `spot`, run to n; returns the backend it reports ("" on failure).
std::string build_and_run(api::Job& j, const std::string& spot, const char* backend, int threads, uint32_t n) {
  if (!j.build(spot, opts(backend, threads)).ok()) return "";
  const api::Progress p = wait_state(j, api::JobState::kReady);
  CHECK(p.state == api::JobState::kReady);
  if (p.state != api::JobState::kReady) return "";
  CHECK(run_to(j, n));
  return p.backend;
}

std::string section_bytes(const std::string& file, const std::string& name) {
  const solfile::FileInfo fi = solfile::read_info(file);
  const solfile::SectionRef* s = fi.find(name);
  return s ? solfile::read_section(fi, *s) : std::string("<missing>");
}
std::string state_bytes(const std::string& file) {
  const solfile::FileInfo fi = solfile::read_info(file);
  std::string out;
  for (const char* n : {"state/flop", "state/turn", "state/river"})
    if (const solfile::SectionRef* s = fi.find(n)) out += std::string(n) + ":" + solfile::read_section(fi, *s);
  return out;
}
std::string strategy_bytes(const std::string& file) {
  return section_bytes(file, "strategy/flop") + section_bytes(file, "strategy/turn") +
         section_bytes(file, "strategy/river");
}
std::string header_string(const std::string& file, const char* key) {
  const solfile::FileInfo fi = solfile::read_info(file);
  const solfile::json::Value* v = fi.header.find(key);
  return v && v->is_string() ? v->as_string() : std::string();
}
std::string parent_id(const std::string& file) {
  const solfile::FileInfo fi = solfile::read_info(file);
  const solfile::json::Value* p = fi.header.find("provenance");
  const solfile::json::Value* id = p && p->is_object() ? p->find("parent_solution_id") : nullptr;
  return id && id->is_string() ? id->as_string() : std::string();
}
size_t header_edit_count(const std::string& file) {
  const solfile::FileInfo fi = solfile::read_info(file);
  const solfile::json::Value* spot = fi.header.find("spot");
  const solfile::json::Value* tree = spot && spot->is_object() ? spot->find("tree") : nullptr;
  const solfile::json::Value* edits = tree && tree->is_object() ? tree->find("edits") : nullptr;
  return edits && edits->is_array() ? edits->as_array("edits").size() : 0;
}

// The edited tree's shape as any solution (live, continued, opened, Save As copy) must answer it.
void check_edited_tree(api::Solution& s, const char* what) {
  api::NodeQuery q;
  q.fields = api::kStrategy;
  q.path = "-";
  const api::NavResult root = s.navigate(q);
  CHECK(root.status.ok() && root.node.header.actions.size() == 3);  // X, B20, B40 (added)
  if (root.node.header.actions.size() == 3) CHECK(root.node.header.actions[2].token == "B40");
  q.path = "X/B20";  // removed
  CHECK(s.navigate(q).status.code == api::Code::kNotFound);
  q.path = "X/X/D8d";  // isomorphic turn card: inherits the template edit (pot bet)
  const api::NavResult turn = s.navigate(q);
  CHECK(turn.status.ok() && turn.node.header.actions.size() == 2);
  if (turn.node.header.actions.size() == 2) CHECK(turn.node.header.actions[1].token == "B40");
  q.path = "B40";  // raise_cap 0: fold or call
  const api::NavResult capped = s.navigate(q);
  CHECK(capped.status.ok() && capped.node.header.actions.size() == 2);
  CHECK(s.capabilities().tree_editing);
  if (!root.status.ok() || !turn.status.ok() || !capped.status.ok()) std::fprintf(stderr, "    (%s)\n", what);
}

}  // namespace

// (a) E8 x E7c: an edited tree saved Full, reopened as a continuation on cpu and on hybrid, equals the
// uninterrupted edited solve bitwise (same backend and board split, any thread count); a hybrid save of the
// edited tree continues on cpu.
TEST(api_wave_b_edited_full_continue_cpu_and_hybrid) {
  constexpr uint32_t n1 = 5, n2 = 11;
  const std::string spot = flop_spot(true);
  const api::SpotCheck chk = api::check_spot(spot);
  CHECK(chk.status.ok() && !chk.spot_key.empty());
  api::Status st;
  std::string hybrid_full;
  for (const char* backend : {"cpu", "hybrid"}) {
    const std::string tag = backend;
    const std::string full1 = tmp(tag + "_n1.isol"), a = tmp(tag + "_a.isol"), b = tmp(tag + "_b.isol"),
                      c = tmp(tag + "_c.isol");
    std::string effective;
    {  // A: Full save at n1, then on to n2 in the same job.
      JobRef job(api::job_create("hu_postflop", st));
      effective = build_and_run(*job.p, spot, backend, 3, n1);
      CHECK(!effective.empty());
      CHECK(job->save(full1, api::SaveMode::kFull).status.ok());
      CHECK(run_to(*job.p, n2));
      CHECK(job->save(a, api::SaveMode::kFull).status.ok());
    }
    if (tag == "hybrid" && effective != "hybrid")
      std::printf("    NOTE: no GPU here (backend %s): the hybrid rule is checked on cpu\n", effective.c_str());
    {  // B: a new job continues the Full save of the edited tree (another thread count).
      JobRef job(api::job_create("hu_postflop", st));
      CHECK(job->build_from_file(full1, opts(backend, 2)).ok());
      const api::Progress p = wait_state(*job.p, api::JobState::kReady);
      CHECK(p.state == api::JobState::kReady && p.iteration == n1 && p.backend == effective);
      if (p.state != api::JobState::kReady) std::fprintf(stderr, "    build_from_file: %s\n", p.error.message.c_str());
      CHECK(log_has(*job.p, "Restored the solver state at iteration 5 (" + effective + ")"));
      CHECK(run_to(*job.p, n2));
      SolRef sol(job->solution());
      CHECK(bool(sol));
      if (sol) check_edited_tree(*sol.p, "continued");
      CHECK(job->save(b, api::SaveMode::kFull).status.ok());
    }
    {  // C: never stopped.
      JobRef job(api::job_create("hu_postflop", st));
      CHECK(build_and_run(*job.p, spot, backend, 4, n2) == effective);
      CHECK(job->save(c, api::SaveMode::kFull).status.ok());
    }
    const std::string sa = state_bytes(a), sb = state_bytes(b), sc = state_bytes(c);
    CHECK(!sa.empty());
    CHECK(sa == sb);
    CHECK(sa == sc);
    CHECK(strategy_bytes(a) == strategy_bytes(b) && strategy_bytes(a) == strategy_bytes(c));
    CHECK(section_bytes(a, "summary/root") == section_bytes(b, "summary/root"));
    // The edited tree and its key travel with every file.
    const std::string tree = section_bytes(full1, "tree");
    CHECK(tree != "<missing>");
    for (const std::string& f : {a, b, c}) {
      CHECK(section_bytes(f, "tree") == tree);
      CHECK(header_string(f, "spot_key") == chk.spot_key);
      CHECK_EQ(header_edit_count(f), size_t(4));
    }
    CHECK(parent_id(b) == header_string(full1, "solution_id"));
    if (tag == "hybrid") hybrid_full = full1;
  }
  // Across backends on the edited tree: the hybrid save continues on cpu (not bitwise, E7c rule 2).
  {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build_from_file(hybrid_full, opts("cpu", 2)).ok());
    const api::Progress p = wait_state(*job.p, api::JobState::kReady);
    CHECK(p.state == api::JobState::kReady && p.iteration == n1 && p.backend == "cpu");
    CHECK(run_to(*job.p, n2));
    SolRef sol(job->solution());
    CHECK(bool(sol));
    if (sol) check_edited_tree(*sol.p, "hybrid -> cpu");
  }
}

// (b) E7c x E8: Save As of an opened edited solution keeps the stored edited tree and its spot_key.
TEST(api_wave_b_save_as_edited_keeps_tree_and_key) {
  constexpr uint32_t n1 = 6, n2 = 10;
  const std::string spot = flop_spot(true);
  const api::SpotCheck chk = api::check_spot(spot);
  CHECK(chk.status.ok());
  // The edits are in the key, the note is not.
  CHECK(chk.spot_key != api::check_spot(flop_spot(false)).spot_key);
  CHECK(chk.spot_key == api::check_spot(flop_spot(true, false)).spot_key);

  const std::string full = tmp("sa_full.isol"), std_file = tmp("sa_std.isol");
  api::Status st;
  {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(build_and_run(*job.p, spot, "cpu", 2, n1) == "cpu");
    CHECK(job->save(full, api::SaveMode::kFull).status.ok());
    CHECK(job->save(std_file, api::SaveMode::kStandard).status.ok());
  }
  const std::string tree = section_bytes(full, "tree");
  CHECK(tree != "<missing>" && section_bytes(std_file, "tree") == tree);
  CHECK(header_string(full, "spot_key") == chk.spot_key);

  struct Case {
    std::string src;
    int32_t load;
    std::vector<api::SaveMode> modes;
  };
  const Case cases[] = {{full, api::kLoadDefault, {api::SaveMode::kStandard, api::SaveMode::kFull}},
                        {full, api::kLoadBrowseOnly, {api::SaveMode::kStandard, api::SaveMode::kFull}},
                        {std_file, api::kLoadDefault, {api::SaveMode::kStandard}}};
  int n = 0;
  std::string full_copy;
  for (const Case& cs : cases) {
    SolRef opened(api::solution_open(cs.src, cs.load, st));
    CHECK(st.ok() && bool(opened));
    if (!opened) continue;
    check_edited_tree(*opened.p, "opened");
    for (api::SaveMode m : cs.modes) {
      const std::string out = tmp("sa_copy_" + std::to_string(n++) + ".isol");
      CHECK(opened->save(out, m).status.ok());
      CHECK(section_bytes(out, "tree") == tree);
      CHECK(header_string(out, "spot_key") == chk.spot_key);
      CHECK_EQ(header_edit_count(out), size_t(4));
      CHECK(strategy_bytes(out) == strategy_bytes(cs.src));
      CHECK(parent_id(out) == header_string(cs.src, "solution_id"));
      SolRef reopened(api::solution_open(out, api::kLoadDefault, st));
      CHECK(st.ok() && bool(reopened));
      if (reopened) check_edited_tree(*reopened.p, "Save As copy");
      if (m == api::SaveMode::kFull) {
        CHECK(state_bytes(out) == state_bytes(cs.src));
        if (full_copy.empty()) full_copy = out;
      }
    }
  }
  // A Full copy of the edited tree continues exactly like the original.
  CHECK(!full_copy.empty());
  std::string continued[2];
  int i = 0;
  for (const std::string& src : {full, full_copy}) {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build_from_file(src, opts("cpu", 3)).ok());
    CHECK(wait_state(*job.p, api::JobState::kReady).iteration == n1);
    CHECK(run_to(*job.p, n2));
    continued[i] = tmp("sa_cont_" + std::to_string(i) + ".isol");
    CHECK(job->save(continued[i], api::SaveMode::kFull).status.ok());
    ++i;
  }
  CHECK(!state_bytes(continued[0]).empty() && state_bytes(continued[0]) == state_bytes(continued[1]));

  // The stored tree, not the header's spot, is what an opened file is and what Save As writes (E8 loads the
  // stored `tree` section; E7c's Save As writes the loaded tree): a file whose header spot has no edits but
  // whose stored tree is the edited one keeps the edited tree and the header's key.
  {
    const spot::HuSpot hs = spot::compile(spot);
    const ActionTree edited_tree(hs.tree);
    CpuSolverOptions co;
    co.use_isomorphism = true;
    co.num_threads = 2;
    CpuSolver solver(edited_tree, hs.board, hs.hands, co);
    solver.iterate(4);
    const api::SpotCheck plain = api::check_spot(flop_spot(false));
    const std::string stripped = tmp("sa_stripped.isol"), out = tmp("sa_stripped_copy.isol");
    solfile::StandardInput in;
    in.solver = &solver;
    in.isomorphism = true;
    in.spot_json = plain.normalized_json;
    in.spot_key = plain.spot_key;
    in.solution_id = "0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2c";
    CHECK(solfile::save_standard(stripped, in).status.ok());
    SolRef opened(api::solution_open(stripped, api::kLoadDefault, st));
    CHECK(st.ok() && bool(opened));
    if (opened) {
      check_edited_tree(*opened.p, "stripped spot");
      CHECK(opened->save(out, api::SaveMode::kStandard).status.ok());
      CHECK(section_bytes(out, "tree") == section_bytes(stripped, "tree"));
      CHECK(header_string(out, "spot_key") == plain.spot_key);
      SolRef reopened(api::solution_open(out, api::kLoadDefault, st));
      CHECK(st.ok() && bool(reopened));
      if (reopened) check_edited_tree(*reopened.p, "stripped spot, Save As copy");
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// (c) E2b x E7c x E8 on JobCore with the real HU backend
// ---------------------------------------------------------------------------------------------------------

namespace {

// Delegates to a real HuBackend; holds one batch until a query waits in the core's queue and records, at every
// check, how many queries the backend had answered.
struct SpyScript {
  std::weak_ptr<session::JobCore> core;
  int hold_batch = -1;
  std::atomic<int> batches{0}, answered{0}, value_passes{0};
  std::mutex mu;
  std::vector<int> answered_at_check;  // index: check number (every batch measures here)
};

class SpyBackend final : public session::SolveBackend {
 public:
  explicit SpyBackend(SpyScript* s) : s_(s), b_(std::make_unique<session::HuBackend>()) {}
  void build(const session::BuildRequest& req, const PhaseFn& p, const LogFn& l) override { b_->build(req, p, l); }
  std::string backend_name() const override { return b_->backend_name(); }
  uint64_t memory_bytes() const override { return b_->memory_bytes(); }
  api::Capabilities capabilities() const override { return b_->capabilities(); }
  std::string spot_json() const override { return b_->spot_json(); }
  std::string provenance_json() const override { return b_->provenance_json(); }
  void set_performance(api::Performance perf, int32_t threads) override { b_->set_performance(perf, threads); }
  int32_t threads() const override { return b_->threads(); }
  bool needs_warmup() const override { return b_->needs_warmup(); }
  void iterate(uint32_t n) override {
    if (s_->batches.fetch_add(1) == s_->hold_batch) {
      const auto t0 = std::chrono::steady_clock::now();  // bounded: a broken test must not hang
      for (;;) {
        auto c = s_->core.lock();
        if (c && c->queries_pending()) break;
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(30)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    b_->iterate(n);
  }
  uint32_t iteration() const override { return b_->iteration(); }
  api::MetricVec measure() override {
    {
      std::lock_guard lk(s_->mu);
      s_->answered_at_check.push_back(s_->answered.load());
    }
    return b_->measure();
  }
  std::string primary_metric() const override { return b_->primary_metric(); }
  void value_pass() override {
    s_->value_passes.fetch_add(1);
    b_->value_pass();
  }
  uint32_t values_iteration() const override { return b_->values_iteration(); }
  session::PathResolution resolve(const std::string& p) override { return b_->resolve(p); }
  api::NavResult navigate(const api::NodeQuery& q) override { return b_->navigate(q); }
  api::LineResult line(const std::string& p) override { return b_->line(p); }
  api::NodeView node(const api::NodeQuery& q) override {
    api::NodeView v = b_->node(q);
    s_->answered.fetch_add(1);
    return v;
  }
  api::ChanceView chance(const std::string& p) override { return b_->chance(p); }
  std::string canonical_path(const std::string& p, api::Status& out) override { return b_->canonical_path(p, out); }
  api::SaveResult save(const std::string& f, api::SaveMode m, const session::SaveContext& ctx) override {
    return b_->save(f, m, ctx);
  }

 private:
  SpyScript* s_;
  std::unique_ptr<session::HuBackend> b_;
};

bool wait_core(session::JobCore& c, api::JobState s, double seconds = 120) {
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < seconds) {
    const api::JobState x = c.state();
    if (x == s) return true;
    if (x == api::JobState::kFailed && s != api::JobState::kFailed) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

}  // namespace

TEST(api_wave_b_auto_refresh_edited_bitwise_queries_before_check) {
  constexpr uint32_t n = 12;
  constexpr int kHold = 3;  // the 4th batch (iteration 4) holds until the query waits
  const std::string spot = flop_spot(true);
  for (const char* backend : {"cpu", "hybrid"}) {
    const std::string tag = backend;
    std::string files[2];
    std::string names[2];
    for (int run = 0; run < 2; ++run) {  // 0: refresh off, quiet; 1: refresh after every batch, one query
      SpyScript s;
      s.hold_batch = run == 1 ? kHold : -1;
      session::JobCoreOptions o;
      o.fixed_batch = 1;
      o.check_every = 1;  // every batch measures: the check of batch kHold is check kHold
      api::Status st;
      auto core = session::JobCore::create(
          "hu_postflop", [&s](const std::string&, api::Status&) { return std::make_unique<SpyBackend>(&s); }, st, o);
      CHECK(st.ok() && core);
      if (!core) return;
      s.core = core;
      if (run == 1) {
        api::ValueRefreshOptions r;
        r.enabled = true;
        r.min_interval_s = 0;               // no time trigger ...
        r.min_iteration_fraction = 0.0001;  // ... any new iteration is due
        r.max_time_share = 1.0;             // never out of budget
        CHECK(core->set_value_refresh(r).ok());
      }
      CHECK(core->build(spot, opts(backend, 2)).ok());
      CHECK(wait_core(*core, api::JobState::kReady));
      names[run] = core->progress(0).backend;
      const uint64_t gen = core->generation();
      api::Targets t;
      t.target_metric = 0;
      t.max_iterations = n;
      CHECK(core->go(t).ok());
      api::NodeView answer;
      if (run == 1) {
        const auto t0 = std::chrono::steady_clock::now();
        while (s.batches.load() <= kHold && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60))
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        api::NodeQuery q;
        q.path = "X/X/D8d";  // the edited, isomorphic turn node
        q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
        q.allow_stale_values = false;  // forces a value pass in the batch drain
        const api::Code c = core->query(gen, 1, [&](session::SolveBackend& b) { answer = b.node(q); });
        CHECK(c == api::Code::kOk);
      }
      CHECK(wait_core(*core, api::JobState::kFinished));
      const api::Progress p = core->progress(0);
      CHECK_EQ(p.iteration, n);
      if (run == 1) {
        CHECK(p.auto_value_passes > 0);
        std::printf("    %s: %u automatic value passes, %d value passes in all\n", tag.c_str(), p.auto_value_passes,
                    s.value_passes.load());
        // The query was answered between the held batch's iterations and its check.
        std::lock_guard lk(s.mu);
        CHECK(s.answered_at_check.size() > size_t(kHold));
        if (s.answered_at_check.size() > size_t(kHold)) {
          CHECK_EQ(s.answered_at_check[kHold - 1], 0);
          CHECK_EQ(s.answered_at_check[kHold], 1);
        }
        // Its answer: the edited node, fresh values (the pass it forced), EQR and matchups filled.
        CHECK(answer.status.ok());
        CHECK(answer.resolved_path == "X/X/D8c" && answer.header.actions.size() == 2);
        if (answer.header.actions.size() == 2) CHECK(answer.header.actions[1].token == "B40");
        CHECK(!answer.values_stale && answer.values_iteration == uint32_t(kHold + 1));
        CHECK_EQ(answer.eqr.size(), size_t(2 * api::kNumCombos));
        CHECK_EQ(answer.matchups.size(), size_t(2 * api::kNumCombos));
      } else {
        CHECK_EQ(p.auto_value_passes, 0u);
      }
      files[run] = tmp(tag + "_refresh_" + std::to_string(run) + ".isol");
      CHECK(core->save(files[run], api::SaveMode::kFull).status.ok());
      core->close();
    }
    CHECK(names[0] == names[1]);
    if (tag == "hybrid" && names[1] != "hybrid")
      std::printf("    NOTE: no GPU here (backend %s): the hybrid case runs on cpu\n", names[1].c_str());
    CHECK(!state_bytes(files[0]).empty());
    CHECK(state_bytes(files[0]) == state_bytes(files[1]));
    CHECK(strategy_bytes(files[0]) == strategy_bytes(files[1]));
  }
}

// ---------------------------------------------------------------------------------------------------------
// E2b x E7c: a value pass forced by a query in run_batch's drain (E7c) counts toward elapsed_s / max_seconds
// ---------------------------------------------------------------------------------------------------------

namespace {

struct ClockScript {
  std::atomic<double> now{0};
  std::weak_ptr<session::JobCore> core;
  std::atomic<int> batches{0};
};

// 1 s per iteration, 5 s per value pass on an injected clock; the second batch holds until a query waits.
class ClockBackend final : public session::SolveBackend {
 public:
  explicit ClockBackend(ClockScript* s) : s_(s) {}
  void build(const session::BuildRequest&, const PhaseFn&, const LogFn&) override {}
  std::string backend_name() const override { return "fake"; }
  uint64_t memory_bytes() const override { return 0; }
  api::Capabilities capabilities() const override { return {}; }
  std::string spot_json() const override { return "{}"; }
  std::string provenance_json() const override { return "{}"; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return 1; }
  void iterate(uint32_t n) override {
    if (s_->batches.fetch_add(1) == 1) {
      const auto t0 = std::chrono::steady_clock::now();
      for (;;) {
        auto c = s_->core.lock();
        if (c && c->queries_pending()) break;
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(30)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    it_ += n;
    s_->now = s_->now.load() + double(n);
  }
  uint32_t iteration() const override { return it_; }
  api::MetricVec measure() override { return {{"exploitability_pct", 100.0 / double(it_ + 1), it_}}; }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override {
    vit_ = it_;
    s_->now = s_->now.load() + 5.0;
  }
  uint32_t values_iteration() const override { return vit_; }
  session::PathResolution resolve(const std::string&) override { return {}; }
  api::NavResult navigate(const api::NodeQuery&) override { return {}; }
  api::LineResult line(const std::string&) override { return {}; }
  api::NodeView node(const api::NodeQuery& q) override {
    if (!q.allow_stale_values && vit_ < it_) value_pass();
    return {};
  }
  api::ChanceView chance(const std::string&) override { return {}; }
  std::string canonical_path(const std::string&, api::Status&) override { return {}; }
  api::SaveResult save(const std::string&, api::SaveMode, const session::SaveContext&) override { return {}; }

 private:
  ClockScript* s_;
  uint32_t it_ = 0, vit_ = 0;
};

}  // namespace

TEST(api_wave_b_query_pass_in_batch_drain_counts_elapsed) {
  ClockScript s;
  session::JobCoreOptions o;
  o.fixed_batch = 1;
  o.check_every = 100;
  o.clock_seconds = [&s] { return s.now.load(); };
  api::Status st;
  auto core = session::JobCore::create(
      "fake", [&s](const std::string&, api::Status&) { return std::make_unique<ClockBackend>(&s); }, st, o);
  CHECK(st.ok() && core);
  if (!core) return;
  s.core = core;
  CHECK(core->build("{}", {}).ok());
  CHECK(wait_core(*core, api::JobState::kReady, 30));
  const uint64_t gen = core->generation();
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 100;
  t.max_seconds = 6.5;  // 2 iterations (2 s) + the query's pass (5 s) = 7 s
  CHECK(core->go(t).ok());
  while (s.batches.load() < 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  api::NodeQuery q;
  q.allow_stale_values = false;
  CHECK(core->query(gen, 1, [&](session::SolveBackend& b) { (void)b.node(q); }) == api::Code::kOk);
  CHECK(wait_core(*core, api::JobState::kFinished, 30));
  const api::Progress p = core->progress(UINT64_MAX);
  core->close();
  // The query arrived during batch 2 and was answered in that batch's drain: its pass ends the run at once.
  CHECK(p.stop_reason == "max seconds");
  CHECK_EQ(p.iteration, 2u);
  CHECK_NEAR(p.elapsed_s, 7.0, 1e-9);
}

// (d) E2b x E8 x E7c: real frequency and EQR on an opened Full file of the edited tree after continuing.
TEST(api_wave_b_real_freq_eqr_opened_continued_edited) {
  constexpr uint32_t n1 = 5, n2 = 12;
  const std::string spot = flop_spot(true);
  const std::string f1 = tmp("rf_n1.isol"), cont = tmp("rf_cont.isol"), never = tmp("rf_never.isol");
  api::Status st;
  {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(build_and_run(*job.p, spot, "cpu", 2, n1) == "cpu");
    CHECK(job->save(f1, api::SaveMode::kFull).status.ok());
  }
  {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build_from_file(f1, opts("cpu", 3)).ok());
    CHECK(wait_state(*job.p, api::JobState::kReady).iteration == n1);
    CHECK(run_to(*job.p, n2));
    CHECK(job->save(cont, api::SaveMode::kFull).status.ok());
  }
  {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(build_and_run(*job.p, spot, "cpu", 2, n2) == "cpu");
    CHECK(job->save(never, api::SaveMode::kFull).status.ok());
  }
  CHECK(state_bytes(cont) == state_bytes(never));

  SolRef a(api::solution_open(cont, api::kLoadDefault, st));
  CHECK(st.ok() && bool(a));
  SolRef b(api::solution_open(cont, api::kLoadBrowseOnly, st));
  CHECK(st.ok() && bool(b));
  SolRef c(api::solution_open(never, api::kLoadDefault, st));
  CHECK(st.ok() && bool(c));
  if (!a || !b || !c) return;
  check_edited_tree(*a.p, "opened continued");

  constexpr size_t C = size_t(api::kNumCombos);
  const uint32_t fields =
      api::kStrategy | api::kReach | api::kValues | api::kActionValues | api::kEquity | api::kMatchups;
  int decisions = 0;
  for (const char* path : {"-", "X", "B40", "X/X", "X/X/D8c", "X/X/D8d", "X/X/D8c/B40", "X/X/D8c/X/X/D4h"}) {
    api::NodeQuery q;
    q.path = path;
    q.fields = fields;
    const api::NodeView v = a->node(q), vb = b->node(q), vc = c->node(q);
    CHECK(v.status.ok() && vb.status.ok() && vc.status.ok());
    if (!v.status.ok()) {
      std::fprintf(stderr, "    %s: %s\n", path, v.status.message.c_str());
      continue;
    }
    // Opened files evaluate at open: fresh values, so EQR is filled (E2b's rule).
    CHECK(!v.values_stale);
    CHECK_EQ(v.matchups.size(), 2 * C);
    CHECK_EQ(v.eqr.size(), 2 * C);
    CHECK_EQ(v.seat_eqr.size(), size_t(2));
    const double pot = double(v.header.pot);
    if (v.seat_ev.size() == 2 && v.seat_eqr.size() == 2 && v.seat_ev[0] + v.seat_ev[1] > 0)
      CHECK_NEAR(v.seat_equity[0] * v.seat_eqr[0] + v.seat_equity[1] * v.seat_eqr[1], 1.0, 1e-3);
    if (v.header.kind == api::NodeKind::kDecision) {
      ++decisions;
      const size_t A = v.header.actions.size();
      const int actor = v.header.actor;
      CHECK_EQ(v.action_freq_real.size(), A);
      // The UI's recomputation from reach x matchups x strategy, and the EV identity.
      double den = 0, sum = 0, ev = 0;
      std::vector<double> num(A, 0.0);
      for (size_t cc = 0; cc < C; ++cc) {
        const double w = double(v.reach[size_t(actor) * C + cc]) * double(v.matchups[size_t(actor) * C + cc]);
        den += w;
        for (size_t x = 0; x < A; ++x) num[x] += w * double(v.strategy[x * C + cc]);
      }
      for (size_t x = 0; x < A && x < v.action_freq_real.size(); ++x) {
        CHECK_NEAR(v.action_freq_real[x], den > 0 ? num[x] / den : 0.0, 1e-5);
        sum += v.action_freq_real[x];
        if (x < v.action_ev_avg.size()) ev += v.action_freq_real[x] * v.action_ev_avg[x];
      }
      CHECK_NEAR(sum, 1.0, 1e-6);
      CHECK_NEAR(ev, v.seat_ev[size_t(actor)], 1e-3 * pot);
    }
    // The continued file answers exactly like the never-stopped one; a browse-only open like a default one.
    for (const api::NodeView* o : {&vb, &vc}) {
      CHECK(o->matchups == v.matchups && o->action_freq_real == v.action_freq_real);
      CHECK(o->eqr == v.eqr && o->seat_eqr == v.seat_eqr && o->seat_ev == v.seat_ev);
    }
  }
  CHECK(decisions >= 6);
}
