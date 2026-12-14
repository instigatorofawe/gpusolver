// PL6w (docs/design/pl6.md §10): Solution::query_hands wired to the exact PLO engine. W1 routing (a live
// job's pages equal PL6's query_hands over omaha_query_data of the same solve; range invariants; refusals),
// W4 opened files (Standard and No rivers: rows as the live solve's within the u16 quantization, river values
// from a transient solver, none above the river), W5 the C7 fixtures (regenerated within a tolerance).

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

#include "../test_framework.hpp"
#include "api_json.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/hand_query.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "mccfr_engine/variant_backend.hpp"
#include "nlohmann/json.hpp"
#include "plo_fixtures.hpp"
#include "session/omaha_resolve.hpp"
#include "spot/spot.hpp"

using nj = nlohmann::json;
using namespace gs::api;
namespace fs = std::filesystem;

namespace {

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  ~Ref() {
    if (p) Release(p);
  }
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;

std::string tmp(const std::string& name) {
  static const fs::path dir = [] {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path d =
        fs::temp_directory_path() /
        ("gpusolver_pl6w_" + std::to_string(static_cast<long long>(getpid())) + "_" + std::to_string(ts));
    fs::create_directories(d);
    return d;
  }();
  return (dir / name).string();
}

nj plo_spot(const char* street, const char* board, const char* r0, const char* r1, const char* bet = "50,pot",
            const char* raise = "pot") {
  nj s =
      nj::parse(R"({"schema":"gs.spot/2","game":{"variant":"plo4","bb":2,"chip_unit":1},"start":{"pot":100},)"
                R"("seats":[{"id":"BB","stack":300},{"id":"BTN","stack":300}],)"
                R"("tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)"
                R"("raise_cap":[1,1,1],"cap_mode":"limit"}})");
  s["start"]["street"] = street;
  s["start"]["board"] = board;
  s["seats"][0]["range"] = r0;
  s["seats"][1]["range"] = r1;
  nj sizes = nj::object();
  const int first = std::string(street) == "flop" ? 0 : std::string(street) == "turn" ? 1 : 2;
  const char* names[] = {"flop", "turn", "river"};
  for (int st = first; st < 3; ++st)
    sizes[names[st]] = nj::array({{{"seat", "BB"}, {"bet", bet}, {"raise", raise}},
                                  {{"seat", "BTN"}, {"bet", bet}, {"raise", raise}}});
  s["tree"]["sizes"] = sizes;
  return s;
}
nj river_spot() { return plo_spot("river", "Th8h4s3c2h", "AA**,KK**,JT98,$ds:T9**", "AA**,KK**,AKQJ,9876"); }
nj turn_spot() { return plo_spot("turn", "Jc8d5d2s", "AA**,KK**,QJT9", "AA**,QQ**,T987", "pot", ""); }
// A turn root whose pot-sized bet is all-in (stacks = the pot): bet, call, then the river runout to a
// showdown no river decision leads to.
nj allin_spot(bool raked) {
  nj s = plo_spot("turn", "Jc8d5d2s", "AA**,KK**,QJT9", "AA**,QQ**,T987", "pot", "");
  s["seats"][0]["stack"] = 100;
  s["seats"][1]["stack"] = 100;
  if (raked) s["game"]["rake"] = {{"pct", 5}, {"cap", 3}};
  return s;
}

