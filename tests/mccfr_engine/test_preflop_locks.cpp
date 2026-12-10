// MC18: node locking for nlhe_mccfr (docs/design/mc18.md; gui_contracts.md §4.13). The E10 calls on a preflop job
// (check, apply, clear, get), the document checks (errors, class conflicts, class symmetrization), the locked seat
// playing its lock and the other seat learning the exact best response to it on heads-up push/fold (the exact
// class evaluator: lock-aware gains), the exploit's value against the unlocked solve, "lock": false, Full save and
// continue with locks (bit for bit), and lock-then-clear = the unlocked solve.
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using namespace gs::api;
using nlohmann::json;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";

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
using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;

Progress wait_for(Job& j, JobState s, double seconds = 120) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

fs::path scratch(const std::string& name) {
  const fs::path d = fs::temp_directory_path() / "gpusolver_mc18_tests";
  fs::create_directories(d);
  return d / name;
}

const Metric* metric(const MetricVec& m, const std::string& id) {
  for (const Metric& x : m)
    if (x.id == id) return &x;
  return nullptr;
}

std::string hu_pushfold(double bb) {
  const std::array<double, 2> st{bb, bb};
  return gs::pushfold::pushfold_spot_json(gs::pushfold::pushfold_spot(2, st, 0.0));
}

// Deterministic, the chart convention (class equity: little noise, exact metrics with the committed table).
std::string opts() {
  return R"({"mode":"deterministic","traversals_per_iteration":4096,"batch":256,"seed":3,)"
         R"("terminal_model":"independent_classes","tables_dir":")" +
         kTables.string() + "\"}";
}

bool build(Job& job, const std::string& spot, const std::string& engine = "nlhe_mccfr",
           const std::string& o = opts()) {
  EngineOptions eo{engine, 2, Performance::kBalanced, o};
  if (!job.build(spot, eo).ok()) return false;
  return wait_for(job, JobState::kReady).state == JobState::kReady;
}

Progress go(Job& job, uint32_t to_iteration) {
  Targets t;
  t.target_metric = 0;  // never reached: the iteration cap ends the run
  t.max_iterations = to_iteration;
  job.go(t);
  return wait_for(job, JobState::kFinished);
}

NodeView node(Solution& s, const std::string& path, uint32_t fields = kStrategy) {
  NodeQuery q;
  q.path = path;
  q.fields = fields;
  return s.node(q);
}

// A class-level push range for the small blind (the root actor of heads-up push/fold: fold, all-in): class c
// pushes with probability (c % 4) / 3 (pure folds, pure pushes and two mixes), the same for every combo.
double push_prob(int cls) { return double(cls % 4) / 3.0; }

json lock_entry(const std::string& path, const std::vector<std::string>& actions, double (*p_last)(int)) {
  json fold = json::array(), push = json::array();
  for (int c = 0; c < gs::kNumCombos; ++c) {
    const double p = p_last(gs::hand_class_of_combo(c));
    fold.push_back(1.0 - p);
    push.push_back(p);
  }
  json e = {{"path", path}, {"strategy", json::array({fold, push})}};
  if (!actions.empty()) e["actions"] = actions;
  return e;
}

std::string doc(const json& locks, const std::string& iso = "") {
  json d = {{"schema", "gs.locks/1"}, {"locks", locks}};
  if (!iso.empty()) d["isomorphism"] = iso;
  return d.dump();
}

std::vector<std::string> tokens(const NodeView& v) {
  std::vector<std::string> t;
  for (const Action& a : v.header.actions) t.push_back(a.token);
  return t;
}

}  // namespace

