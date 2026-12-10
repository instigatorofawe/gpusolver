// UA1 (docs/design/unified_app.md §3.2, gui_contracts.md §4.15): node flags and live seats on the heads-up
// backends (the HU engine live and opened, the W0 stub), the two-seat view on a hand-made N-seat node, and the
// C7 fixtures that carry the new fields. The blueprint's side is in tests/mccfr_engine/test_blueprint_api.cpp
// (ua1_*), the nlhe_mccfr stub's in test_mccfr_stub.cpp.
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "../temp_dir.hpp"
#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

using namespace gs::api;
using nlohmann::json;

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
using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;

Progress wait_for(Job& j, JobState s, int seconds = 120) {
  Progress p;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < end) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

// Small ranges, a one-size tree: a flop spot (turn and river deals below) and a river spot (no deal at all).
const char* kFlopSpot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("seats":[{"id":"BB","stack":80,"range":"AA,KK,KQs,JTs,T9s,A5s"},{"id":"BTN","stack":80,"range":"QQ,JJ,AKs,98s,KJs,AK"}],)"
    R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";
const char* kRiverSpot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("start":{"street":"river","board":"QsJh8h2h5c","pot":40},)"
    R"("seats":[{"id":"BB","stack":80,"range":"AA,KK,KQs,JTs,T9s"},{"id":"BTN","stack":80,"range":"QQ,JJ,AKs,98s,KJs"}],)"
    R"("tree":{"kind":"sizes","sizes":{"river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]}}})";

SolRef solve(JobRef& job, const std::string& spot, const char* engine, uint32_t iterations) {
  Status st;
  job.p = job_create(engine, st);
  if (!job) return SolRef();
  EngineOptions o;
  o.engine_id = engine;
  o.threads = 2;
  if (std::string(engine) == "hu_postflop") o.engine_json = R"({"backend":"cpu","isomorphism":true})";
  if (!job->build(spot, o).ok() || wait_for(*job.p, JobState::kReady).state != JobState::kReady) return SolRef();
  Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  if (!job->go(t).ok() || wait_for(*job.p, JobState::kFinished).state != JobState::kFinished) return SolRef();
  return SolRef(job->solution());
}

NavResult nav(Solution& s, const std::string& path, uint32_t fields = kStrategy | kReach) {
  NodeQuery q;
  q.path = path;
  q.fields = fields;
  return s.navigate(q);
}

bool no_postflop_state(const NodeFlags& f) {
  return f.postflop == PostflopState::kNone && !f.postflop_available && f.postflop_reason.empty();
}