Progress wait_for(Job& j, std::initializer_list<JobState> states, double sec = 300) {
  Progress p;
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < sec) {
    p = j.progress(UINT64_MAX);
    for (JobState s : states)
      if (p.state == s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

bool solve(Job& job, const nj& spot, uint32_t iterations) {
  EngineOptions o;
  o.engine_id = gs::spot::kOmahaEngineId;
  o.threads = 3;
  if (!job.build(spot.dump(), o).ok()) return false;
  if (wait_for(job, {JobState::kReady, JobState::kFailed}).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  if (!job.go(t).ok()) return false;
  return wait_for(job, {JobState::kFinished, JobState::kFailed, JobState::kStopped}).state ==
         JobState::kFinished;
}

// The same solve on the engine (bitwise the job's for every thread count, pl4.md P1).
struct Direct {
  gs::spot::HuSpot spot;
  std::unique_ptr<gs::ActionTree> tree;
  std::unique_ptr<gs::OmahaSolver> solver;
  Direct(const nj& s, int iterations) {
    const gs::spot::CheckResult cr = gs::spot::check(s.dump());
    if (!cr.hu) throw std::runtime_error("Direct: spot rejected");
    spot = *cr.hu;
    tree = std::make_unique<gs::ActionTree>(spot.tree);
    gs::OmahaSolverOptions o;
    o.num_threads = 1;
    solver = std::make_unique<gs::OmahaSolver>(*tree, spot.board, gs::spot::omaha_hand_sets(spot),
                                               spot.variant, o);
    solver->iterate(iterations);
  }
};

constexpr uint32_t kAll = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv) |
                          uint32_t(HandTableField::kActionEv) | uint32_t(HandTableField::kEquity) |
                          uint32_t(HandTableField::kEqr);

HandTableQuery hq(const std::string& path, StringVec group_by, int seat = -1, uint32_t fields = kAll) {
  HandTableQuery q;
  q.path = path;
  q.seat = seat;
  q.group_by = std::move(group_by);
  q.fields = fields;
  q.limit = 5000;
  return q;
}

bool rel(double a, double b, double tol) {
  return std::fabs(a - b) <= tol * std::max(1.0, std::max(std::fabs(a), std::fabs(b)));
}

// Rows of two pages: keys, hands, combos, reach and frequencies exactly; EVs within `ev_tol` (chips), equity
// exactly.
bool same_rows(const HandTablePage& a, const HandTablePage& b, double ev_tol, double freq_tol = 0) {
  if (a.rows.size() != b.rows.size() || a.total_rows != b.total_rows) return false;
  for (size_t i = 0; i < a.rows.size(); ++i) {
    const HandTableRow &x = a.rows[i], &y = b.rows[i];
    bool ok = x.key == y.key && x.hands == y.hands && x.combos == y.combos && x.freq.size() == y.freq.size();
    ok = ok && (freq_tol == 0 ? x.reach == y.reach : rel(x.reach, y.reach, 1e-6));
    for (size_t f = 0; ok && f < x.freq.size(); ++f) ok = std::fabs(x.freq[f] - y.freq[f]) <= freq_tol;
    ok = ok && std::fabs(x.ev - y.ev) <= ev_tol &&
         std::fabs(x.equity - y.equity) <= (freq_tol == 0 ? 1e-12 : 1e-4);
    for (size_t f = 0; ok && f < x.action_ev.size() && f < y.action_ev.size(); ++f)
      ok = std::fabs(x.action_ev[f] - y.action_ev[f]) <= ev_tol;
    if (!ok) {
      std::printf("  row %zu: %s %u %.9g %.9g ev %.9g eq %.9g vs %s %u %.9g %.9g ev %.9g eq %.9g\n", i,
                  x.key.c_str(), x.hands, x.combos, x.reach, x.ev, x.equity, y.key.c_str(), y.hands, y.combos,
                  y.reach, y.ev, y.equity);
      return false;
    }
  }
  return true;
}

// The seats' range EVs at a node: totals.ev of seat 0 and seat 1.
double ev_sum(Solution& sol, const std::string& path) {
  double s = 0;
  for (int seat = 0; seat < 2; ++seat) {
    const HandTablePage p = sol.query_hands(hq(path, {"pair"}, seat, uint32_t(HandTableField::kEv)));
    CHECK(p.status.ok());
    s += p.totals.ev;
  }
  return s;
}

}  // namespace

// W1: a live river job against PL6's query_hands over omaha_query_data of the same solve (rows bit for bit
// except EVs, which come from node_values instead of root_values), the range invariants, a deeper node and a
// terminal.
TEST(api_pl6w_live_river) {
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, river_spot(), 40));
  if (!job) return;
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (!sol) return;
  CHECK(sol->capabilities().hand_tables);
  const Direct d(river_spot(), 40);

  NodeQuery nq;
  nq.path = "-";
  nq.fields = kStrategy | kValues;
  nq.allow_stale_values = false;
  const NodeView root = sol->node(nq);
  CHECK(root.status.ok() && root.seat_ev.size() == 2);
  const HandTableQuery q = hq("-", {"made"});
  const HandTablePage p = sol->query_hands(q);
  CHECK(p.status.ok());
  CHECK_EQ(p.available, kAll);
  CHECK_EQ(p.values_iteration, 40u);
  CHECK(p.space.variant == "plo4" && p.space.cards == 4 && p.space.count == 270725u);
  CHECK_EQ(p.actions.size(), root.header.actions.size());
  // Range invariants: combos and action frequencies as NodeView's; the actor's EV is the root game value.
  CHECK(rel(p.totals.reach, root.seat_combos[0], 1e-9));
  for (size_t a = 0; a < p.totals.freq.size() && a < root.action_freq.size(); ++a)
    CHECK(std::fabs(p.totals.freq[a] - root.action_freq[a]) <= 1e-9);
  CHECK(rel(p.totals.ev, root.seat_ev[0], 1e-5));
  CHECK(rel(ev_sum(*sol.p, "-"), 100.0, 1e-5));

  // The same page from PL6's adapter on the direct solve.
  gs::HandQueryCache cache;
  {
    const gs::OmahaQueryData qd = gs::omaha_query_data(*d.solver, {0, 0});
    const HandTablePage dp = gs::query_hands(qd.view(0), q, cache);
    CHECK(dp.status.ok());
    CHECK(same_rows(p, dp, 1e-3));
    CHECK(rel(p.totals.ev, dp.totals.ev, 1e-5));
  }
  // A deeper node: IP after OOP's first action (no EV from the adapter below the root).
  const std::string child = root.header.actions[0].token;
  const uint32_t child_node = d.tree->children(0)[0];
  for (int seat = 0; seat < 2; ++seat) {
    const HandTableQuery cq =
        hq(child, {"suits"}, seat, uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEquity));
    const HandTablePage cp = sol->query_hands(cq);
    gs::OmahaQueryOptions o;
    o.root_ev = false;
    const gs::OmahaQueryData qd = gs::omaha_query_data(*d.solver, {child_node, 0}, o);
    const HandTablePage dp = gs::query_hands(qd.view(seat), cq, cache);
    CHECK(cp.status.ok() && dp.status.ok());
    CHECK(same_rows(cp, dp, 0));
    CHECK_EQ(cp.available, seat == 1 ? uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEquity)
                                     : uint32_t(HandTableField::kEquity));
  }
  CHECK(rel(ev_sum(*sol.p, child), 100.0, 1e-5));
  // A terminal (OOP checks, IP checks: showdown): a seat must be named; the seats' EVs sum to the pot.
  const std::string sd = child + "/" + sol->node({child, kStrategy}).header.actions[0].token;
  const HandTablePage none = sol->query_hands(hq(sd, {"made"}));
  CHECK(none.status.code == Code::kInvalidArgument && none.status.location == "seat");
  CHECK(rel(ev_sum(*sol.p, sd), 100.0, 1e-5));
  const HandTablePage t1 = sol->query_hands(hq(sd, {"made"}, 1));
  CHECK(t1.status.ok() && t1.actions.empty() && t1.totals.freq.empty());
}