// The (unadvertised) capability, check_locks without side effects, and every refusal: document errors (all reported, in order),
// paths that are not lockable, rows and action guards, class conflicts (no rebuild offer), engines and files
// without node locking.
TEST(mc18_locks_checks_and_refusals) {
  Status st;
  JobRef job(job_create("nlhe_mccfr", st));
  CHECK(job && build(*job.p, hu_pushfold(10)));
  if (!job) return;
  SolRef live(job->solution());
  // The capability (MC18's GUI part advertises it), in the registry and on the live solution; the root decision's
  // flag says it locks.
  CHECK(live && live->capabilities().node_locking);
  for (const EngineInfo& e : engines())
    if (e.id == "nlhe_mccfr") CHECK(e.caps.node_locking);
  const NodeView root = node(*live.p, "-");
  CHECK(root.flags.locks);
  const std::vector<std::string> acts = tokens(root);
  CHECK_EQ(acts.size(), size_t(2));
  const std::string push = acts.back();
  const json ok = lock_entry("-", acts, push_prob);

  // check_locks: counts, nothing applied.
  LockResult r = job->check_locks(doc(json::array({ok})));
  CHECK(r.status.ok());
  CHECK(!r.applied && r.locks == 1 && r.instances == 1 && r.rows == gs::kNumCombos && r.unlocked_rows == 0);
  CHECK(r.conflicts.empty() && r.errors.empty() && !r.rebuild_offer);
  CHECK(r.max_symmetry_adjustment.size() == 1 && r.max_symmetry_adjustment[0] == 0.0);
  CHECK(job->get_locks().empty());
  // Classes the lock leaves at all zero are not locked.
  json partial = ok;
  for (int c = 0; c < gs::kNumCombos; ++c)
    if (gs::hand_class_of_combo(c) >= 100) partial["strategy"][0][size_t(c)] = partial["strategy"][1][size_t(c)] = 0.0;
  int64_t want = 0;
  for (int c = 0; c < gs::kNumCombos; ++c) want += gs::hand_class_of_combo(c) < 100;
  CHECK_EQ(job->check_locks(doc(json::array({partial}))).rows, want);

  // Document errors: every failing lock, in order, with its pointer; nothing else reported.
  CHECK(job->check_locks("{").status.code == Code::kInvalidArgument);
  r = job->check_locks(R"({"schema":"gs.locks/2","locks":[]})");
  CHECK(r.status.code == Code::kInvalidArgument && r.status.location == "/schema" && r.errors.size() == 1);
  json bad_rows = ok;
  bad_rows["strategy"].push_back(ok["strategy"][0]);
  json bad_acts = ok;
  bad_acts["actions"] = json::array({"F", "C"});
  json neg = ok;
  neg["strategy"][1][7] = -1.0;
  r = job->check_locks(doc(json::array({ok, lock_entry(push + "/X", {}, push_prob), lock_entry("B999", {}, push_prob),
                                        bad_rows, bad_acts, neg, lock_entry("F", {}, push_prob)})));
  CHECK(r.status.code == Code::kNotFound);
  CHECK_EQ(r.errors.size(), size_t(6));
  if (r.errors.size() == 6) {
    CHECK(r.errors[0].lock == 1 && r.errors[0].status.location == "/locks/1/path");
    CHECK(r.errors[1].lock == 2 && r.errors[1].status.code == Code::kNotFound);
    CHECK(r.errors[2].status.location == "/locks/3/strategy");
    CHECK(r.errors[3].status.location == "/locks/4/actions");
    CHECK(r.errors[4].status.location == "/locks/5/strategy/1/7");
    CHECK(r.errors[5].lock == 6 && r.errors[5].status.code == Code::kInvalidArgument);  // a terminal
  }
  CHECK(r.conflicts.empty() && r.rows == 0 && r.max_symmetry_adjustment.empty());
  // The BB's node (facing the all-in) is lockable; a Pio node id is not a preflop path.
  CHECK(job->check_locks(doc(json::array({lock_entry(push, {}, push_prob)}))).status.ok());
  CHECK(job->check_locks(doc(json::array({lock_entry("r:0", {}, push_prob)}))).status.code == Code::kUnsupported);

  // Class conflicts: a class with some combos locked and others not, or rows more than 0.05 apart, is refused
  // under both isomorphism modes, without a rebuild offer.
  json half = ok;
  {
    int seen = 0;
    for (int c = 0; c < gs::kNumCombos && seen < 1; ++c)
      if (gs::hand_class_of_combo(c) == 1) {
        half["strategy"][0][size_t(c)] = half["strategy"][1][size_t(c)] = 0.0;  // one combo of class 1 unlocked
        ++seen;
      }
  }
  for (const std::string iso : {"reject", "apply_to_class"}) {
    r = job->check_locks(doc(json::array({ok, half}), iso));
    CHECK(r.status.code == Code::kInvalidArgument && r.status.location == "/locks/1/path");
    CHECK(r.conflicts.size() == 1 && r.conflicts[0].lock == 1 && !r.rebuild_offer && r.errors.empty());
    CHECK(r.conflicts[0].reason.find(gs::hand_class_name(1)) != std::string::npos);
  }
  json apart = ok;
  for (int c = 0; c < gs::kNumCombos; ++c)
    if (gs::hand_class_of_combo(c) == 2) {
      apart["strategy"][0][size_t(c)] = c % 2 ? 0.0 : 0.2;
      apart["strategy"][1][size_t(c)] = c % 2 ? 1.0 : 0.8;
    }
  CHECK(job->check_locks(doc(json::array({apart}))).conflicts.size() == 1);
  CHECK(job->apply_locks(doc(json::array({apart}))).status.code == Code::kInvalidArgument);
  CHECK(job->get_locks().empty());

  // Rows within 0.05 across a class are made exactly class-symmetric, and the change is reported.
  json near = ok;
  for (int c = 0; c < gs::kNumCombos; ++c)
    if (gs::hand_class_of_combo(c) == 5) {
      near["strategy"][0][size_t(c)] = c % 2 ? 0.48 : 0.52;
      near["strategy"][1][size_t(c)] = c % 2 ? 0.52 : 0.48;
    }
  r = job->apply_locks(doc(json::array({near})));
  CHECK(r.status.ok() && r.applied);
  CHECK(r.max_symmetry_adjustment.size() == 1 && r.max_symmetry_adjustment[0] > 0.01 &&
        r.max_symmetry_adjustment[0] < 0.03);
  const json kept = json::parse(job->get_locks());
  CHECK(kept["schema"] == "gs.locks/1" && kept["locks"].size() == 1);
  {
    double first = -1;
    bool same = true;
    for (int c = 0; c < gs::kNumCombos; ++c)
      if (gs::hand_class_of_combo(c) == 5) {
        const double v = kept["locks"][0]["strategy"][1][size_t(c)].get<double>();
        if (first < 0) first = v;
        same = same && v == first;
      }
    CHECK(same && std::fabs(first - 0.5) < 0.02);
  }
  CHECK(job->clear_locks().ok());
  CHECK(job->get_locks().empty());

  // pushfold_exact has no node locking; an opened solution cannot change its locks.
  JobRef pf(job_create("pushfold_exact", st));
  CHECK(pf && build(*pf.p, hu_pushfold(10), "pushfold_exact", R"({"tables_dir":")" + kTables.string() + "\"}"));
  if (pf) {
    SolRef s(pf->solution());
    CHECK(s && !s->capabilities().node_locking);
    CHECK(pf->apply_locks(doc(json::array({ok}))).status.code == Code::kUnsupported);
  }
}

