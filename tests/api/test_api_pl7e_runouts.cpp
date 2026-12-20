// PL7e-2 (docs/design/pl7e.md §3): runout reports for exact PLO. Solution::capabilities() sets runouts for a
// heads-up postflop solution with hand tables that is exact (hu_postflop_omaha and its stub; the blueprint
// stub keeps it off), and runout_report's hand-space path builds the report from range-level child NodeViews,
// query_hands totals for the values the views leave out, and weights from query_hands group_by ["holds"] at
// the chance node. The C7 fixture runouts_plo4.json (real engine, turn spot) regenerates within a tolerance.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../test_framework.hpp"
#include "api_json.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/cards.hpp"
#include "nlohmann/json.hpp"
#include "plo_fixtures.hpp"
#include "spot/spot.hpp"

using namespace gs::api;
using nj = nlohmann::json;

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

// A PLO4 turn root (pot 100, stacks 300, a pot-sized bet on the turn and the river), the fixture's board.
std::string turn_spot(const char* r0 = "AA**,KK**,QJT9", const char* r1 = "AA**,QQ**,T987") {
  return std::string(R"({"schema":"gs.spot/2","game":{"variant":"plo4","bb":2,"chip_unit":1},)") +
         R"("start":{"pot":100,"street":"turn","board":"Jc8d5d2s"},)" +
         R"("seats":[{"id":"BB","stack":300,"range":")" + r0 + R"("},{"id":"BTN","stack":300,"range":")" + r1 +
         R"("}],"tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)"
         R"("raise_cap":[1,1,1],"cap_mode":"limit","sizes":{"turn":[{"seat":"BB","bet":"pot","raise":""},)"
         R"({"seat":"BTN","bet":"pot","raise":""}],"river":[{"seat":"BB","bet":"pot","raise":""},)"
         R"({"seat":"BTN","bet":"pot","raise":""}]}}})";
}