// W1 refusals and routing: bad seat, unknown path, cancellation, hold'em and PLO preflop solutions.
TEST(api_pl6w_refusals) {
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, river_spot(), 5));
  if (!job) return;
  SolRef sol(job->solution());
  if (!sol) return;
  HandTablePage p = sol->query_hands(hq("-", {"made"}, 2));
  CHECK(p.status.code == Code::kInvalidArgument && p.status.location == "seat");
  p = sol->query_hands(hq("Q/Z/Z", {"made"}));
  CHECK(!p.status.ok() && p.rows.empty());
  p = sol->query_hands(hq("-", {"nope"}));
  CHECK(p.status.code == Code::kInvalidArgument && p.status.location == "group_by/0");
  sol->cancel_before(10);
  HandTableQuery cq = hq("-", {"made"});
  cq.epoch = 5;
  CHECK(sol->query_hands(cq).status.code == Code::kCancelled);
  cq.epoch = 11;
  CHECK(sol->query_hands(cq).status.ok());

  bool omaha_listed = false;
  for (const EngineInfo& e : engines())
    if (e.id == gs::spot::kOmahaEngineId) omaha_listed = e.caps.hand_tables;
  CHECK(omaha_listed);

  // Hold'em (the stub engine) and PL8b's variant backend: kUnsupported.
  JobRef hj(job_create("hu_postflop_fixtures", st));
  CHECK(bool(hj));
  if (hj) {
    hj->build("", {});
    CHECK(wait_for(*hj.p, {JobState::kReady, JobState::kFailed}).state == JobState::kReady);
    SolRef hs(hj->solution());
    CHECK(bool(hs));
    if (hs) {
      CHECK(!hs->capabilities().hand_tables);
      CHECK(hs->query_hands(hq("-", {"made"})).status.code == Code::kUnsupported);
    }
  }
  // Unbuilt variant backend: kStale (built PLO4 preflop/blueprint solutions serve query_hands in PL6x).
  CHECK(gs::mccfr_engine::make_variant_backend()->query_hands(hq("-", {"iso"})).status.code == Code::kStale);
}