// Heads-up push/fold 10 bb with the small blind locked to a class push range that is not an equilibrium: the
// small blind's strategy is the lock exactly, the big blind's converges to the exact best response to it (its
// lock-aware gain goes to 0, the locked seat's is 0 by definition), and the exploit's value shows against the
// unlocked solve: the big blind wins what the small blind gives up.
TEST(mc18_locked_pushfold_best_response) {
  Status st;
  JobRef job(job_create("nlhe_mccfr", st));
  CHECK(job && build(*job.p, hu_pushfold(10)));
  if (!job) return;
  SolRef live(job->solution());
  const NodeView root = node(*live.p, "-");
  const std::vector<std::string> acts = tokens(root);
  const int sb = root.header.actor, bb = 1 - sb;
  const LockResult r = job->apply_locks(doc(json::array({lock_entry("-", acts, push_prob)})));
  CHECK(r.status.ok() && r.applied && r.rows == gs::kNumCombos);
  const Progress p = go(*job.p, 32);
  CHECK(p.state == JobState::kFinished);
  bool logged = false;
  for (const std::string& l : job->progress(0).log) logged = logged || l.find("Locked 1 node") != std::string::npos;
  CHECK(logged);

  // The locked seat plays its lock (f32 of the normalized row).
  const NodeView v = node(*live.p, "-");
  double worst = 0;
  for (int c = 0; c < gs::kNumCombos; ++c)
    worst = std::max(worst, std::fabs(double(v.strategy[size_t(gs::kNumCombos) + size_t(c)]) -
                                      push_prob(gs::hand_class_of_combo(c))));
  CHECK(worst < 1e-6);

  // Gains: the locked seat none, the other close to none (the job's exact, lock-aware metrics).
  const Metric* g_sb = metric(p.metrics, "gain_pct_seat" + std::to_string(sb));
  const Metric* g_bb = metric(p.metrics, "gain_pct_seat" + std::to_string(bb));
  const Metric* nc = metric(p.metrics, "nashconv_mbb");
  CHECK(g_sb && g_bb && nc);
  if (g_sb && g_bb && nc) {
    std::printf("    locked SB: gain %% pot SB %.3g BB %.3g, nashconv %.3g mbb\n", g_sb->value, g_bb->value, nc->value);
    CHECK(g_sb->value == 0.0);
    CHECK(g_bb->value >= 0 && g_bb->value < 0.3);  // % of the 1.5 bb pot (measured 0.15)
  }

  // The exact best response to the lock (class evaluator) against the big blind's trained strategy.
  const auto tables = gs::pushfold::load_equity_tables_from_dir(2, gs::pushfold::TerminalModel::kTrueGame, kTables.string());
  const auto tree = gs::pushfold::compile_or_throw(gs::pushfold::pushfold_spot(2, std::array<double, 2>{10, 10}, 0.0));
  const gs::pushfold::ClassGame cg(tree, tables, gs::pushfold::TerminalModel::kTrueGame);
  std::vector<double> prof = gs::pushfold::uniform_profile(tree);
  const auto& dec = tree.decision_nodes();
  CHECK_EQ(dec.size(), size_t(2));
  const NodeView facing = node(*live.p, acts.back());
  CHECK(facing.header.actor == bb);
  for (size_t d = 0; d < dec.size(); ++d) {
    const size_t k = tree.node(dec[d]).num_edges;
    const bool sb_node = tree.node(dec[d]).actor == sb;
    double* row = prof.data() + size_t(tree.action_offset(int32_t(d))) * 169;
    for (int c = 0; c < 169; ++c) {
      std::array<int, 12> cc{};
      gs::hand_class_combos(c, cc);
      for (size_t a = 0; a < k; ++a)
        row[size_t(c) * k + a] = sb_node ? (a + 1 == k ? push_prob(c) : 1 - push_prob(c))
                                         : facing.strategy[a * gs::kNumCombos + size_t(cc[0])];
    }
  }
  const gs::pushfold::Evaluation ev = gs::pushfold::evaluate_exact(cg, prof);
  int decided = 0, agree = 0;
  for (size_t d = 0; d < dec.size(); ++d) {
    if (tree.node(dec[d]).actor != bb) continue;
    const size_t k = tree.node(dec[d]).num_edges;
    const size_t base = size_t(tree.action_offset(int32_t(d))) * 169;
    for (int c = 0; c < 169; ++c) {
      const double q0 = ev.action_value_bb[base + size_t(c) * k], q1 = ev.action_value_bb[base + size_t(c) * k + 1];
      if (std::fabs(q1 - q0) < 0.25) continue;  // close to indifferent (bb per dealt hand of the class)
      ++decided;
      agree += prof[base + size_t(c) * k + (q1 > q0 ? 1 : 0)] > 0.9;
    }
  }
  std::printf("    BB best response: %d of %d clearly decided classes agree; BB gain %.3g mbb\n", agree, decided,
              ev.gain_bb[size_t(bb)] * 1000);
  CHECK(decided > 100);
  CHECK_EQ(agree, decided);
  CHECK(ev.gain_bb[size_t(bb)] * 1000 < 4.5);  // measured 2.3

  // The exploit's value: the unlocked solve against the locked one, per seat (exact values, mbb/hand).
  JobRef plain(job_create("nlhe_mccfr", st));
  CHECK(plain && build(*plain.p, hu_pushfold(10)));
  const Progress pp = go(*plain.p, 32);
  const Metric* ev_sb_locked = metric(p.metrics, "ev_seat" + std::to_string(sb));
  const Metric* ev_bb_locked = metric(p.metrics, "ev_seat" + std::to_string(bb));
  const Metric* ev_sb_plain = metric(pp.metrics, "ev_seat" + std::to_string(sb));
  const Metric* ev_bb_plain = metric(pp.metrics, "ev_seat" + std::to_string(bb));
  CHECK(ev_sb_locked && ev_bb_locked && ev_sb_plain && ev_bb_plain);
  CHECK(!metric(pp.metrics, "gain_pct_seat0"));  // gains are reported with locks only
  if (ev_sb_locked && ev_bb_locked && ev_sb_plain && ev_bb_plain) {
    std::printf("    EV mbb/hand: SB %.1f locked vs %.1f, BB %.1f locked vs %.1f\n", ev_sb_locked->value,
                ev_sb_plain->value, ev_bb_locked->value, ev_bb_plain->value);
    CHECK(ev_bb_locked->value - ev_bb_plain->value > 50);  // the BB exploits the lock
    CHECK_NEAR(ev_sb_locked->value + ev_bb_locked->value, 0.0, 1e-6);
  }
}