Progress wait_for(Job& j, std::initializer_list<JobState> states) {
  Progress p;
  for (int i = 0; i < 120000; ++i) {
    p = j.progress(UINT64_MAX);
    for (JobState s : states)
      if (p.state == s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return p;
}

// A built (and, with iterations > 0, solved) job of `engine`; null on failure.
Job* built(const std::string& engine, const std::string& spot, uint32_t iterations) {
  Status st;
  Job* j = job_create(engine, st);
  if (!j) return nullptr;
  EngineOptions o;
  o.engine_id = engine;
  o.threads = 2;
  if (!j->build(spot, o).ok() || wait_for(*j, {JobState::kReady, JobState::kFailed}).state != JobState::kReady) {
    gs_api_job_release(j);
    return nullptr;
  }
  if (iterations > 0) {
    Targets t;
    t.target_metric = 0;
    t.max_iterations = iterations;
    j->go(t);
    if (wait_for(*j, {JobState::kFinished, JobState::kFailed, JobState::kStopped}).state != JobState::kFinished) {
      gs_api_job_release(j);
      return nullptr;
    }
  }
  return j;
}

bool rel(double a, double b, double tol) {
  return std::fabs(a - b) <= tol * std::max({1.0, std::fabs(a), std::fabs(b)});
}

// The seats' reach at `chance` and, per card, the reach of the hands holding it (query_hands "holds").
struct HoldsReach {
  double total[2] = {0, 0};
  double holding[2][52] = {};
};
HoldsReach holds_reach(Solution& sol, const std::string& chance) {
  HoldsReach h;
  for (int s = 0; s < 2; ++s) {
    HandTableQuery q;
    q.path = chance;
    q.seat = s;
    q.group_by = {"holds"};
    q.limit = 64;
    const HandTablePage p = sol.query_hands(q);
    CHECK(p.status.ok() && p.overlapping);
    h.total[s] = p.totals.reach;
    for (const HandTableRow& r : p.rows) {
      const auto c = gs::parse_card(r.key.substr(6));
      CHECK(c.has_value());
      if (c) h.holding[s][int(*c)] = r.reach;
    }
  }
  return h;
}

// Shared checks of a hand-space report at template "X/X/D*" (the river after check-check) of the turn spot.
void check_report_shape(const RunoutReport& rr, Solution& sol) {
  CHECK(rr.status.ok());
  if (!rr.status.ok()) {
    std::printf("  runouts: %s\n", rr.status.message.c_str());
    return;
  }
  CHECK_EQ(rr.rows.size(), size_t(52));
  CHECK(rr.chance_path == "X/X" && rr.street == Street::kRiver);
  CHECK(rr.target_kind == NodeKind::kDecision && rr.actor == 0 && rr.actions.size() == 2 && rr.seats.size() == 2);
  // The 4 board cards are dead; the 48 rivers available, with weights from the seats' reach without the hands
  // holding the card.
  const HoldsReach h = holds_reach(sol, "X/X");
  double wsum = 0, msum = 0;
  int avail = 0;
  for (int c = 0; c < 52; ++c) msum += (h.total[0] - h.holding[0][c]) * (h.total[1] - h.holding[1][c]);
  for (const char* bs : {"Jc", "8d", "5d", "2s"}) {
    const int b = int(*gs::parse_card(bs));
    CHECK(!rr.rows[size_t(b)].available && rr.rows[size_t(b)].state == CardState::kDead);
    msum -= (h.total[0] - h.holding[0][b]) * (h.total[1] - h.holding[1][b]);
  }
  for (const RunoutRow& r : rr.rows) {
    if (!r.available) continue;
    ++avail;
    wsum += r.weight;
    const double d0 = h.total[0] - h.holding[0][r.card], d1 = h.total[1] - h.holding[1][r.card];
    CHECK(rel(r.weight, d0 * d1 / msum, 1e-9));
    CHECK_EQ(r.target_freq, 1.0);
    // The target is the node right after the deal: its seat hand counts are the dealt reach.
    CHECK(r.seat_combos.size() == 2 && rel(r.seat_combos[0], d0, 1e-5) && rel(r.seat_combos[1], d1, 1e-5));
    CHECK(r.action_freq.size() == 2 && rel(r.action_freq[0] + r.action_freq[1], 1.0, 1e-6));
    CHECK(r.seat_ev.size() == 2 && r.seat_equity.size() == 2 && r.action_ev_avg.size() == 2);
    CHECK(r.path == "X/X/D" + gs::card_string(gs::Card(r.card)));
  }
  CHECK_EQ(avail, 48);
  CHECK(rel(wsum, 1.0, 1e-9));
  CHECK(rr.average.available && rr.average.action_freq.size() == 2 && rr.average.seat_ev.size() == 2);
}

}  // namespace

// The capability: exact PLO (the stub here) gets runouts, the blueprint stub does not; the engine catalog's
// own value is unchanged (a solution's capabilities decide).
TEST(api_pl7e_runouts_capability) {
  JobRef exact(built("hu_postflop_omaha_stub", turn_spot(), 0));
  JobRef bp(built("hu_postflop_omaha_stub_blueprint", turn_spot(), 0));
  CHECK(bool(exact) && bool(bp));
  if (!exact || !bp) return;
  SolRef se(exact->solution()), sb(bp->solution());
  CHECK(se->capabilities().runouts && se->capabilities().hand_tables);
  CHECK(!sb->capabilities().runouts && sb->capabilities().card_abstraction);
  // Node flags follow: a turn root of the exact stub has runouts (a river still to come), the blueprint's not.
  NodeQuery q;
  q.path = "-";
  CHECK(se->node(q).flags.runouts);
  CHECK(!sb->node(q).flags.runouts);
  // The blueprint is refused by the report too.
  const RunoutReport rb = sb->runouts("X/X/D*", kStrategy);
  CHECK(rb.status.code == Code::kUnsupported && rb.rows.empty());
  for (const EngineInfo& e : engines())
    if (e.id == "hu_postflop_omaha") CHECK(!e.caps.runouts);
}

// The stub: weights from "holds", seat counts, frequencies, values from the views; target_freq below an action;
// one D* only; cancellation.
TEST(api_pl7e_runouts_stub) {
  JobRef job(built("hu_postflop_omaha_stub", turn_spot("AA**,KK**,QQ**", "AA**,KK**,JJ**"), 10));
  CHECK(bool(job));
  if (!job) return;
  SolRef sol(job->solution());
  check_report_shape(sol->runouts("X/X/D*", kStrategy | kValues | kEquity), *sol.p);

  // Below an action: target_freq = the product of the seats' counts at the target over the dealt reach, here
  // OOP's check frequency at the river root.
  const RunoutReport rx = sol->runouts("X/X/D*/X", kStrategy);
  CHECK(rx.status.ok() && rx.actor == 1);
  int checked = 0;
  for (const RunoutRow& r : rx.rows) {
    if (!r.available) continue;
    NodeQuery nq;
    nq.path = "X/X/D" + gs::card_string(gs::Card(r.card));
    nq.fields = kStrategy;
    const NodeView root = sol->node(nq);
    CHECK(root.status.ok() && root.header.actions.size() == 2 && root.header.actions[0].token == "X");
    if (root.action_freq.empty()) continue;
    CHECK(rel(r.target_freq, root.action_freq[0], 1e-5));
    ++checked;
  }
  CHECK_EQ(checked, 48);
  CHECK(rx.average.target_freq > 0 && rx.average.target_freq < 1);

  // Errors as the hold'em report's: no D*, two D*, a flop deal is not a runout.
  CHECK(sol->runouts("X/X", kStrategy).status.code == Code::kInvalidArgument);
  CHECK(sol->runouts("X/X/D*/X/X/D*", kStrategy).status.code == Code::kInvalidArgument);
  CHECK(sol->runouts("B100/D*", kStrategy).status.code != Code::kOk);  // not a chance node
  // A report whose epoch is below the watermark is cancelled.
  sol->cancel_before(sol->cancel_watermark() + 5);
  RunoutQuery cq;
  cq.path_template = "X/X/D*";
  cq.epoch = 1;
  CHECK(sol->runouts(cq).status.code == Code::kCancelled);
}

// The real engine (the fixture's turn spot): values come from query_hands totals (the views carry EVs at the
// root only), and the report matches the committed C7 fixture within a tolerance.
TEST(api_pl7e_runouts_fixture) {
  std::string error;
  bool inspected = false;
  // The checks run on the fixture's own solution (one solve: this case is among the slowest under ASan).
  const plo_fixtures::Report rep = plo_fixtures::make_runouts(error, [&](Solution& sol, const RunoutReport& report) {
    inspected = true;
    CHECK(sol.capabilities().runouts);
    check_report_shape(report, sol);
    // A row's values are the seat totals of query_hands at its target.
    for (const RunoutRow& r : report.rows) {
      if (!r.available) continue;
      for (int s = 0; s < 2; ++s) {
        HandTableQuery q;
        q.path = r.path;
        q.seat = s;
        q.limit = 1;
        q.fields = uint32_t(HandTableField::kEv) | uint32_t(HandTableField::kEquity);
        const HandTablePage p = sol.query_hands(q);
        CHECK(p.status.ok());
        CHECK(rel(r.seat_ev[size_t(s)], p.totals.ev, 1e-9));
        CHECK(rel(r.seat_equity[size_t(s)], p.totals.equity, 1e-9));
      }
      break;
    }
  });
  CHECK(rep.report.status.ok());
  if (!rep.report.status.ok()) {
    std::printf("  %s\n", error.c_str());
    return;
  }
  CHECK(inspected);
  CHECK(rep.report.values_iteration >= 1);
  const std::string path = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/plo/api/" + rep.file;
  std::ifstream f(path, std::ios::binary);
  CHECK(f.good());
  if (!f.good()) {
    std::printf("  missing %s (regenerate: dump_fixtures --plo tests/fixtures/plo/api)\n", path.c_str());
    return;
  }
  const std::set<std::string> exact = {"card", "representative", "iteration", "values_iteration", "actor"};
  const nj want = nj::parse(f), got = nj::parse(json::to_json(rep.report));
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
    std::printf("  %s differs at %s (regenerate: dump_fixtures --plo tests/fixtures/plo/api)\n", rep.file.c_str(),
                where.c_str());
}

namespace {

// PL7e within_at: per river card of "X/X" (the turn's chance node), the group `within` (and `filter`) selected
// at the chance node keeps its hands, less the ones holding the card: hands(X/X/Dc) = hands(X/X) - holds(c).
// Returns the cards checked with hands left.
int check_within_at(Solution& sol, int seat, const std::string& within, const std::string& filter) {
  HandTableQuery base;
  base.path = "X/X";
  base.seat = seat;
  base.within = within;
  base.filter = filter;
  base.limit = 1;
  const HandTablePage at = sol.query_hands(base);
  CHECK(at.status.ok());
  if (!at.status.ok()) {
    std::printf("  X/X %s %s: %s\n", within.c_str(), filter.c_str(), at.status.message.c_str());
    return 0;
  }
  HandTableQuery hq = base;
  hq.group_by = {"holds"};
  hq.limit = 64;
  const HandTablePage holds = sol.query_hands(hq);
  CHECK(holds.status.ok());
  uint32_t holding[52] = {};
  for (const HandTableRow& r : holds.rows)
    if (r.order < 52) holding[r.order] = r.hands;
  int with_hands = 0;
  const std::set<std::string> board = {"Jc", "8d", "5d", "2s"};
  for (int c = 0; c < 52; ++c) {
    const std::string cs = gs::card_string(gs::Card(c));
    if (board.count(cs)) continue;
    HandTableQuery q = base;
    q.path = "X/X/D" + cs;
    q.within_at = "X/X";
    q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv);
    const HandTablePage p = sol.query_hands(q);
    const uint32_t want = at.totals.hands - holding[c];
    if (want == 0 && !within.empty()) {
      CHECK(p.status.code == Code::kNotFound && p.status.location == "within");
      continue;
    }
    CHECK(p.status.ok());
    if (!p.status.ok()) {
      std::printf("  %s: %s at %s\n", q.path.c_str(), p.status.message.c_str(), p.status.location.c_str());
      continue;
    }
    CHECK_EQ(p.totals.hands, want);
    CHECK(p.totals.hands <= at.totals.hands);
    CHECK(p.totals.key == within);
    if (p.totals.hands > 0) ++with_hands;
    if (seat == 0 && p.totals.hands > 0) {  // OOP acts at the river root
      CHECK(p.totals.freq.size() == 2 && rel(p.totals.freq[0] + p.totals.freq[1], 1.0, 1e-5));
      CHECK(std::isfinite(p.totals.ev));
    }
  }
  return with_hands;
}

// A draw row (and a made row) of seat `seat` at "X/X" with hands.
std::string first_row(Solution& sol, int seat, const char* key, bool skip_none) {
  HandTableQuery q;
  q.path = "X/X";
  q.seat = seat;
  q.group_by = {key};
  const HandTablePage p = sol.query_hands(q);
  CHECK(p.status.ok());
  for (const HandTableRow& r : p.rows)
    if (r.hands > 0 && !(skip_none && (r.key == "draw:no_draw" || r.key == "made:no_made_hand"))) return r.key;
  return {};
}

void check_within_at_solution(Solution& sol) {
  // A turn draw: on every river the draw classes are re-read as none, so without within_at the group is gone;
  // with it the turn's drawing hands stay (less the ones holding the card).
  const std::string draw = first_row(sol, 0, "draw", true);
  CHECK(!draw.empty());
  if (!draw.empty()) {
    CHECK(check_within_at(sol, 0, draw, "") > 40);
    HandTableQuery plain;
    plain.path = "X/X/D3h";
    plain.seat = 0;
    plain.within = draw;
    plain.limit = 1;
    CHECK(sol.query_hands(plain).status.code == Code::kNotFound);  // the river's own reading: no draw
  }
  const std::string made = first_row(sol, 1, "made", true);
  CHECK(!made.empty());
  if (!made.empty()) {
    CHECK(check_within_at(sol, 1, made, "") > 40);
    CHECK(check_within_at(sol, 1, "", made) > 40);  // a board-category filter, read at the chance node too
  }
  CHECK(check_within_at(sol, 1, "holds:As", "") > 0);  // board-independent keys are unchanged by it
  // within_at = path is the plain query.
  HandTableQuery a;
  a.path = "X/X/D3h";
  a.seat = 0;
  a.within = made.empty() ? "holds:As" : made;
  a.limit = 1;
  HandTableQuery b = a;
  b.within_at = a.path;
  const HandTablePage pa = sol.query_hands(a), pb = sol.query_hands(b);
  CHECK(pa.status.code == pb.status.code && pa.totals.hands == pb.totals.hands);
  // A path that does not resolve: the error at "within_at".
  HandTableQuery bad = a;
  bad.within_at = "X/B999";
  const HandTablePage pbad = sol.query_hands(bad);
  CHECK(!pbad.status.ok() && pbad.status.location == "within_at");
}

}  // namespace