// W4: opened Standard river and turn files, and a No rivers turn file.
TEST(api_pl6w_opened) {
  Status st;
  // River root, Standard: rows as the live solution's within the u16 quantization; values from the transient
  // solver.
  {
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(bool(job) && solve(*job.p, river_spot(), 40));
    if (!job) return;
    const std::string file = tmp("river.isol");
    CHECK(job->save(file, SaveMode::kStandard).status.ok());
    SolRef live(job->solution()), sol(solution_open(file, kLoadDefault, st));
    CHECK(bool(sol) && bool(live));
    if (!sol || !live) return;
    CHECK(sol->capabilities().hand_tables);
    // The root (reach = the initial weights: the same rows), then IP after a check (quantized reach: totals).
    for (const char* path : {"-", "X"}) {
      for (int seat = 0; seat < 2; ++seat) {
        const HandTableQuery q = hq(path, {"made", "suits"}, seat);
        const HandTablePage a = sol->query_hands(q), b = live->query_hands(q);
        CHECK(a.status.ok() && b.status.ok());
        CHECK_EQ(a.available, b.available);
        CHECK_EQ(a.values_iteration, 40u);
        if (std::string(path) == "-") CHECK(same_rows(a, b, 0.05, 2e-4));
        CHECK(rel(a.totals.reach, b.totals.reach, 1e-3));
        CHECK(std::fabs(a.totals.ev - b.totals.ev) <= 0.05);
        CHECK(std::fabs(a.totals.equity - b.totals.equity) <= 1e-3);
      }
      CHECK(rel(ev_sum(*sol.p, path), 100.0, 1e-5));
    }
  }
  // Turn root, Standard and No rivers: no values on the turn; river nodes have them.
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, turn_spot(), 20));
  if (!job) return;
  const std::string std_file = tmp("turn.isol"), nr_file = tmp("turn_nr.isol");
  CHECK(job->save(std_file, SaveMode::kStandard).status.ok());
  CHECK(job->save(nr_file, SaveMode::kNoRivers).status.ok());
  SolRef live(job->solution()), sf(solution_open(std_file, kLoadDefault, st)),
      nr(solution_open(nr_file, kLoadDefault, st));
  CHECK(bool(live) && bool(sf) && bool(nr));
  if (!live || !sf || !nr) return;
  for (Solution* s : {sf.p, nr.p}) {
    const HandTablePage t = s->query_hands(hq("-", {"made"}));
    CHECK(t.status.ok());
    CHECK_EQ(t.available, uint32_t(HandTableField::kFreq));
    CHECK_EQ(t.values_iteration, 0u);
    HandTableQuery fq = hq("-", {"made"});
    fq.filter = "eq > 50";
    const HandTablePage f = s->query_hands(fq);
    CHECK(f.status.code == Code::kUnsupported && f.status.location == "filter");
  }
  // The live job serves turn equity and EVs.
  const HandTablePage lt = live->query_hands(hq("-", {"made"}));
  CHECK(lt.status.ok() && lt.available == kAll);
  // A river node below X / X and a dealt card.
  std::string card;
  for (const CardOutcome& co : live->chance("X/X").cards)
    if (co.state == CardState::kDealt) {
      card = gs::card_string(gs::Card(co.card));
      break;
    }
  CHECK(!card.empty());
  const std::string rp = "X/X/D" + card;
  for (int seat = 0; seat < 2; ++seat) {
    const HandTableQuery q = hq(rp, {"made"}, seat);
    const HandTablePage a = sf->query_hands(q), b = live->query_hands(q), c = nr->query_hands(q);
    CHECK(a.status.ok() && b.status.ok() && c.status.ok());
    // OOP (seat 0) acts first on the river.
    const uint32_t want =
        seat == 0 ? kAll : kAll & ~(uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kActionEv));
    CHECK_EQ(a.available, want);
    CHECK_EQ(c.available, want);
    CHECK(rel(a.totals.reach, b.totals.reach, 1e-3));
    CHECK(std::fabs(a.totals.ev - b.totals.ev) <= 0.05);
    std::printf("  river node %s seat %d: totals ev live %.6f, Standard %.6f, No rivers (re-solved) %.6f\n",
                rp.c_str(), seat, b.totals.ev, a.totals.ev, c.totals.ev);
  }
  for (Solution* s : {sf.p, nr.p, live.p}) CHECK(rel(ev_sum(*s, rp), 100.0, 1e-5));
  // The chance node X / X (turn street): a seat must be named; live equity over the 48 rivers.
  CHECK(live->query_hands(hq("X/X", {"made"})).status.location == "seat");
  const HandTablePage ch = live->query_hands(hq("X/X", {"made"}, 0));
  CHECK(ch.status.ok() &&
        ch.available == (kAll & ~uint32_t(HandTableField::kFreq) & ~uint32_t(HandTableField::kActionEv)));
}