// "lock": false writes the rows once (the strategy is the row at once, then evolves) and is never kept; a later
// lock:false entry on a locked node cuts its classes from the kept lock:true entry.
TEST(mc18_lock_false_writes_once) {
  Status st;
  JobRef job(job_create("nlhe_mccfr", st));
  CHECK(job && build(*job.p, hu_pushfold(10)));
  if (!job) return;
  CHECK(go(*job.p, 2).state == JobState::kFinished);
  SolRef live(job->solution());
  json once = lock_entry("-", {}, push_prob);
  once["lock"] = false;
  LockResult r = job->apply_locks(doc(json::array({once})));
  CHECK(r.status.ok() && r.applied && r.rows == 0 && r.unlocked_rows == gs::kNumCombos && r.instances == 1);
  CHECK(job->get_locks().empty());
  NodeView v = node(*live.p, "-");
  double worst = 0;
  for (int c = 0; c < gs::kNumCombos; ++c)
    worst = std::max(worst, std::fabs(double(v.strategy[size_t(gs::kNumCombos) + size_t(c)]) -
                                      push_prob(gs::hand_class_of_combo(c))));
  CHECK(worst < 1e-6);
  CHECK(go(*job.p, 4).state == JobState::kFinished);
  v = node(*live.p, "-");
  worst = 0;
  for (int c = 0; c < gs::kNumCombos; ++c)
    worst = std::max(worst, std::fabs(double(v.strategy[size_t(gs::kNumCombos) + size_t(c)]) -
                                      push_prob(gs::hand_class_of_combo(c))));
  CHECK(worst > 0.05);  // evolved

  // lock:true, then lock:false on the classes below 20: the kept entry locks classes 20 and up only.
  json low = lock_entry("-", {}, push_prob);
  low["lock"] = false;
  for (int c = 0; c < gs::kNumCombos; ++c)
    if (gs::hand_class_of_combo(c) >= 20) low["strategy"][0][size_t(c)] = low["strategy"][1][size_t(c)] = 0.0;
  r = job->apply_locks(doc(json::array({lock_entry("-", {}, push_prob), low})));
  CHECK(r.status.ok() && r.rows + r.unlocked_rows == gs::kNumCombos && r.unlocked_rows > 0 && r.rows > 0);
  const json kept = json::parse(job->get_locks());
  CHECK(kept["locks"].size() == 1 && kept["locks"][0].contains("combos"));
  int64_t n = 0;
  bool right = true;
  for (int c = 0; c < gs::kNumCombos; ++c) {
    const bool on = kept["locks"][0]["combos"][size_t(c)].get<int>() != 0;
    n += on;
    right = right && on == (gs::hand_class_of_combo(c) >= 20);
  }
  CHECK(right && n == r.rows);
  // Re-applying the kept document locks the same rows.
  CHECK_EQ(job->check_locks(job->get_locks()).rows, r.rows);
}