// PL7e (pl7e.md §3, runout group focus): HandTableQuery::within_at on the exact stub, the real engine (the
// fixture's turn spot: well under 300 MB) and the blueprint stub (unsupported).
TEST(api_pl7e_within_at) {
  {
    JobRef job(built("hu_postflop_omaha_stub", turn_spot("AA**,KK**,QQ**", "AA**,KK**,JJ**"), 3));
    CHECK(bool(job));
    if (job) {
      SolRef sol(job->solution());
      check_within_at_solution(*sol.p);
    }
  }
  {
    // 20 iterations (the fixture's): after a couple OOP may check no hand at all.
    JobRef job(built(gs::spot::kOmahaEngineId, turn_spot("AA**,KK**,QJT9", "AA**,QQ**,T987"), 20));
    CHECK(bool(job));
    if (job) {
      SolRef sol(job->solution());
      check_within_at_solution(*sol.p);
    }
  }
  {
    JobRef bp(built("hu_postflop_omaha_stub_blueprint", turn_spot(), 0));
    CHECK(bool(bp));
    if (bp) {
      SolRef sol(bp->solution());
      HandTableQuery q;
      q.path = "X/X/D3h";
      q.seat = 0;
      q.within = "holds:As";
      q.within_at = "X/X";
      q.limit = 1;
      const HandTablePage p = sol->query_hands(q);
      CHECK(p.status.code == Code::kUnsupported && p.status.location == "within_at");
    }
  }
}