// Review fixes: opened files' river values without a river decision on the line (an all-in before the river)
// and river equity without the transient solver. First the kernels against the solver's own walk and equity
// (raked and unraked), then the API: opened Standard and No rivers files against the live job.
TEST(api_pl6w_river_kernels) {
  for (const bool raked : {false, true}) {
    const Direct d(allin_spot(raked), 10);
    const gs::ActionTree& t = *d.tree;
    uint32_t sd = UINT32_MAX;  // a river showdown below a runout deal
    for (uint32_t i = 0; i < t.size() && sd == UINT32_MAX; ++i)
      if (t.node(i).kind == gs::NodeKind::kShowdown && t.node(i).street == gs::Street::kRiver &&
          t.node(uint32_t(t.node(i).parent)).kind == gs::NodeKind::kChance)
        sd = i;
    CHECK(sd != UINT32_MAX);
    if (sd == UINT32_MAX) return;
    CHECK(raked == t.config().raked());
    const int nb = d.solver->num_boards(gs::Street::kRiver);
    double worst_ev = 0, worst_eq = 0;
    for (const int b : {0, nb / 2, nb - 1}) {
      const gs::BoardInstance& bi = d.solver->board(gs::Street::kRiver, b);
      const std::vector<gs::Card> cards(bi.cards.begin(), bi.cards.begin() + bi.num_cards);
      const gs::CardMask bm = gs::mask_of(cards);
      std::array<std::vector<float>, 2> reach;
      for (int p = 0; p < 2; ++p) {
        reach[size_t(p)] = d.solver->hands(p).weights;
        for (size_t i = 0; i < reach[size_t(p)].size(); ++i)
          if (d.solver->hands(p).masks[i] & bm)
            reach[size_t(p)][i] = 0.f;
          else if (i % 3 == 0)
            reach[size_t(p)][i] *= 0.25f;  // a reach that is not the initial weights
      }
      const gs::OmahaNodeValues want = d.solver->node_values({sd, b}, reach);
      const auto ranks = gs::session::river_ranks(*d.solver, cards);
      const gs::OmahaNodeValues got = gs::session::showdown_values(*d.solver, t, sd, *ranks, reach);
      const double pot = double(t.pot(sd));
      for (int p = 0; p < 2; ++p) {
        CHECK(got.matchups[size_t(p)] == want.matchups[size_t(p)]);
        for (size_t i = 0; i < want.ev[size_t(p)].size(); ++i)
          worst_ev =
              std::max(worst_ev, std::fabs(double(got.ev[size_t(p)][i]) - want.ev[size_t(p)][i]) / pot);
        const std::vector<float> eq = gs::session::river_equity(*d.solver, *ranks, p, reach[size_t(1 - p)]);
        const std::vector<float> weq = d.solver->node_equity({sd, b}, p, reach[size_t(1 - p)]);
        CHECK_EQ(eq.size(), weq.size());
        for (size_t i = 0; i < eq.size() && i < weq.size(); ++i)
          worst_eq = std::max(worst_eq, std::fabs(double(eq[i]) - weq[i]));
      }
    }
    std::printf("  %s: showdown EV worst %.3g of the pot, equity worst %.3g\n", raked ? "raked" : "unraked",
                worst_ev, worst_eq);
    CHECK(worst_ev <= 1e-6);
    CHECK(worst_eq <= 1e-7);
  }
}