// Locks are saved (Full and Standard: the `locks` section), an opened file reports them and refuses changes, and a
// continued Full save re-applies them: 4 + 4 rounds = 8 rounds bit for bit. Lock then clear = never locked.
TEST(mc18_locks_save_continue_and_clear) {
  Status st;
  const std::string spot = hu_pushfold(10);
  const std::string d = doc(json::array({lock_entry("-", {}, push_prob)}));
  const fs::path full = scratch("locked_full.gsol"), std_file = scratch("locked_std.gsol");
  const fs::path cont = scratch("locked_cont.gsol"), ref = scratch("locked_ref.gsol");
  JobRef a(job_create("nlhe_mccfr", st));
  CHECK(a && build(*a.p, spot) && a->apply_locks(d).applied);
  if (!a) return;
  CHECK(go(*a.p, 4).state == JobState::kFinished);
  const std::string kept = a->get_locks();
  CHECK(!kept.empty());
  CHECK(a->save(full.string(), SaveMode::kFull).status.ok());
  CHECK(a->save(std_file.string(), SaveMode::kStandard).status.ok());
  for (const fs::path& f : {full, std_file}) CHECK(gs::mccfr_engine::read_preflop_header(f.string()).locks_json == kept);
  SolRef opened(solution_open(full.string(), kLoadDefault, st));
  CHECK(opened && st.ok());
  if (opened) {
    CHECK(opened->locks_json() == kept);
    CHECK(!opened->capabilities().node_locking);
    CHECK(!node(*opened.p, "-").flags.locks);  // the capability bounds the node flag (read-only in the app)
  }

  JobRef b(job_create("nlhe_mccfr", st));
  CHECK(b && b->build_from_file(full.string(), {"nlhe_mccfr", 3, Performance::kBalanced, ""}).ok());
  if (!b) return;
  Progress pb = wait_for(*b.p, JobState::kReady);
  CHECK(pb.state == JobState::kReady);
  CHECK(b->get_locks() == kept);
  bool logged = false;
  for (const std::string& l : b->progress(0).log) logged = logged || l.find("Locks restored") != std::string::npos;
  CHECK(logged);
  CHECK(go(*b.p, 8).iteration == 8u);
  CHECK(b->save(cont.string(), SaveMode::kFull).status.ok());
  JobRef c(job_create("nlhe_mccfr", st));
  CHECK(c && build(*c.p, spot) && c->apply_locks(d).applied);
  CHECK(go(*c.p, 8).state == JobState::kFinished);
  CHECK(c->save(ref.string(), SaveMode::kFull).status.ok());
  const auto fc = gs::mccfr_engine::read_preflop_header(cont.string());
  const auto fr = gs::mccfr_engine::read_preflop_header(ref.string());
  for (const char* sec : {"strategy/preflop", "state/regrets", "state/averages", "locks"})
    CHECK(gs::mccfr_engine::raw_section(fc, sec) == gs::mccfr_engine::raw_section(fr, sec));

  // Lock, clear, solve = solve.
  const fs::path cleared = scratch("cleared.gsol"), plain = scratch("plain.gsol");
  JobRef x(job_create("nlhe_mccfr", st));
  CHECK(x && build(*x.p, spot) && x->apply_locks(d).applied && x->clear_locks().ok());
  CHECK(x->get_locks().empty());
  CHECK(go(*x.p, 4).state == JobState::kFinished);
  CHECK(x->save(cleared.string(), SaveMode::kFull).status.ok());
  JobRef y(job_create("nlhe_mccfr", st));
  CHECK(y && build(*y.p, spot));
  CHECK(go(*y.p, 4).state == JobState::kFinished);
  CHECK(y->save(plain.string(), SaveMode::kFull).status.ok());
  const auto fx = gs::mccfr_engine::read_preflop_header(cleared.string());
  const auto fy = gs::mccfr_engine::read_preflop_header(plain.string());
  CHECK(fx.locks_json.empty());
  for (const char* sec : {"strategy/preflop", "state/regrets", "state/averages"})
    CHECK(gs::mccfr_engine::raw_section(fx, sec) == gs::mccfr_engine::raw_section(fy, sec));
}

