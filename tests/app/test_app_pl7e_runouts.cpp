// PL7e-2 (docs/design/pl7e.md §3): PLO runouts and group focus in the app core.
// * The Runouts window's report for exact PLO (hu_postflop_omaha_stub, and one small real hu_postflop_omaha turn
//   spot, well under 300 MB): RunoutsModel serves it; the blueprint stub keeps it off.
// * Group focus: query_runout_focus (PLO: query_hands within the pinned key, group_by []; NLHE: the class's
//   combos in the target's 1,326-combo view), focused_runout_report (weights, the focus seat's columns, the
//   average), the grid's "N hands" details and the table's Hands column with its tooltip.
// * RunoutFocusModel: one query per next card, filled progressively, superseded by a new request or clear(),
//   a preempted card (a navigation raised the solution's watermark while its query ran: QueryQueue epochs)
//   sent again; past the retries it stays loading until the same focus is requested again.
// * Membership: a PLO group is the hands its key selects at the pin's node (within_at), less the card holders.
// * A focus seat that does not act keeps the actor's actions, with a note.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/cards.hpp"
#include "app/job_model.hpp"
#include "app/runouts_model.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {

// `small`: ranges of a few hundred hands each (the real engine's turn solve stays far below 300 MB).
std::string plo4_turn_spot(bool small = false) {
  const std::string bb = small ? "AAQ*,KKJ*,QQT*" : "AA**,KK**,QQ**,JT98";
  const std::string btn = small ? "AAJ*,KKT*,JJ9*" : "AA**,KK**,JJ**,T987";
  return R"({
    "schema": "gs.spot/2",
    "game": {"variant": "plo4", "limit": "pl", "chip_unit": 1, "bb": 2},
    "start": {"street": "turn", "board": "Kh7d2c9s", "pot": 20},
    "seats": [
      {"id": "BB", "stack": 90, "committed": 10, "range": ")" + bb + R"("},
      {"id": "BTN", "stack": 90, "committed": 10, "range": ")" + btn + R"("}
    ],
    "tree": {
      "kind": "sizes",
      "sizes": {
        "turn": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}],
        "river": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}]
      }
    }
  })";
}