TEST(api_pl6w_allin_showdown_on_open) {
  Status st;
  for (const bool raked : {false, true}) {
    const nj spot = allin_spot(raked);
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(bool(job));
    if (!job) return;
    // A job built but not run serves the uniform profile's EVs, stamped iteration 1 (NodeView's convention).
    EngineOptions o;
    o.engine_id = gs::spot::kOmahaEngineId;
    o.threads = 3;
    CHECK(job->build(spot.dump(), o).ok());
    CHECK(wait_for(*job.p, {JobState::kReady, JobState::kFailed}).state == JobState::kReady);
    {
      SolRef ready(job->solution());
      CHECK(bool(ready));
      if (!ready) return;
      const HandTablePage p0 = ready->query_hands(hq("-", {"made"}));
      CHECK(p0.status.ok() && (p0.available & uint32_t(HandTableField::kEv)) != 0);
      CHECK_EQ(p0.values_iteration, 1u);
    }
    Targets tg;
    tg.target_metric = 0;
    tg.max_iterations = 20;
    CHECK(job->go(tg).ok());
    CHECK(wait_for(*job.p, {JobState::kFinished, JobState::kFailed, JobState::kStopped}).state ==
          JobState::kFinished);
    const std::string std_file = tmp(raked ? "allin_r.isol" : "allin.isol");
    const std::string nr_file = tmp(raked ? "allin_r_nr.isol" : "allin_nr.isol");
    CHECK(job->save(std_file, SaveMode::kStandard).status.ok());
    CHECK(job->save(nr_file, SaveMode::kNoRivers).status.ok());
    SolRef live(job->solution()), sf(solution_open(std_file, kLoadDefault, st)),
        nr(solution_open(nr_file, kLoadDefault, st));
    CHECK(bool(live) && bool(sf) && bool(nr));
    if (!live || !sf || !nr) return;
    // OOP bets the pot (all-in), IP calls: the turn -> river runout, then a river showdown.
    NodeQuery nq;
    nq.path = "-";
    nq.fields = kStrategy;
    const NodeView root = live->node(nq);
    CHECK(root.status.ok() && root.header.actions.size() == 2);
    if (root.header.actions.size() != 2) return;
    const std::string bet = root.header.actions[1].token;
    std::string call;
    nq.path = bet;
    for (const auto& a : live->node(nq).header.actions)
      if (a.token == "C") call = a.token;
    CHECK(!call.empty());
    std::string card;
    for (const CardOutcome& co : live->chance(bet + "/" + call).cards)
      if (co.state == CardState::kDealt) {
        card = gs::card_string(gs::Card(co.card));
        break;
      }
    CHECK(!card.empty());
    const std::string sd = bet + "/" + call + "/D" + card;
    CHECK(live->query_hands(hq(sd, {"made"})).status.location == "seat");  // a terminal: no actor
    const gs::spot::CheckResult cr = gs::spot::check(spot.dump());
    const double pot = 300.0, rake = raked ? cr.hu->tree.rake_of(pot) : 0.0;
    CHECK(!raked || rake > 0);
    const uint32_t want = kAll & ~(uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kActionEv));
    for (int seat = 0; seat < 2; ++seat) {
      const HandTableQuery q = hq(sd, {"made"}, seat);
      const HandTablePage b = live->query_hands(q);
      CHECK(b.status.ok());
      CHECK_EQ(b.available, want);
      for (Solution* s : {sf.p, nr.p}) {
        const HandTablePage a = s->query_hands(q);
        CHECK(a.status.ok());
        CHECK_EQ(a.available, want);
        CHECK_EQ(a.values_iteration, 20u);
        CHECK(rel(a.totals.reach, b.totals.reach, 1e-3));
        CHECK(std::fabs(a.totals.ev - b.totals.ev) <= 0.05);
        CHECK(std::fabs(a.totals.equity - b.totals.equity) <= 1e-3);
        // An equity filter is served there too.
        HandTableQuery fq = hq(sd, {"made"}, seat, uint32_t(HandTableField::kFreq));
        fq.filter = "eq > 50";
        CHECK(s->query_hands(fq).status.ok());
      }
      std::printf("  %s showdown %s seat %d: totals ev live %.6f, Standard %.6f, No rivers %.6f\n",
                  raked ? "raked" : "unraked", sd.c_str(), seat, b.totals.ev, sf->query_hands(q).totals.ev,
                  nr->query_hands(q).totals.ev);
    }
    // The seats' EVs sum to the pot less the rake every showdown pays.
    for (Solution* s : {sf.p, nr.p, live.p}) CHECK(rel(ev_sum(*s, sd), pot - rake, 1e-5));
  }
}

