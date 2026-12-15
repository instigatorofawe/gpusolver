// TR3 (docs/design/trainer.md §6, §7.3; docs/design/tr1_tr3.md §3):
// All-in equity adjustment, exact HU EV loss, unbiasedness and variance reduction of AIVAT across
// hu_postflop, pushfold_exact, and mw3_postflop, preservation of hero EV loss under suboptimal play,
// and streaming session aggregation / breakdowns.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/practice.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/showdown.hpp"
#include "practice/format.hpp"
#include "practice/scoring.hpp"

using namespace gs::api;

namespace {

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};

using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;
using PracticeRef = Ref<PracticeTable, gs_api_practice_release>;

Progress wait_for(Job& j, JobState target, double seconds = 120.0) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == target || p.state == JobState::kFailed) return p;
    const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (dt > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

SolRef solve_spot(JobRef& job, const std::string& engine_id, const std::string& spot_json,
                  const std::string& engine_json, uint32_t max_iterations, double target_metric = 0.0,
                  int32_t threads = 2) {
  Status st;
  job.p = job_create(engine_id, st);
  if (!st.ok() || !job) return SolRef();
  EngineOptions eo;
  eo.engine_id = engine_id;
  eo.threads = threads;
  eo.engine_json = engine_json;
  if (!job->build(spot_json, eo).ok()) return SolRef();
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return SolRef();
  Targets t;
  t.target_metric = target_metric;
  t.max_iterations = max_iterations;
  if (!job->go(t).ok()) return SolRef();
  if (wait_for(*job.p, JobState::kFinished).state != JobState::kFinished) return SolRef();
  return SolRef(job->solution());
}

int32_t sample_probs(const FloatVec& probs, size_t n_legal, std::mt19937_64& rng) {
  if (n_legal <= 1) return 0;
  double sum = 0.0;
  const size_t n = std::min(probs.size(), n_legal);
  for (size_t i = 0; i < n; ++i) {
    if (probs[i] > 0.0f && std::isfinite(probs[i])) sum += double(probs[i]);
  }
  if (!(sum > 0.0)) {
    std::uniform_int_distribution<size_t> dist(0, n_legal - 1);
    return int32_t(dist(rng));
  }
  std::uniform_real_distribution<double> udist(0.0, sum);
  const double target = udist(rng);
  double acc = 0.0;
  int32_t last_pos = 0;
  for (size_t i = 0; i < n; ++i) {
    if (probs[i] > 0.0f && std::isfinite(probs[i])) {
      last_pos = int32_t(i);
      acc += double(probs[i]);
      if (target < acc) return int32_t(i);
    }
  }
  return last_pos;
}

uint16_t parse_combo(const std::string& text) {
  const auto cards = gs::parse_cards(text);
  CHECK(cards && cards->size() == 2);
  if (!cards || cards->size() != 2) return 0;
  return uint16_t(gs::combo_index((*cards)[0], (*cards)[1]));
}

std::array<gs::Card, 5> parse_board5(const std::string& text) {
  std::array<gs::Card, 5> b{};
  const auto cards = gs::parse_cards(text);
  CHECK(cards && cards->size() == 5);
  if (!cards || cards->size() != 5) return b;
  for (size_t i = 0; i < 5; ++i) b[i] = (*cards)[i];
  return b;
}

struct DiffStats {
  double mean_bb100 = 0.0;
  double se_bb100 = 0.0;
};

DiffStats summarize_diff_bb(const std::vector<double>& diffs) {
  DiffStats out;
  const size_t n = diffs.size();
  if (n == 0) return out;
  double sum = 0.0;
  for (double d : diffs) sum += d;
  const double mean = sum / double(n);
  out.mean_bb100 = mean * 100.0;
  if (n >= 2) {
    double ss = 0.0;
    for (double d : diffs) {
      const double e = d - mean;
      ss += e * e;
    }
    const double var = ss / double(n - 1);
    out.se_bb100 = std::sqrt(std::max(0.0, var) / double(n)) * 100.0;
  }
  return out;
}

void check_metric_near(const MetricSummary& a, const MetricSummary& b, double tol) {
  CHECK_NEAR(a.mean_bb100, b.mean_bb100, tol);
  CHECK_NEAR(a.ci95_bb100, b.ci95_bb100, tol);
  CHECK_NEAR(a.total_bb, b.total_bb, tol);
  CHECK_NEAR(a.variance_bb2, b.variance_bb2, tol);
}

void check_breakdowns_near(const BreakdownRowVec& a, const BreakdownRowVec& b, uint64_t expected_hands, double tol) {
  CHECK_EQ(a.size(), b.size());
  uint64_t total_hands = 0;
  for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
    CHECK(a[i].key == b[i].key);
    CHECK_EQ(a[i].hands, b[i].hands);
    check_metric_near(a[i].actual, b[i].actual, tol);
    check_metric_near(a[i].allin_adj, b[i].allin_adj, tol);
    check_metric_near(a[i].aivat, b[i].aivat, tol);
    CHECK_NEAR(a[i].ev_loss_bb100, b[i].ev_loss_bb100, tol);
    total_hands += a[i].hands;
  }
  CHECK_EQ(total_hands, expected_hands);
}

// Small HU flop all-in/check-down spot for end-to-end all-in adjustment verification.
const char* kHuFlopAllinSpot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1,"rake":{"pct":0}},)"
    R"("seats":[{"id":"BB","stack":40,"committed":20,"range":"AA,KK,QQ,AKs,JTs"},)"
    R"({"id":"BTN","stack":40,"committed":20,"range":"AA,KK,QQ,AKs,QJs"}],)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
    R"("flop":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";

// Small HU river spot for exact EV loss verification.
const char* kHuRiverSpot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1,"rake":{"pct":0}},)"
    R"("seats":[{"id":"BB","stack":200,"committed":50,"range":"QQ,JJ,AQs,KQs,T9s,76s"},)"
    R"({"id":"BTN","stack":200,"committed":50,"range":"AA,KK,AJs,QJs,A5s"}],)"
    R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
    R"("river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]}}})";

// Small wet HU turn spot with flush/straight draws, turn/river bets & shoves.
const char* kHuTurnSpot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1,"rake":{"pct":0}},)"
    R"("seats":[{"id":"BB","stack":60,"committed":20,"range":"AA,KK,KQs,JTs,T9s,76s"},)"
    R"({"id":"BTN","stack":60,"committed":20,"range":"QQ,JJ,AKs,QJs,98s,A5s"}],)"
    R"("start":{"street":"turn","board":"QsJh8h3c","pot":40},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{)"
    R"("turn":[{"seat":"BB","bet":"50,a","raise":""},{"seat":"BTN","bet":"50,a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"50,a","raise":""},{"seat":"BTN","bet":"50,a","raise":""}]}}})";

// 2-seat 15bb push/fold preflop spot for pushfold_exact.
const char* kHuPushfold15bbSpot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50,"ante":{"mode":"none"}},)"
    R"("seats":[{"id":"BB","stack":1500},{"id":"SB","stack":1500}],)"
    R"("start":{"street":"preflop"},)"
    R"("tree":{"kind":"rules","max_postflop_players":2,"open_limps":false,"preflop":[{"allow":["fold","allin"]}]}})";