json read_json(const std::string& rel) {
  std::ifstream f(std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

}  // namespace

// The HU engine: both seats play every node; decisions are lockable (live) and editable; runouts wherever a turn
// or river deal is on the line or still to come; nothing is abstracted. An opened file cannot lock.
TEST(api_ua1_hu_engine_flags) {
  JobRef job;
  SolRef live = solve(job, kFlopSpot, "hu_postflop", 20);
  CHECK(bool(live));
  if (!live) return;
  const NavResult root = nav(*live.p, "-");
  CHECK(root.status.ok() && root.node.live_seats == (I32Vec{0, 1}));
  const NodeFlags& f = root.node.flags;
  CHECK(!f.abstracted && f.runouts && f.locks && f.tree_edit && no_postflop_state(f));
  CHECK(live_seat_view(root.node).reach == root.node.reach);  // heads-up: unchanged
  const NavResult ch = nav(*live.p, "X/X");  // the turn deal
  CHECK(ch.status.ok() && ch.node.header.kind == NodeKind::kChance && ch.node.header.street == Street::kFlop);
  CHECK(ch.node.flags.runouts && !ch.node.flags.locks && !ch.node.flags.tree_edit && no_postflop_state(ch.node.flags));
  const NavResult rv = nav(*live.p, "X/X/D3c/X/X/D4d");
  CHECK(rv.status.ok() && rv.node.header.street == Street::kRiver);
  CHECK(rv.node.flags.runouts && rv.node.flags.locks && rv.node.live_seats == (I32Vec{0, 1}));
  const ChanceView cv = live->chance("X/X");
  CHECK(cv.status.ok() && cv.postflop == PostflopState::kNone && cv.postflop_reason.empty());
  // The capabilities bound the flags: an opened file cannot lock.
  gs::test::ScopedTempDir dir("ua1_hu");
  const std::string file = (dir.path() / "flop.isol").string();
  CHECK(job->save(file, SaveMode::kStandard).status.ok());
  Status os;
  SolRef opened(solution_open(file, kLoadDefault, os));
  CHECK(os.ok() && bool(opened));
  if (opened) {
    CHECK(!opened->capabilities().node_locking);
    const NavResult o = nav(*opened.p, "-");
    CHECK(o.status.ok() && !o.node.flags.locks && o.node.flags.tree_edit && o.node.flags.runouts);
    CHECK(opened->node({"-", kStrategy, 0, true, false}).flags.locks == false);
  }
  // A river spot has no deal anywhere: no runouts.
  JobRef rjob;
  SolRef river = solve(rjob, kRiverSpot, "hu_postflop", 10);
  CHECK(bool(river));
  if (river) {
    const NavResult r = nav(*river.p, "-");
    CHECK(r.status.ok() && !r.node.flags.runouts && r.node.flags.locks && r.node.live_seats == (I32Vec{0, 1}));
  }
  // An error answer carries no flags.
  const NavResult bad = nav(*live.p, "X/B99");
  CHECK(!bad.status.ok() && !bad.node.flags.locks && bad.node.live_seats.empty());
}

// The W0 stub: the same structural flags; its capabilities (no tree editing) bound them.
TEST(api_ua1_hu_stub_flags) {
  JobRef job;
  SolRef sol = solve(job, "", "hu_postflop_stub", 30);
  CHECK(bool(sol));
  if (!sol) return;
  const Capabilities caps = sol->capabilities();
  const NavResult root = nav(*sol.p, "-");
  CHECK(root.status.ok() && root.node.live_seats == (I32Vec{0, 1}));
  CHECK(root.node.flags.runouts == caps.runouts && root.node.flags.locks == caps.node_locking);
  CHECK(root.node.flags.tree_edit == caps.tree_editing && !root.node.flags.abstracted);
  CHECK(no_postflop_state(root.node.flags));
  const NavResult ch = nav(*sol.p, "X/B18/C");
  CHECK(ch.status.ok() && ch.node.header.kind == NodeKind::kChance);
  CHECK(!ch.node.flags.locks && !ch.node.flags.tree_edit && ch.node.flags.runouts == caps.runouts);
}

// live_seat_view on a hand-made three-seat postflop node: rows, entries, the actor and the action seats move to
// the two live seats; everything per actor stays.
TEST(api_ua1_live_seat_view) {
  NodeView v;
  v.seats = {{0, "SB", "SB"}, {1, "BB", "BB"}, {2, "BTN", "BTN"}};
  v.live_seats = {1, 2};
  v.header.actor = 2;
  v.header.stacks = {100, 200, 300};
  v.header.committed = {1, 2, 3};
  Action a;
  a.seat = 2;
  v.header.actions = {a, a};
  const size_t N = size_t(kNumCombos);
  for (FloatVec* m : {&v.reach, &v.ev, &v.ev_se, &v.equity, &v.matchups}) {
    m->resize(3 * N);
    for (size_t i = 0; i < m->size(); ++i) (*m)[i] = float(i / N) + float(i % N) * 1e-4f;
  }
  v.present.assign(3 * N, 0);
  for (size_t i = N; i < 3 * N; ++i) v.present[i] = 1;
  v.strategy.assign(2 * N, 0.5f);
  v.seat_combos = {10, 20, 30};
  v.seat_ev = {1, 2, 3};
  v.seat_equity = {0, 0.4, 0.6};
  v.action_freq = {0.5, 0.5};
  v.flags.abstracted = true;
  const NodeView w = live_seat_view(v);
  CHECK(w.status.ok() && w.seats.size() == 2 && w.seats[0].id == "BB" && w.seats[1].index == 2);
  CHECK(w.reach.size() == 2 * N && w.reach[0] == 1.f && w.reach[N] == 2.f && w.ev[N + 5] == v.ev[2 * N + 5]);
  CHECK(w.present.size() == 2 * N && w.present[0] == 1 && w.matchups[7] == v.matchups[N + 7]);
  CHECK(w.ev_se.size() == 2 * N && w.ev_se[N + 3] == v.ev_se[2 * N + 3]);  // MC19: errors move with the values
  CHECK(w.eqr.empty());  // empty stays empty
  CHECK(w.seat_combos == (DoubleVec{20, 30}) && w.seat_ev == (DoubleVec{2, 3}) && w.seat_equity == (DoubleVec{0.4, 0.6}));
  CHECK(w.header.stacks == (I64Vec{200, 300}) && w.header.committed == (I64Vec{2, 3}));
  CHECK(w.header.actor == 1 && w.header.actions[0].seat == 1 && w.header.actions[1].seat == 1);
  CHECK(w.strategy == v.strategy && w.action_freq == v.action_freq && w.flags.abstracted);
  CHECK(w.live_seats == v.live_seats);
  // Idempotent; other views come back unchanged.
  CHECK(live_seat_view(w).reach == w.reach && live_seat_view(w).header.actor == 1);
  NodeView multi = v;
  multi.live_seats = {0, 1, 2};
  CHECK(live_seat_view(multi).seats.size() == 3);
  NodeView pre = v;
  pre.live_seats.clear();
  CHECK(live_seat_view(pre).reach.size() == 3 * N);
  NodeView bad = v;
  bad.live_seats = {1, 7};
  CHECK(live_seat_view(bad).seats.size() == 3);
  NodeView err = v;
  err.status = {Code::kNotFound, "x", ""};
  CHECK(live_seat_view(err).seats.size() == 3);
  // MC14: two seats left in a three-way pot (a postflop fold) have no two-seat form.
  NodeView pot3 = v;
  pot3.flags.pot_players = 3;
  const NodeView p3 = live_seat_view(pot3);
  CHECK(p3.status.ok() && p3.seats.size() == 3 && p3.reach.size() == 3 * N && p3.header.actor == 2);
  NodeView pot2 = v;
  pot2.flags.pot_players = 2;
  CHECK(live_seat_view(pot2).seats.size() == 2);
}

// The C7 fixtures carry the new fields (dump_fixtures writes them; the reproduce checks keep them current).
TEST(api_ua1_fixtures) {
  const json hu = read_json("tests/fixtures/api/nav_root.json");
  const json& f = hu["node"]["flags"];
  CHECK(f["runouts"] == true && f["locks"] == true && f["tree_edit"] == false && f["abstracted"] == false);
  CHECK(f["postflop"] == "none" && f["postflop_available"] == false && f["postflop_reason"] == "");
  CHECK(hu["node"]["live_seats"] == json::array({0, 1}));
  CHECK(read_json("tests/fixtures/api/chance_X_B18_C.json")["postflop"] == "none");
  const json hroot = read_json("tests/fixtures/mccfr/api/nav_F_F_F_R250_F_C.json")["node"];
  CHECK(hroot["flags"]["postflop"] == "no_postflop" && hroot["live_seats"] == json::array({1, 5}));
  CHECK(hroot["flags"]["postflop_reason"] == "this solution has no postflop");
  const json mroot = read_json("tests/fixtures/mccfr/api/nav_3way_F_F_F_R250_C_C.json")["node"];
  CHECK(mroot["flags"]["postflop"] == "multiway" && mroot["live_seats"] == json::array({0, 1, 5}));
  const json mch = read_json("tests/fixtures/mccfr/api/chance_3way_F_F_F_R250_C_C.json");
  CHECK(mch["status"]["code"] == "not_found" && mch["postflop"] == "multiway");
  CHECK(mch["postflop_reason"] == "multiway: ends at equity" && mch["cards_per_deal"] == 3);
  const json hch = read_json("tests/fixtures/mccfr/api/chance_F_F_F_R250_F_C.json");
  CHECK(hch["status"]["code"] == "not_found" && hch["postflop"] == "no_postflop");
  const json pre = read_json("tests/fixtures/mccfr/api/nav_root.json")["node"];
  CHECK(pre["flags"]["postflop"] == "none" && pre["live_seats"].empty() && pre["flags"]["locks"] == false);
}