// Equity alone at an opened file's river node needs no transient solver: the arena grows by a rank table
// only, far less than the solver an EV query then builds.
TEST(api_pl6w_equity_without_river_solver) {
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, river_spot(), 20));
  if (!job) return;
  const std::string file = tmp("river_eq.isol");
  CHECK(job->save(file, SaveMode::kStandard).status.ok());
  SolRef live(job->solution()), sol(solution_open(file, kLoadDefault, st));
  CHECK(bool(sol) && bool(live));
  if (!sol || !live) return;
  // Warm the per-board caches with a values-free query first.
  CHECK(sol->query_hands(hq("X", {"made"}, 1, uint32_t(HandTableField::kFreq))).status.ok());
  const uint64_t m0 = sol->memory_bytes();
  const HandTableQuery eq = hq("X", {"made"}, 1, uint32_t(HandTableField::kEquity));
  const HandTablePage a = sol->query_hands(eq), b = live->query_hands(eq);
  CHECK(a.status.ok() && b.status.ok());
  CHECK_EQ(a.available, uint32_t(HandTableField::kEquity));
  CHECK_EQ(a.values_iteration, 0u);
  CHECK(std::fabs(a.totals.equity - b.totals.equity) <= 1e-3);
  const uint64_t m1 = sol->memory_bytes();
  CHECK(sol->query_hands(hq("X", {"made"}, 1, uint32_t(HandTableField::kEv))).status.ok());
  const uint64_t m2 = sol->memory_bytes();
  std::printf("  arena: %llu, after equity +%llu, after EV +%llu bytes\n", (unsigned long long)m0,
              (unsigned long long)(m1 - m0), (unsigned long long)(m2 - m1));
  CHECK(m1 >= m0 && m2 > m1);
  CHECK(m1 - m0 < (m2 - m1) / 4);
}

// W5: the committed fixtures regenerate within a tolerance (strings, booleans and counts exactly).
TEST(api_pl6w_fixtures) {
  std::string error;
  const auto pages = plo_fixtures::make(error);
  CHECK(!pages.empty());
  if (pages.empty()) {
    std::printf("  %s\n", error.c_str());
    return;
  }
  const std::set<std::string> exact = {"hands",  "total_rows", "order", "available", "values_iteration",
                                       "bucket", "cards",      "count"};
  for (const auto& p : pages) {
    const std::string path = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/plo/api/" + p.file;
    std::ifstream f(path, std::ios::binary);
    CHECK(f.good());
    if (!f.good()) {
      std::printf("  missing %s (regenerate: dump_fixtures --plo tests/fixtures/plo/api)\n", path.c_str());
      continue;
    }
    const nj want = nj::parse(f), got = nj::parse(gs::api::json::to_json(p.page));
    std::string where;
    std::function<bool(const nj&, const nj&, const std::string&)> eq = [&](const nj& a, const nj& b,
                                                                           const std::string& key) {
      if (a.is_number() && b.is_number()) {
        const double x = a.get<double>(), y = b.get<double>();
        if (exact.count(key) ? x == y
                             : std::fabs(x - y) <= 1e-5 * std::max(1.0, std::max(std::fabs(x), std::fabs(y))))
          return true;
        where = key + ": " + a.dump() + " vs " + b.dump();
        return false;
      }
      if (a.type() != b.type() || a.size() != b.size()) {
        where = key + ": shape";
        return false;
      }
      if (a.is_object()) {
        for (auto it = a.begin(); it != a.end(); ++it)
          if (!b.contains(it.key()) || !eq(it.value(), b[it.key()], it.key())) return false;
        return true;
      }
      if (a.is_array()) {
        for (size_t i = 0; i < a.size(); ++i)
          if (!eq(a[i], b[i], key)) return false;
        return true;
      }
      if (a == b) return true;
      where = key + ": " + a.dump() + " vs " + b.dump();
      return false;
    };
    const bool same = eq(got, want, "");
    CHECK(same);
    if (!same)
      std::printf("  %s differs at %s (regenerate: dump_fixtures --plo tests/fixtures/plo/api)\n",
                  p.file.c_str(), where.c_str());
    CHECK(got["status"]["code"] == "ok");
  }
}