// A frequency lock for a pool tendency ("the big blind folds 40% to the all-in"): adjust_lock_strategy on the
// node's view (strategy, action values and reach per combo, class by class identical) moves the classes that lose
// least first; its rows pass the class check as they are, and the locked node folds 40% from then on.
TEST(mc18_frequency_lock) {
  Status st;
  JobRef job(job_create("nlhe_mccfr", st));
  CHECK(job && build(*job.p, hu_pushfold(10)));
  if (!job) return;
  CHECK(go(*job.p, 8).state == JobState::kFinished);
  SolRef live(job->solution());
  const std::vector<std::string> acts = tokens(node(*live.p, "-"));
  const std::string facing = acts.back();
  const NodeView v = node(*live.p, facing, kStrategy | kReach | kActionValues);
  CHECK(v.status.ok() && v.header.actions.size() == 2);
  const int actor = v.header.actor;
  LockAdjust in;
  in.strategy = v.strategy;
  in.action_ev = v.action_ev;
  in.weights.assign(v.reach.begin() + ptrdiff_t(actor) * gs::kNumCombos,
                    v.reach.begin() + ptrdiff_t(actor + 1) * gs::kNumCombos);
  in.target = {0.4f, 0.6f};
  const LockAdjustResult adj = adjust_lock_strategy(in);
  CHECK(adj.status.ok() && adj.achieved.size() == 2);
  if (!adj.status.ok() || adj.achieved.size() != 2) return;
  CHECK(std::fabs(adj.achieved[0] - 0.4f) < 1e-3);
  json rows = json::array();
  for (size_t a = 0; a < 2; ++a)
    rows.push_back(std::vector<float>(adj.strategy.begin() + ptrdiff_t(a) * gs::kNumCombos,
                                      adj.strategy.begin() + ptrdiff_t(a + 1) * gs::kNumCombos));
  const LockResult r = job->apply_locks(doc(json::array({{{"path", facing}, {"strategy", rows}}})));
  CHECK(r.status.ok() && r.applied && r.rows == gs::kNumCombos);
  CHECK(r.max_symmetry_adjustment.size() == 1 && r.max_symmetry_adjustment[0] < 1e-6);
  CHECK(go(*job.p, 10).state == JobState::kFinished);
  const NodeView after = node(*live.p, facing);
  CHECK(after.header.action_freq.size() == 2 && std::fabs(after.header.action_freq[0] - 0.4) < 1e-3);
}

