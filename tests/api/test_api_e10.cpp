// E10 (gui_contracts.md §4.13, docs/design/v02_e10.md): node locking through gs::api.
// - Job::check_locks / apply_locks / clear_locks / get_locks / set_locks on gs.locks/1 documents: the locked
//   strategy reads back exactly, the C8 states (kBusy while running), malformed documents with JSON pointers.
// - The lock-aware stop rule: per-seat best-response gains (gain_pct_seat<i>) and Targets::target_seat.
// - Isomorphism conflicts: specific-card locks on a card solved together with others, all-runouts locks that
//   differ between isomorphic runouts; the rebuild offer and its memory delta; "apply_to_class".
// - Full save and continue: the locks section, restored by build_from_file, bitwise like the job that went on.
// - adjust_lock_strategy (Pio 2.0 slider semantics) on a hand-made example.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gsol/gsol.hpp"

using namespace gs;
namespace fs = std::filesystem;

namespace {

// A small turn spot: Ks7s2s5h (clubs and diamonds interchangeable: isomorphic rivers), one bet size per street.
const char* kTurn =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":300},{"id":"BTN","role":"IP","stack":300}],)"
    R"("start":{"street":"turn","board":"Ks7s2s5h","pot":100},)"
    R"("ranges":{"BB":"AA,KK,AK,KQs,T9s,A5s,87s,65s,QQ","BTN":"QQ-99,AQ,KJs,76s,A5s,JTs,KQ"},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"turn":[{"seat":"BB","bet":"75","raise":""},)"
    R"({"seat":"BTN","bet":"75","raise":""}],"river":[{"seat":"BB","bet":"75","raise":""},)"
    R"({"seat":"BTN","bet":"75","raise":""}]}}})";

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

api::EngineOptions opts(const char* backend, bool iso, int threads = 2) {
  api::EngineOptions o;
  o.threads = threads;
  o.engine_json = std::string(R"({"backend":")") + backend + R"(","isomorphism":)" + (iso ? "true" : "false") + "}";
  return o;
}

// A per-process folder, removed at exit (another worktree may run the same tests at the same time).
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
  static const ScopedTempDir d("gpusolver_e10");
  return (d.dir / name).string();
}

bool run_to(api::Job& j, uint32_t iterations) {
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  if (!j.go(t).ok()) return false;
  const api::Progress p = wait_state(j, api::JobState::kFinished);
  return p.state == api::JobState::kFinished && p.iteration == iterations;
}

void build(api::Job& j, const char* backend, bool iso) {
  CHECK(j.build(kTurn, opts(backend, iso)).ok());
  CHECK(wait_state(j, api::JobState::kReady).state == api::JobState::kReady);
}

const api::Metric* metric(const api::Progress& p, const std::string& id) {
  for (const api::Metric& m : p.metrics)
    if (m.id == id) return &m;
  return nullptr;
}

// A gs.locks/1 document with one lock: every combo plays action `pure` (or, pure < 0, the rows given).
std::string row_json(const std::vector<float>& r) {
  std::string o = "[";
  char buf[32];
  for (size_t c = 0; c < r.size(); ++c) {
    std::snprintf(buf, sizeof buf, "%s%.9g", c ? "," : "", double(r[c]));
    o += buf;
  }
  return o + "]";
}
std::string lock_entry(const std::string& path, const std::vector<std::vector<float>>& rows, bool all_runouts = false,
                       const std::string& extra = "") {
  std::string o = R"({"path":")" + path + R"(","all_runouts":)" + (all_runouts ? "true" : "false") + extra +
                  R"(,"strategy":[)";
  for (size_t a = 0; a < rows.size(); ++a) o += (a ? "," : "") + row_json(rows[a]);
  return o + "]}";
}
std::string doc(const std::vector<std::string>& entries, const char* iso = nullptr) {
  std::string o = R"({"schema":"gs.locks/1",)";
  if (iso) o += std::string(R"("isomorphism":")") + iso + R"(",)";
  o += R"("locks":[)";
  for (size_t i = 0; i < entries.size(); ++i) o += (i ? "," : "") + entries[i];
  return o + "]}";
}
std::vector<std::vector<float>> pure_rows(int k, int a) {
  std::vector<std::vector<float>> rows(size_t(k), std::vector<float>(size_t(kNumCombos), 0.f));
  for (int c = 0; c < kNumCombos; ++c) rows[size_t(a)][size_t(c)] = 1.f;
  return rows;
}
int action_index(const api::NodeView& v, api::ActionKind kind) {
  for (size_t a = 0; a < v.header.actions.size(); ++a)
    if (v.header.actions[a].kind == kind) return int(a);
  return -1;
}

}  // namespace

TEST(api_e10_engine_reports_node_locking) {
  const api::EngineInfoVec e = api::engines();
  CHECK(!e.empty() && e[0].caps.node_locking);
  bool g0 = false, g1 = false;
  for (const api::MetricDef& m : e[0].metrics) {
    g0 = g0 || m.id == "gain_pct_seat0";
    g1 = g1 || m.id == "gain_pct_seat1";
  }
  CHECK(g0 && g1);
}

TEST(api_e10_lock_root_and_read_back) {
  // OOP's turn root locked to bet with every combo (cpu and hybrid): the strategy reads back exactly after a
  // solve; the metrics carry the per-seat gains; get_locks returns the normalized document; clear_locks drops it;
  // changing locks while running is kBusy.
  for (const char* backend : {"cpu", "hybrid"}) {
    api::Status st;
    JobRef job(api::job_create("hu_postflop", st));
    build(*job.p, backend, true);
    SolRef sol(job->solution());
    CHECK(bool(sol));
    api::NodeQuery q;
    q.path = "-";
    const api::NodeView root0 = sol->node(q);
    CHECK(root0.status.ok());
    const int k = int(root0.header.actions.size());
    const int bet = action_index(root0, api::ActionKind::kBet);
    CHECK(k >= 2 && bet >= 0);
    const std::string d = doc({lock_entry("-", pure_rows(k, bet))});
    const api::LockResult chk = job->check_locks(d);
    CHECK(chk.status.ok());
    CHECK(!chk.applied && chk.locks == 1 && chk.instances == 1 && chk.rows > 0);
    CHECK(job->get_locks().empty());
    const api::LockResult r = job->apply_locks(d);
    CHECK(r.status.ok() && r.applied && r.rows == chk.rows);
    CHECK(!job->get_locks().empty() && job->get_locks().find("gs.locks/1") != std::string::npos);
    CHECK(run_to(*job.p, 40));
    const api::NodeView root = sol->node(q);
    double worst = 0;
    for (int c = 0; c < kNumCombos; ++c) {
      if (!root.present.empty() && !root.present[size_t(c)]) continue;
      if (root.reach[size_t(c)] <= 0) continue;
      for (int a = 0; a < k; ++a)
        worst = std::max(worst, std::fabs(double(root.strategy[size_t(a) * kNumCombos + size_t(c)]) - (a == bet ? 1.0 : 0.0)));
    }
    const api::Progress p = job->progress(UINT64_MAX);
    const api::Metric* g0 = metric(p, "gain_pct_seat0");
    const api::Metric* g1 = metric(p, "gain_pct_seat1");
    const api::Metric* ex = metric(p, "exploitability_pct");
    std::printf("    %s: locked rows %lld, |strategy - lock| %.1e; expl %.3f%%, gains %.3f%% / %.3f%%\n", backend,
                (long long)r.rows, worst, ex ? ex->value : -1, g0 ? g0->value : -1, g1 ? g1->value : -1);
    CHECK(worst == 0);
    CHECK(g0 && g1 && ex);
    if (g0 && g1 && ex) CHECK(std::fabs(0.5 * (g0->value + g1->value) - ex->value) < 1e-6 * std::max(1.0, ex->value));
    // While running: kBusy (the run owns the solver), checking is fine.
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 1000000;
    CHECK(job->go(t).ok());
    CHECK(job->apply_locks(d).status.code == api::Code::kBusy);
    CHECK(job->clear_locks().code == api::Code::kBusy);
    CHECK(job->stop().ok() || job->progress(UINT64_MAX).state == api::JobState::kStopped);
    CHECK(wait_state(*job.p, api::JobState::kStopped).state == api::JobState::kStopped);
    // Clearing: the gains disappear from the metrics (an unraked unlocked solve measures one best response).
    CHECK(job->clear_locks().ok());
    CHECK(job->get_locks().empty());
    CHECK(metric(job->progress(UINT64_MAX), "gain_pct_seat0") == nullptr);
    CHECK(job->set_locks(d).ok());  // set_locks == apply_locks(...).status
    CHECK(!job->get_locks().empty());
  }
}

TEST(api_e10_malformed_documents) {
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  CHECK(job->check_locks(doc({})).status.code == api::Code::kInvalidArgument);  // no tree yet
  build(*job.p, "cpu", false);
  const std::vector<float> one(size_t(kNumCombos), 1.f);
  struct Bad {
    std::string text;
    api::Code code;
    std::string location;
  } bad[] = {
      {"{", api::Code::kInvalidArgument, ""},
      {R"({"schema":"gs.locks/2","locks":[]})", api::Code::kInvalidArgument, "/schema"},
      {R"({"schema":"gs.locks/1"})", api::Code::kInvalidArgument, "/locks"},
      {R"({"schema":"gs.locks/1","isomorphism":"maybe","locks":[]})", api::Code::kInvalidArgument, "/isomorphism"},
      {doc({lock_entry("-", {one})}), api::Code::kInvalidArgument, "/locks/0/strategy"},          // 1 row, k > 1
      {doc({lock_entry("X/B999", {one, one})}), api::Code::kNotFound, "/locks/0/path"},  // no such action
      {doc({lock_entry("-", {one, one}, false, R"(,"actions":["F","C"])")}), api::Code::kInvalidArgument,
       "/locks/0/actions"},
      {doc({R"({"path":"-","strategy":[[1,2]]})"}), api::Code::kInvalidArgument, "/locks/0/strategy/0"},
  };
  for (const Bad& b : bad) {
    const api::LockResult r = job->apply_locks(b.text);
    if (r.status.code != b.code || r.status.location != b.location)
      std::printf("    %s -> %d %s (%s)\n", b.text.substr(0, 60).c_str(), int(r.status.code), r.status.location.c_str(),
                  r.status.message.c_str());
    CHECK(r.status.code == b.code);
    CHECK(r.status.location == b.location);
    CHECK(!r.applied);
  }
  CHECK(job->get_locks().empty());
  // A combo that is locked must have frequency: all-zero rows are simply not locked; negative values are refused.
  std::vector<float> neg = one;
  neg[100] = -1;
  CHECK(job->apply_locks(doc({lock_entry("-", {one, neg})})).status.location == "/locks/0/strategy/1/100");
  // Values the solver stores as float: one above FLT_MAX (finite as a double) is refused at its own pointer, and
  // so is a combo whose row sum overflows float (in action order: at the action where it does). check_locks
  // makes the same checks as apply_locks (it used to accept both, and apply refused them without a location).
  // Combo 549 of the second row is 1e39 (not a float): the document text is written by hand.
  std::string row1 = "[";
  for (int c = 0; c < kNumCombos; ++c) row1 += std::string(c ? "," : "") + (c == 549 ? "1e39" : "1");
  row1 += "]";
  const std::string huge =
      R"({"schema":"gs.locks/1","locks":[{"path":"-","strategy":[)" + row_json(one) + "," + row1 + "]}]}";
  std::vector<float> near = one, near2 = one;
  near[200] = 3e38f;
  near2[200] = 3e38f;
  const std::string overflow = doc({lock_entry("-", {near, near2})});
  for (const bool apply : {false, true}) {
    const api::LockResult a = apply ? job->apply_locks(huge) : job->check_locks(huge);
    CHECK(a.status.code == api::Code::kInvalidArgument);
    CHECK(a.status.location == "/locks/0/strategy/1/549");
    const api::LockResult b = apply ? job->apply_locks(overflow) : job->check_locks(overflow);
    CHECK(b.status.code == api::Code::kInvalidArgument);
    CHECK(b.status.location == "/locks/0/strategy/1/200");
    CHECK(!a.applied && !b.applied);
  }
  // 3e38 alone stays finite: accepted (normalized to 1 against the other action's 1).
  CHECK(job->check_locks(doc({lock_entry("-", {near, one})})).status.ok());
  CHECK(job->get_locks().empty());
}

TEST(api_e10_check_locks_reports_all_failing_locks) {
  // Open issue 13: check_locks / apply_locks report every failing lock in document order, each with its JSON
  // pointer, rather than stopping at the first error (mixing parse-time and tree-resolution errors alongside
  // valid locks).
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  build(*job.p, "cpu", false);
  const std::vector<float> one(size_t(kNumCombos), 1.f);
  std::vector<float> neg = one;
  neg[42] = -1.f;
  // Lock 0: wrong row count (/locks/0/strategy)
  // Lock 1: valid lock at root (not reported in errors)
  // Lock 2: unknown path (/locks/2/path, kNotFound)
  // Lock 3: malformed strategy value (/locks/3/strategy/1/42, kInvalidArgument)
  // Lock 4: wrong actions guard (/locks/4/actions, kInvalidArgument)
  const std::string mixed = doc({
      lock_entry("-", {one}),
      lock_entry("-", {one, one}),
      lock_entry("X/B999", {one, one}),
      lock_entry("-", {one, neg}),
      lock_entry("-", {one, one}, false, R"(,"actions":["F","C"])"),
  });
  for (const bool apply : {false, true}) {
    const api::LockResult r = apply ? job->apply_locks(mixed) : job->check_locks(mixed);
    CHECK(!r.applied);
    CHECK_EQ(r.locks, 5);
    CHECK(r.status.code == api::Code::kInvalidArgument);
    CHECK(r.status.location == "/locks/0/strategy");
    CHECK_EQ(r.errors.size(), size_t(4));
    if (r.errors.size() == 4) {
      CHECK_EQ(r.errors[0].lock, 0);
      CHECK(r.errors[0].status.code == api::Code::kInvalidArgument);
      CHECK(r.errors[0].status.location == "/locks/0/strategy");
      CHECK_EQ(r.errors[1].lock, 2);
      CHECK(r.errors[1].status.code == api::Code::kNotFound);
      CHECK(r.errors[1].status.location == "/locks/2/path");
      CHECK_EQ(r.errors[2].lock, 3);
      CHECK(r.errors[2].status.code == api::Code::kInvalidArgument);
      CHECK(r.errors[2].status.location == "/locks/3/strategy/1/42");
      CHECK_EQ(r.errors[3].lock, 4);
      CHECK(r.errors[3].status.code == api::Code::kInvalidArgument);
      CHECK(r.errors[3].status.location == "/locks/4/actions");
    }
  }
  CHECK(job->get_locks().empty());
}

TEST(api_e10_isomorphism_conflicts) {
  // Ks7s2s5h: river clubs and diamonds are solved together. "X/X/D3c" locks the instance that 3d shares.
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  build(*job.p, "cpu", true);
  SolRef sol(job->solution());
  api::NodeQuery q;
  q.path = "X/X/D3c";
  const api::NodeView v = sol->node(q);
  CHECK(v.status.ok());
  const int k = int(v.header.actions.size());
  const std::string specific = doc({lock_entry("X/X/D3c", pure_rows(k, 0))});
  api::LockResult r = job->check_locks(specific);
  std::printf("    specific: %s; %zu conflict(s)%s; arena %llu -> %llu bytes without isomorphism\n",
              r.status.message.c_str(), r.conflicts.size(),
              r.conflicts.empty() ? "" : (" [" + r.conflicts[0].reason + "]").c_str(),
              (unsigned long long)r.bytes, (unsigned long long)r.bytes_without_isomorphism);
  CHECK(r.status.code == api::Code::kInvalidArgument);
  CHECK_EQ(r.conflicts.size(), size_t(1));
  if (!r.conflicts.empty()) {
    CHECK_EQ(r.conflicts[0].lock, 0);
    CHECK(r.conflicts[0].runouts == api::StringVec{"3d"});
    CHECK(r.conflicts[0].path == "X/X/D3c");
  }
  CHECK(r.rebuild_offer);
  CHECK(r.bytes_without_isomorphism > r.bytes && r.bytes > 0);
  CHECK(!job->apply_locks(specific).applied);
  CHECK(job->get_locks().empty());
  // apply_to_class: applied, the conflict still reported; 3d plays the lock too (suit-permuted).
  const std::string cls = doc({lock_entry("X/X/D3c", pure_rows(k, 0))}, "apply_to_class");
  r = job->apply_locks(cls);
  CHECK(r.status.ok() && r.applied && r.conflicts.size() == 1);
  // A turn-card-free lock (the turn root) has no conflict; neither has a suit-symmetric all-runouts lock.
  CHECK(job->check_locks(doc({lock_entry("X/X/D*", pure_rows(k, 0), true)})).status.ok());
  CHECK(job->check_locks(doc({lock_entry("X/X/D*", pure_rows(k, 0), true)})).conflicts.empty());
  // An all-runouts lock that treats clubs and diamonds differently: a conflict without runouts.
  std::vector<std::vector<float>> asym = pure_rows(k, 0);
  for (int c = 0; c < kNumCombos; ++c) {
    const Hole h = combo_hole(c);
    if (suit_of(h.c1) == 0 || suit_of(h.c2) == 0) {  // a club: the other action
      asym[0][size_t(c)] = 0;
      asym[size_t(k - 1)][size_t(c)] = 1;
    }
  }
  r = job->check_locks(doc({lock_entry("X/X/D*", asym, true)}));
  CHECK(r.status.code == api::Code::kInvalidArgument && r.conflicts.size() == 1 && r.rebuild_offer);
  if (!r.conflicts.empty()) CHECK(r.conflicts[0].runouts.empty());
  // Without isomorphism nothing conflicts.
  JobRef plain(api::job_create("hu_postflop", st));
  build(*plain.p, "cpu", false);
  r = plain->check_locks(specific);
  CHECK(r.status.ok() && r.conflicts.empty() && !r.rebuild_offer);
  r = plain->check_locks(doc({lock_entry("X/X/D*", asym, true)}));
  CHECK(r.status.ok() && r.conflicts.empty());
  CHECK(r.instances > 40);  // every river card below X/X
}

TEST(api_e10_full_save_and_continue_keep_locks) {
  // A locked job saved Full at n1 and continued by build_from_file equals the job that went on (bitwise state),
  // and keeps its locks (the locks section; get_locks; Solution::locks_json of the opened file; Save As).
  constexpr uint32_t n1 = 6, n2 = 14;
  const std::string f1 = tmp("lk_n1.isol"), a = tmp("lk_a.isol"), b = tmp("lk_b.isol"), c = tmp("lk_c.isol");
  api::Status st;
  std::string lock_doc;
  for (const char* backend : {"cpu", "hybrid"}) {
    {
      JobRef job(api::job_create("hu_postflop", st));
      build(*job.p, backend, true);
      SolRef sol(job->solution());
      api::NodeQuery q;
      q.path = "-";
      const int k = int(sol->node(q).header.actions.size());
      // The root (every combo) and every river decision after X/X on every runout (all_runouts), mixed rows.
      std::vector<std::vector<float>> mixed = pure_rows(k, 0);
      for (int cc = 0; cc < kNumCombos; ++cc) mixed[size_t(k - 1)][size_t(cc)] = 0.25f;
      api::NodeQuery qr;
      qr.path = "X/X/D3c";
      const int kr = int(sol->node(qr).header.actions.size());
      std::vector<std::vector<float>> rv(size_t(kr), std::vector<float>(size_t(kNumCombos), 1.f));
      const std::string d = doc({lock_entry("-", mixed), lock_entry("X/X/D*", rv, true)});
      CHECK(job->apply_locks(d).applied);
      lock_doc = job->get_locks();
      CHECK(run_to(*job.p, n1));
      CHECK(job->save(f1, api::SaveMode::kFull).status.ok());
      CHECK(run_to(*job.p, n2));
      CHECK(job->save(a, api::SaveMode::kFull).status.ok());
    }
    {
      JobRef job(api::job_create("hu_postflop", st));
      api::EngineOptions o = opts(backend, true);
      CHECK(job->build_from_file(f1, o).ok());
      const api::Progress p = wait_state(*job.p, api::JobState::kReady);
      CHECK(p.state == api::JobState::kReady && p.iteration == n1);
      bool restored = false;
      for (const std::string& l : job->progress(0).log) restored = restored || l.rfind("Restored 2 node lock(s)", 0) == 0;
      CHECK(restored);
      CHECK(job->get_locks() == lock_doc);
      CHECK(run_to(*job.p, n2));
      CHECK(job->save(b, api::SaveMode::kFull).status.ok());
    }
    auto section = [](const std::string& f, const std::string& n) {
      const solfile::FileInfo fi = solfile::read_info(f);
      const solfile::SectionRef* s = fi.find(n);
      return s ? solfile::read_section(fi, *s) : std::string("<missing>");
    };
    bool same = true;
    for (const char* n : {"state/turn", "state/river", "strategy/river"}) same = same && section(a, n) == section(b, n);
    std::printf("    %s: continued locked solve == uninterrupted (state, strategies) bitwise: %d\n", backend, int(same));
    CHECK(same);
    CHECK(section(f1, "locks") == lock_doc);
    CHECK(section(b, "locks") == lock_doc);
    // The opened file reports its locks and keeps them on Save As.
    SolRef opened(api::solution_open(b, api::kLoadDefault, st));
    CHECK(bool(opened));
    if (opened) {
      CHECK(opened->locks_json() == lock_doc);
      CHECK(opened->save(c, api::SaveMode::kStandard).status.ok());
      CHECK(section(c, "locks") == lock_doc);
    }
  }
}

TEST(api_e10_stop_on_one_seat_gain) {
  // Targets::target_seat: a locked solve stops when the unlocked seat's gain reaches the target.
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  build(*job.p, "cpu", true);
  SolRef sol(job->solution());
  api::NodeQuery q;
  q.path = "-";
  const int k = int(sol->node(q).header.actions.size());
  CHECK(job->apply_locks(doc({lock_entry("-", pure_rows(k, 0))})).applied);  // OOP checks everything
  api::Targets t;
  t.target_metric = 0.5;
  t.target_seat = 1;
  t.max_iterations = 3000;
  CHECK(job->go(t).ok());
  const api::Progress p = wait_state(*job.p, api::JobState::kFinished);
  const api::Metric* g1 = metric(p, "gain_pct_seat1");
  bool reached = false;
  for (const std::string& l : job->progress(0).log) reached = reached || l.find("accuracy reached") != std::string::npos;
  std::printf("    stopped at iteration %u, IP gain %.3f%% pot\n", p.iteration, g1 ? g1->value : -1);
  CHECK(p.state == api::JobState::kFinished);
  CHECK(g1 && g1->value <= 0.5);
  CHECK(reached);
}

TEST(api_e10_adjust_lock_strategy) {
  // Three combos (weights 1, 1, 2) that all bet; betting is worth 10 / 4 / 7 chips more than checking, so moving
  // a combo from bet to check loses that much.
  api::LockAdjust in;
  in.strategy.assign(2 * size_t(kNumCombos), 0.f);
  in.action_ev.assign(2 * size_t(kNumCombos), 0.f);
  in.weights.assign(size_t(kNumCombos), 0.f);
  const int cs[3] = {10, 20, 30};
  const float w[3] = {1, 1, 2}, evb[3] = {10, 4, 7};
  for (int i = 0; i < 3; ++i) {
    in.weights[size_t(cs[i])] = w[i];
    in.strategy[size_t(kNumCombos) + size_t(cs[i])] = 1.f;  // all bet
    in.action_ev[size_t(kNumCombos) + size_t(cs[i])] = evb[i];
  }
  // Check frequency 0 -> 25%: one combo-weight moves; the smallest loss is combo 20 (4 chips, weight 1 = 25%).
  in.target = {0.25f, 0.75f};
  api::LockAdjustResult r = api::adjust_lock_strategy(in);
  CHECK(r.status.ok());
  CHECK_NEAR(r.strategy[size_t(cs[1])], 1.0, 1e-6);
  CHECK_NEAR(r.strategy[size_t(cs[0])], 0.0, 1e-6);
  CHECK_NEAR(r.strategy[size_t(cs[2])], 0.0, 1e-6);
  CHECK_NEAR(r.achieved[0], 0.25, 1e-6);
  CHECK_NEAR(r.ev_loss, 4.0 * 1 / 4, 1e-6);
  // 50%: combo 20 (25%) then half of combo 30 (weight 2: 25% of 50%), loss 7.
  in.target = {0.5f, 0.5f};
  r = api::adjust_lock_strategy(in);
  CHECK_NEAR(r.strategy[size_t(cs[1])], 1.0, 1e-6);
  CHECK_NEAR(r.strategy[size_t(cs[2])], 0.5, 1e-6);
  CHECK_NEAR(r.strategy[size_t(cs[0])], 0.0, 1e-6);
  CHECK_NEAR(r.ev_loss, (4.0 + 7.0) / 4, 1e-6);
  // A mixing threshold of 3.5 chips groups 4 and 7: they move together, proportionally (weights 1 and 2 -> the
  // same fraction of each): 50% of 4 weight = 2 = f x 3, f = 2/3.
  in.mixing_threshold = 3.5;
  r = api::adjust_lock_strategy(in);
  CHECK_NEAR(r.strategy[size_t(cs[1])], 2.0 / 3, 1e-6);
  CHECK_NEAR(r.strategy[size_t(cs[2])], 2.0 / 3, 1e-6);
  CHECK_NEAR(r.strategy[size_t(cs[0])], 0.0, 1e-6);
  CHECK_NEAR(r.achieved[0], 0.5, 1e-6);
  // Without EVs: proportional over the selection.
  in.action_ev.clear();
  in.mixing_threshold = 0;
  r = api::adjust_lock_strategy(in);
  for (int i = 0; i < 3; ++i) CHECK_NEAR(r.strategy[size_t(cs[i])], 0.5, 1e-6);
  // Selection: only combo 30; don't-touch keeps an action fixed.
  in.selected.assign(size_t(kNumCombos), 0);
  in.selected[size_t(cs[2])] = 1;
  in.target = {1.f, 0.f};
  r = api::adjust_lock_strategy(in);
  CHECK_NEAR(r.strategy[size_t(cs[2])], 1.0, 1e-6);
  CHECK_NEAR(r.strategy[size_t(cs[0])], 0.0, 1e-6);  // unselected: unchanged
  in.dont_touch = {0, 1};  // bet is held: check cannot gain anything
  r = api::adjust_lock_strategy(in);
  CHECK(r.status.ok());
  CHECK_NEAR(r.strategy[size_t(cs[2])], 0.0, 1e-6);
  CHECK_NEAR(r.achieved[1], 1.0, 1e-6);
  in.target = {0.f};
  CHECK(api::adjust_lock_strategy(in).status.code == api::Code::kInvalidArgument);  // wrong k
  CHECK(r.ev_gain == 0);  // every move above gave EV up
}

TEST(api_e10_adjust_lock_strategy_reports_gains_apart) {
  // A move towards a higher-EV action wins EV: ev_loss stays >= 0 (what is given up) and ev_gain reports the win.
  // One combo (weight 1) bets 100%; checking is worth 5, betting 0; target check 100%.
  api::LockAdjust in;
  in.strategy.assign(2 * size_t(kNumCombos), 0.f);
  in.action_ev.assign(2 * size_t(kNumCombos), 0.f);
  in.weights.assign(size_t(kNumCombos), 0.f);
  in.weights[7] = 1;
  in.strategy[size_t(kNumCombos) + 7] = 1.f;  // bet
  in.action_ev[7] = 5.f;                      // check EV
  in.target = {1.f, 0.f};
  api::LockAdjustResult r = api::adjust_lock_strategy(in);
  CHECK(r.status.ok());
  CHECK_NEAR(r.strategy[7], 1.0, 1e-9);
  CHECK_EQ(r.ev_loss, 0.0);
  CHECK_NEAR(r.ev_gain, 5.0, 1e-9);
  // Mixed: two combos (weights 1 and 1) bet; combo 7 gains 5 by checking, combo 8 loses 3. Target check 100%:
  // both move; the means over the selection (weight 2) are 3/2 given up and 5/2 won.
  in.weights[8] = 1;
  in.strategy[size_t(kNumCombos) + 8] = 1.f;
  in.action_ev[size_t(kNumCombos) + 8] = 3.f;  // bet EV of combo 8
  r = api::adjust_lock_strategy(in);
  CHECK(r.status.ok());
  CHECK_NEAR(r.ev_loss, 1.5, 1e-9);
  CHECK_NEAR(r.ev_gain, 2.5, 1e-9);
}

TEST(api_e10b_unlocked_strategy_sets_once_and_evolves) {
  // E10b: "lock": false writes rows once into the strategy without locking them. Values right after applying equal
  // the values of the set strategy; get_locks() and saved files do not keep lock:false entries; after further
  // iterations the node evolves; Full save + continue is bitwise identical on cpu and hybrid.
  for (const char* backend : {"cpu", "hybrid"}) {
    // 1. Compare values right after lock:false against an identical solver locked with lock:true at the same state.
    api::Status st;
    JobRef job_u(api::job_create("hu_postflop", st));
    JobRef job_l(api::job_create("hu_postflop", st));
    CHECK(st.ok() && bool(job_u) && bool(job_l));
    build(*job_u.p, backend, true);
    build(*job_l.p, backend, true);
    CHECK(run_to(*job_u.p, 10));
    CHECK(run_to(*job_l.p, 10));

    SolRef sol_u(job_u->solution()), sol_l(job_l->solution());
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kStrategy | api::kValues | api::kReach;
    const api::NodeView before = sol_u->node(q);
    CHECK(before.status.ok());
    const int k = int(before.header.actions.size());
    const int bet = action_index(before, api::ActionKind::kBet);
    CHECK(k >= 2 && bet >= 0);

    // Malformed "lock" field must fail at /locks/0/lock.
    const std::string bad_lock = doc({lock_entry("-", pure_rows(k, bet), false, R"(,"lock":"yes")")});
    const api::LockResult bad_r = job_u->check_locks(bad_lock);
    CHECK(bad_r.status.code == api::Code::kInvalidArgument);
    CHECK(bad_r.status.location == "/locks/0/lock");

    const std::string d_unlocked = doc({lock_entry("-", pure_rows(k, bet), false, R"(,"lock":false)")});
    const std::string d_locked = doc({lock_entry("-", pure_rows(k, bet), false, R"(,"lock":true)")});
    const api::LockResult chk = job_u->check_locks(d_unlocked);
    CHECK(chk.status.ok() && !chk.applied && chk.locks == 1 && chk.instances == 1);
    CHECK_EQ(chk.rows, int64_t(0));
    CHECK(chk.unlocked_rows > 0);

    const api::LockResult app_u = job_u->apply_locks(d_unlocked);
    const api::LockResult app_l = job_l->apply_locks(d_locked);
    CHECK(app_u.status.ok() && app_u.applied && app_u.rows == 0 && app_u.unlocked_rows == chk.unlocked_rows);
    CHECK(app_l.status.ok() && app_l.applied && app_l.rows == chk.unlocked_rows && app_l.unlocked_rows == 0);
    CHECK(job_u->get_locks().empty());  // lock:false is NOT kept as a lock

    // Immediately after applying: strategy and values match the set strategy exactly.
    const api::NodeView vu0 = sol_u->node(q);
    const api::NodeView vl0 = sol_l->node(q);
    CHECK(vu0.status.ok() && vl0.status.ok());
    double worst_strat = 0;
    for (int c = 0; c < kNumCombos; ++c) {
      if (!vu0.present.empty() && !vu0.present[size_t(c)]) continue;
      if (vu0.reach[size_t(c)] <= 0) continue;
      for (int a = 0; a < k; ++a)
        worst_strat = std::max(worst_strat,
                               std::fabs(double(vu0.strategy[size_t(a) * kNumCombos + size_t(c)]) - (a == bet ? 1.0 : 0.0)));
    }
    CHECK(worst_strat == 0.0);
    CHECK_EQ(vu0.seat_ev.size(), size_t(2));
    CHECK_NEAR(vu0.seat_ev[0], vl0.seat_ev[0], 1e-6);
    CHECK_NEAR(vu0.seat_ev[1], vl0.seat_ev[1], 1e-6);

    // Saved file right after lock:false must have no "locks" section.
    const std::string f0 = tmp(std::string("e10b_u0_") + backend + ".isol");
    CHECK(job_u->save(f0, api::SaveMode::kFull).status.ok());
    {
      const solfile::FileInfo fi = solfile::read_info(f0);
      CHECK(fi.find("locks") == nullptr);
      SolRef opened(api::solution_open(f0, api::kLoadDefault, st));
      CHECK(st.ok() && bool(opened) && opened->locks_json().empty());
    }

    // After further iterations the unlocked node evolves freely, and Full save + continue is bitwise identical.
    CHECK(run_to(*job_u.p, 15));
    const std::string f1 = tmp(std::string("e10b_u1_") + backend + ".isol");
    CHECK(job_u->save(f1, api::SaveMode::kFull).status.ok());
    CHECK(run_to(*job_u.p, 25));
    const std::string fa = tmp(std::string("e10b_ua_") + backend + ".isol");
    CHECK(job_u->save(fa, api::SaveMode::kFull).status.ok());
    const api::NodeView vu1 = sol_u->node(q);
    double max_move = 0;
    for (int c = 0; c < kNumCombos; ++c) {
      if (!vu1.present.empty() && !vu1.present[size_t(c)]) continue;
      if (vu1.reach[size_t(c)] <= 0) continue;
      for (int a = 0; a < k; ++a)
        max_move = std::max(max_move,
                            std::fabs(double(vu1.strategy[size_t(a) * kNumCombos + size_t(c)]) - (a == bet ? 1.0 : 0.0)));
    }
    std::printf("    %s unlocked: max strategy move after 15 it = %.4f\n", backend, max_move);
    CHECK(max_move > 0.05);
    CHECK(job_u->get_locks().empty());

    // Continue from f1 -> 25: bitwise identical state and strategies.
    JobRef cont(api::job_create("hu_postflop", st));
    api::EngineOptions co;
    co.threads = 2;
    co.engine_json = std::string(R"({"backend":")") + backend + R"(","isomorphism":true})";
    CHECK(cont->build_from_file(f1, co).ok());
    CHECK(wait_state(*cont.p, api::JobState::kReady).state == api::JobState::kReady);
    CHECK(cont->get_locks().empty());
    CHECK(run_to(*cont.p, 25));
    const std::string fb = tmp(std::string("e10b_ub_") + backend + ".isol");
    CHECK(cont->save(fb, api::SaveMode::kFull).status.ok());
    {
      const solfile::FileInfo fia = solfile::read_info(fa), fib = solfile::read_info(fb);
      for (const char* sec : {"state/turn", "state/river", "strategy/turn", "strategy/river"}) {
        const auto* sa = fia.find(sec);
        const auto* sb = fib.find(sec);
        CHECK((sa == nullptr) == (sb == nullptr));
        if (sa && sb) CHECK(solfile::read_section(fia, *sa) == solfile::read_section(fib, *sb));
      }
    }

    // 2. Mixed lock:true + later lock:false overriding pocket pairs on the same node:
    //    only the remaining lock:true combos stay locked and persist in get_locks() / .isol.
    JobRef mix(api::job_create("hu_postflop", st));
    build(*mix.p, backend, true);
    std::string pair_mask = R"(,"lock":false,"combos":[)";
    for (int c = 0; c < kNumCombos; ++c) {
      const Hole h = combo_hole(c);
      pair_mask += std::string(c ? "," : "") + (rank_of(h.c1) == rank_of(h.c2) ? "1" : "0");
    }
    pair_mask += "]";
    const std::string d_mix = doc({lock_entry("-", pure_rows(k, bet)), lock_entry("-", pure_rows(k, 0), false, pair_mask)});
    const api::LockResult mr = mix->apply_locks(d_mix);
    CHECK(mr.status.ok() && mr.applied && mr.rows > 0 && mr.unlocked_rows > 0);
    CHECK_EQ(mr.rows + mr.unlocked_rows, chk.unlocked_rows);
    const std::string kept_locks = mix->get_locks();
    CHECK(!kept_locks.empty());
    CHECK(kept_locks.find("\"lock\":false") == std::string::npos);
    CHECK(run_to(*mix.p, 10));
    const std::string mf1 = tmp(std::string("e10b_m1_") + backend + ".isol");
    CHECK(mix->save(mf1, api::SaveMode::kFull).status.ok());
    CHECK(run_to(*mix.p, 20));
    const std::string mfa = tmp(std::string("e10b_ma_") + backend + ".isol");
    CHECK(mix->save(mfa, api::SaveMode::kFull).status.ok());
    SolRef msol(mix->solution());
    const api::NodeView mv = msol->node(q);
    double pair_move = 0, nonpair_err = 0;
    for (int c = 0; c < kNumCombos; ++c) {
      if (!mv.present.empty() && !mv.present[size_t(c)]) continue;
      if (mv.reach[size_t(c)] <= 0) continue;
      const Hole h = combo_hole(c);
      if (rank_of(h.c1) == rank_of(h.c2)) {
        pair_move = std::max(pair_move, std::fabs(double(mv.strategy[size_t(c)]) - 1.0));
      } else {
        for (int a = 0; a < k; ++a)
          nonpair_err = std::max(nonpair_err,
                                 std::fabs(double(mv.strategy[size_t(a) * kNumCombos + size_t(c)]) - (a == bet ? 1.0 : 0.0)));
      }
    }
    CHECK(nonpair_err == 0.0);
    CHECK(pair_move > 0.01);
    JobRef mcont(api::job_create("hu_postflop", st));
    CHECK(mcont->build_from_file(mf1, co).ok());
    CHECK(wait_state(*mcont.p, api::JobState::kReady).state == api::JobState::kReady);
    CHECK(mcont->get_locks() == kept_locks);
    CHECK(run_to(*mcont.p, 20));
    const std::string mfb = tmp(std::string("e10b_mb_") + backend + ".isol");
    CHECK(mcont->save(mfb, api::SaveMode::kFull).status.ok());
    {
      const solfile::FileInfo fia = solfile::read_info(mfa), fib = solfile::read_info(mfb);
      for (const char* sec : {"state/turn", "state/river", "strategy/turn", "strategy/river"}) {
        const auto* sa = fia.find(sec);
        const auto* sb = fib.find(sec);
        CHECK((sa == nullptr) == (sb == nullptr));
        if (sa && sb) CHECK(solfile::read_section(fia, *sa) == solfile::read_section(fib, *sb));
      }
    }
  }
}

TEST(api_e10b_errors_clear_conflicts_and_apply_to_class_pointer) {
  // E10b review minor (a): a document with errors returns errors only (no conflict list, rebuild_offer, bytes,
  // counts, or max_symmetry_adjustment).
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  CHECK(st.ok() && bool(job));
  build(*job.p, "cpu", true);  // Ks7s2s5h: river 3c/3d isomorphic
  SolRef sol(job->solution());
  api::NodeQuery q;
  q.path = "X/X/D3c";
  const int k3c = int(sol->node(q).header.actions.size());
  CHECK(k3c >= 2);
  const std::string conflict_plus_err = doc({lock_entry("X/X/D3c", pure_rows(k3c, 0)),
                                             lock_entry("X/B999", pure_rows(2, 0))});
  for (const bool apply : {false, true}) {
    const api::LockResult r = apply ? job->apply_locks(conflict_plus_err) : job->check_locks(conflict_plus_err);
    CHECK(!r.applied);
    CHECK(r.status.code == api::Code::kNotFound);
    CHECK(r.status.location == "/locks/1/path");
    CHECK_EQ(r.errors.size(), size_t(1));
    CHECK(r.conflicts.empty());
    CHECK(!r.rebuild_offer);
    CHECK_EQ(r.bytes, uint64_t(0));
    CHECK_EQ(r.bytes_without_isomorphism, uint64_t(0));
    CHECK_EQ(r.instances, int64_t(0));
    CHECK_EQ(r.rows, int64_t(0));
    CHECK_EQ(r.unlocked_rows, int64_t(0));
    CHECK(r.max_symmetry_adjustment.empty());
  }

  // E10b review minor (b): under "apply_to_class", status and JSON pointer name the unresolvable conflict the
  // policy actually refused, not an earlier resolvable dealt-card conflict.
  const std::string flop =
      R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
      R"("players":[{"id":"BB","role":"OOP","stack":100},{"id":"BTN","role":"IP","stack":100}],)"
      R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
      R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
      R"("flop":[{"seat":"BB","bet":"50","raise":"3x"},{"seat":"BTN","bet":"50","raise":"3x"}],)"
      R"("turn":[{"seat":"BB","bet":"50","raise":"3x"},{"seat":"BTN","bet":"50","raise":"3x"}],)"
      R"("river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]},)"
      R"("add_allin_spr":0,"force_allin_spr":0,"merging":0,"raise_cap":[2,1,0],"cap_mode":"limit"}})";
  JobRef fjob(api::job_create("hu_postflop", st));
  api::EngineOptions o;
  o.threads = 2;
  o.engine_json = R"({"backend":"cpu","isomorphism":true})";
  CHECK(fjob->build(flop, o).ok());
  CHECK(wait_state(*fjob.p, api::JobState::kReady).state == api::JobState::kReady);

  // Lock 0: X/X/D8d (resolvable dealt-card conflict with 8c).
  // Lock 1: "-" with club/diamond asymmetric rows (unresolvable board-symmetry conflict).
  std::vector<std::vector<float>> asym_root(2, std::vector<float>(size_t(kNumCombos), 0.5f));
  for (int c = 0; c < kNumCombos; ++c) {
    const Hole h = combo_hole(c);
    const bool has_c = suit_of(h.c1) == 0 || suit_of(h.c2) == 0;
    const bool has_d = suit_of(h.c1) == 1 || suit_of(h.c2) == 1;
    if (has_c && !has_d) {
      asym_root[0][size_t(c)] = 0.f;
      asym_root[1][size_t(c)] = 1.f;
    } else if (has_d && !has_c) {
      asym_root[0][size_t(c)] = 1.f;
      asym_root[1][size_t(c)] = 0.f;
    }
  }
  const std::string d_cls =
      doc({lock_entry("X/X/D8d", pure_rows(2, 0)), lock_entry("-", asym_root)}, "apply_to_class");
  const std::string d_rej =
      doc({lock_entry("X/X/D8d", pure_rows(2, 0)), lock_entry("-", asym_root)}, "reject");
  for (const bool apply : {false, true}) {
    const api::LockResult r_cls = apply ? fjob->apply_locks(d_cls) : fjob->check_locks(d_cls);
    CHECK(!r_cls.applied);
    CHECK(r_cls.status.code == api::Code::kInvalidArgument);
    CHECK(r_cls.status.location == "/locks/1/path");
    CHECK(r_cls.status.message.rfind("1 lock(s) differ between suits", 0) == 0);
    CHECK_EQ(r_cls.conflicts.size(), size_t(2));
    CHECK(r_cls.rebuild_offer);

    const api::LockResult r_rej = apply ? fjob->apply_locks(d_rej) : fjob->check_locks(d_rej);
    CHECK(!r_rej.applied);
    CHECK(r_rej.status.code == api::Code::kInvalidArgument);
    CHECK(r_rej.status.location == "/locks/0/path");
    CHECK(r_rej.status.message.rfind("2 lock(s)", 0) == 0);
    CHECK_EQ(r_rej.conflicts.size(), size_t(2));
    CHECK(r_rej.rebuild_offer);
  }
}

