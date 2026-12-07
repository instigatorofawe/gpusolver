// E10 integration onto v0.2 wave B (docs/design/v02_e10_integration.md): node locking together with E8's tree
// edits, E2b's automatic value refresh and real frequency / EQR, and E7c's Save As, hybrid continuation and
// queries answered before the check.
// (a) E10 x E8: lock paths resolve against the edited tree (added, removed and replaced actions; isomorphic turn
//     cards); a lock on a node that a later edit removes is reported by check_locks after the rebuild;
//     describe_tree and the live outline are unaffected by locks.
// (b) E10 x E2b (x E7c): automatic value refresh (and a query-forced value pass) during a locked solve leaves the
//     solver state bitwise identical (cpu and hybrid); at locked nodes the real frequency is the lock's
//     reach x matchups mix and EQR / EV identities hold.
// (c) E10 x E7c x E8: Save As of a locked, edited Full file keeps the tree section, edits, spot_key and the locks
//     section; build_from_file of the copy restores the locks and continues bitwise (cpu and hybrid).
// (d) E10 x E7c: during a locked solve, a node query and a check_locks posted during a batch are answered
//     before that batch's check; apply / clear return kBusy while running; the run is bitwise the quiet one.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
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
#include "gsol/json.hpp"
#include "session/hu_backend.hpp"
#include "session/job_core.hpp"
#include "session/solve_backend.hpp"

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

// Wave B's edited two-tone flop (QsJh2h; 8c / 8d isomorphic on the turn): a pot lead added at the root (B40), B20
// removed after a check, turn bets replaced by pot at X/X/D*, no raise after the B40 lead. `extra` appends edits.
std::string flop_spot(const std::string& extra = "") {
  return R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
         R"("players":[{"id":"BB","role":"OOP","stack":100},{"id":"BTN","role":"IP","stack":100}],)"
         R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
         R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
         R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
         R"("flop":[{"seat":"BB","bet":"50","raise":"3x"},{"seat":"BTN","bet":"50","raise":"3x"}],)"
         R"("turn":[{"seat":"BB","bet":"50","raise":"3x"},{"seat":"BTN","bet":"50","raise":"3x"}],)"
         R"("river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]},)"
         R"("add_allin_spr":0,"force_allin_spr":0,"merging":0,"raise_cap":[2,1,0],"cap_mode":"limit",)"
         R"("edits":[{"op":"add_size","at":"-","size":"100","note":"pot lead"},)"
         R"({"op":"remove_action","at":"X","action":"B20"},)"
         R"({"op":"replace_sizes","at":"X/X/D*","bet":"100","streets":["turn"],"scope":"subtree"},)"
         R"({"op":"raise_cap","at":"B40","cap":0})" +
         extra + "]}}";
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
  static const ScopedTempDir d("gpusolver_e10_int");
  return (d.dir / name).string();
}