namespace {
// Mean over the 169 classes of |p - q| for the last action's probability at `path` (class representatives).
double class_diff(Solution& a, Solution& b, const std::string& path) {
  const NodeView va = node(a, path), vb = node(b, path);
  const size_t k = va.header.actions.size();
  if (k == 0 || va.strategy.size() != k * gs::kNumCombos || vb.strategy.size() != va.strategy.size()) return 1e9;
  double sum = 0;
  for (int c = 0; c < 169; ++c) {
    std::array<int, 12> cc{};
    gs::hand_class_combos(c, cc);
    const size_t i = (k - 1) * gs::kNumCombos + size_t(cc[0]);
    sum += std::fabs(double(va.strategy[i]) - double(vb.strategy[i]));
  }
  return sum / 169.0;
}
}  // namespace

// Lock, train under the lock, clear, train on: the solve returns to the unlocked one. Heads-up push/fold 10 bb,
// 8 unlocked rounds, 16 rounds with the small blind locked to a non-equilibrium range (the big blind's tables
// learn to exploit it; the small blind's keep what they held), then the locks are cleared and both jobs run on to
// 128 and 512 rounds. The locked phase moves the big blind far from the unlocked solve; afterwards both seats'
// strategies, the exact NashConv and the seat values converge back to the never-locked solve's.
TEST(mc18_lock_train_clear_converges_back) {
  Status st;
  const std::string spot = hu_pushfold(10);
  JobRef a(job_create("nlhe_mccfr", st)), b(job_create("nlhe_mccfr", st));
  CHECK(a && build(*a.p, spot) && b && build(*b.p, spot));
  if (!a || !b) return;
  SolRef la(a->solution()), lb(b->solution());
  const std::vector<std::string> acts = tokens(node(*la.p, "-"));
  const std::string facing = acts.back();
  CHECK(go(*a.p, 8).iteration == 8u && go(*b.p, 8).iteration == 8u);
  const LockResult r = a->apply_locks(doc(json::array({lock_entry("-", acts, push_prob)})));
  CHECK(r.status.ok() && r.applied);
  CHECK(go(*a.p, 24).iteration == 24u && go(*b.p, 24).iteration == 24u);
  const double bb_locked = class_diff(*la.p, *lb.p, facing);
  CHECK(a->clear_locks().ok());
  CHECK(a->get_locks().empty());
  // Right after clearing, the small blind reports its own (pre-lock) average again, not the lock.
  const double sb_cleared = class_diff(*la.p, *lb.p, "-");
  {
    const NodeView v = node(*la.p, "-");
    double off_lock = 0;
    for (int c = 0; c < 169; ++c) {
      std::array<int, 12> cc{};
      gs::hand_class_combos(c, cc);
      off_lock += std::fabs(double(v.strategy[size_t(gs::kNumCombos) + size_t(cc[0])]) - push_prob(c)) / 169.0;
    }
    std::printf("    SB right after clearing: %.3g from the lock\n", off_lock);
    CHECK(off_lock > 0.1);
  }
  // Train on, unlocked, to 128 and 512 rounds: the gaps to the never-locked solve shrink (the stale locked-phase
  // contributions to the linear averages weigh about (24 / t)^2) and end within tolerance.
  struct Gap {
    double bb, sb, nc_a, nc_b, ev_a, ev_b;
  };
  const auto gap_at = [&](uint32_t end) {
    const Progress qa = go(*a.p, end), qb = go(*b.p, end);
    CHECK(qa.iteration == end && qb.iteration == end);
    CHECK(!metric(qa.metrics, "gain_pct_seat0"));  // the cleared job's metrics are the unlocked game's
    const Metric* na = metric(qa.metrics, "nashconv_mbb");
    const Metric* nb = metric(qb.metrics, "nashconv_mbb");
    const Metric* ea = metric(qa.metrics, "ev_seat0");
    const Metric* eb = metric(qb.metrics, "ev_seat0");
    CHECK(na && nb && ea && eb);
    Gap g{class_diff(*la.p, *lb.p, facing), class_diff(*la.p, *lb.p, "-"), na ? na->value : 1e9,
          nb ? nb->value : 0.0, ea ? ea->value : 1e9, eb ? eb->value : 0.0};
    std::printf("    %4u rounds: class diff BB %.3g SB %.3g; NashConv %.3g vs %.3g mbb; EV seat 0 %.2f vs %.2f\n", end,
                g.bb, g.sb, g.nc_a, g.nc_b, g.ev_a, g.ev_b);
    return g;
  };
  std::printf("    after the locked phase: class diff BB %.3g; SB right after clearing %.3g\n", bb_locked, sb_cleared);
  CHECK(bb_locked > 0.1);  // the lock moved the unlocked seat (measured 0.17)
  const Gap g128 = gap_at(128), g512 = gap_at(512);
  // Measured: 128 rounds BB 0.021, SB 0.035, NashConv 9.4 vs 2.0; 512 rounds BB 0.0021, SB 0.0051, NashConv 1.31
  // vs 0.88, EV seat 0 0.21 mbb apart.
  CHECK(g512.bb < g128.bb / 3 && g512.sb < g128.sb / 3);
  CHECK(g512.nc_a - g512.nc_b < (g128.nc_a - g128.nc_b) / 3);
  CHECK(g512.bb < 0.01 && g512.sb < 0.015);
  CHECK(g512.nc_a < 2 * g512.nc_b + 0.5);
  CHECK(std::fabs(g512.ev_a - g512.ev_b) < 2.0);
}