// Small 3-seat wet turn spot for mw3_postflop.
const char* kMw3TurnSpot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":10,"chip_unit":1},)"
    R"("seats":[{"id":"SB","stack":60,"range":"AA,QQ,JTs,98s"},)"
    R"({"id":"BB","stack":60,"range":"KK,JJ,AQs,T9s"},)"
    R"({"id":"BTN","stack":60,"range":"TT,99,KQs,QJs"}],)"
    R"("start":{"street":"turn","board":"Ks7s2s5h","pot":60},)"
    R"("tree":{"kind":"sizes","syntax":"engine","sizes":{)"
    R"("flop":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"MID","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}],)"
    R"("turn":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"MID","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}],)"
    R"("river":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"MID","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}]}}})";

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// 1. All-in adjustment matches exact equity (HU flop, HU turn, 3-way side-pot + rake, non-all-in).

TEST(api_tr3_allin_adj_matches_equity) {
  // (a) HU flop all-in (no rake and with rake) against gs::api::equity.
  {
    gs::practice::HandScoringInput in;
    in.num_seats = 2;
    in.hero_seat = 0;
    in.bb = 2;
    in.hole_combos[0] = parse_combo("AsKs");
    in.hole_combos[1] = parse_combo("QdQc");
    in.board5 = parse_board5("JsTs2c7d3h");
    in.realized_board_cards = 5;
    in.went_allin_before_river = true;
    in.allin_board_cards = 3;
    in.final_folded_mask = 0;
    in.final_committed = {100, 100};
    in.final_dead = {0, 0};
    in.saw_flop = true;
    in.players_saw_flop = 2;
    in.actual_hero_chips = -100.0;  // QQ held on 7d 3h

    const I32Vec flop3{int32_t(in.board5[0]), int32_t(in.board5[1]), int32_t(in.board5[2])};
    const HandEquity eq = equity("nlhe", {"AsKs", "QdQc"}, flop3);
    CHECK(eq.status.ok() && eq.exact && eq.equity.size() == size_t(2));

    const double expected_unraked = eq.equity[0] * 200.0 - 100.0;
    CHECK_NEAR(gs::practice::compute_allin_adjusted_chips(in), expected_unraked, 1e-9);

    const PracticeHandScore sc = gs::practice::score_hand(in, false);
    CHECK(sc.was_allin_before_river);
    CHECK_NEAR(sc.allin_adj_chips, expected_unraked, 1e-9);
    CHECK_NEAR(sc.allin_adj_bb, expected_unraked / 2.0, 1e-9);

    // With 5% rake capped at 8 chips (total pot = 200 -> rake = 8).
    in.rake.rate = 0.05;
    in.rake.cap = 8.0;
    in.rake.no_flop_no_drop = true;
    const double expected_raked = eq.equity[0] * (200.0 - 8.0) - 100.0;
    CHECK_NEAR(gs::practice::compute_allin_adjusted_chips(in), expected_raked, 1e-9);
  }

  // (b) HU turn all-in with dead antes + rake.
  {
    gs::practice::HandScoringInput in;
    in.num_seats = 2;
    in.hero_seat = 0;
    in.bb = 2;
    in.rake.rate = 0.05;
    in.rake.cap = 10.0;
    in.rake.no_flop_no_drop = true;
    in.hole_combos[0] = parse_combo("AhKh");
    in.hole_combos[1] = parse_combo("7s7d");
    in.board5 = parse_board5("Qh9h2c3s4d");
    in.realized_board_cards = 5;
    in.went_allin_before_river = true;
    in.allin_board_cards = 4;
    in.final_folded_mask = 0;
    in.final_committed = {150, 150};
    in.final_dead = {5, 5};  // pot = 310 (even), rake = min(15.5, 10) = 10 -> net pot = 300
    in.saw_flop = true;
    in.players_saw_flop = 2;
    in.actual_hero_chips = -155.0;

    const I32Vec turn4{int32_t(in.board5[0]), int32_t(in.board5[1]), int32_t(in.board5[2]), int32_t(in.board5[3])};
    const HandEquity eq = equity("nlhe", {"AhKh", "7s7d"}, turn4);
    CHECK(eq.status.ok() && eq.exact);
    const double expected = eq.equity[0] * 300.0 - 155.0;
    CHECK_NEAR(gs::practice::compute_allin_adjusted_chips(in), expected, 1e-9);
  }

  // (c) 3-way side-pot + rake all-in on the turn (main pot 300 eligible {0,1,2}; side pot 200 eligible {0,2};
  // total 500; 5% rake capped at 20 -> proportional rake 12 on main pot, 8 on side pot).
  {
    gs::practice::HandScoringInput in;
    in.num_seats = 3;
    in.hero_seat = 0;
    in.bb = 10;
    in.rake.rate = 0.05;
    in.rake.cap = 20.0;
    in.rake.no_flop_no_drop = true;
    in.hole_combos[0] = parse_combo("AhKh");
    in.hole_combos[1] = parse_combo("QcQd");
    in.hole_combos[2] = parse_combo("JsTs");
    in.board5 = parse_board5("9h8s2h3cKd");
    in.realized_board_cards = 5;
    in.went_allin_before_river = true;
    in.allin_board_cards = 4;
    in.final_folded_mask = 0;
    in.final_committed = {200, 100, 200};
    in.final_dead = {0, 0, 0};
    in.saw_flop = true;
    in.players_saw_flop = 3;
    in.actual_hero_chips = 280.0;

    const I32Vec turn4{int32_t(in.board5[0]), int32_t(in.board5[1]), int32_t(in.board5[2]), int32_t(in.board5[3])};
    const HandEquity eq_main = equity("nlhe", {"AhKh", "QcQd", "JsTs"}, turn4);
    CHECK(eq_main.status.ok() && eq_main.exact);

    // Side-pot equity (seat 0 vs seat 2) over the 42 remaining river cards not blocked by any seat or turn4.
    gs::CardMask used = 0;
    for (int s = 0; s < 3; ++s) used |= gs::combo_mask(in.hole_combos[size_t(s)]);
    for (int i = 0; i < 4; ++i) used |= gs::card_bit(in.board5[size_t(i)]);
    double side_eq0_sum = 0.0;
    int rem_rivers = 0;
    for (int c = 0; c < gs::kNumCards; ++c) {
      if (gs::has_card(used, gs::Card(c))) continue;
      I32Vec b5 = turn4;
      b5.push_back(c);
      const HandEquity eq_side = equity("nlhe", {"AhKh", "JsTs"}, b5);
      CHECK(eq_side.status.ok());
      side_eq0_sum += eq_side.equity[0];
      ++rem_rivers;
    }
    CHECK_EQ(rem_rivers, 42);
    const double eq_side0 = side_eq0_sum / double(rem_rivers);

    const double expected_s0 = eq_main.equity[0] * (300.0 - 12.0) + eq_side0 * (200.0 - 8.0) - 200.0;
    const double got_s0 = gs::practice::compute_allin_adjusted_chips(in);
    CHECK_NEAR(got_s0, expected_s0, 1e-9);

    in.hero_seat = 1;
    const double expected_s1 = eq_main.equity[1] * (300.0 - 12.0) - 100.0;
    const double got_s1 = gs::practice::compute_allin_adjusted_chips(in);
    CHECK_NEAR(got_s1, expected_s1, 1e-9);

    in.hero_seat = 2;
    const double got_s2 = gs::practice::compute_allin_adjusted_chips(in);
    CHECK_NEAR(got_s0 + got_s1 + got_s2, -20.0, 1e-9);  // conservation: nets sum to -rake
  }

  // (d) Non-all-in hand and river all-in: allin_adj == actual; plus end-to-end check via PracticeTable.
  {
    gs::practice::HandScoringInput in;
    in.num_seats = 2;
    in.hero_seat = 0;
    in.bb = 2;
    in.hole_combos[0] = parse_combo("AsKs");
    in.hole_combos[1] = parse_combo("QdQc");
    in.board5 = parse_board5("JsTs2c7d3h");
    in.realized_board_cards = 5;
    in.went_allin_before_river = false;
    in.allin_board_cards = 3;
    in.final_committed = {100, 100};
    in.actual_hero_chips = -100.0;
    CHECK_NEAR(gs::practice::compute_allin_adjusted_chips(in), -100.0, 1e-12);

    in.went_allin_before_river = true;
    in.allin_board_cards = 5;
    in.actual_hero_chips = 87.5;
    CHECK_NEAR(gs::practice::compute_allin_adjusted_chips(in), 87.5, 1e-12);
  }

  // End-to-end PracticeTable check on HU flop all-in vs check-down non-all-in.
  {
    JobRef job;
    SolRef sol = solve_spot(job, "hu_postflop", kHuFlopAllinSpot, R"({"backend":"cpu","isomorphism":true})", 30, 0.0);
    CHECK(bool(sol));
    if (!sol) return;

    PracticeOptions opts;
    opts.mode = PracticeMode::kPostflopDrill;
    opts.hero_seat = 0;
    opts.score_aivat = false;
    opts.score_ev_loss = false;
    opts.seed = 77;
    Status ps;
    PracticeRef tbl(practice_open(sol.p, opts, ps));
    CHECK(ps.ok() && bool(tbl));
    if (!tbl) return;

    int saw_flop_allin = 0;
    int saw_non_allin = 0;
    for (int h = 0; h < 60 && (saw_flop_allin < 3 || saw_non_allin < 3); ++h) {
      PracticeState st = tbl->deal();
      CHECK(st.status.ok());
      const bool try_shove = (saw_flop_allin < 3);
      while (st.status.ok() && !st.hand_over) {
        CHECK(st.hero_to_act);
        int32_t pick = 0;
        if (try_shove) {
          for (const auto& pa : st.legal) {
            if (pa.action.kind == ActionKind::kAllIn || pa.action.kind == ActionKind::kCall) {
              pick = pa.index;
              break;
            }
          }
        } else {
          for (const auto& pa : st.legal) {
            if (pa.action.kind == ActionKind::kCheck || pa.action.kind == ActionKind::kFold) {
              pick = pa.index;
              break;
            }
          }
        }
        st = tbl->act(pick);
        if (st.status.ok() && !st.hand_over) st = tbl->step_to_hero();
      }
      CHECK(st.status.ok() && st.hand_over);
      const PracticeHandRecord rec = tbl->record();
      CHECK(rec.status.ok());
      if (rec.score.was_allin_before_river && rec.settlement_kind == "showdown") {
        // Flop all-in: committed is 60 each (pot 120), board[0..2] is the flop.
        CHECK(try_shove);
        CHECK_EQ(rec.board.size(), size_t(5));
        const I32Vec flop3{rec.board[0], rec.board[1], rec.board[2]};
        const std::string h0 = gs::hole_string(gs::combo_hole(rec.hole_combos[0]));
        const std::string h1 = gs::hole_string(gs::combo_hole(rec.hole_combos[1]));
        const HandEquity eq = equity("nlhe", {h0, h1}, flop3);
        CHECK(eq.status.ok());
        const double expected = eq.equity[0] * 120.0 - 60.0;
        CHECK_NEAR(rec.score.allin_adj_chips, expected, 1e-9);
        ++saw_flop_allin;
      } else if (!rec.score.was_allin_before_river) {
        CHECK_NEAR(rec.score.allin_adj_chips, rec.score.actual_chips, 1e-12);
        ++saw_non_allin;
      }
    }
    CHECK(saw_flop_allin >= 3);
    CHECK(saw_non_allin >= 3);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 2. Exact HU EV loss matches Solution::node (ev - action_ev) within 1e-3 chips.

TEST(api_tr3_ev_loss_exact_hu) {
  JobRef job;
  SolRef sol =
      solve_spot(job, "hu_postflop", kHuRiverSpot, R"({"backend":"cpu","isomorphism":true})", 500, 0.01);
  CHECK(bool(sol));
  if (!sol) return;

  NodeQuery q_root;
  q_root.path = "-";
  q_root.fields = kStrategy | kReach | kValues | kActionValues;
  q_root.allow_stale_values = false;
  const NodeView nv_root = sol->node(q_root);
  CHECK(nv_root.status.ok() && !nv_root.values_stale);
  CHECK(!nv_root.ev.empty() && !nv_root.action_ev.empty());

  NodeQuery q_facing;
  q_facing.path = "X/B50";
  q_facing.fields = kStrategy | kReach | kValues | kActionValues;
  q_facing.allow_stale_values = false;
  const NodeView nv_facing = sol->node(q_facing);
  CHECK(nv_facing.status.ok() && !nv_facing.values_stale);
  CHECK(!nv_facing.ev.empty() && !nv_facing.action_ev.empty());

  PracticeOptions opts;
  opts.mode = PracticeMode::kPostflopDrill;
  opts.hero_seat = 0;
  opts.score_aivat = true;
  opts.score_ev_loss = true;
  opts.seed = 12345;
  Status ps;
  PracticeRef tbl(practice_open(sol.p, opts, ps));
  CHECK(ps.ok() && bool(tbl));
  if (!tbl) return;

  const size_t n_root_acts = nv_root.header.actions.size();
  const size_t n_face_acts = nv_facing.header.actions.size();
  int nash_checked = 0;
  int subopt_checked = 0;

  for (int h = 0; h < 120 && (nash_checked < 15 || subopt_checked < 15); ++h) {
    PracticeState st = tbl->deal();
    CHECK(st.status.ok());
    const bool test_nash = (nash_checked < 15) && ((h % 2 == 0) || (subopt_checked >= 15));
    double expected_hand_ev_loss = 0.0;

    while (st.status.ok() && !st.hand_over) {
      CHECK(st.hero_to_act);
      const int c = st.hole_combos[0];
      const bool at_root = (st.path == "-");
      CHECK(at_root || st.path == "X/B50");
      const NodeView& nv = at_root ? nv_root : nv_facing;
      const size_t n_acts = at_root ? n_root_acts : n_face_acts;
      CHECK_EQ(st.legal.size(), n_acts);

      const double sol_ev = double(nv.ev[size_t(c)]);
      int32_t best_a = 0;
      float best_p = -1.0f;
      int32_t worst_a = 0;
      double worst_q = 1e30;
      for (size_t a = 0; a < n_acts; ++a) {
        const float p = nv.strategy[a * size_t(kNumCombos) + size_t(c)];
        const double q = double(nv.action_ev[a * size_t(kNumCombos) + size_t(c)]);
        if (p > best_p) {
          best_p = p;
          best_a = int32_t(a);
        }
        if (q < worst_q) {
          worst_q = q;
          worst_a = int32_t(a);
        }
      }

      int32_t pick = best_a;
      bool expect_subopt = false;
      if (!test_nash) {
        if (sol_ev - worst_q > 0.5) {
          pick = worst_a;
          expect_subopt = true;
        } else if (at_root) {
          // Check so we can face BTN's bet at X/B50 and trigger a clear suboptimal fold/call.
          for (const auto& pa : st.legal) {
            if (pa.action.kind == ActionKind::kCheck) {
              pick = pa.index;
              break;
            }
          }
        }
      }

      const double sol_q = double(nv.action_ev[size_t(pick) * size_t(kNumCombos) + size_t(c)]);
      const double want_loss = sol_ev - sol_q;

      st = tbl->act(pick);
      CHECK(st.status.ok());
      const PracticeDecision dec = tbl->last_decision();
      CHECK(dec.is_hero && dec.has_ev_loss && !dec.values_estimated);
      CHECK_NEAR(dec.ev_strategy, sol_ev, 1e-3);
      CHECK_NEAR(dec.ev_chosen, sol_q, 1e-3);
      CHECK_NEAR(dec.ev_loss, want_loss, 1e-3);
      expected_hand_ev_loss += dec.ev_loss;

      if (test_nash && at_root) {
        // Near-Nash action with positive strategy mass must have near-zero EV loss.
        CHECK(std::fabs(dec.ev_loss) < 0.25);
        ++nash_checked;
      } else if (expect_subopt) {
        CHECK(dec.ev_loss > 0.5);
        ++subopt_checked;
      }

      if (st.status.ok() && !st.hand_over) st = tbl->step_to_hero();
    }

    CHECK(st.status.ok() && st.hand_over);
    const PracticeHandRecord rec = tbl->record();
    CHECK(rec.status.ok() && rec.score.has_ev_loss);
    CHECK_NEAR(rec.score.total_ev_loss_chips, expected_hand_ev_loss, 1e-9);
    CHECK_NEAR(rec.score.total_ev_loss_bb, expected_hand_ev_loss / double(rec.bb), 1e-9);
  }

  CHECK(nash_checked >= 15);
  CHECK(subopt_checked >= 15);
}

// ---------------------------------------------------------------------------------------------------------
// 3. AIVAT unbiasedness, hero=solver root EV validation, and variance reduction on HU postflop (turn).

TEST(api_tr3_aivat_unbiased_and_variance_hu_postflop) {
  JobRef job;
  SolRef sol =
      solve_spot(job, "hu_postflop", kHuTurnSpot, R"({"backend":"cpu","isomorphism":true})", 200, 0.05);
  CHECK(bool(sol));
  if (!sol) return;

  NodeQuery q;
  q.path = "-";
  q.fields = kValues | kReach;
  q.allow_stale_values = false;
  const NodeView nv = sol->node(q);
  CHECK(nv.status.ok() && !nv.values_stale && nv.seat_ev.size() == size_t(2));

  // hu_postflop reports expected share of pot from the postflop root; subtract hero's start_committed (20)
  // to obtain expected net chips per hand matching PracticeHandScore::actual_chips.
  const double expected_net_chips = nv.seat_ev[0] - 20.0;
  const double expected_bb100 = (expected_net_chips / 2.0) * 100.0;

  PracticeOptions opts;
  opts.mode = PracticeMode::kPostflopDrill;
  opts.hero_seat = 0;
  opts.score_aivat = true;
  opts.score_ev_loss = false;
  opts.seed = 42;
  Status ps;
  PracticeRef tbl(practice_open(sol.p, opts, ps));
  CHECK(ps.ok() && bool(tbl));
  if (!tbl) return;

  constexpr int kHands = 2500;
  std::mt19937_64 hero_rng(20260301ull);
  std::vector<double> diffs;
  diffs.reserve(size_t(kHands));

  for (int h = 0; h < kHands; ++h) {
    PracticeState st = tbl->deal();
    CHECK(st.status.ok());
    while (st.status.ok() && !st.hand_over) {
      CHECK(st.hero_to_act);
      const HandRow hr = tbl->hero_row(false);
      CHECK(hr.status.ok());
      const int32_t act = sample_probs(hr.probs, st.legal.size(), hero_rng);
      st = tbl->act(act);
      if (st.status.ok() && !st.hand_over) st = tbl->step_to_hero();
    }
    CHECK(st.status.ok() && st.hand_over);
    const PracticeHandRecord rec = tbl->record();
    CHECK(rec.status.ok() && rec.score.has_aivat && !rec.score.aivat_estimated);
    diffs.push_back(rec.score.actual_bb - rec.score.aivat_bb);
  }

  const PracticeSessionStats stats = tbl->stats();
  CHECK_EQ(stats.hands, uint64_t(kHands));
  CHECK(!stats.aivat_estimated);

  const double se_actual_bb100 = std::sqrt(stats.actual.variance_bb2 / double(kHands)) * 100.0;
  const double se_aivat_bb100 = std::sqrt(stats.aivat.variance_bb2 / double(kHands)) * 100.0;
  const DiffStats ds = summarize_diff_bb(diffs);

  // (a) Hero=solver actual mean matches solution's root EV within 4 * SE.
  CHECK(std::fabs(stats.actual.mean_bb100 - expected_bb100) <= 4.0 * se_actual_bb100);
  CHECK(std::fabs(stats.aivat.mean_bb100 - expected_bb100) <= 4.0 * se_aivat_bb100);

  // (b) AIVAT unbiasedness: |mean(actual - aivat)| <= 4 * SE(diff).
  CHECK(std::fabs(ds.mean_bb100) <= 4.0 * ds.se_bb100 + 1e-9);

  // (c) Variance reduction: strictly reduces variance by > 1.3x.
  CHECK(stats.aivat_variance_factor > 1.3);
}

// ---------------------------------------------------------------------------------------------------------
// 4. AIVAT unbiasedness & variance reduction on preflop (pushfold_exact) and 3-way postflop (mw3_postflop).

TEST(api_tr3_aivat_unbiased_preflop_and_mw3) {
  // (a) 2-seat 15bb pushfold_exact preflop spot.
  {
    const std::string tables_dir = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/data/equity";
    const std::string pf_opts = std::string(R"({"tables_dir":")") + tables_dir + "\"}";
    JobRef job;
    SolRef sol = solve_spot(job, "pushfold_exact", kHuPushfold15bbSpot, pf_opts, 200, 0.0);
    CHECK(bool(sol));
    if (!sol) return;

    PracticeOptions opts;
    opts.mode = PracticeMode::kPreflopDrill;
    opts.rotation = SeatRotation::kRotating;
    opts.hero_seat = 0;
    opts.score_aivat = true;
    opts.score_ev_loss = false;
    opts.aivat_samples = 32;
    opts.seed = 101;
    Status ps;
    PracticeRef tbl(practice_open(sol.p, opts, ps));
    CHECK(ps.ok() && bool(tbl));
    if (!tbl) return;

    constexpr int kHands = 1000;
    std::mt19937_64 hero_rng(20260401ull);
    std::vector<double> diffs;
    diffs.reserve(size_t(kHands));

    for (int h = 0; h < kHands; ++h) {
      PracticeState st = tbl->deal();
      CHECK(st.status.ok());
      while (st.status.ok() && !st.hand_over) {
        CHECK(st.hero_to_act);
        const HandRow hr = tbl->hero_row(false);
        CHECK(hr.status.ok());
        const int32_t act = sample_probs(hr.probs, st.legal.size(), hero_rng);
        st = tbl->act(act);
        if (st.status.ok() && !st.hand_over) st = tbl->step_to_hero();
      }
      CHECK(st.status.ok() && st.hand_over);
      const PracticeHandRecord rec = tbl->record();
      CHECK(rec.status.ok() && rec.score.has_aivat && !rec.score.aivat_estimated);
      diffs.push_back(rec.score.actual_bb - rec.score.aivat_bb);
    }

    const PracticeSessionStats stats = tbl->stats();
    CHECK_EQ(stats.hands, uint64_t(kHands));
    const DiffStats ds = summarize_diff_bb(diffs);
    CHECK(std::fabs(ds.mean_bb100) <= 4.0 * ds.se_bb100 + 1e-9);
    CHECK(stats.aivat_variance_factor > 1.1);
  }

  // (b) 3-seat mw3_postflop wet turn spot.
  {
    JobRef job;
    SolRef sol = solve_spot(job, "mw3_postflop", kMw3TurnSpot, R"({"isomorphism":true})", 25, 0.0);
    CHECK(bool(sol));
    if (!sol) return;

    PracticeOptions opts;
    opts.mode = PracticeMode::kPostflopDrill;
    opts.rotation = SeatRotation::kRotating;
    opts.hero_seat = 0;
    opts.score_aivat = true;
    opts.score_ev_loss = false;
    opts.seed = 202;
    Status ps;
    PracticeRef tbl(practice_open(sol.p, opts, ps));
    CHECK(ps.ok() && bool(tbl));
    if (!tbl) return;

    constexpr int kHands = 1200;
    std::mt19937_64 hero_rng(20260402ull);
    std::vector<double> diffs;
    diffs.reserve(size_t(kHands));

    for (int h = 0; h < kHands; ++h) {
      PracticeState st = tbl->deal();
      CHECK(st.status.ok());
      while (st.status.ok() && !st.hand_over) {
        CHECK(st.hero_to_act);
        const HandRow hr = tbl->hero_row(false);
        CHECK(hr.status.ok());
        const int32_t act = sample_probs(hr.probs, st.legal.size(), hero_rng);
        st = tbl->act(act);
        if (st.status.ok() && !st.hand_over) st = tbl->step_to_hero();
      }
      CHECK(st.status.ok() && st.hand_over);
      const PracticeHandRecord rec = tbl->record();
      CHECK(rec.status.ok() && rec.score.has_aivat && !rec.score.aivat_estimated);
      diffs.push_back(rec.score.actual_bb - rec.score.aivat_bb);
    }

    const PracticeSessionStats stats = tbl->stats();
    CHECK_EQ(stats.hands, uint64_t(kHands));
    const DiffStats ds = summarize_diff_bb(diffs);
    CHECK(std::fabs(ds.mean_bb100) <= 4.0 * ds.se_bb100 + 1e-9);
    CHECK(stats.aivat_variance_factor > 1.1);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 5. AIVAT does NOT zero out hero's mistakes (preserves hero EV loss under check/fold policy).

TEST(api_tr3_aivat_preserves_hero_ev_loss) {
  JobRef job;
  SolRef sol =
      solve_spot(job, "hu_postflop", kHuTurnSpot, R"({"backend":"cpu","isomorphism":true})", 200, 0.05);
  CHECK(bool(sol));
  if (!sol) return;

  NodeQuery q;
  q.path = "-";
  q.fields = kValues | kReach;
  q.allow_stale_values = false;
  const NodeView nv = sol->node(q);
  CHECK(nv.status.ok() && nv.seat_ev.size() == size_t(2));
  const double solver_root_ev_bb100 = ((nv.seat_ev[0] - 20.0) / 2.0) * 100.0;

  PracticeOptions opts;
  opts.mode = PracticeMode::kPostflopDrill;
  opts.hero_seat = 0;
  opts.score_aivat = true;
  opts.score_ev_loss = false;
  opts.seed = 303;
  Status ps;
  PracticeRef tbl(practice_open(sol.p, opts, ps));
  CHECK(ps.ok() && bool(tbl));
  if (!tbl) return;

  constexpr int kHands = 1000;
  std::vector<double> diffs;
  diffs.reserve(size_t(kHands));

  for (int h = 0; h < kHands; ++h) {
    PracticeState st = tbl->deal();
    CHECK(st.status.ok());
    while (st.status.ok() && !st.hand_over) {
      CHECK(st.hero_to_act);
      // Strictly suboptimal check-fold policy: fold whenever facing a bet, else check.
      int32_t pick = 0;
      for (const auto& pa : st.legal) {
        if (pa.action.kind == ActionKind::kFold) {
          pick = pa.index;
          break;
        }
        if (pa.action.kind == ActionKind::kCheck) {
          pick = pa.index;
        }
      }
      st = tbl->act(pick);
      if (st.status.ok() && !st.hand_over) st = tbl->step_to_hero();
    }
    CHECK(st.status.ok() && st.hand_over);
    const PracticeHandRecord rec = tbl->record();
    CHECK(rec.status.ok() && rec.score.has_aivat);
    diffs.push_back(rec.score.actual_bb - rec.score.aivat_bb);
  }

  const PracticeSessionStats stats = tbl->stats();
  CHECK_EQ(stats.hands, uint64_t(kHands));
  const DiffStats ds = summarize_diff_bb(diffs);

  // Unbiased even under a bad hero policy: aivat matches actual within 4 * SE(diff).
  CHECK(std::fabs(ds.mean_bb100) <= 4.0 * ds.se_bb100 + 1e-9);
  // Hero's mistakes remain clearly visible: strictly negative and far below solver root EV.
  CHECK(stats.aivat.mean_bb100 < 0.0);
  CHECK(stats.aivat.mean_bb100 < solver_root_ev_bb100 - 100.0);
  CHECK(stats.actual.mean_bb100 < solver_root_ev_bb100 - 100.0);
}

// ---------------------------------------------------------------------------------------------------------
// 6. Session stats match practice_aggregate(records) across all metrics/breakdowns; reset_stats clears cleanly.

TEST(api_tr3_aggregation_and_breakdowns) {
  JobRef job;
  SolRef sol =
      solve_spot(job, "hu_postflop", kHuTurnSpot, R"({"backend":"cpu","isomorphism":true})", 50, 0.0);
  CHECK(bool(sol));
  if (!sol) return;

  PracticeOptions opts;
  opts.mode = PracticeMode::kPostflopDrill;
  opts.rotation = SeatRotation::kRotating;
  opts.hero_seat = 0;
  opts.score_aivat = true;
  opts.score_ev_loss = true;
  opts.seed = 404;
  Status ps;
  PracticeRef tbl(practice_open(sol.p, opts, ps));
  CHECK(ps.ok() && bool(tbl));
  if (!tbl) return;

  constexpr int kHands = 60;
  PracticeHandRecordVec records;
  records.reserve(size_t(kHands));
  double manual_actual_bb = 0.0;
  double manual_ev_loss_bb = 0.0;

  for (int h = 0; h < kHands; ++h) {
    PracticeState st = tbl->deal();
    CHECK(st.status.ok());
    int step = 0;
    while (st.status.ok() && !st.hand_over) {
      CHECK(st.hero_to_act);
      const int32_t pick = int32_t((h + step) % int(st.legal.size()));
      ++step;
      st = tbl->act(pick);
      if (st.status.ok() && !st.hand_over) st = tbl->step_to_hero();
    }
    CHECK(st.status.ok() && st.hand_over);
    PracticeHandRecord rec = tbl->record();
    CHECK(rec.status.ok());
    manual_actual_bb += rec.score.actual_bb;
    if (rec.score.has_ev_loss) manual_ev_loss_bb += rec.score.total_ev_loss_bb;
    records.push_back(std::move(rec));
  }

  const PracticeSessionStats live = tbl->stats();
  const PracticeSessionStats agg = practice_aggregate(records);

  constexpr double kTol = 1e-9;
  CHECK_EQ(live.hands, uint64_t(kHands));
  CHECK_EQ(agg.hands, live.hands);
  check_metric_near(live.actual, agg.actual, kTol);
  check_metric_near(live.allin_adj, agg.allin_adj, kTol);
  check_metric_near(live.aivat, agg.aivat, kTol);
  CHECK_NEAR(live.aivat_variance_factor, agg.aivat_variance_factor, kTol);
  CHECK_NEAR(live.ev_loss_bb100, agg.ev_loss_bb100, kTol);
  CHECK_NEAR(live.total_ev_loss_bb, agg.total_ev_loss_bb, kTol);
  CHECK(live.aivat_estimated == agg.aivat_estimated);

  CHECK_NEAR(live.actual.total_bb, manual_actual_bb, kTol);
  CHECK_NEAR(live.actual.mean_bb100, (manual_actual_bb / double(kHands)) * 100.0, kTol);
  CHECK_NEAR(live.total_ev_loss_bb, manual_ev_loss_bb, kTol);
  CHECK_NEAR(live.ev_loss_bb100, (manual_ev_loss_bb / double(kHands)) * 100.0, kTol);
  CHECK(live.ev_loss_bb100 > 0.0);

  CHECK_EQ(live.by_seat.size(), size_t(2));
  CHECK(!live.by_pot_type.empty());
  CHECK(!live.by_street.empty());
  CHECK(!live.by_source.empty());

  check_breakdowns_near(live.by_seat, agg.by_seat, uint64_t(kHands), kTol);
  check_breakdowns_near(live.by_pot_type, agg.by_pot_type, uint64_t(kHands), kTol);
  check_breakdowns_near(live.by_street, agg.by_street, uint64_t(kHands), kTol);
  check_breakdowns_near(live.by_source, agg.by_source, uint64_t(kHands), kTol);

  // reset_stats() clears all running totals & breakdowns without resetting the dealer sequence.
  CHECK(tbl->reset_stats().ok());
  const PracticeSessionStats cleared = tbl->stats();
  const PracticeSessionStats empty_agg = practice_aggregate({});
  CHECK_EQ(cleared.hands, uint64_t(0));
  check_metric_near(cleared.actual, empty_agg.actual, 0.0);
  check_metric_near(cleared.allin_adj, empty_agg.allin_adj, 0.0);
  check_metric_near(cleared.aivat, empty_agg.aivat, 0.0);
  CHECK_NEAR(cleared.actual.mean_bb100, 0.0, 0.0);
  CHECK_NEAR(cleared.actual.total_bb, 0.0, 0.0);
  CHECK_NEAR(cleared.actual.variance_bb2, 0.0, 0.0);
  CHECK_NEAR(cleared.actual.ci95_bb100, 0.0, 0.0);
  CHECK_NEAR(cleared.aivat_variance_factor, 1.0, 0.0);
  CHECK_NEAR(cleared.ev_loss_bb100, 0.0, 0.0);
  CHECK_NEAR(cleared.total_ev_loss_bb, 0.0, 0.0);
  CHECK(!cleared.aivat_estimated);
  CHECK(cleared.by_seat.empty());
  CHECK(cleared.by_pot_type.empty());
  CHECK(cleared.by_street.empty());
  CHECK(cleared.by_source.empty());

  // Play 10 more hands after reset_stats() and verify stats track only the post-reset window.
  PracticeHandRecordVec post_reset;
  post_reset.reserve(10);
  for (int h = 0; h < 10; ++h) {
    PracticeState st = tbl->deal();
    CHECK(st.status.ok());
    while (st.status.ok() && !st.hand_over) {
      st = tbl->act(0);
      if (st.status.ok() && !st.hand_over) st = tbl->step_to_hero();
    }
    CHECK(st.status.ok() && st.hand_over);
    post_reset.push_back(tbl->record());
  }
  CHECK_EQ(post_reset[0].hand_index, uint64_t(kHands));

  const PracticeSessionStats live2 = tbl->stats();
  const PracticeSessionStats agg2 = practice_aggregate(post_reset);
  CHECK_EQ(live2.hands, uint64_t(10));
  check_metric_near(live2.actual, agg2.actual, kTol);
  check_metric_near(live2.allin_adj, agg2.allin_adj, kTol);
  check_metric_near(live2.aivat, agg2.aivat, kTol);
  CHECK_NEAR(live2.ev_loss_bb100, agg2.ev_loss_bb100, kTol);
  check_breakdowns_near(live2.by_seat, agg2.by_seat, uint64_t(10), kTol);
  check_breakdowns_near(live2.by_pot_type, agg2.by_pot_type, uint64_t(10), kTol);
  check_breakdowns_near(live2.by_street, agg2.by_street, uint64_t(10), kTol);
  check_breakdowns_near(live2.by_source, agg2.by_source, uint64_t(10), kTol);
}

// ---------------------------------------------------------------------------------------------------------
// 7. Review regression tests: folded-card exclusion in compute_exact_expected_net, odd_chip_unit propagation,
//    non-finite JSON guards, and exact 3-way pot calculation in text HH.

TEST(api_tr3_review_regressions) {
  // (a) compute_exact_expected_net on a 3-seat turn/flop/river pot where folded seat 2 holds live outs.
  //     Seat 0: AhKh (nut flush draw), Seat 1: QsQd (top set), Seat 2 (folded): JhTh (blocks 2 heart outs).
  //     Board4: Qh 7h 2c 3d (42 remaining river cards; 2h/3h pair board giving Seat 1 a full house, so
  //     Seat 0 wins on exactly 5/42 rivers = {9h,8h,6h,5h,4h}, vs 7/44 if folded seat 2 were ignored).
  {
    std::array<uint16_t, 10> hole_combos{};
    hole_combos[0] = parse_combo("AhKh");
    hole_combos[1] = parse_combo("QsQd");
    hole_combos[2] = parse_combo("JhTh");
    const std::array<gs::Card, 5> board5 = parse_board5("Qh7h2c3d9h");

    gs::PotInput pi;
    pi.num_seats = 3;
    pi.committed = {100, 100, 20};
    pi.dead = {0, 0, 0};
    pi.folded = uint32_t{1} << 2;
    pi.saw_flop = true;
    pi.players_saw_flop = 2;
    pi.odd_chip_unit = 1;

    gs::RakeRule rake;
    rake.rate = 0.05;
    rake.cap = 10.0;  // total pot = 220 -> rake = min(11, 10) = 10, net pot = 210
    rake.no_flop_no_drop = true;

    // Turn (4 board cards): exact 5/42 * 210 - 100 = -75, 37/42 * 210 - 100 = +85, folded = -20.
    const auto net_turn = gs::practice::compute_exact_expected_net(
        3, hole_combos, std::span<const gs::Card>(board5.data(), 4), pi, rake);
    CHECK_NEAR(net_turn[0], -75.0, 1e-9);
    CHECK_NEAR(net_turn[1], 85.0, 1e-9);
    CHECK_NEAR(net_turn[2], -20.0, 1e-9);
    CHECK_NEAR(net_turn[0] + net_turn[1] + net_turn[2], -10.0, 1e-9);

    const I32Vec turn4{int32_t(board5[0]), int32_t(board5[1]), int32_t(board5[2]), int32_t(board5[3])};
    const HandEquity eq_turn_ignored = equity("nlhe", {"AhKh", "QsQd"}, turn4);
    CHECK(eq_turn_ignored.status.ok() && eq_turn_ignored.exact);
    const double net0_turn_ignored = eq_turn_ignored.equity[0] * 210.0 - 100.0;
    CHECK(std::fabs(net_turn[0] - net0_turn_ignored) > 5.0);

    // Flop (3 board cards): folded seat blocks 2 flush outs + Broadway outs; conservation sum(net) == -rake.
    const auto net_flop = gs::practice::compute_exact_expected_net(
        3, hole_combos, std::span<const gs::Card>(board5.data(), 3), pi, rake);
    CHECK_NEAR(net_flop[2], -20.0, 1e-9);
    CHECK_NEAR(net_flop[0] + net_flop[1] + net_flop[2], -10.0, 1e-9);

    const I32Vec flop3{int32_t(board5[0]), int32_t(board5[1]), int32_t(board5[2])};
    const HandEquity eq_flop_ignored = equity("nlhe", {"AhKh", "QsQd"}, flop3);
    CHECK(eq_flop_ignored.status.ok() && eq_flop_ignored.exact);
    const double net0_flop_ignored = eq_flop_ignored.equity[0] * 210.0 - 100.0;
    CHECK(net_flop[0] < net0_flop_ignored - 2.0);

    // River (5 board cards): 9h completes nut flush for Seat 0 -> +110 / -100 / -20.
    const auto net_river = gs::practice::compute_exact_expected_net(
        3, hole_combos, std::span<const gs::Card>(board5.data(), 5), pi, rake);
    CHECK_NEAR(net_river[0], 110.0, 1e-9);
    CHECK_NEAR(net_river[1], -100.0, 1e-9);
    CHECK_NEAR(net_river[2], -20.0, 1e-9);
    CHECK_NEAR(net_river[0] + net_river[1] + net_river[2], -10.0, 1e-9);
  }

  // (b) odd_chip_unit = 5 split pot: pot = 105 split 2 ways -> seat 0 receives 55 (net +5), seat 1 receives 50
  //     (net 0), NOT 53/52 (+3/+2). Guaranteed 100% tie on all 42 rivers (AhAs vs AdAc on rainbow KsQc8d4h).
  {
    std::array<uint16_t, 10> hole_combos{};
    hole_combos[0] = parse_combo("AhAs");
    hole_combos[1] = parse_combo("AdAc");
    hole_combos[2] = parse_combo("2c3d");
    const std::array<gs::Card, 5> board5 = parse_board5("KsQc8d4h2s");

    gs::PotInput pi;
    pi.num_seats = 3;
    pi.committed = {50, 50, 5};
    pi.dead = {0, 0, 0};
    pi.folded = uint32_t{1} << 2;
    pi.saw_flop = true;
    pi.players_saw_flop = 2;
    pi.odd_chip_unit = 5;

    gs::RakeRule unraked;
    const auto nets_turn = gs::practice::compute_exact_expected_net(
        3, hole_combos, std::span<const gs::Card>(board5.data(), 4), pi, unraked);
    CHECK_NEAR(nets_turn[0], 5.0, 1e-9);   // won 55 - 50 committed
    CHECK_NEAR(nets_turn[1], 0.0, 1e-9);   // won 50 - 50 committed
    CHECK_NEAR(nets_turn[2], -5.0, 1e-9);  // folded 5

    const auto nets_river = gs::practice::compute_exact_expected_net(
        3, hole_combos, std::span<const gs::Card>(board5.data(), 5), pi, unraked);
    CHECK_NEAR(nets_river[0], 5.0, 1e-9);
    CHECK_NEAR(nets_river[1], 0.0, 1e-9);
    CHECK_NEAR(nets_river[2], -5.0, 1e-9);

    // Contrast with odd_chip_unit = 1 -> 53/52 (+3/+2).
    pi.odd_chip_unit = 1;
    const auto nets_u1 = gs::practice::compute_exact_expected_net(
        3, hole_combos, std::span<const gs::Card>(board5.data(), 4), pi, unraked);
    CHECK_NEAR(nets_u1[0], 3.0, 1e-9);
    CHECK_NEAR(nets_u1[1], 2.0, 1e-9);

    // Verify odd_chip_unit propagation through compute_allin_adjusted_chips and score_hand.
    gs::practice::HandScoringInput in;
    in.num_seats = 3;
    in.hero_seat = 0;
    in.bb = 10;
    in.odd_chip_unit = 5;
    in.hole_combos = hole_combos;
    in.board5 = board5;
    in.realized_board_cards = 5;
    in.went_allin_before_river = true;
    in.allin_board_cards = 4;
    in.final_folded_mask = uint32_t{1} << 2;
    in.final_committed = {50, 50, 5};
    in.final_dead = {0, 0, 0};
    in.saw_flop = true;
    in.players_saw_flop = 2;
    in.actual_hero_chips = 5.0;

    CHECK_NEAR(gs::practice::compute_allin_adjusted_chips(in), 5.0, 1e-9);
    const PracticeHandScore sc0 = gs::practice::score_hand(in, true);
    CHECK_NEAR(sc0.allin_adj_chips, 5.0, 1e-9);
    CHECK_NEAR(sc0.aivat_chips, 5.0, 1e-9);

    in.hero_seat = 1;
    in.actual_hero_chips = 0.0;
    CHECK_NEAR(gs::practice::compute_allin_adjusted_chips(in), 0.0, 1e-9);
    const PracticeHandScore sc1 = gs::practice::score_hand(in, true);
    CHECK_NEAR(sc1.allin_adj_chips, 0.0, 1e-9);
    CHECK_NEAR(sc1.aivat_chips, 0.0, 1e-9);
  }

  // (c) record_to_json never emits null for EV/score/settlement fields even with !has_ev_loss or NaN/Inf.
  {
    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double pinf = std::numeric_limits<double>::infinity();
    const double ninf = -std::numeric_limits<double>::infinity();

    PracticeHandRecord rec;
    rec.hand_index = 7;
    rec.seed = 99;
    rec.mode = PracticeMode::kPostflopDrill;
    rec.start_path = "-";
    rec.num_seats = 2;
    rec.hero_seat = 0;
    rec.seat_ids = {"BB", "BTN"};
    rec.starting_stacks = {100, 100};
    rec.blinds_and_antes = {2, 1};
    rec.bb = 2;
    rec.rake_paid = pinf;
    rec.hole_combos = {int32_t(parse_combo("AsKs")), int32_t(parse_combo("QdQc"))};
    rec.settlement_kind = "showdown";
    rec.pot_type = "srp";
    rec.net_chips = {qnan, -50.0};

    // Decision 0: !has_ev_loss with NaN/Inf values.
    PracticeDecision d0;
    d0.street = 1;
    d0.seat = 0;
    d0.is_hero = true;
    d0.path = "-";
    d0.chosen_action.kind = ActionKind::kCheck;
    d0.chosen_action.pot_fraction = qnan;
    d0.probs = {0.5f, std::numeric_limits<float>::quiet_NaN()};
    d0.has_ev_loss = false;
    d0.ev_strategy = qnan;
    d0.ev_chosen = pinf;
    d0.ev_loss = ninf;
    d0.ev_se = qnan;
    rec.decisions.push_back(d0);

    // Decision 1: !has_ev_loss with finite dummy values -> must still emit 0.0.
    PracticeDecision d1;
    d1.street = 1;
    d1.seat = 1;
    d1.is_hero = false;
    d1.path = "X";
    d1.chosen_action.kind = ActionKind::kCheck;
    d1.has_ev_loss = false;
    d1.ev_strategy = 12.5;
    d1.ev_chosen = 7.5;
    d1.ev_loss = 5.0;
    d1.ev_se = 0.25;
    rec.decisions.push_back(d1);

    // Decision 2: has_ev_loss = true with partial non-finite values.
    PracticeDecision d2;
    d2.street = 2;
    d2.seat = 0;
    d2.is_hero = true;
    d2.path = "X/X/D7d";
    d2.chosen_action.kind = ActionKind::kCheck;
    d2.has_ev_loss = true;
    d2.ev_strategy = qnan;
    d2.ev_chosen = 3.25;
    d2.ev_loss = pinf;
    d2.ev_se = ninf;
    rec.decisions.push_back(d2);

    rec.score.actual_chips = qnan;
    rec.score.actual_bb = pinf;
    rec.score.allin_adj_chips = ninf;
    rec.score.allin_adj_bb = qnan;
    rec.score.aivat_chips = qnan;
    rec.score.aivat_bb = pinf;
    rec.score.aivat_correction_chips = ninf;
    rec.score.has_aivat = true;
    rec.score.has_ev_loss = false;
    rec.score.total_ev_loss_chips = qnan;
    rec.score.total_ev_loss_bb = pinf;

    const std::string json_str = gs::practice::record_to_json(rec);
    const nlohmann::json j = nlohmann::json::parse(json_str);

    // Verify no null anywhere in the serialized hand record.
    std::function<void(const nlohmann::json&)> assert_no_null = [&](const nlohmann::json& node) {
      CHECK(!node.is_null());
      if (node.is_object()) {
        for (const auto& [k, v] : node.items()) {
          (void)k;
          assert_no_null(v);
        }
      } else if (node.is_array()) {
        for (const auto& elem : node) assert_no_null(elem);
      }
    };
    assert_no_null(j);

    CHECK_EQ(j["decisions"].size(), size_t(3));
    for (int di : {0, 1}) {
      const auto& dj = j["decisions"][size_t(di)];
      CHECK(dj["ev_strategy"].is_number());
      CHECK(dj["ev_chosen"].is_number());
      CHECK(dj["ev_loss"].is_number());
      CHECK(dj["ev_se"].is_number());
      CHECK_NEAR(dj["ev_strategy"].get<double>(), 0.0, 1e-12);
      CHECK_NEAR(dj["ev_chosen"].get<double>(), 0.0, 1e-12);
      CHECK_NEAR(dj["ev_loss"].get<double>(), 0.0, 1e-12);
      CHECK_NEAR(dj["ev_se"].get<double>(), 0.0, 1e-12);
    }
    CHECK_NEAR(j["decisions"][2]["ev_strategy"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(j["decisions"][2]["ev_chosen"].get<double>(), 3.25, 1e-12);
    CHECK_NEAR(j["decisions"][2]["ev_loss"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(j["decisions"][2]["ev_se"].get<double>(), 0.0, 1e-12);

    const auto& sc = j["score"];
    CHECK_NEAR(sc["actual_chips"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(sc["actual_bb"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(sc["allin_adj_chips"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(sc["allin_adj_bb"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(sc["aivat_chips"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(sc["aivat_bb"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(sc["aivat_correction_chips"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(sc["total_ev_loss_chips"].get<double>(), 0.0, 1e-12);
    CHECK_NEAR(sc["total_ev_loss_bb"].get<double>(), 0.0, 1e-12);
  }

  // (d) 3-way pot text HH Total pot is exact (300, not 400).
  {
    PracticeHandRecord rec;
    rec.hand_index = 0;
    rec.seed = 42;
    rec.mode = PracticeMode::kEndToEnd;
    rec.start_path = "-";
    rec.num_seats = 3;
    rec.hero_seat = 0;
    rec.seat_ids = {"SB", "BB", "BTN"};
    rec.starting_stacks = {500, 500, 500};
    rec.blinds_and_antes = {5, 10, 0};
    rec.bb = 10;
    rec.rake_paid = 0.0;
    rec.hole_combos = {int32_t(parse_combo("AsAc")), int32_t(parse_combo("KsKc")), int32_t(parse_combo("QsQc"))};
    const auto b5 = parse_board5("2d5h7c9sJd");
    for (gs::Card c : b5) rec.board.push_back(int32_t(c));
    rec.settlement_kind = "showdown";
    rec.pot_type = "multiway";
    rec.net_chips = {200.0, -100.0, -100.0};

    auto mk_dec = [](int32_t seat, ActionKind kind, int64_t commit) {
      PracticeDecision d;
      d.street = 0;
      d.seat = seat;
      d.chosen_action.kind = kind;
      d.chosen_action.seat = seat;
      d.chosen_action.street_to = commit;
      d.chosen_action.total_commit = commit;
      return d;
    };
    rec.decisions.push_back(mk_dec(2, ActionKind::kRaise, 100));
    rec.decisions.push_back(mk_dec(0, ActionKind::kCall, 100));
    rec.decisions.push_back(mk_dec(1, ActionKind::kCall, 100));

    const std::string hh = gs::practice::record_to_text_hh(rec);
    CHECK(hh.find("Total pot 300.00 (30.00 bb)") != std::string::npos);
    CHECK(hh.find("Total pot 400") == std::string::npos);

    // Also verify postflop-drill 3-way record with equal blinds_and_antes (no raises) and fallback without commits.
    PracticeHandRecord post_rec = rec;
    post_rec.decisions.clear();
    post_rec.blinds_and_antes = {100, 100, 100};
    const std::string hh_post = gs::practice::record_to_text_hh(post_rec);
    CHECK(hh_post.find("Total pot 300.00 (30.00 bb)") != std::string::npos);
    CHECK(hh_post.find("Total pot 400") == std::string::npos);

    PracticeHandRecord fallback_rec = rec;
    fallback_rec.decisions.clear();
    fallback_rec.blinds_and_antes = {0, 0, 0};
    const std::string hh_fallback = gs::practice::record_to_text_hh(fallback_rec);
    CHECK(hh_fallback.find("Total pot 200.00 (20.00 bb)") != std::string::npos);
    CHECK(hh_fallback.find("Total pot 400") == std::string::npos);
  }
}