api::EngineOptions opts(const char* backend, int threads, bool iso = true) {
  api::EngineOptions o;
  o.threads = threads;
  o.engine_json = std::string(R"({"backend":")") + backend + R"(","isomorphism":)" + (iso ? "true" : "false") + "}";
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

// ---- gs.locks/1 documents
using Rows = std::vector<std::vector<float>>;  // k x 1326, display suits

std::string row_json(const std::vector<float>& r) {
  std::string o = "[";
  char buf[32];
  for (size_t c = 0; c < r.size(); ++c) {
    std::snprintf(buf, sizeof buf, "%s%.9g", c ? "," : "", double(r[c]));
    o += buf;
  }
  return o + "]";
}
std::string lock_entry(const std::string& path, const Rows& rows, bool all_runouts = false,
                       const std::vector<std::string>& actions = {}, const std::vector<uint8_t>& combos = {}) {
  std::string o = R"({"path":")" + path + R"(","all_runouts":)" + (all_runouts ? "true" : "false");
  if (!actions.empty()) {
    o += R"(,"actions":[)";
    for (size_t a = 0; a < actions.size(); ++a) o += std::string(a ? "," : "") + "\"" + actions[a] + "\"";
    o += "]";
  }
  if (!combos.empty()) {
    o += R"(,"combos":[)";
    for (size_t c = 0; c < combos.size(); ++c) o += std::string(c ? "," : "") + (combos[c] ? "1" : "0");
    o += "]";
  }
  o += R"(,"strategy":[)";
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
Rows pure_rows(int k, int a) {
  Rows rows(size_t(k), std::vector<float>(size_t(kNumCombos), 0.f));
  for (int c = 0; c < kNumCombos; ++c) rows[size_t(a)][size_t(c)] = 1.f;
  return rows;
}
// Mixed rows that depend on the combo's ranks only (so they are invariant under the c <-> d swap of the isomorphic
// turn cards), with dyadic frequencies (exact in float after normalization).
Rows mixed_rows(int k) {
  static const float pat3[4][3] = {{1, 0, 0}, {1, 1, 2}, {0, 1, 1}, {2, 1, 1}};
  static const float pat2[4][2] = {{1, 0}, {1, 1}, {0, 1}, {3, 1}};
  Rows rows(size_t(k), std::vector<float>(size_t(kNumCombos), 0.f));
  for (int c = 0; c < kNumCombos; ++c) {
    const Hole h = combo_hole(c);
    const int p = (rank_of(h.c1) + 2 * rank_of(h.c2)) % 4;
    float sum = 0;
    for (int a = 0; a < k; ++a) sum += k == 3 ? pat3[p][a] : k == 2 ? pat2[p][a] : (a == p % k ? 1.f : 0.f);
    for (int a = 0; a < k; ++a)
      rows[size_t(a)][size_t(c)] = (k == 3 ? pat3[p][a] : k == 2 ? pat2[p][a] : (a == p % k ? 1.f : 0.f)) / sum;
  }
  return rows;
}

// Largest |strategy - lock| over the combos the actor holds at the node.
double lock_error(const api::NodeView& v, const Rows& lock) {
  constexpr size_t C = size_t(api::kNumCombos);
  const size_t A = v.header.actions.size();
  const int actor = v.header.actor;
  if (A != lock.size() || v.strategy.size() != A * C || v.reach.size() < 2 * C) return 1e9;
  double worst = 0;
  for (size_t c = 0; c < C; ++c) {
    if (v.reach[size_t(actor) * C + c] <= 0) continue;
    for (size_t a = 0; a < A; ++a) worst = std::max(worst, std::fabs(double(v.strategy[a * C + c]) - double(lock[a][c])));
  }
  return worst;
}

// The test's lock document on the edited tree: OOP's root (X, B20, B40 added) mixed, and OOP's turn decision
// after X/X on every turn (actions X, B40 after replace_sizes) mixed, all runouts.
std::string edited_lock_doc() {
  return doc({lock_entry("-", mixed_rows(3), false, {"X", "B20", "B40"}),
              lock_entry("X/X/D*", mixed_rows(2), true, {"X", "B40"})});
}

// E2b's identities at a locked decision node, with the lock rows as the strategy: the real frequency is the
// lock's reach x matchups mix, sums to 1 and recombines action EVs into the actor's EV; EQR is filled and
// consistent with equity.
void check_locked_node_values(const api::NodeView& v, const Rows& lock, const char* what) {
  constexpr size_t C = size_t(api::kNumCombos);
  CHECK(v.status.ok());
  if (!v.status.ok()) {
    std::fprintf(stderr, "    %s: %s\n", what, v.status.message.c_str());
    return;
  }
  CHECK(!v.values_stale);
  const size_t A = v.header.actions.size();
  const int actor = v.header.actor;
  CHECK_EQ(A, lock.size());
  CHECK(lock_error(v, lock) <= 1e-6);
  CHECK_EQ(v.matchups.size(), 2 * C);
  CHECK_EQ(v.eqr.size(), 2 * C);
  CHECK_EQ(v.seat_eqr.size(), size_t(2));
  CHECK_EQ(v.action_freq_real.size(), A);
  if (A != lock.size() || v.matchups.size() != 2 * C || v.action_freq_real.size() != A) return;
  double den = 0;
  std::vector<double> num(A, 0.0);
  for (size_t c = 0; c < C; ++c) {
    const double w = double(v.reach[size_t(actor) * C + c]) * double(v.matchups[size_t(actor) * C + c]);
    den += w;
    for (size_t a = 0; a < A; ++a) num[a] += w * double(lock[a][c]);
  }
  double sum = 0, ev = 0, worst = 0;
  for (size_t a = 0; a < A; ++a) {
    worst = std::max(worst, std::fabs(v.action_freq_real[a] - (den > 0 ? num[a] / den : 0.0)));
    sum += v.action_freq_real[a];
    if (a < v.action_ev_avg.size()) ev += v.action_freq_real[a] * v.action_ev_avg[a];
  }
  CHECK(worst <= 1e-5);
  CHECK_NEAR(sum, 1.0, 1e-6);
  const double pot = double(v.header.pot);
  if (v.seat_ev.size() == 2) CHECK_NEAR(ev, v.seat_ev[size_t(actor)], 1e-3 * pot);
  if (v.seat_ev.size() == 2 && v.seat_eqr.size() == 2 && v.seat_ev[0] + v.seat_ev[1] > 0)
    CHECK_NEAR(v.seat_equity[0] * v.seat_eqr[0] + v.seat_equity[1] * v.seat_eqr[1], 1.0, 1e-3);
  std::printf("    %s: |real freq - lock mix| %.1e, sum %.7f\n", what, worst, sum);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// (a) E10 x E8: locks on an edited tree
// ---------------------------------------------------------------------------------------------------------

TEST(api_e10_int_locks_resolve_on_edited_tree) {
  const std::string spot = flop_spot();
  const api::TreeDescription desc0 = api::describe_tree(spot);
  CHECK(desc0.status.ok() && desc0.total_nodes > 0);
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  CHECK(job->build(spot, opts("cpu", 2)).ok());
  CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (!sol) return;
  // Both v0.2 capabilities on the live edited solve (E8's tree_editing, E10's node_locking).
  CHECK(sol->capabilities().tree_editing && sol->capabilities().node_locking);
  api::NodeQuery q;
  q.fields = api::kStrategy | api::kReach;
  q.path = "B20";  // IP facing OOP's (kept) half-pot bet
  const api::NodeView facing = sol->node(q);
  CHECK(facing.status.ok() && facing.header.actions.size() >= 2);
  const int kf = int(facing.header.actions.size());
  int call = -1;
  for (int a = 0; a < kf; ++a)
    if (facing.header.actions[size_t(a)].kind == api::ActionKind::kCall) call = a;
  CHECK(call >= 0);

  // Paths and actions are the edited tree's: the added root lead, the replaced turn bet (also on the
  // non-isomorphic turn 8s), IP's response to B20.
  const Rows root = mixed_rows(3), turn = mixed_rows(2), resp = pure_rows(kf, std::max(call, 0));
  const std::string d = doc({lock_entry("-", root, false, {"X", "B20", "B40"}),
                             lock_entry("X/X/D8s", turn, false, {"X", "B40"}), lock_entry("B20", resp)});
  api::LockResult r = job->check_locks(d);
  CHECK(r.status.ok() && r.conflicts.empty());
  CHECK(r.locks == 3 && r.instances == 3 && r.rows > 0);
  // The unedited tree's shape is refused at the right pointer.
  r = job->check_locks(doc({lock_entry("-", pure_rows(2, 0), false, {"X", "B20"})}));
  CHECK(r.status.code == api::Code::kInvalidArgument && r.status.location == "/locks/0/strategy");
  r = job->check_locks(doc({lock_entry("-", root, false, {"X", "B20", "B30"})}));
  CHECK(r.status.code == api::Code::kInvalidArgument && r.status.location == "/locks/0/actions");
  r = job->check_locks(doc({lock_entry("X/X/D8s", turn, false, {"X", "B20"})}));  // the turn bet was replaced
  CHECK(r.status.code == api::Code::kInvalidArgument && r.status.location == "/locks/0/actions");
  // X/B20 was removed by the edits.
  r = job->check_locks(doc({lock_entry("X/X/D8s", turn), lock_entry("X/B20", pure_rows(2, 0))}));
  CHECK(r.status.code == api::Code::kNotFound && r.status.location == "/locks/1/path");
  // The isomorphic turn card of the edited subtree: a conflict naming 8c, with the rebuild offer.
  r = job->check_locks(doc({lock_entry("X/X/D8d", turn)}));
  CHECK(r.status.code == api::Code::kInvalidArgument && r.conflicts.size() == 1 && r.rebuild_offer);
  if (!r.conflicts.empty()) CHECK(r.conflicts[0].runouts == api::StringVec{"8c"});
  CHECK(r.bytes_without_isomorphism > r.bytes);
  // All runouts of the edited turn template.
  r = job->check_locks(doc({lock_entry("X/X/D*", turn, true, {"X", "B40"})}));
  CHECK(r.status.ok() && r.conflicts.empty() && r.instances > 1);
  const int64_t turn_instances = r.instances;

  r = job->apply_locks(d);
  CHECK(r.status.ok() && r.applied);
  CHECK(run_to(*job.p, 10));
  q.fields = api::kStrategy | api::kReach;
  q.path = "-";
  const double e_root = lock_error(sol->node(q), root);
  q.path = "X/X/D8s";
  const double e_turn = lock_error(sol->node(q), turn);
  q.path = "B20";
  const double e_resp = lock_error(sol->node(q), resp);
  std::printf("    |strategy - lock|: root %.1e, X/X/D8s %.1e, B20 %.1e; X/X/D* instances %lld\n", e_root, e_turn,
              e_resp, (long long)turn_instances);
  CHECK(e_root <= 1e-6 && e_turn <= 1e-6 && e_resp <= 1e-6);

  // describe_tree of the spot and the locked job's outline: locks change no tree.
  const api::TreeDescription desc1 = api::describe_tree(spot);
  CHECK(desc1.status.ok());
  CHECK(desc1.total_nodes == desc0.total_nodes && desc1.decision_nodes == desc0.decision_nodes);
  CHECK(desc1.spot_key == desc0.spot_key && desc1.outline.nodes.size() == desc0.outline.nodes.size());
  const api::TreeOutline live = sol->outline("-", -1);
  CHECK(live.status.ok() && live.total_nodes == desc0.total_nodes);
  CHECK_EQ(live.nodes.size(), desc0.outline.nodes.size());
  bool same = live.nodes.size() == desc0.outline.nodes.size();
  for (size_t i = 0; same && i < live.nodes.size(); ++i)
    same = live.nodes[i].path == desc0.outline.nodes[i].path &&
           live.nodes[i].actions.size() == desc0.outline.nodes[i].actions.size();
  CHECK(same);

  // A later edit removes B20 at the root: the rebuild drops the locks, and check_locks reports the lock on the
  // removed node (B20) at its path, and the root lock by its row count.
  const std::string spot2 = flop_spot(R"(,{"op":"remove_action","at":"-","action":"B20"})");
  CHECK(api::check_spot(spot2).status.ok());
  CHECK(job->build(spot2, opts("cpu", 2)).ok());
  CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);
  CHECK(job->get_locks().empty());
  r = job->check_locks(doc({lock_entry("X/X/D8s", turn), lock_entry("B20", resp)}));
  CHECK(r.status.code == api::Code::kNotFound && r.status.location == "/locks/1/path");
  r = job->check_locks(d);
  CHECK(r.status.code == api::Code::kInvalidArgument && r.status.location == "/locks/0/strategy");
  // Open issue 13: check_locks reports both failing locks (root row count at /locks/0/strategy and removed B20
  // at /locks/2/path) in document order, while X/X/D8s (lock 1) still resolves.
  CHECK_EQ(r.errors.size(), size_t(2));
  if (r.errors.size() == 2) {
    CHECK_EQ(r.errors[0].lock, 0);
    CHECK(r.errors[0].status.code == api::Code::kInvalidArgument && r.errors[0].status.location == "/locks/0/strategy");
    CHECK_EQ(r.errors[1].lock, 2);
    CHECK(r.errors[1].status.code == api::Code::kNotFound && r.errors[1].status.location == "/locks/2/path");
  }
  // E10b review minor (a): when a document has errors, LockResult carries errors only (no conflict list,
  // rebuild_offer, bytes, counts, or symmetry adjustments).
  CHECK_EQ(r.instances, int64_t(0));
  CHECK_EQ(r.rows, int64_t(0));
  CHECK(r.conflicts.empty() && !r.rebuild_offer && r.bytes == 0 && r.bytes_without_isomorphism == 0);
  CHECK(r.max_symmetry_adjustment.empty());
  CHECK(job->check_locks(doc({lock_entry("X/X/D8s", turn, false, {"X", "B40"})})).status.ok());  // still there
  std::printf("    after the edit: %s\n", job->check_locks(doc({lock_entry("B20", resp)})).status.message.c_str());
}

// ---------------------------------------------------------------------------------------------------------
// JobCore with the real HU backend behind a recording wrapper: (b) and (d)
// ---------------------------------------------------------------------------------------------------------

namespace {

struct SpyScript {
  std::weak_ptr<session::JobCore> core;
  std::set<int> hold_batches;  // these batches wait (bounded) until a query waits in the core's queue
  std::atomic<int> batches{0};
  std::mutex mu;
  std::vector<std::string> events;  // "it:N" after a batch, "measure:N", "node", "lock_check", "lock_apply", "vpass"
  void add(std::string e) {
    std::lock_guard lk(mu);
    events.push_back(std::move(e));
  }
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
    if (s_->hold_batches.count(s_->batches.fetch_add(1))) {
      const auto t0 = std::chrono::steady_clock::now();  // bounded: a broken test must not hang
      for (;;) {
        auto c = s_->core.lock();
        if (c && c->queries_pending()) break;
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(30)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    b_->iterate(n);
    s_->add("it:" + std::to_string(b_->iteration()));
  }
  uint32_t iteration() const override { return b_->iteration(); }
  api::MetricVec measure() override {
    s_->add("measure:" + std::to_string(b_->iteration()));
    return b_->measure();
  }
  std::string primary_metric() const override { return b_->primary_metric(); }
  void value_pass() override {
    s_->add("vpass");
    b_->value_pass();
  }
  uint32_t values_iteration() const override { return b_->values_iteration(); }
  session::PathResolution resolve(const std::string& p) override { return b_->resolve(p); }
  api::NavResult navigate(const api::NodeQuery& q) override { return b_->navigate(q); }
  api::LineResult line(const std::string& p) override { return b_->line(p); }
  api::NodeView node(const api::NodeQuery& q) override {
    api::NodeView v = b_->node(q);
    s_->add("node");
    return v;
  }
  api::ChanceView chance(const std::string& p) override { return b_->chance(p); }
  std::string canonical_path(const std::string& p, api::Status& out) override { return b_->canonical_path(p, out); }
  api::SaveResult save(const std::string& f, api::SaveMode m, const session::SaveContext& ctx) override {
    return b_->save(f, m, ctx);
  }
  api::LockResult set_locks(const std::string& d, bool apply) override {
    api::LockResult r = b_->set_locks(d, apply);
    s_->add(apply ? "lock_apply" : "lock_check");
    return r;
  }
  std::string locks_json() const override { return b_->locks_json(); }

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

void wait_batches(SpyScript& s, int more_than) {
  const auto t0 = std::chrono::steady_clock::now();
  while (s.batches.load() <= more_than && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60))
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// Position of `e` in the events, or -1.
long find_event(const std::vector<std::string>& ev, const std::string& e, size_t from = 0) {
  for (size_t i = from; i < ev.size(); ++i)
    if (ev[i] == e) return long(i);
  return -1;
}

// `what` happened after batch `it`'s iterations and before its check ("it:N" < what < "measure:N").
bool between_batch_and_check(const std::vector<std::string>& ev, const std::string& what, uint32_t it) {
  const long b = find_event(ev, "it:" + std::to_string(it));
  const long w = b < 0 ? -1 : find_event(ev, what, size_t(b));
  const long m = b < 0 ? -1 : find_event(ev, "measure:" + std::to_string(it), size_t(b));
  return b >= 0 && w > b && m > w;
}

std::shared_ptr<session::JobCore> make_core(SpyScript& s) {
  session::JobCoreOptions o;
  o.fixed_batch = 1;
  o.check_every = 1;  // every batch measures
  api::Status st;
  auto core = session::JobCore::create(
      "hu_postflop", [&s](const std::string&, api::Status&) { return std::make_unique<SpyBackend>(&s); }, st, o);
  CHECK(st.ok() && core);
  if (core) s.core = core;
  return core;
}

}  // namespace

// (b) E10 x E2b: automatic value refresh during a locked solve changes nothing; real frequency and EQR at the
// locked nodes are consistent with the lock.
TEST(api_e10_int_auto_refresh_locked_bitwise_real_freq) {
  constexpr uint32_t n = 12;
  constexpr int kHold = 3;  // batch 4 holds until the query waits
  const std::string spot = flop_spot(), locks = edited_lock_doc();
  const Rows root = mixed_rows(3), turn = mixed_rows(2);
  for (const char* backend : {"cpu", "hybrid"}) {
    const std::string tag = backend;
    std::string files[2], names[2];
    for (int run = 0; run < 2; ++run) {  // 0: refresh off, quiet; 1: refresh after every batch, one query
      SpyScript s;
      if (run == 1) s.hold_batches = {kHold};
      auto core = make_core(s);
      if (!core) return;
      if (run == 1) {
        api::ValueRefreshOptions r;
        r.enabled = true;
        r.min_interval_s = 0;
        r.min_iteration_fraction = 0.0001;  // any new iteration is due
        r.max_time_share = 1.0;             // never out of budget
        CHECK(core->set_value_refresh(r).ok());
      }
      CHECK(core->build(spot, opts(backend, 2)).ok());
      CHECK(wait_core(*core, api::JobState::kReady));
      names[run] = core->progress(0).backend;
      const api::LockResult lr = core->locks(locks, true);
      CHECK(lr.status.ok() && lr.applied);
      const uint64_t gen = core->generation();
      api::Targets t;
      t.target_metric = 0;
      t.max_iterations = n;
      CHECK(core->go(t).ok());
      api::NodeView mid;
      if (run == 1) {
        wait_batches(s, kHold);
        api::NodeQuery q;
        q.path = "X/X/D8d";  // the locked, edited, isomorphic turn node
        q.fields = api::kStrategy | api::kReach | api::kValues | api::kActionValues | api::kEquity | api::kMatchups;
        q.allow_stale_values = false;  // forces a value pass in the batch drain
        CHECK(core->query(gen, 1, [&](session::SolveBackend& b) { mid = b.node(q); }) == api::Code::kOk);
      }
      CHECK(wait_core(*core, api::JobState::kFinished));
      const api::Progress p = core->progress(0);
      CHECK_EQ(p.iteration, n);
      if (run == 1) {
        CHECK(p.auto_value_passes > 0);
        std::printf("    %s: %u automatic value passes\n", tag.c_str(), p.auto_value_passes);
        std::lock_guard lk(s.mu);
        CHECK(between_batch_and_check(s.events, "node", uint32_t(kHold + 1)));
        // The mid-run answer: fresh values at that iteration, the lock held, the identities.
        CHECK(mid.values_iteration == uint32_t(kHold + 1));
        check_locked_node_values(mid, turn, (tag + " mid-run X/X/D8d").c_str());
      } else {
        CHECK_EQ(p.auto_value_passes, 0u);
      }
      if (run == 1) {  // after the run (values fresh from the final pass): the locked nodes and their identities
        api::NodeQuery q;
        q.fields = api::kStrategy | api::kReach | api::kValues | api::kActionValues | api::kEquity | api::kMatchups;
        api::NodeView v[3];
        const char* paths[3] = {"-", "X/X/D8d", "X/X/D8s"};
        for (int i = 0; i < 3; ++i) {
          q.path = paths[i];
          CHECK(core->query(gen, 1, [&](session::SolveBackend& b) { v[i] = b.node(q); }) == api::Code::kOk);
        }
        check_locked_node_values(v[0], root, (tag + " root").c_str());
        check_locked_node_values(v[1], turn, (tag + " X/X/D8d").c_str());
        check_locked_node_values(v[2], turn, (tag + " X/X/D8s").c_str());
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
    CHECK(section_bytes(files[0], "locks") != "<missing>");
    CHECK(section_bytes(files[0], "locks") == section_bytes(files[1], "locks"));
  }
}

// (c) E10 x E7c x E8: a locked, edited Full save through Save As and build_from_file.
TEST(api_e10_int_locked_edited_save_as_and_continue) {
  constexpr uint32_t n1 = 5, n2 = 11;
  const std::string spot = flop_spot();
  const api::SpotCheck chk = api::check_spot(spot);
  CHECK(chk.status.ok());
  api::Status st;
  for (const char* backend : {"cpu", "hybrid"}) {
    const std::string tag = backend;
    const std::string f1 = tmp(tag + "_lk_n1.isol"), a = tmp(tag + "_lk_a.isol");
    std::string lock_doc, effective;
    {  // A: locked edited solve, Full save at n1, then on to n2.
      JobRef job(api::job_create("hu_postflop", st));
      CHECK(job->build(spot, opts(backend, 3)).ok());
      const api::Progress p = wait_state(*job.p, api::JobState::kReady);
      CHECK(p.state == api::JobState::kReady);
      effective = p.backend;
      CHECK(job->apply_locks(edited_lock_doc()).applied);
      lock_doc = job->get_locks();
      CHECK(!lock_doc.empty());
      CHECK(run_to(*job.p, n1));
      CHECK(job->save(f1, api::SaveMode::kFull).status.ok());
      CHECK(run_to(*job.p, n2));
      CHECK(job->save(a, api::SaveMode::kFull).status.ok());
    }
    if (tag == "hybrid" && effective != "hybrid")
      std::printf("    NOTE: no GPU here (backend %s): the hybrid rule is checked on cpu\n", effective.c_str());
    const std::string tree = section_bytes(f1, "tree");
    CHECK(tree != "<missing>");
    CHECK(section_bytes(f1, "locks") == lock_doc);
    // Save As from a default and a browse-only open, Full and Standard: tree, key, edits, locks.
    std::vector<std::string> full_copies;
    int i = 0;
    for (const int32_t load : {api::kLoadDefault, api::kLoadBrowseOnly}) {
      SolRef opened(api::solution_open(f1, load, st));
      CHECK(st.ok() && bool(opened));
      if (!opened) continue;
      CHECK(opened->locks_json() == lock_doc);
      // An opened file: tree edits yes; its locks are read-only (locks_json), editing them needs a job.
      CHECK(opened->capabilities().tree_editing && !opened->capabilities().node_locking);
      for (const api::SaveMode m : {api::SaveMode::kFull, api::SaveMode::kStandard}) {
        const std::string out = tmp(tag + "_lk_copy_" + std::to_string(i++) + ".isol");
        CHECK(opened->save(out, m).status.ok());
        CHECK(section_bytes(out, "tree") == tree);
        CHECK(header_string(out, "spot_key") == chk.spot_key);
        CHECK_EQ(header_edit_count(out), size_t(4));
        CHECK(section_bytes(out, "locks") == lock_doc);
        CHECK(strategy_bytes(out) == strategy_bytes(f1));
        CHECK(parent_id(out) == header_string(f1, "solution_id"));
        SolRef reopened(api::solution_open(out, api::kLoadDefault, st));
        CHECK(st.ok() && bool(reopened));
        if (reopened) CHECK(reopened->locks_json() == lock_doc);
        if (m == api::SaveMode::kFull) {
          CHECK(state_bytes(out) == state_bytes(f1));
          full_copies.push_back(out);
        }
      }
    }
    // Each Full copy continues: the locks come back, and the result is the uninterrupted locked solve.
    CHECK_EQ(full_copies.size(), size_t(2));
    for (size_t c = 0; c < full_copies.size(); ++c) {
      JobRef job(api::job_create("hu_postflop", st));
      CHECK(job->build_from_file(full_copies[c], opts(backend, 2)).ok());
      const api::Progress p = wait_state(*job.p, api::JobState::kReady);
      CHECK(p.state == api::JobState::kReady && p.iteration == n1 && p.backend == effective);
      if (p.state != api::JobState::kReady) std::fprintf(stderr, "    build_from_file: %s\n", p.error.message.c_str());
      CHECK(log_has(*job.p, "Restored the solver state at iteration 5 (" + effective + ")"));
      CHECK(log_has(*job.p, "Restored 2 node lock(s)"));
      CHECK(job->get_locks() == lock_doc);
      CHECK(run_to(*job.p, n2));
      const std::string b = tmp(tag + "_lk_b_" + std::to_string(c) + ".isol");
      CHECK(job->save(b, api::SaveMode::kFull).status.ok());
      const bool same = !state_bytes(a).empty() && state_bytes(b) == state_bytes(a) &&
                        strategy_bytes(b) == strategy_bytes(a);
      std::printf("    %s: copy %zu continued == uninterrupted locked edited solve (bitwise): %d\n", tag.c_str(), c,
                  int(same));
      CHECK(same);
      CHECK(section_bytes(b, "locks") == lock_doc);
      CHECK(section_bytes(b, "tree") == tree);
      CHECK(header_string(b, "spot_key") == chk.spot_key);
      CHECK(parent_id(b) == header_string(full_copies[c], "solution_id"));
    }
  }
}

// (d) E10 x E7c: queries and lock commands during a locked solve's batches.
TEST(api_e10_int_queries_and_lock_commands_during_locked_solve) {
  constexpr uint32_t n = 10;
  constexpr int kHoldQuery = 3, kHoldCheck = 6;  // batches 4 and 7 hold until a query waits
  const std::string spot = flop_spot(), locks = edited_lock_doc();
  const Rows root = mixed_rows(3);
  std::string files[2];
  for (int run = 0; run < 2; ++run) {  // 0: quiet; 1: queries and lock commands while running
    SpyScript s;
    if (run == 1) s.hold_batches = {kHoldQuery, kHoldCheck};
    auto core = make_core(s);
    if (!core) return;
    CHECK(core->build(spot, opts("cpu", 2)).ok());
    CHECK(wait_core(*core, api::JobState::kReady));
    const api::LockResult applied = core->locks(locks, true);
    CHECK(applied.status.ok() && applied.applied);
    const std::string lock_doc = core->locks_json();
    const uint64_t gen = core->generation();
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = n;
    CHECK(core->go(t).ok());
    if (run == 1) {
      wait_batches(s, kHoldQuery);  // batch 4 is held (Running)
      CHECK(core->locks(locks, true).status.code == api::Code::kBusy);
      CHECK(core->locks(R"({"schema":"gs.locks/1","locks":[]})", true).status.code == api::Code::kBusy);
      api::NodeView v;
      api::NodeQuery q;
      q.path = "-";
      q.fields = api::kStrategy | api::kReach;
      CHECK(core->query(gen, 1, [&](session::SolveBackend& b) { v = b.node(q); }) == api::Code::kOk);
      CHECK(v.status.ok() && v.iteration == uint32_t(kHoldQuery + 1));
      CHECK(lock_error(v, root) <= 1e-6);
      wait_batches(s, kHoldCheck);  // batch 7 is held
      const api::LockResult c = core->locks(locks, false);  // a check is a query: answered in the batch drain
      CHECK(c.status.ok() && !c.applied && c.rows == applied.rows && c.instances == applied.instances);
      CHECK(core->locks_json() == lock_doc);
    }
    CHECK(wait_core(*core, api::JobState::kFinished));
    CHECK_EQ(core->progress(0).iteration, n);
    if (run == 1) {
      std::lock_guard lk(s.mu);
      CHECK(between_batch_and_check(s.events, "node", uint32_t(kHoldQuery + 1)));
      CHECK(between_batch_and_check(s.events, "lock_check", uint32_t(kHoldCheck + 1)));
      // Only the Ready apply reached the backend; the refused commands never did.
      long applies = 0;
      for (const std::string& e : s.events) applies += e == "lock_apply";
      CHECK_EQ(applies, 1L);
    }
    CHECK(core->locks_json() == lock_doc);
    files[run] = tmp("busy_" + std::to_string(run) + ".isol");
    CHECK(core->save(files[run], api::SaveMode::kFull).status.ok());
    core->close();
  }
  CHECK(!state_bytes(files[0]).empty() && state_bytes(files[0]) == state_bytes(files[1]));
  CHECK(strategy_bytes(files[0]) == strategy_bytes(files[1]));
}

// (e) Open issue 11: a lock above an isomorphic chance node whose rows or combo mask are not invariant under the
// suit swaps the solve treats as symmetries on the lock's board must be reported as a conflict (refused even
// under "apply_to_class", with the rebuild-without-isomorphism offer). (f) covers the river and own-strategy locks.
TEST(api_e10_int_lock_above_isomorphic_deal_conflicts) {
  const std::string spot = flop_spot();  // QsJh2h: clubs (0) and diamonds (1) are isomorphic
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  CHECK(st.ok() && bool(job));
  CHECK(job->build(spot, opts("cpu", 2, true)).ok());
  CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);

  // Probe from v02_e10_integration.md §3.7: OOP root locked with club-only combos leading B40, diamond-only
  // combos checking, and other combos splitting X / B20 half and half.
  Rows asym_root(3, std::vector<float>(size_t(kNumCombos), 0.f));
  Rows asym_turn(2, std::vector<float>(size_t(kNumCombos), 0.f));
  std::vector<uint8_t> asym_mask(size_t(kNumCombos), 0);
  std::vector<uint8_t> sym_mask(size_t(kNumCombos), 0);
  for (int c = 0; c < kNumCombos; ++c) {
    const Hole h = combo_hole(c);
    const bool has_c = suit_of(h.c1) == 0 || suit_of(h.c2) == 0;
    const bool has_d = suit_of(h.c1) == 1 || suit_of(h.c2) == 1;
    if (has_c && !has_d) {
      asym_root[2][size_t(c)] = 1.f;  // B40
      asym_turn[1][size_t(c)] = 1.f;  // B40
      asym_mask[size_t(c)] = 1;
    } else if (has_d && !has_c) {
      asym_root[0][size_t(c)] = 1.f;  // X
      asym_turn[0][size_t(c)] = 1.f;  // X
    } else {
      asym_root[0][size_t(c)] = 0.5f;
      asym_root[1][size_t(c)] = 0.5f;
      asym_turn[0][size_t(c)] = 0.5f;
      asym_turn[1][size_t(c)] = 0.5f;
    }
    if (rank_of(h.c1) == rank_of(h.c2)) sym_mask[size_t(c)] = 1;  // pocket pairs: suit-symmetric
  }

  // 1. Asymmetric root lock: conflict under "reject" and also refused under "apply_to_class".
  const std::string d_root = doc({lock_entry("-", asym_root, false, {"X", "B20", "B40"})});
  const std::string d_root_cls = doc({lock_entry("-", asym_root, false, {"X", "B20", "B40"})}, "apply_to_class");
  for (const std::string& d : {d_root, d_root_cls}) {
    const api::LockResult chk = job->check_locks(d);
    CHECK(chk.status.code == api::Code::kInvalidArgument);
    CHECK_EQ(chk.conflicts.size(), size_t(1));
    if (!chk.conflicts.empty()) {
      CHECK_EQ(chk.conflicts[0].lock, 0);
      CHECK(chk.conflicts[0].path == "-");
      CHECK(chk.conflicts[0].solved_path == "-");
      CHECK(chk.conflicts[0].runouts.empty());
    }
    CHECK(chk.rebuild_offer);
    CHECK(chk.bytes_without_isomorphism > chk.bytes && chk.bytes > 0);
    const api::LockResult app = job->apply_locks(d);
    CHECK(app.status.code == api::Code::kInvalidArgument && !app.applied);
    CHECK(job->get_locks().empty());
  }

  // 2. Suit-symmetric rows with an asymmetric combo mask: also conflicts under both policies.
  const std::string d_mask = doc({lock_entry("-", pure_rows(3, 2), false, {"X", "B20", "B40"}, asym_mask)});
  const std::string d_mask_cls =
      doc({lock_entry("-", pure_rows(3, 2), false, {"X", "B20", "B40"}, asym_mask)}, "apply_to_class");
  for (const std::string& d : {d_mask, d_mask_cls}) {
    const api::LockResult chk = job->check_locks(d);
    CHECK(chk.status.code == api::Code::kInvalidArgument);
    CHECK_EQ(chk.conflicts.size(), size_t(1));
    CHECK(chk.rebuild_offer);
    CHECK(!job->apply_locks(d).applied);
  }

  // 3. Specific lock on a non-isomorphic turn card (X/X/D8s) and all-runouts turn lock (X/X/D*): c and d are
  //    still isomorphic on the river below non-c/d turns, so c/d-asymmetric rows conflict and cannot apply_to_class.
  const std::string d_turn8s = doc({lock_entry("X/X/D8s", asym_turn, false, {"X", "B40"})});
  const std::string d_turn8s_cls = doc({lock_entry("X/X/D8s", asym_turn, false, {"X", "B40"})}, "apply_to_class");
  const std::string d_turn_all = doc({lock_entry("X/X/D*", asym_turn, true, {"X", "B40"})});
  const std::string d_turn_all_cls = doc({lock_entry("X/X/D*", asym_turn, true, {"X", "B40"})}, "apply_to_class");
  for (const std::string& d : {d_turn8s, d_turn8s_cls, d_turn_all, d_turn_all_cls}) {
    const api::LockResult chk = job->check_locks(d);
    CHECK(chk.status.code == api::Code::kInvalidArgument);
    CHECK_EQ(chk.conflicts.size(), size_t(1));
    if (!chk.conflicts.empty()) CHECK(chk.conflicts[0].runouts.empty());
    CHECK(chk.rebuild_offer);
  }

  // 4. By contrast, X/X/D8d breaks c<->d once 8c/8d is dealt, so c and d are no longer interchangeable there:
  //    only the dealt-card conflict ("8c") applies, and "apply_to_class" succeeds.
  const api::LockResult d8d_rej = job->check_locks(doc({lock_entry("X/X/D8d", asym_turn, false, {"X", "B40"})}));
  CHECK(d8d_rej.status.code == api::Code::kInvalidArgument);
  CHECK_EQ(d8d_rej.conflicts.size(), size_t(1));
  if (!d8d_rej.conflicts.empty()) CHECK(d8d_rej.conflicts[0].runouts == api::StringVec{"8c"});
  const api::LockResult d8d_cls =
      job->check_locks(doc({lock_entry("X/X/D8d", asym_turn, false, {"X", "B40"})}, "apply_to_class"));
  CHECK(d8d_cls.status.ok() && d8d_cls.conflicts.size() == 1);

  // 5. Suit-symmetric root lock (and suit-symmetric combo mask): no conflict.
  const api::LockResult sym_ok = job->check_locks(doc({lock_entry("-", mixed_rows(3), false, {"X", "B20", "B40"})}));
  CHECK(sym_ok.status.ok() && sym_ok.conflicts.empty() && !sym_ok.rebuild_offer);
  const api::LockResult sym_mask_ok =
      job->check_locks(doc({lock_entry("-", mixed_rows(3), false, {"X", "B20", "B40"}, sym_mask)}));
  CHECK(sym_mask_ok.status.ok() && sym_mask_ok.conflicts.empty() && !sym_mask_ok.rebuild_offer);

  // 6. Rebuild without isomorphism: the same asymmetric root lock applies and solves with matching gains & expl.
  CHECK(job->build(spot, opts("cpu", 2, false)).ok());
  CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);
  const api::LockResult noiso_chk = job->check_locks(d_root);
  CHECK(noiso_chk.status.ok() && noiso_chk.conflicts.empty() && !noiso_chk.rebuild_offer);
  const api::LockResult noiso_app = job->apply_locks(d_root);
  CHECK(noiso_app.status.ok() && noiso_app.applied);
  CHECK(run_to(*job.p, 400));
  const api::Progress p = job->progress(UINT64_MAX);
  auto find_m = [&](const char* id) -> const api::Metric* {
    for (const api::Metric& m : p.metrics)
      if (m.id == id) return &m;
    return nullptr;
  };
  const api::Metric* ex = find_m("exploitability_pct");
  const api::Metric* g0 = find_m("gain_pct_seat0");
  const api::Metric* g1 = find_m("gain_pct_seat1");
  CHECK(ex && g0 && g1);
  if (ex && g0 && g1) {
    std::printf("    without iso (400 it): expl %.4f%%, gains %.4f%% / %.4f%%\n", ex->value, g0->value, g1->value);
    CHECK(std::fabs(0.5 * (g0->value + g1->value) - ex->value) < 1e-6 * std::max(1.0, ex->value));
    CHECK(ex->value < 0.05);
  }
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (sol) {
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kStrategy | api::kReach;
    CHECK(lock_error(sol->node(q), asym_root) <= 1e-6);
  }
}


// (f) Follow-up to (e): the symmetry a lock must respect is the one the solve exploits on the lock's own board,
// on every street. A river lock on a board where c and d are still interchangeable (QsJh2h 8s 7h) feeds asymmetric
// values back into the turn and flop strategies above it, hence asymmetric reach into the shared runouts, so it
// conflicts like a flop or turn lock; a river card that breaks c <-> d (7c) leaves only the dealt-card conflict.
// And a lock copied from the solve's own strategy must pass: that strategy is close to suit-symmetric but not
// bitwise (float rounding grows through regret matching, with or without isomorphism).
TEST(api_e10_int_lock_symmetry_on_every_street) {
  const std::string spot = flop_spot();  // QsJh2h: clubs (0) and diamonds (1) are isomorphic
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  CHECK(st.ok() && bool(job));
  CHECK(job->build(spot, opts("cpu", 2, true)).ok());
  CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);
  CHECK(run_to(*job.p, 200));

  // 1. Each node locked to its own current strategy (rows copied from the node view), and all of them at once.
  const std::vector<std::string> paths = {"-", "X", "B40", "X/X/D8s", "X/X/D8s/X", "X/X/D8s/X/X/D7h",
                                          "X/X/D8s/X/X/D7h/X"};
  std::vector<std::string> own;
  std::vector<size_t> k_at;
  {
    SolRef sol(job->solution());
    CHECK(bool(sol));
    if (!sol) return;
    for (const std::string& p : paths) {
      api::NodeQuery q;
      q.path = p;
      q.fields = api::kStrategy | api::kReach;
      const api::NodeView v = sol->node(q);
      CHECK(v.status.ok());
      const size_t A = v.header.actions.size();
      Rows rows(A, std::vector<float>(size_t(kNumCombos), 0.f));
      for (size_t a = 0; a < A; ++a)
        for (size_t c = 0; c < size_t(kNumCombos); ++c) rows[a][c] = v.strategy[a * size_t(kNumCombos) + c];
      own.push_back(lock_entry(p, rows));
      k_at.push_back(A);
      const api::LockResult chk = job->check_locks(doc({own.back()}));
      if (!chk.status.ok() || !chk.conflicts.empty())
        std::fprintf(stderr, "    own strategy at %s: %s %s\n", p.c_str(), chk.status.message.c_str(),
                     chk.conflicts.empty() ? "" : chk.conflicts[0].reason.c_str());
      CHECK(chk.status.ok() && chk.conflicts.empty() && !chk.rebuild_offer);
    }
  }
  const api::LockResult own_app = job->apply_locks(doc(own));
  CHECK(own_app.status.ok() && own_app.applied && own_app.conflicts.empty());
  CHECK(job->check_locks(job->get_locks()).conflicts.empty());  // the normalized document re-reads the same
  CHECK(job->clear_locks().ok());

  // 2. Club-only combos play the last action, diamond-only combos the first (others mixed evenly), scaled by
  //    `amount` towards the even mix: asymmetric beyond the tolerance conflicts on every street, including the
  //    river; a 1% asymmetry (below it) does not.
  auto asym = [](size_t k, float amount) {
    Rows r(k, std::vector<float>(size_t(kNumCombos), 1.f / float(k)));
    for (int c = 0; c < kNumCombos; ++c) {
      const Hole h = combo_hole(c);
      const bool has_c = suit_of(h.c1) == 0 || suit_of(h.c2) == 0;
      const bool has_d = suit_of(h.c1) == 1 || suit_of(h.c2) == 1;
      if (has_c == has_d) continue;
      const size_t up = has_c ? k - 1 : 0;
      for (size_t a = 0; a < k; ++a) r[a][size_t(c)] = (1.f - amount) / float(k) + (a == up ? amount : 0.f);
    }
    return r;
  };
  for (size_t i = 0; i < paths.size(); ++i) {
    if (k_at[i] < 2) continue;  // "X": IP's only action after the edit (B20 removed)
    for (const char* policy : {"reject", "apply_to_class"}) {
      const api::LockResult big = job->check_locks(doc({lock_entry(paths[i], asym(k_at[i], 1.f))}, policy));
      CHECK(big.status.code == api::Code::kInvalidArgument);
      CHECK_EQ(big.conflicts.size(), size_t(1));
      if (!big.conflicts.empty()) CHECK(big.conflicts[0].runouts.empty());
      CHECK(big.rebuild_offer && big.bytes_without_isomorphism > big.bytes);
      CHECK(!job->apply_locks(doc({lock_entry(paths[i], asym(k_at[i], 1.f))}, policy)).applied);
      const api::LockResult small = job->check_locks(doc({lock_entry(paths[i], asym(k_at[i], 0.01f))}, policy));
      CHECK(small.status.ok() && small.conflicts.empty());
    }
  }
  CHECK(job->get_locks().empty());

  // 3. River 7c (solved together with 7d): c <-> d no longer holds on that board, so only the dealt-card conflict
  //    remains and "apply_to_class" applies it.
  const Rows r7c = asym(2, 1.f);
  const api::LockResult c7_rej = job->check_locks(doc({lock_entry("X/X/D8s/X/X/D7c", r7c)}));
  CHECK(c7_rej.status.code == api::Code::kInvalidArgument && c7_rej.conflicts.size() == 1);
  if (!c7_rej.conflicts.empty()) CHECK(c7_rej.conflicts[0].runouts == api::StringVec{"7d"});
  const api::LockResult c7_cls = job->apply_locks(doc({lock_entry("X/X/D8s/X/X/D7c", r7c)}, "apply_to_class"));
  CHECK(c7_cls.status.ok() && c7_cls.applied && c7_cls.conflicts.size() == 1);
  CHECK(job->clear_locks().ok());
}

// (g) E10b exact symmetry under isomorphism: accepted rows within kSymmetryTolerance are averaged over the full
// suit-permutation orbit and renormalized in float before applying and storing; max_symmetry_adjustment reports the
// largest per-lock change; stored rows are bit-for-bit symmetric; per-seat gains vs exploitability agree and match
// an iso=false solve using the same symmetrized locks; monotone flops (3 interchangeable suits, |G|=6) symmetrize
// across the full S_3 orbit and reject 3-cycle violations.
TEST(api_e10b_exact_symmetry_and_monotone_orbit) {
  const std::string spot = flop_spot();  // QsJh2h: clubs (0) and diamonds (1) interchangeable
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  CHECK(st.ok() && bool(job));
  CHECK(job->build(spot, opts("cpu", 2, true)).ok());
  CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);
  CHECK(run_to(*job.p, 200));

  // 1. Copy own strategies on flop, turn, and river; add a 0.02 c/d perturbation at root (within 0.05 tolerance).
  const std::vector<std::string> paths = {"-", "B40", "X/X/D8s", "X/X/D8s/X/X/D7h"};
  std::vector<std::string> entries;
  {
    SolRef sol(job->solution());
    CHECK(bool(sol));
    for (size_t idx = 0; idx < paths.size(); ++idx) {
      api::NodeQuery q;
      q.path = paths[idx];
      q.fields = api::kStrategy | api::kReach;
      const api::NodeView v = sol->node(q);
      CHECK(v.status.ok());
      const size_t A = v.header.actions.size();
      Rows rows(A, std::vector<float>(size_t(kNumCombos), 0.f));
      for (size_t a = 0; a < A; ++a)
        for (size_t c = 0; c < size_t(kNumCombos); ++c) rows[a][c] = v.strategy[a * size_t(kNumCombos) + c];
      if (idx == 0) {
        // Perturb club-only combos by +0.02 on action 0 (or -0.02 if near 1) so root definitely needs symmetrization.
        for (int c = 0; c < kNumCombos; ++c) {
          if (v.reach[size_t(c)] <= 0) continue;
          const Hole h = combo_hole(c);
          const bool has_c = suit_of(h.c1) == 0 || suit_of(h.c2) == 0;
          const bool has_d = suit_of(h.c1) == 1 || suit_of(h.c2) == 1;
          if (!has_c || has_d) continue;
          const float delta = rows[0][size_t(c)] <= 0.9f ? 0.02f : -0.02f;
          rows[0][size_t(c)] += delta;
          if (rows[1][size_t(c)] >= delta && delta > 0) rows[1][size_t(c)] -= delta;
          else if (rows[2][size_t(c)] >= delta && delta > 0) rows[2][size_t(c)] -= delta;
          else if (delta < 0) rows[1][size_t(c)] -= delta;
        }
      }
      entries.push_back(lock_entry(paths[idx], rows));
    }
  }
  const api::LockResult chk = job->check_locks(doc(entries));
  CHECK(chk.status.ok() && chk.conflicts.empty());
  CHECK_EQ(chk.max_symmetry_adjustment.size(), paths.size());
  CHECK(chk.max_symmetry_adjustment[0] > 0.005 && chk.max_symmetry_adjustment[0] <= 0.025);

  const api::LockResult app = job->apply_locks(doc(entries));
  CHECK(app.status.ok() && app.applied && app.conflicts.empty());
  CHECK_EQ(app.max_symmetry_adjustment.size(), paths.size());
  CHECK_NEAR(app.max_symmetry_adjustment[0], chk.max_symmetry_adjustment[0], 1e-12);

  // Stored rows in the solver are bit-for-bit symmetric across c <-> d on every locked street.
  const auto cd_swap = suit_swap(0, 1);
  {
    SolRef sol(job->solution());
    for (const std::string& p : paths) {
      api::NodeQuery q;
      q.path = p;
      q.fields = api::kStrategy | api::kReach;
      const api::NodeView v = sol->node(q);
      CHECK(v.status.ok());
      const size_t A = v.header.actions.size();
      const int actor = v.header.actor;
      for (int c = 0; c < kNumCombos; ++c) {
        if (v.reach[size_t(actor) * size_t(kNumCombos) + size_t(c)] <= 0) continue;
        const int d = combo_index(permute_suit(combo_hole(c), cd_swap));
        if (v.reach[size_t(actor) * size_t(kNumCombos) + size_t(d)] <= 0) continue;
        for (size_t a = 0; a < A; ++a)
          CHECK(v.strategy[a * size_t(kNumCombos) + size_t(c)] == v.strategy[a * size_t(kNumCombos) + size_t(d)]);
      }
    }
  }

  // Re-checking the stored normalized document reports 0.0 symmetry adjustment on every lock.
  const std::string sym_doc = job->get_locks();
  const api::LockResult rechk = job->check_locks(sym_doc);
  CHECK(rechk.status.ok() && rechk.conflicts.empty());
  CHECK_EQ(rechk.max_symmetry_adjustment.size(), paths.size());
  for (double adj : rechk.max_symmetry_adjustment) CHECK(adj == 0.0);

  // Solving from iteration 0 with iso=true vs iso=false using the exact same symmetrized locks: per-seat gains and
  // exploitability agree tightly both internally and across iso=true / iso=false.
  auto find_m = [](const api::Progress& p, const char* id) -> double {
    for (const api::Metric& m : p.metrics)
      if (m.id == id) return m.value;
    return -1.0;
  };
  double expl[2]{}, g0[2]{}, g1[2]{};
  for (int use_iso : {0, 1}) {
    JobRef j(api::job_create("hu_postflop", st));
    CHECK(j->build(spot, opts("cpu", 2, use_iso != 0)).ok());
    CHECK(wait_state(*j.p, api::JobState::kReady).state == api::JobState::kReady);
    CHECK(j->apply_locks(sym_doc).applied);
    CHECK(run_to(*j.p, 1));
    {
      const api::Progress p1 = j->progress(UINT64_MAX);
      const double e1 = find_m(p1, "exploitability_pct");
      const double a1 = find_m(p1, "gain_pct_seat0");
      const double b1 = find_m(p1, "gain_pct_seat1");
      std::printf("    use_iso=%d it=1: expl=%.8f |mean-expl|=%.3e\n", use_iso, e1, std::fabs(0.5 * (a1 + b1) - e1));
      CHECK(std::fabs(0.5 * (a1 + b1) - e1) < 1e-5 * std::max(1.0, e1));
    }
    CHECK(run_to(*j.p, 300));
    const api::Progress p = j->progress(UINT64_MAX);
    expl[use_iso] = find_m(p, "exploitability_pct");
    g0[use_iso] = find_m(p, "gain_pct_seat0");
    g1[use_iso] = find_m(p, "gain_pct_seat1");
    CHECK(expl[use_iso] >= 0 && g0[use_iso] >= 0 && g1[use_iso] >= 0);
    std::printf("    use_iso=%d it=300: expl=%.8f g0=%.8f g1=%.8f |mean-expl|=%.3e\n", use_iso, expl[use_iso],
                g0[use_iso], g1[use_iso], std::fabs(0.5 * (g0[use_iso] + g1[use_iso]) - expl[use_iso]));
    CHECK(std::fabs(0.5 * (g0[use_iso] + g1[use_iso]) - expl[use_iso]) <
          (use_iso ? 1e-4 : 1e-5) * std::max(1.0, expl[use_iso]));
  }
  std::printf("    symmetrized 4-street lock (300 it): iso expl %.4f%% (%.4f/%.4f) vs no-iso %.4f%% (%.4f/%.4f)\n",
              expl[1], g0[1], g1[1], expl[0], g0[0], g1[0]);
  CHECK(std::fabs(expl[1] - expl[0]) < 0.02);
  CHECK(std::fabs(g0[1] - g0[0]) < 0.02);
  CHECK(std::fabs(g1[1] - g1[0]) < 0.02);

  // 2. Monotone flop QsJs2s: {c, d, h} are interchangeable (|G| = 6, S_3 orbit).
  const std::string mono =
      R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
      R"("players":[{"id":"BB","role":"OOP","stack":100},{"id":"BTN","role":"IP","stack":100}],)"
      R"("start":{"street":"flop","board":"QsJs2s","pot":40},)"
      R"("ranges":{"BB":"AK,AA,KK","BTN":"QQ,JJ,AK"},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
      R"("flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
      R"("turn":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
      R"("river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]},)"
      R"("add_allin_spr":0,"force_allin_spr":0,"merging":0,"raise_cap":[1,1,1],"cap_mode":"limit"}})";
  JobRef mjob(api::job_create("hu_postflop", st));
  CHECK(mjob->build(mono, opts("cpu", 2, true)).ok());
  CHECK(wait_state(*mjob.p, api::JobState::kReady).state == api::JobState::kReady);

  // The 6 offsuit AK combos using {c, d, h} form one S_3 orbit: AcKd, AdKc, AcKh, AhKc, AdKh, AhKd.
  const int c_orbit[6] = {
      combo_index(Hole{make_card(12, 0), make_card(11, 1)}),  // AcKd
      combo_index(Hole{make_card(12, 1), make_card(11, 0)}),  // AdKc
      combo_index(Hole{make_card(12, 0), make_card(11, 2)}),  // AcKh
      combo_index(Hole{make_card(12, 2), make_card(11, 0)}),  // AhKc
      combo_index(Hole{make_card(12, 1), make_card(11, 2)}),  // AdKh
      combo_index(Hole{make_card(12, 2), make_card(11, 1)}),  // AhKd
  };
  const float vals[6] = {0.48f, 0.49f, 0.50f, 0.50f, 0.51f, 0.52f};  // diameter 0.04 <= 0.05, mean = 0.50
  Rows mrows(2, std::vector<float>(size_t(kNumCombos), 0.5f));
  for (int j = 0; j < 6; ++j) {
    mrows[0][size_t(c_orbit[j])] = vals[j];
    mrows[1][size_t(c_orbit[j])] = 1.f - vals[j];
  }
  const api::LockResult mapp = mjob->apply_locks(doc({lock_entry("-", mrows)}));
  CHECK(mapp.status.ok() && mapp.applied && mapp.conflicts.empty());
  CHECK_EQ(mapp.max_symmetry_adjustment.size(), size_t(1));
  CHECK_NEAR(mapp.max_symmetry_adjustment[0], 0.02, 1e-5);
  {
    SolRef msol(mjob->solution());
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kStrategy;
    const api::NodeView v = msol->node(q);
    CHECK(v.status.ok());
    for (int j = 0; j < 6; ++j) {
      CHECK(v.strategy[size_t(c_orbit[j])] == v.strategy[size_t(c_orbit[0])]);
      CHECK(v.strategy[size_t(kNumCombos) + size_t(c_orbit[j])] == v.strategy[size_t(kNumCombos) + size_t(c_orbit[0])]);
      CHECK_NEAR(v.strategy[size_t(c_orbit[j])], 0.5, 1e-6);
    }
  }
  const api::LockResult mrechk = mjob->check_locks(mjob->get_locks());
  CHECK(mrechk.status.ok() && mrechk.max_symmetry_adjustment.size() == 1 && mrechk.max_symmetry_adjustment[0] == 0.0);

  // 3-cycle violation: every single transposition differs by 0.03 <= 0.05, while AcKd (0.47) vs AdKh (0.53) differ
  // by 0.06 > 0.05 (related by 3-cycle (c d h)). Must be rejected as unresolvable board-symmetry conflict!
  // Graph edges (single transpositions):
  //   c<->d: AcKd(0.47) <-> AdKc(0.50), AcKh(0.50) <-> AdKh(0.53), AhKc(0.50) <-> AhKd(0.50)
  //   c<->h: AcKd(0.47) <-> AhKd(0.50), AcKh(0.50) <-> AhKc(0.50), AdKc(0.50) <-> AdKh(0.53)
  //   d<->h: AcKd(0.47) <-> AcKh(0.50), AdKc(0.50) <-> AhKc(0.50), AdKh(0.53) <-> AhKd(0.50)
  // Every transposition diff <= 0.03, yet orbit diameter = 0.53 - 0.47 = 0.06 > 0.05!
  const float cyc[6] = {0.47f, 0.50f, 0.50f, 0.50f, 0.53f, 0.50f};
  for (int j = 0; j < 6; ++j) {
    mrows[0][size_t(c_orbit[j])] = cyc[j];
    mrows[1][size_t(c_orbit[j])] = 1.f - cyc[j];
  }
  const api::LockResult cyc_chk = mjob->check_locks(doc({lock_entry("-", mrows)}, "apply_to_class"));
  CHECK(cyc_chk.status.code == api::Code::kInvalidArgument);
  CHECK_EQ(cyc_chk.conflicts.size(), size_t(1));
  CHECK(cyc_chk.rebuild_offer);
}