// Targets::target_seat on a preflop job: the locked solve stops on the chosen seat's lock-aware gain
// (gain_pct_seat<s>) once it is under the target.
TEST(mc18_target_seat_stops_on_gain) {
  Status st;
  JobRef job(job_create("nlhe_mccfr", st));
  CHECK(job && build(*job.p, hu_pushfold(10)));
  if (!job) return;
  SolRef live(job->solution());
  const NodeView root = node(*live.p, "-");
  const int bb = 1 - root.header.actor;
  CHECK(job->apply_locks(doc(json::array({lock_entry("-", tokens(root), push_prob)}))).applied);
  Targets t;
  t.target_metric = 0.3;  // % pot
  t.target_seat = bb;
  t.max_iterations = 400;
  CHECK(job->go(t).ok());
  const Progress p = wait_for(*job.p, JobState::kFinished);
  const Metric* g = metric(p.metrics, "gain_pct_seat" + std::to_string(bb));
  const Metric* apr = metric(p.metrics, "avg_pos_regret_mbb");
  std::printf("    stopped at %u (%s); BB gain %.3g %% pot, avg_pos_regret %.3g mbb\n", p.iteration,
              p.stop_reason.c_str(), g ? g->value : -1.0, apr ? apr->value : -1.0);
  CHECK(p.stop_reason == "accuracy reached");
  CHECK(p.iteration < 400u);
  CHECK(g && g->value <= 0.3);
  // Not checked: that the primary metric was still above 0.3 at the stop. The gain is measured on a time cadence,
  // so on a slow machine (2-core CI runners: stopped at 232 with avg_pos_regret 0.19) both can be below the target
  // by the time the gain is read. Which metric JobCore stops on is covered exactly by
  // api_job_core_target_seat_seeds_last_metric (tests/api/test_session.cpp).
  CHECK(apr != nullptr);
}