api::Progress wait_state(api::Job& job, api::JobState want, double timeout_s = 60.0) {
  const auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    api::Progress p = job.progress(0);
    if (p.state == want || p.state == api::JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > timeout_s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

struct Solved {
  api::Job* job = nullptr;
  SolutionRef sol;
  Solved() = default;
  Solved(const Solved&) = delete;
  Solved& operator=(const Solved&) = delete;
  ~Solved() {
    sol.reset();
    if (job) gs_api_job_release(job);
  }
};

void solve(Solved& out, const char* engine, const std::string& spot, int iterations) {
  api::Status st;
  out.job = api::job_create(engine, st);
  if (!out.job || !st.ok()) return;
  api::EngineOptions eo{engine, 2, api::Performance::kBalanced, "{}"};
  if (!out.job->build(spot, eo).ok()) return;
  if (wait_state(*out.job, api::JobState::kReady).state != api::JobState::kReady) return;
  if (iterations > 0) {
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = uint32_t(iterations);
    if (!out.job->go(t).ok()) return;
    if (wait_state(*out.job, api::JobState::kFinished).state != api::JobState::kFinished) return;
  }
  out.sol = SolutionRef(out.job->solution(), gs_api_solution_release);
}

std::shared_ptr<const api::RunoutReport> fetch(const SolutionRef& sol, const std::string& tpl, uint32_t fields) {
  ManualPoster poster;
  RunoutsModel rm(poster.poster());
  rm.request(sol, tpl, fields, 1);
  CHECK(test::wait_until(30.0, [&] {
    poster.drain();
    return !rm.loading();
  }));
  if (!rm.error().ok()) std::printf("  runouts %s: %s\n", tpl.c_str(), rm.error().message.c_str());
  return rm.report();
}

// Runs `fm` to completion.
bool finish(RunoutFocusModel& fm, ManualPoster& poster, double seconds = 30.0) {
  return test::wait_until(seconds, [&] {
    poster.drain();
    return fm.active() && !fm.loading();
  });
}

bool near(double a, double b, double tol = 1e-9) {
  return std::fabs(a - b) <= tol * std::max({1.0, std::fabs(a), std::fabs(b)});
}

int card_of(const char* s) { return *parse_card(s); }

// The group's totals at `path` straight from query_hands.
api::HandTablePage direct(api::Solution& sol, const RunoutFocusTarget& t, const std::string& path) {
  api::HandTableQuery q;
  q.path = path;
  q.seat = t.seat;
  q.within = t.key;
  q.within_at = t.at_path;
  q.limit = 1;
  q.fields = uint32_t(api::HandTableField::kFreq) | uint32_t(api::HandTableField::kEv) |
             uint32_t(api::HandTableField::kEquity);
  return sol.query_hands(q);
}

// Checks of a finished PLO focus on `rep` against query_hands at every target.
void check_plo_focus(api::Solution& sol, const api::RunoutReport& rep, const RunoutFocusModel& fm) {
  CHECK_EQ(fm.done(), fm.total());
  int with_hands = 0;
  for (const api::RunoutRow& r : rep.rows) {
    if (!r.available) continue;
    const RunoutFocusCard& c = fm.cards()[size_t(r.card)];
    CHECK(c.done && c.status.ok());
    const api::HandTablePage p = direct(sol, fm.target(), r.path);
    if (p.status.code == api::Code::kNotFound) {
      CHECK_EQ(c.hands, 0u);  // every hand of the group holds the card
      continue;
    }
    CHECK(p.status.ok());
    CHECK_EQ(c.hands, p.totals.hands);
    CHECK(near(c.reach, p.totals.reach));
    if (c.hands > 0) {
      ++with_hands;
      CHECK(c.freq.size() == rep.actions.size());
      double s = 0;
      for (double f : c.freq) s += f;
      CHECK(near(s, 1.0, 1e-5));
      CHECK(std::isfinite(c.ev) && std::isfinite(c.equity));
      CHECK(near(c.ev, p.totals.ev) && near(c.equity, p.totals.equity));
    }
  }
  CHECK(with_hands > 0);
}

}  // namespace

// The stub: the report, a Key cards focus (holds:Ah), a made-category focus, the focused report, the grid and
// table additions.
TEST(app_pl7e_runouts_plo_stub_focus) {
  Solved s;
  solve(s, "hu_postflop_omaha_stub", plo4_turn_spot(), 5);
  CHECK(s.sol != nullptr);
  if (!s.sol) return;
  CHECK(s.sol->capabilities().runouts);
  const uint32_t fields = api::kStrategy | api::kValues | api::kEquity;
  const auto rep = fetch(s.sol, "X/X/D*", fields);
  CHECK(rep && rep->status.ok());
  if (!rep || !rep->status.ok()) return;
  int avail = 0;
  for (const auto& r : rep->rows) avail += r.available;
  CHECK_EQ(avail, 48);
  CHECK(rep->actor == 0 && rep->actions.size() >= 2);

  ManualPoster poster;
  RunoutFocusModel fm(poster.poster());
  int changes = 0;
  fm.on_changed = [&] { ++changes; };
  RunoutFocusTarget ah;
  ah.key = "holds:Ah";
  ah.label = "A♥";
  ah.seat = 0;
  CHECK(ah.valid());
  CHECK(runout_focus_caption(ah) == "Focus: A♥");
  fm.request(s.sol, rep, ah, fields);
  CHECK(fm.active() && fm.loading());
  CHECK_EQ(fm.total(), 48);
  CHECK_EQ(fm.queries_sent(), uint64_t(48));
  // The same request again keeps the queries.
  fm.request(s.sol, rep, ah, api::kStrategy);
  CHECK_EQ(fm.queries_sent(), uint64_t(48));
  CHECK(finish(fm, poster));
  CHECK(changes >= 48);  // one notification per card, progressively
  check_plo_focus(*s.sol, *rep, fm);
  // A♥ itself: no hand of the group is left.
  const int c_ah = card_of("Ah");
  CHECK(fm.cards()[size_t(c_ah)].done && fm.cards()[size_t(c_ah)].hands == 0);

  // The focused report: the group's columns, weights renormalized over the answered cards.
  const api::RunoutReport fr = focused_runout_report(*rep, ah, fm.cards());
  double wsum = 0;
  for (const auto& r : fr.rows) {
    if (!r.available) continue;
    wsum += r.weight;
    CHECK_EQ(r.target_freq, 1.0);
    const RunoutFocusCard& c = fm.cards()[size_t(r.card)];
    CHECK(r.seat_combos.size() == 2 && near(r.seat_combos[0], c.reach) && std::isnan(r.seat_combos[1]));
    if (r.card == c_ah) {
      CHECK(r.weight == 0 && r.action_freq.empty() && r.seat_ev.empty());
      continue;
    }
    CHECK(r.action_freq == c.freq);
    CHECK(r.seat_ev.size() == 2 && near(r.seat_ev[0], c.ev) && std::isnan(r.seat_ev[1]));
    CHECK(r.seat_equity.size() == 2 && near(r.seat_equity[0], c.equity));
    // The card's weight x the group's share of the seat's reach at the target (before renormalizing).
    const api::RunoutRow& b = rep->rows[size_t(r.card)];
    CHECK(r.weight > 0 && b.seat_combos[0] > 0);
  }
  CHECK(near(wsum, 1.0));
  double fsum = 0;
  for (double f : fr.average.action_freq) fsum += f;
  CHECK(near(fsum, 1.0, 1e-6));
  CHECK(std::isfinite(fr.average.seat_ev[0]) && std::isnan(fr.average.seat_ev[1]));

  // Grid details and the table's Hands column (with its tooltip); without focus the builders are unchanged.
  RunoutGridOptions o;
  o.metric = runout_metric_choices(fr, o.format, o.band_order).front();
  o.board = {card_of("Kh"), card_of("7d"), card_of("2c"), card_of("9s")};
  const RunoutGridModel plain = build_runout_grid(*rep, o);
  const RunoutTableModel plain_t = build_runout_table(*rep, o);
  o.focus = &fm.cards();
  o.focus_omaha = true;
  const RunoutGridModel g = build_runout_grid(fr, o);
  const int c_as = card_of("As");
  const std::string n_as = std::to_string(fm.cards()[size_t(c_as)].hands);
  CHECK(g.cells[size_t(c_as)].detail.find(n_as + " hands") != std::string::npos);
  CHECK(g.cells[size_t(c_ah)].detail.find("0 hands") != std::string::npos);
  CHECK(plain.cells[size_t(c_as)].detail.find(" hands") == std::string::npos);
  const RunoutTableModel t = build_runout_table(fr, o);
  CHECK_EQ(t.columns.size(), plain_t.columns.size() + 1);
  CHECK(t.columns[1].title == "Hands" && t.columns[1].tip == runout_focus_tip(true));
  CHECK(runout_focus_tip(true).find("drop out") != std::string::npos);
  CHECK(runout_focus_tip(false).find("combos") != std::string::npos);
  for (const auto& row : t.rows) {
    if (row.is_average) continue;
    CHECK(row.values.front() == std::to_string(fm.cards()[size_t(row.card)].hands));
  }
  // Sorting by the Hands column (1) puts the most hands first.
  const RunoutTableModel ts = build_runout_table(fr, o, 1, true);
  for (size_t i = 2; i < ts.rows.size(); ++i) CHECK(ts.rows[i - 1].sort_keys[1] >= ts.rows[i].sort_keys[1]);
  CHECK(ts.to_tsv().find("Card\tHands\tWeight") == 0);

  // A made-category row and a draw row of the chance node (Classes pins at "X/X"): the group keeps the hands
  // pinned there (within_at), less the ones holding each card. Never more than pinned; a turn draw stays a
  // group on the river (where every draw class reads as none).
  for (const char* gk : {"made", "draw"}) {
    api::HandTableQuery mq;
    mq.path = "X/X";
    mq.seat = 0;
    mq.group_by = {gk};
    const api::HandTablePage page = s.sol->query_hands(mq);
    CHECK(page.status.ok() && !page.rows.empty());
    const api::HandTableRow* row = nullptr;
    for (const auto& r : page.rows)
      if (r.hands > 0 && r.key != "draw:no_draw" && r.key != "made:no_made_hand") {
        row = &r;
        break;
      }
    CHECK(row != nullptr);
    if (!row) continue;
    RunoutFocusTarget mt;
    mt.key = row->key;
    mt.label = row->label;
    mt.seat = 0;
    mt.at_path = "X/X";
    fm.request(s.sol, rep, mt, fields);
    CHECK(fm.target().same(mt) && fm.done() == 0);
    CHECK(finish(fm, poster));
    check_plo_focus(*s.sol, *rep, fm);
    api::HandTableQuery hq;
    hq.path = "X/X";
    hq.seat = 0;
    hq.within = row->key;
    hq.group_by = {"holds"};
    hq.limit = 64;
    const api::HandTablePage holds = s.sol->query_hands(hq);
    CHECK(holds.status.ok());
    std::vector<uint32_t> holding(52, 0);
    for (const auto& r : holds.rows)
      if (r.order < 52) holding[size_t(r.order)] = r.hands;
    int kept = 0;
    for (const auto& r : rep->rows) {
      if (!r.available) continue;
      const RunoutFocusCard& c = fm.cards()[size_t(r.card)];
      CHECK(c.hands <= row->hands);
      CHECK_EQ(c.hands, row->hands - holding[size_t(r.card)]);
      if (c.hands > 0) ++kept;
    }
    CHECK(kept > 40);
    // Without the pin's node (each card's own reading) a turn draw is gone on every river.
    if (std::string(gk) == "draw") {
      RunoutFocusTarget own = mt;
      own.at_path.clear();
      const RunoutFocusCard c = query_runout_focus(*s.sol, own, "X/X/D3h", fields, 0);
      CHECK(c.status.ok() && c.hands == 0);
    }
  }
  fm.clear();
  CHECK(!fm.active() && fm.cards().empty());
}

// PL7e review: a focus seat that does not act at the target keeps the acting seat's whole-range actions (under
// the group's weights), and says so; the acting seat's focus shows its own.
TEST(app_pl7e_runouts_focus_non_actor) {
  Solved s;
  solve(s, "hu_postflop_omaha_stub", plo4_turn_spot(), 3);
  CHECK(s.sol != nullptr);
  if (!s.sol) return;
  const uint32_t fields = api::kStrategy | api::kValues;
  const auto rep = fetch(s.sol, "X/X/D*", fields);
  CHECK(rep && rep->status.ok() && rep->actor == 0);
  if (!rep || !rep->status.ok()) return;
  ManualPoster poster;
  RunoutFocusModel fm(poster.poster());
  RunoutFocusTarget t;
  t.key = "holds:As";
  t.label = "A♠";
  t.seat = 1;  // IP: OOP acts at the river root
  t.at_path = "X/X";
  fm.request(s.sol, rep, t, fields);
  CHECK(finish(fm, poster));
  bool note = false;
  const api::RunoutReport fr = focused_runout_report(*rep, t, fm.cards(), &note);
  CHECK(note);
  CHECK(runout_focus_actor_note().find("does not act") != std::string::npos);
  int rows = 0;
  for (const auto& r : fr.rows) {
    if (!r.available || fm.cards()[size_t(r.card)].hands == 0) continue;
    ++rows;
    CHECK(r.action_freq == rep->rows[size_t(r.card)].action_freq);  // the actor's
    CHECK(r.seat_ev.size() == 2 && std::isnan(r.seat_ev[0]) && std::isfinite(r.seat_ev[1]));  // the group's EV
  }
  CHECK(rows > 40);
  CHECK(fr.average.action_freq.size() == rep->actions.size());
  t.seat = 0;
  fm.request(s.sol, rep, t, fields);
  CHECK(finish(fm, poster));
  const api::RunoutReport fo = focused_runout_report(*rep, t, fm.cards(), &note);
  CHECK(!note);
  for (const auto& r : fo.rows)
    if (r.available && fm.cards()[size_t(r.card)].hands > 0) CHECK(r.action_freq == fm.cards()[size_t(r.card)].freq);
}

// PL7e review: a live solve's refreshes raise the watermark while the cards load: only the card in flight is
// preempted (its epoch is taken when it starts), it goes out again, and every card ends answered. A card
// preempted more than kFocusRetries times in a row is not an answer: it stays loading until the next request of
// the same focus sends it again.
TEST(app_pl7e_runouts_focus_refresh_preempts_in_flight) {
  Solved s;
  solve(s, "hu_postflop_omaha_stub", plo4_turn_spot(), 3);
  CHECK(s.sol != nullptr);
  if (!s.sol) return;
  const auto rep = fetch(s.sol, "X/X/D*", api::kStrategy);
  CHECK(rep && rep->status.ok());
  if (!rep || !rep->status.ok()) return;
  RunoutFocusTarget t;
  t.key = "holds:Ks";
  t.label = "K♠";
  t.seat = 0;
  t.at_path = "X/X";

  std::atomic<int> raises{20}, cancelled{0};
  ManualPoster poster;
  RunoutFocusModel fm(poster.poster(), [&](api::Solution& sol, const RunoutFocusTarget& ft, const std::string& path,
                                           uint32_t fields, uint64_t epoch) {
    if (raises.fetch_sub(1) > 0) sol.cancel_before(std::max<uint64_t>(1, sol.cancel_watermark()) + 1);  // a refresh mid-query
    RunoutFocusCard c = query_runout_focus(sol, ft, path, fields, epoch);
    if (c.status.code == api::Code::kCancelled) ++cancelled;
    return c;
  });
  fm.request(s.sol, rep, t, api::kStrategy);
  CHECK(finish(fm, poster));
  CHECK_EQ(cancelled.load(), 20);
  CHECK_EQ(fm.done(), 48);
  CHECK_EQ(fm.queries_sent(), uint64_t(48 + 20));
  for (const auto& r : rep->rows)
    if (r.available) CHECK(fm.cards()[size_t(r.card)].done && fm.cards()[size_t(r.card)].status.ok());

  // One card preempted every time: past the retries it stays loading (not "cancelled"), and the same request
  // sends it again.
  std::atomic<bool> block{true};
  std::atomic<int> as_calls{0};
  const std::string as_path = "X/X/DAs";
  RunoutFocusModel fm2(poster.poster(), [&](api::Solution& sol, const RunoutFocusTarget& ft, const std::string& path,
                                            uint32_t fields, uint64_t epoch) {
    if (path == as_path) {
      ++as_calls;
      if (block.load()) {
        RunoutFocusCard c;
        c.done = true;
        c.status = {api::Code::kCancelled, "cancelled", path};
        return c;
      }
    }
    return query_runout_focus(sol, ft, path, fields, epoch);
  });
  fm2.request(s.sol, rep, t, api::kStrategy);
  CHECK(test::wait_until(30.0, [&] {
    poster.drain();
    return fm2.done() == 47 && as_calls.load() == 1 + RunoutFocusModel::kFocusRetries;
  }));
  poster.drain();
  const int c_as = card_of("As");
  CHECK(fm2.loading() && !fm2.cards()[size_t(c_as)].done);
  const uint64_t sent = fm2.queries_sent();
  block = false;
  fm2.request(s.sol, rep, t, api::kStrategy);  // the same focus (e.g. the next report or offer change)
  CHECK_EQ(fm2.queries_sent(), sent + 1);
  CHECK(finish(fm2, poster));
  CHECK(fm2.done() == 48 && fm2.cards()[size_t(c_as)].done && fm2.cards()[size_t(c_as)].status.ok());
  fm2.request(s.sol, rep, t, api::kStrategy);  // nothing left to send
  CHECK_EQ(fm2.queries_sent(), sent + 1);
}

// Progressive fill, supersession, and cancellation through the solution's watermark (QueryQueue epochs): a
// Browser navigation cancels the queued cards, which are retried at the new watermark.
TEST(app_pl7e_runouts_focus_progress_and_cancel) {
  Solved s;
  solve(s, "hu_postflop_omaha_stub", plo4_turn_spot(), 3);
  CHECK(s.sol != nullptr);
  if (!s.sol) return;
  const auto rep = fetch(s.sol, "X/X/D*", api::kStrategy);
  CHECK(rep && rep->status.ok());
  if (!rep || !rep->status.ok()) return;

  std::mutex mu;
  std::condition_variable cv;
  int allowed = 0;  // queries the worker may still run
  std::atomic<int> calls{0}, cancelled{0};
  ManualPoster poster;
  RunoutFocusModel fm(poster.poster(), [&](api::Solution& sol, const RunoutFocusTarget& t, const std::string& path,
                                           uint32_t fields, uint64_t epoch) {
    {
      std::unique_lock<std::mutex> lk(mu);
      cv.wait(lk, [&] { return allowed > 0; });
      --allowed;
    }
    ++calls;
    RunoutFocusCard c = query_runout_focus(sol, t, path, fields, epoch);
    if (c.status.code == api::Code::kCancelled) ++cancelled;
    return c;
  });
  RunoutFocusTarget t;
  t.key = "holds:As";
  t.label = "A♠";
  t.seat = 0;
  fm.request(s.sol, rep, t, api::kStrategy);
  CHECK_EQ(fm.total(), 48);

  // Five cards, then the rest: the model fills as the answers come.
  {
    std::lock_guard<std::mutex> lk(mu);
    allowed = 5;
  }
  cv.notify_all();
  CHECK(test::wait_until(10.0, [&] {
    poster.drain();
    return fm.done() == 5;
  }));
  CHECK(fm.loading());

  // A navigation raises the watermark: the queued cards' queries (epoch below it) are cancelled by the
  // solution's query queue and retried at the new watermark.
  s.sol->cancel_before(s.sol->cancel_watermark() + 10);
  {
    std::lock_guard<std::mutex> lk(mu);
    allowed = 1000;
  }
  cv.notify_all();
  CHECK(finish(fm, poster));
  // Only the card in flight (its query had started at the old watermark) is preempted; the queued ones start
  // at the new one.
  CHECK_EQ(cancelled.load(), 1);
  CHECK_EQ(fm.queries_sent(), uint64_t(49));
  for (const auto& r : rep->rows)
    if (r.available) CHECK(fm.cards()[size_t(r.card)].status.ok());

  // A new request supersedes the old one's queued tasks; clear() drops everything.
  {
    std::lock_guard<std::mutex> lk(mu);
    allowed = 0;
  }
  RunoutFocusTarget t2 = t;
  t2.key = "holds:Ks";
  t2.label = "K♠";
  fm.request(s.sol, rep, t, api::kStrategy | api::kValues);  // more fields: a new request
  CHECK_EQ(fm.done(), 0);
  fm.request(s.sol, rep, t2, api::kStrategy);
  CHECK(fm.target().same(t2));
  const int before = calls.load();
  {
    std::lock_guard<std::mutex> lk(mu);
    allowed = 1000;
  }
  cv.notify_all();
  CHECK(finish(fm, poster));
  CHECK(fm.target().same(t2) && fm.done() == 48);
  // The first request's tasks returned without a query (superseded) or were dropped on arrival.
  CHECK(calls.load() - before <= 48 + 48);
  fm.clear();
  poster.drain();
  CHECK(!fm.active());
  {
    RunoutFocusModel gone(poster.poster());
    gone.request(s.sol, rep, t, api::kStrategy);
  }
  poster.drain();  // posted callbacks after destruction are no-ops
}

// NLHE: the pinned class's combos at each target (the hold'em engine has no hand tables).
TEST(app_pl7e_runouts_nlhe_focus) {
  auto job = std::make_unique<JobModel>("hu_postflop_stub");
  api::EngineOptions opts;
  opts.engine_id = "hu_postflop_stub";
  CHECK(job->build(test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot")), opts).ok());
  CHECK(test::wait_until(5.0, [&] {
    job->poll();
    return job->state() == api::JobState::kReady;
  }));
  api::Targets tg;
  tg.max_iterations = 10;
  CHECK(job->go(tg).ok());
  CHECK(test::wait_until(5.0, [&] {
    job->poll();
    return job->state() == api::JobState::kFinished;
  }));
  const SolutionRef sol = job->solution();
  const uint32_t fields = api::kStrategy | api::kValues | api::kEquity;
  const auto rep = fetch(sol, "X/B18/C/D*", fields);
  CHECK(rep && rep->status.ok());
  if (!rep || !rep->status.ok()) return;
  // The class with the most reach for the actor at the first turn card (a class the range holds).
  const int seat = rep->actor >= 0 ? rep->actor : 0;
  int cls = -1;
  {
    std::string first;
    for (const auto& r : rep->rows)
      if (r.available && first.empty()) first = r.path;
    api::NodeQuery q;
    q.path = first;
    q.fields = api::kReach;
    const api::NodeView v = sol->node(q);
    CHECK(v.status.ok());
    double best = 0;
    for (int k = 0; k < kNumClasses && v.status.ok(); ++k) {
      const auto& info = class_table()[size_t(k)];
      double sum = 0;
      for (int j = 0; j < info.count; ++j) {
        const size_t i = size_t(seat) * api::kNumCombos + size_t(info.combos[size_t(j)]);
        if (v.present[i]) sum += v.reach[i];
      }
      if (sum > best) {
        best = sum;
        cls = k;
      }
    }
  }
  CHECK(cls >= 0);
  if (cls < 0) return;
  RunoutFocusTarget t;
  t.hand_class = cls;
  t.label = std::string(class_table()[size_t(cls)].name);
  t.seat = seat;
  CHECK(t.valid() && t.key.empty());
  ManualPoster poster;
  RunoutFocusModel fm(poster.poster());
  fm.request(sol, rep, t, fields);
  CHECK(finish(fm, poster));
  int checked = 0;
  for (const auto& r : rep->rows) {
    if (!r.available) continue;
    const RunoutFocusCard& c = fm.cards()[size_t(r.card)];
    CHECK(c.done && c.status.ok());
    CHECK(c.hands <= uint32_t(class_table()[size_t(cls)].count));
    // By hand from the target's view.
    api::NodeQuery q;
    q.path = r.path;
    q.fields = api::kReach | api::kStrategy;
    const api::NodeView v = sol->node(q);
    CHECK(v.status.ok());
    uint32_t hands = 0;
    double reach = 0, f0 = 0;
    const auto& info = class_table()[size_t(cls)];
    for (int k = 0; k < info.count; ++k) {
      const size_t i = size_t(t.seat) * api::kNumCombos + size_t(info.combos[size_t(k)]);
      if (!v.present[i] || !(v.reach[i] > 0)) continue;
      ++hands;
      reach += v.reach[i];
      f0 += v.reach[i] * v.strategy[size_t(info.combos[size_t(k)])];
    }
    CHECK_EQ(c.hands, hands);
    CHECK(near(c.reach, reach, 1e-6));
    if (hands > 0) {
      CHECK(!c.freq.empty() && near(c.freq[0], f0 / reach, 1e-6));
      CHECK(std::isfinite(c.ev) && std::isfinite(c.equity));
      ++checked;
    }
  }
  CHECK(checked > 0);
  // The focused report and the table say "Combos" for hold'em.
  const api::RunoutReport fr = focused_runout_report(*rep, t, fm.cards());
  RunoutGridOptions o;
  o.metric = runout_metric_choices(fr, o.format, o.band_order).front();
  o.focus = &fm.cards();
  o.focus_omaha = false;
  const RunoutTableModel tbl = build_runout_table(fr, o);
  CHECK(tbl.columns.size() >= 2 && tbl.columns[1].title == "Combos");
  const RunoutGridModel g = build_runout_grid(fr, o);
  for (const auto& r : rep->rows)
    if (r.available && fm.cards()[size_t(r.card)].hands > 1)
      CHECK(g.cells[size_t(r.card)].detail.find(std::to_string(fm.cards()[size_t(r.card)].hands) + " combos") !=
            std::string::npos);
}

// The blueprint stub has no runouts; one small real hu_postflop_omaha turn spot has, with focus (query_hands
// values at every river).
TEST(app_pl7e_runouts_real_engine) {
  {
    Solved bp;
    solve(bp, "hu_postflop_omaha_stub_blueprint", plo4_turn_spot(), 0);
    CHECK(bp.sol != nullptr);
    if (bp.sol) CHECK(!bp.sol->capabilities().runouts);
  }
  Solved s;
  solve(s, "hu_postflop_omaha", plo4_turn_spot(true), 10);
  CHECK(s.sol != nullptr);
  if (!s.sol) return;
  CHECK(s.sol->capabilities().runouts);
  const uint32_t fields = api::kStrategy | api::kValues | api::kEquity;
  const auto rep = fetch(s.sol, "X/X/D*", fields);
  CHECK(rep && rep->status.ok());
  if (!rep || !rep->status.ok()) return;
  double wsum = 0;
  int avail = 0;
  for (const auto& r : rep->rows) {
    if (!r.available) continue;
    ++avail;
    wsum += r.weight;
    CHECK(r.seat_ev.size() == 2 && r.seat_equity.size() == 2 && r.action_freq.size() == rep->actions.size());
  }
  CHECK_EQ(avail, 48);
  CHECK(near(wsum, 1.0));
  RunoutFocusTarget t;
  t.key = "holds:Ac";
  t.label = "A♣";
  t.seat = 0;
  ManualPoster poster;
  RunoutFocusModel fm(poster.poster());
  fm.request(s.sol, rep, t, fields);
  CHECK(finish(fm, poster, 60.0));
  check_plo_focus(*s.sol, *rep, fm);
}