TEST(api_e10b_unlocked_entries_keep_saved_locks_exact) {
  // E10b: the lock set kept for get_locks() and saved files (lock:true entries; lock:false ones dropped, and the
  // combos they release cut from earlier lock:true entries) re-applies to exactly the solver's locked rows. A
  // single-board lock:false after an all_runouts lock:true that would release combos on that board only cannot be
  // kept that way (an all_runouts entry holds on every runout) and is refused as an error at its "lock" member.
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  CHECK(st.ok() && bool(job));
  build(*job.p, "cpu", false);
  SolRef sol(job->solution());
  api::NodeQuery q;
  q.path = "X/X/D8c";
  const int k = int(sol->node(q).header.actions.size());
  CHECK(k >= 2);
  // Re-applies get_locks() on a fresh job and compares the locked rows.
  auto relocked_rows = [&](const std::string& kept) {
    JobRef fresh(api::job_create("hu_postflop", st));
    build(*fresh.p, "cpu", false);
    if (kept.empty()) return int64_t(0);
    const api::LockResult r = fresh->apply_locks(kept);
    CHECK(r.status.ok() && r.applied);
    return r.rows;
  };
  const std::string all_true = lock_entry("X/X/D*", pure_rows(k, 0), true);
  const std::string one_false = lock_entry("X/X/D8c", pure_rows(k, 1), false, R"(,"lock":false)");
  const std::string all_false = lock_entry("X/X/D*", pure_rows(k, 1), true, R"(,"lock":false)");
  const std::string one_true = lock_entry("X/X/D8c", pure_rows(k, 0));

  // Refused: the all_runouts lock would come back on 8c from the saved set.
  for (const bool apply : {false, true}) {
    const std::string d = doc({all_true, one_false});
    const api::LockResult r = apply ? job->apply_locks(d) : job->check_locks(d);
    CHECK(!r.applied && r.status.code == api::Code::kInvalidArgument);
    CHECK(r.status.location == "/locks/1/lock");
    CHECK_EQ(r.errors.size(), size_t(1));
  }
  CHECK(job->get_locks().empty());
  // Accepted: a later lock:true entry locks the released combos again; all_runouts lock:false releases a single-board
  // lock:true; the reverse order (lock:false first) keeps the later lock:true.
  for (const auto& entries : std::vector<std::vector<std::string>>{
           {all_true, one_false, one_true}, {one_true, all_false}, {one_false, all_true}, {all_false, one_true}}) {
    const api::LockResult r = job->apply_locks(doc(entries));
    CHECK(r.status.ok() && r.applied);
    std::printf("    %zu entries: %lld locked rows, %lld unlocked rows written\n", entries.size(),
                static_cast<long long>(r.rows), static_cast<long long>(r.unlocked_rows));
    CHECK_EQ(relocked_rows(job->get_locks()), r.rows);
  }
}
