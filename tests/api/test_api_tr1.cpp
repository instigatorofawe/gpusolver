// TR1 (docs/design/trainer.md §7.1, docs/design/tr1_tr3.md): single-hand Solution::hand_row across engines,
// PracticeTable postflop / preflop / end-to-end drills, flop-set sampling, seat rotation, deterministic seed
// replay, isomorphic flop projection override, and gs.hand/1 JSON + plain-text hand history formatting.
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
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

using namespace gs::api;
using nlohmann::json;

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

std::filesystem::path equity_tables_dir() {
  return std::filesystem::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";
}

Progress wait_for(Job& j, JobState target, int seconds = 60) {
  Progress p;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < end) {
    p = j.progress(0);
    if (p.state == target || p.state == JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

SolRef solve_spot(JobRef& job, const std::string& spot_json, const char* engine_id,
                  const std::string& engine_json, uint32_t iterations, int32_t threads = 2) {
  Status st;
  job.p = job_create(engine_id, st);
  if (!job || !st.ok()) return SolRef();
  EngineOptions opts;
  opts.engine_id = engine_id;
  opts.threads = threads;
  opts.engine_json = engine_json;
  if (!job->build(spot_json, opts).ok()) return SolRef();
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return SolRef();
  Targets t;
  t.target_metric = 0.0;
  t.max_iterations = iterations;
  if (!job->go(t).ok()) return SolRef();
  if (wait_for(*job.p, JobState::kFinished).state != JobState::kFinished) return SolRef();
  return SolRef(job->solution());
}

std::string make_hu_river_spot() {
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
         R"("start":{"street":"river","board":"QsJh8h2h5c","pot":40},)"
         R"("seats":[{"id":"BB","stack":80,"range":"AA,KK,KQs,JTs,T9s"},)"
         R"({"id":"BTN","stack":80,"range":"QQ,JJ,AKs,98s,KJs"}],)"
         R"("tree":{"kind":"sizes","sizes":{"river":[{"seat":"BB","bet":"50","raise":""},)"
         R"({"seat":"BTN","bet":"50","raise":""}]}}})";
}

std::string make_hu_turn_spot() {
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
         R"("start":{"street":"turn","board":"QsJh8h2h","pot":40},)"
         R"("seats":[{"id":"BB","stack":80,"range":"AA,KK,JTs"},)"
         R"({"id":"BTN","stack":80,"range":"QQ,JJ,98s"}],)"
         R"("tree":{"kind":"sizes","sizes":{"turn":[{"seat":"BB","bet":"50","raise":""},)"
         R"({"seat":"BTN","bet":"50","raise":""}],)"
         R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";
}

std::string make_hu_flop_spot(const std::string& board) {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"bb", 2}, {"chip_unit", 1}};
  s["start"] = {{"street", "flop"}, {"board", board}, {"pot", 40}};
  s["seats"] = json::array({
      {{"id", "BB"}, {"stack", 80}, {"range", "TT,99,88,JTs"}},
      {{"id", "BTN"}, {"stack", 80}, {"range", "QQ,JJ,77,98s"}},
  });
  s["tree"] = {
      {"kind", "sizes"},
      {"sizes",
       {
           {"flop", json::array({{{"seat", "BB"}, {"bet", "50"}, {"raise", ""}},
                                 {{"seat", "BTN"}, {"bet", "50"}, {"raise", ""}}})},
           {"turn", json::array({{{"seat", "BB"}, {"bet", "a"}, {"raise", ""}},
                                 {{"seat", "BTN"}, {"bet", "a"}, {"raise", ""}}})},
           {"river", json::array({{{"seat", "BB"}, {"bet", "a"}, {"raise", ""}},
                                  {{"seat", "BTN"}, {"bet", "a"}, {"raise", ""}}})},
       }},
  };
  return s.dump();
}

std::string make_hu_pushfold_spot() {
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50,"ante":{"mode":"none"}},)"
         R"("seats":[{"id":"BB","stack":1000},{"id":"SB","stack":1000}],)"
         R"("start":{"street":"preflop"},)"
         R"("tree":{"kind":"rules","max_postflop_players":2,"open_limps":false,)"
         R"("preflop":[{"allow":["fold","allin"]}]}})";
}

std::string make_hu_preflop_floproot_spot() {
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50,"ante":{"mode":"none"}},)"
         R"("seats":[{"id":"BB","stack":1000},{"id":"SB","stack":1000}],)"
         R"("start":{"street":"preflop"},)"
         R"("tree":{"kind":"rules","max_postflop_players":2,"preflop":[)"
         R"({"when":{"facing":"unopened","position":["SB"]},"allow":["fold","call","raise"],"raise":["2.5bb"]},)"
         R"({"when":{"facing":"limp","position":["BB"]},"allow":["check","raise"],"raise":["3x"]},)"
         R"({"allow":["fold","call","allin"]}]}})";
}

std::string make_hu_blueprint_spot() {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  // Suit-symmetric compact ranges keep both blueprint training and projected exact HU solve fast.
  s["seats"] = json::array({
      {{"id", "BB"}, {"stack", 1000}, {"range", "AA,KK,QQ,JJ,TT,99,88,77,JTs,T9s,98s"}},
      {{"id", "SB"}, {"stack", 1000}, {"range", "AA,KK,QQ,JJ,TT,66,55,44,KQs,QJs,87s"}},
  });
  s["start"] = {{"street", "preflop"}};
  s["tree"] = {
      {"kind", "rules"},
      {"max_postflop_players", 2},
      {"preflop",
       json::array({
           {{"when", {{"facing", "unopened"}, {"position", json::array({"SB"})}}},
            {"allow", json::array({"fold", "call", "raise"})},
            {"raise", json::array({"2.5bb"})}},
           {{"when", {{"facing", "limp"}, {"position", json::array({"BB"})}}},
            {"allow", json::array({"check", "raise"})},
            {"raise", json::array({"3x"})}},
           {{"allow", json::array({"fold", "call", "allin"})}},
       })},
      {"postflop",
       json::array({
           {{"when", {{"pot_type", json::array({"limped", "srp", "3bp", "4bp"})}, {"players", 2}}},
            {"tree",
             {{"kind", "sizes"},
              {"syntax", "pio"},
              {"sizes",
               {{"flop", json::array({{{"role", "OOP"}, {"bet", "50"}, {"raise", ""}},
                                      {{"role", "IP"}, {"bet", "50"}, {"raise", ""}}})},
                {"turn", json::array({{{"role", "OOP"}, {"bet", "100"}, {"raise", ""}},
                                      {{"role", "IP"}, {"bet", "100"}, {"raise", ""}}})},
                {"river", json::array({{{"role", "OOP"}, {"bet", "100"}, {"raise", ""}},
                                       {{"role", "IP"}, {"bet", "100"}, {"raise", ""}}})}}},
              {"raise_cap", json::array({1, 1, 1})},
              {"cap_mode", "nl"}}}},
       })},
  };
  return s.dump();
}

std::string make_mw3_river_spot() {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"bb", 10}, {"chip_unit", 1}};
  s["seats"] = json::array({
      {{"id", "SB"}, {"stack", 50}, {"range", "AA,KK,QQ"}},
      {{"id", "BB"}, {"stack", 50}, {"range", "JJ,TT,99"}},
      {{"id", "BTN"}, {"stack", 50}, {"range", "AKs,AQs,KQs"}},
  });
  s["start"] = {{"street", "river"}, {"board", "AsKd7c4h2s"}, {"pot", 30}};
  json sizes = json::array({
      {{"role", "OOP"}, {"bet", "50%"}, {"raise", ""}},
      {{"role", "MID"}, {"bet", "50%"}, {"raise", ""}},
      {{"role", "IP"}, {"bet", "50%"}, {"raise", ""}},
  });
  s["tree"] = {
      {"kind", "sizes"},
      {"syntax", "engine"},
      {"sizes", {{"flop", sizes}, {"turn", sizes}, {"river", sizes}}},
  };
  return s.dump();
}

gs::CardMask mask_from_i32_board(const I32Vec& board) {
  gs::CardMask m = 0;
  for (int32_t c : board) {
    if (c >= 0 && c < gs::kNumCards) m |= gs::card_bit(gs::Card(c));
  }
  return m;
}

void check_hand_row_matches_node(Solution& sol, const std::string& path, bool check_values) {
  NodeQuery q;
  q.path = path;
  q.fields = kStrategy | kReach | (check_values ? (kValues | kActionValues) : 0u);
  q.epoch = 0;
  q.allow_stale_values = true;
  q.with_line = false;

  const NodeView nv = sol.node(q);
  CHECK(nv.status.ok());
  if (!nv.status.ok()) return;
  CHECK(nv.header.kind == NodeKind::kDecision);
  const int32_t actor = nv.header.actor;
  const size_t A = nv.header.actions.size();
  const size_t N = size_t(kNumCombos);
  CHECK(actor >= 0);
  CHECK(A >= 1);

  const gs::CardMask board_mask = mask_from_i32_board(nv.header.board);
  std::vector<int32_t> present_combos;
  std::vector<int32_t> absent_combos;
  std::vector<int32_t> blocked_combos;
  for (int32_t c = 0; c < kNumCombos; ++c) {
    const bool blocked = board_mask != 0 && ((gs::combo_mask(c) & board_mask) != 0);
    const bool pres = nv.present[size_t(actor) * N + size_t(c)] != 0;
    if (blocked) {
      if (blocked_combos.size() < 4) blocked_combos.push_back(c);
    } else if (pres) {
      if (present_combos.size() < 8) present_combos.push_back(c);
    } else {
      if (absent_combos.size() < 4) absent_combos.push_back(c);
    }
  }
  CHECK(!present_combos.empty());
  if (board_mask != 0) CHECK(!blocked_combos.empty());

  auto verify_combo = [&](int32_t c, bool is_blocked, bool check_default_overload) {
    const size_t seat_idx = size_t(actor) * N + size_t(c);
    const bool expected_present = nv.present[seat_idx] != 0;
    const float expected_reach = nv.reach[seat_idx];

    const HandRow r0 = sol.hand_row(path, c, false);
    CHECK(r0.status.ok());
    if (!r0.status.ok()) return;
    CHECK(r0.path == nv.header.path);
    CHECK_EQ(r0.combo, c);
    CHECK_EQ(r0.actor, actor);
    CHECK(r0.present == expected_present);
    CHECK_NEAR(r0.reach, expected_reach, 1e-5);
    CHECK_EQ(r0.actions.size(), A);
    CHECK_EQ(r0.probs.size(), A);
    for (size_t a = 0; a < A; ++a) {
      CHECK(r0.actions[a].token == nv.header.actions[a].token);
      if (expected_present) {
        CHECK_NEAR(r0.probs[a], nv.strategy[a * N + size_t(c)], 1e-5);
      } else if (is_blocked) {
        CHECK_NEAR(r0.probs[a], 0.0, 1e-6);
      }
    }
    if (is_blocked) {
      CHECK(!r0.present);
      CHECK_NEAR(r0.reach, 0.0, 1e-6);
    }
    CHECK(!r0.has_ev && !r0.has_action_ev && r0.action_ev.empty());
    if (!nv.bucket.empty()) {
      const int32_t exp_b = nv.bucket[size_t(c)] == 0xFFFFu ? -1 : int32_t(nv.bucket[size_t(c)]);
      CHECK_EQ(r0.bucket, exp_b);
    }

    if (check_default_overload) {
      const HandRow rd = sol.hand_row(path, c);
      CHECK(rd.status.ok() && rd.path == r0.path && rd.combo == r0.combo && rd.present == r0.present);
      CHECK(rd.probs == r0.probs && !rd.has_ev && !rd.has_action_ev);
    }

    if (check_values) {
      const HandRow r1 = sol.hand_row(path, c, true);
      CHECK(r1.status.ok());
      if (!r1.status.ok()) return;
      CHECK(r1.path == nv.header.path);
      CHECK_EQ(r1.combo, c);
      CHECK_EQ(r1.actor, actor);
      CHECK(r1.present == expected_present);
      CHECK_NEAR(r1.reach, expected_reach, 1e-5);
      CHECK_EQ(r1.probs.size(), A);
      CHECK(r1.values_estimated == nv.values_estimated);
      for (size_t a = 0; a < A; ++a) {
        if (expected_present) {
          CHECK_NEAR(r1.probs[a], nv.strategy[a * N + size_t(c)], 1e-5);
        } else if (is_blocked) {
          CHECK_NEAR(r1.probs[a], 0.0, 1e-6);
        }
      }
      const bool expect_ev = !nv.ev.empty();
      const bool expect_aev = !nv.action_ev.empty();
      CHECK(r1.has_ev == expect_ev);
      CHECK(r1.has_action_ev == expect_aev);
      if (expect_ev) {
        const float ev = nv.ev[seat_idx];
        if (std::isfinite(ev)) CHECK_NEAR(r1.ev, ev, 1e-4);
        if (!nv.ev_se.empty()) {
          const float se = nv.ev_se[seat_idx];
          if (std::isfinite(se))
            CHECK_NEAR(r1.ev_se, se, 1e-4);
          else if (std::isinf(se))
            CHECK(std::isinf(r1.ev_se));
        }
      }
      if (expect_aev) {
        CHECK_EQ(r1.action_ev.size(), A);
        for (size_t a = 0; a < A; ++a) {
          const float aev = nv.action_ev[a * N + size_t(c)];
          if (std::isfinite(aev)) CHECK_NEAR(r1.action_ev[a], aev, 1e-4);
        }
      }
    }
  };

  for (size_t i = 0; i < present_combos.size(); ++i) verify_combo(present_combos[i], false, i == 0);
  for (int32_t c : absent_combos) verify_combo(c, false, false);
  for (int32_t c : blocked_combos) verify_combo(c, true, false);
}

int32_t find_action(const PracticeActionVec& legal, std::string_view token) {
  for (const PracticeAction& pa : legal) {
    if (pa.step == token) return pa.index;
  }
  return -1;
}

std::string format_flop_sorted(const std::array<gs::Card, 3>& flop) {
  std::array<gs::Card, 3> sorted = flop;
  std::sort(sorted.begin(), sorted.end(), std::greater<gs::Card>());
  return gs::card_string(sorted[0]) + gs::card_string(sorted[1]) + gs::card_string(sorted[2]);
}

std::array<gs::Card, 3> find_non_identity_iso_flop(const std::array<gs::Card, 3>& flop) {
  const gs::CardMask orig = gs::card_bit(flop[0]) | gs::card_bit(flop[1]) | gs::card_bit(flop[2]);
  std::array<uint8_t, 4> perm{0, 1, 2, 3};
  do {
    std::array<gs::Card, 3> cand{
        gs::permute_suit(flop[0], perm),
        gs::permute_suit(flop[1], perm),
        gs::permute_suit(flop[2], perm),
    };
    const gs::CardMask m = gs::card_bit(cand[0]) | gs::card_bit(cand[1]) | gs::card_bit(cand[2]);
    if (m != orig) return cand;
  } while (std::next_permutation(perm.begin(), perm.end()));
  return flop;
}

std::string to_lower(std::string s) {
  for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  return s;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// 1. Solution::hand_row vs Solution::node on hu_postflop (river + turn, present / blocked / non-decision).

TEST(api_tr1_hand_row_matches_node_hu) {
  JobRef rjob;
  SolRef river = solve_spot(rjob, make_hu_river_spot(), "hu_postflop",
                            R"({"backend":"cpu","isomorphism":true})", 15);
  CHECK(bool(river));
  if (!river) return;

  check_hand_row_matches_node(*river.p, "-", /*check_values=*/true);
  check_hand_row_matches_node(*river.p, "X", /*check_values=*/true);

  // Non-decision nodes (terminal showdown & terminal fold) must return kInvalidArgument.
  const HandRow sd0 = river->hand_row("X/X", 0, false);
  const HandRow sd1 = river->hand_row("X/X", 0, true);
  CHECK(sd0.status.code == Code::kInvalidArgument);
  CHECK(sd1.status.code == Code::kInvalidArgument);

  const NodeView root = river->node({"-", kStrategy, 0, true, false});
  CHECK(root.status.ok() && root.header.actions.size() >= 2);
  if (root.status.ok() && root.header.actions.size() >= 2) {
    const std::string fold_path = root.header.actions[1].token + "/F";
    CHECK(river->hand_row(fold_path, 0, false).status.code == Code::kInvalidArgument);
  }

  // Out-of-range combo and unknown path errors.
  CHECK(river->hand_row("-", -1, false).status.code == Code::kInvalidArgument);
  CHECK(river->hand_row("-", kNumCombos, false).status.code == Code::kInvalidArgument);
  CHECK(river->hand_row("-", -1, true).status.code == Code::kInvalidArgument);
  CHECK(river->hand_row("X/B999", 0, false).status.code == Code::kNotFound);

  // Small HU turn spot: chance node error + suit-isomorphic river card (3d isomorphic to 3c on QsJh8h2h).
  JobRef tjob;
  SolRef turn = solve_spot(tjob, make_hu_turn_spot(), "hu_postflop",
                           R"({"backend":"cpu","isomorphism":true})", 10);
  CHECK(bool(turn));
  if (!turn) return;
  CHECK(turn->node({"X/X", kStrategy, 0, true, false}).header.kind == NodeKind::kChance);
  CHECK(turn->hand_row("X/X", 0, false).status.code == Code::kInvalidArgument);
  CHECK(turn->hand_row("X/X", 0, true).status.code == Code::kInvalidArgument);
  check_hand_row_matches_node(*turn.p, "X/X/D3d", /*check_values=*/true);
}

// ---------------------------------------------------------------------------------------------------------
// 2. Solution::hand_row vs Solution::node on pushfold_exact, mw3_postflop, and hu_postflop_stub.

TEST(api_tr1_hand_row_matches_node_preflop_and_mw3) {
  // pushfold_exact (HU 10bb push/fold).
  {
    const std::string pf_opts = json{{"tables_dir", equity_tables_dir().string()}, {"value_deals", 1024}}.dump();
    JobRef job;
    SolRef pf = solve_spot(job, make_hu_pushfold_spot(), "pushfold_exact", pf_opts, 20);
    CHECK(bool(pf));
    if (pf) {
      check_hand_row_matches_node(*pf.p, "-", /*check_values=*/true);
      check_hand_row_matches_node(*pf.p, "A1000", /*check_values=*/true);
      CHECK(pf->hand_row("F", 0, false).status.code == Code::kInvalidArgument);
      CHECK(pf->hand_row("F", 0, true).status.code == Code::kInvalidArgument);
      CHECK(pf->hand_row("-", -1, false).status.code == Code::kInvalidArgument);
      CHECK(pf->hand_row("-", kNumCombos, false).status.code == Code::kInvalidArgument);
    }
  }

  // mw3_postflop (small 3-way river spot).
  {
    JobRef job;
    SolRef mw3 = solve_spot(job, make_mw3_river_spot(), "mw3_postflop", "", 15);
    CHECK(bool(mw3));
    if (mw3) {
      check_hand_row_matches_node(*mw3.p, "-", /*check_values=*/true);
      check_hand_row_matches_node(*mw3.p, "X", /*check_values=*/true);
      check_hand_row_matches_node(*mw3.p, "X/X", /*check_values=*/true);
      CHECK(mw3->hand_row("X/X/X", 0, false).status.code == Code::kInvalidArgument);
      CHECK(mw3->hand_row("-", -1, false).status.code == Code::kInvalidArgument);
    }
  }

  // hu_postflop_stub (default QsJh2h stub).
  {
    JobRef job;
    SolRef stub = solve_spot(job, "", "hu_postflop_stub", "", 20);
    CHECK(bool(stub));
    if (stub) {
      check_hand_row_matches_node(*stub.p, "-", /*check_values=*/true);
      check_hand_row_matches_node(*stub.p, "X/B18", /*check_values=*/true);
      CHECK(stub->hand_row("X/B18/C", 0, false).status.code == Code::kInvalidArgument);
      CHECK(stub->hand_row("-", -1, false).status.code == Code::kInvalidArgument);
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// 3. Postflop drill (single spot + 2-flop set with kNatural / kUniform) and deterministic seed replay.

TEST(api_tr1_postflop_drill_and_replay) {
  // Monotone flop (S_4 orbit weight 4) and rainbow flop (S_4 orbit weight 24).
  JobRef job_mono, job_rain;
  SolRef sol_mono = solve_spot(job_mono, make_hu_flop_spot("AsKsQs"), "hu_postflop",
                               R"({"backend":"cpu","isomorphism":true})", 5);
  SolRef sol_rain = solve_spot(job_rain, make_hu_flop_spot("AsKd7c"), "hu_postflop",
                               R"({"backend":"cpu","isomorphism":true})", 5);
  CHECK(bool(sol_mono) && bool(sol_rain));
  if (!sol_mono || !sol_rain) return;

  // Single-spot postflop drill exercising deal, hero_row, act, last_decision, bot_step, step_to_hero, record.
  PracticeOptions opts;
  opts.mode = PracticeMode::kPostflopDrill;
  opts.hero_seat = 0;
  opts.seed = 42;
  opts.score_aivat = true;
  opts.score_ev_loss = true;
  opts.aivat_samples = 16;

  Status st;
  PracticeRef tbl(practice_open(sol_rain.p, opts, st));
  CHECK(st.ok() && bool(tbl));
  if (!tbl) return;

  CHECK(tbl->state().status.code == Code::kInvalidArgument);
  CHECK(tbl->record().status.code == Code::kInvalidArgument);

  PracticeState s0 = tbl->deal();
  CHECK(s0.status.ok());
  CHECK(!s0.hand_over && s0.hero_to_act);
  CHECK_EQ(s0.actor, 0);
  CHECK_EQ(s0.hero_seat, 0);
  CHECK_EQ(s0.board.size(), size_t(3));
  CHECK_EQ(s0.hole_combos.size(), size_t(2));
  CHECK(s0.active_source == SourceKind::kExactHu && s0.active_source_label == "exact");
  CHECK(!s0.legal.empty());

  const HandRow hr0 = tbl->hero_row(false);
  const HandRow hr1 = tbl->hero_row(true);
  const HandRow direct = sol_rain->hand_row(s0.path, s0.hole_combos[0], false);
  CHECK(hr0.status.ok() && hr1.status.ok() && direct.status.ok());
  CHECK(hr0.present && hr1.present);
  CHECK_EQ(hr0.combo, s0.hole_combos[0]);
  CHECK_EQ(hr0.probs.size(), s0.legal.size());
  for (size_t i = 0; i < hr0.probs.size() && i < direct.probs.size(); ++i) {
    CHECK_NEAR(hr0.probs[i], direct.probs[i], 1e-5);
  }
  CHECK(hr1.has_ev && hr1.has_action_ev);
  CHECK_EQ(hr1.action_ev.size(), s0.legal.size());

  std::vector<int32_t> hero_choices;
  PracticeState cur = tbl->act(0);
  hero_choices.push_back(0);
  CHECK(cur.status.ok());
  const PracticeDecision hdec = tbl->last_decision();
  CHECK(hdec.is_hero && hdec.seat == 0 && hdec.chosen_index == 0);
  CHECK(hdec.source_kind == SourceKind::kExactHu && hdec.source_label == "exact");
  CHECK(hdec.has_ev_loss);

  // Hero is not to act right after acting: hero_row must fail, bot_step advances seat 1.
  CHECK(!cur.hand_over && !cur.hero_to_act && cur.actor == 1);
  CHECK(tbl->hero_row(false).status.code == Code::kInvalidArgument);

  cur = tbl->bot_step();
  CHECK(cur.status.ok());
  const PracticeDecision bdec = tbl->last_decision();
  CHECK(!bdec.is_hero && bdec.seat == 1);

  cur = tbl->step_to_hero();
  for (int guard = 0; guard < 32 && !cur.hand_over; ++guard) {
    CHECK(cur.status.ok() && cur.hero_to_act && !cur.legal.empty());
    hero_choices.push_back(0);
    cur = tbl->act(0);
    CHECK(cur.status.ok());
    cur = tbl->step_to_hero();
  }
  CHECK(cur.hand_over);

  const PracticeHandRecord rec = tbl->record();
  CHECK(rec.status.ok());
  CHECK_EQ(rec.seed, s0.hand_seed);
  CHECK(rec.hole_combos == s0.hole_combos);
  CHECK(!rec.decisions.empty());
  CHECK(rec.settlement_kind == "showdown" || rec.settlement_kind == "fold");
  CHECK_EQ(rec.net_chips.size(), size_t(2));
  CHECK_NEAR(rec.net_chips[0] + rec.net_chips[1], 0.0, 1e-6);
  CHECK(rec.score.has_ev_loss);

  // Deterministic replay via deal_seed(rec.seed) on a fresh table with a different session seed.
  PracticeOptions replay_opts = opts;
  replay_opts.seed = 99999;
  PracticeRef replay_tbl(practice_open(sol_rain.p, replay_opts, st));
  CHECK(st.ok() && bool(replay_tbl));
  if (replay_tbl) {
    PracticeState rs = replay_tbl->deal_seed(rec.seed);
    CHECK(rs.status.ok());
    CHECK(rs.hole_combos == rec.hole_combos);
    CHECK(rs.board == s0.board);
    for (int32_t choice : hero_choices) {
      CHECK(!rs.hand_over && rs.hero_to_act);
      rs = replay_tbl->act(choice);
      CHECK(rs.status.ok());
      rs = replay_tbl->step_to_hero();
    }
    CHECK(rs.hand_over);
    const PracticeHandRecord rec2 = replay_tbl->record();
    CHECK(rec2.status.ok());
    CHECK(rec2.hole_combos == rec.hole_combos);
    CHECK(rec2.board == rec.board);
    CHECK(rec2.settlement_kind == rec.settlement_kind);
    CHECK_EQ(rec2.decisions.size(), rec.decisions.size());
    for (size_t i = 0; i < rec.decisions.size() && i < rec2.decisions.size(); ++i) {
      CHECK_EQ(rec2.decisions[i].seat, rec.decisions[i].seat);
      CHECK(rec2.decisions[i].is_hero == rec.decisions[i].is_hero);
      CHECK(rec2.decisions[i].path == rec.decisions[i].path);
      CHECK_EQ(rec2.decisions[i].chosen_index, rec.decisions[i].chosen_index);
    }
    CHECK_EQ(rec2.net_chips.size(), rec.net_chips.size());
    for (size_t i = 0; i < rec.net_chips.size() && i < rec2.net_chips.size(); ++i) {
      CHECK_NEAR(rec2.net_chips[i], rec.net_chips[i], 1e-9);
    }
  }

  // 2-flop set: natural S_4 orbit weights (4 vs 24 -> 1:6) vs uniform weights (1:1).
  const gs::CardMask mono_mask = gs::mask_of(*gs::parse_cards("AsKsQs"));
  const gs::CardMask rain_mask = gs::mask_of(*gs::parse_cards("AsKd7c"));

  auto sample_two_flops = [&](FlopDrawMode mode, int& mono_cnt, int& rain_cnt) {
    PracticeOptions fo;
    fo.mode = PracticeMode::kPostflopDrill;
    fo.hero_seat = 0;
    fo.seed = 777;
    fo.flop_draw = mode;
    fo.score_aivat = false;
    Status fs;
    PracticeRef ft(practice_open(sol_mono.p, SolutionPtrVec{sol_rain.p}, fo, fs));
    CHECK(fs.ok() && bool(ft));
    if (!ft) return;
    mono_cnt = 0;
    rain_cnt = 0;
    for (int i = 0; i < 200; ++i) {
      const PracticeState ds = ft->deal();
      CHECK(ds.status.ok() && ds.board.size() == 3);
      const gs::CardMask bm = mask_from_i32_board(ds.board);
      if (bm == mono_mask)
        ++mono_cnt;
      else if (bm == rain_mask)
        ++rain_cnt;
      if (i == 0) {
        const HandRow hr = ft->hero_row(false);
        CHECK(hr.status.ok() && hr.present);
      }
    }
    // Play one hand on the 2-flop table and verify deal_seed replays the exact same flop and hole cards.
    PracticeState ds = ft->deal();
    const I32Vec dealt_board = ds.board;
    const I32Vec dealt_holes = ds.hole_combos;
    const uint64_t dealt_seed = ds.hand_seed;
    for (int g = 0; g < 32 && !ds.hand_over; ++g) {
      ds = ft->act(0);
      ds = ft->step_to_hero();
    }
    CHECK(ds.hand_over);
    const PracticeHandRecord frec = ft->record();
    CHECK(frec.status.ok() && frec.seed == dealt_seed);
    const PracticeState replay = ft->deal_seed(frec.seed);
    CHECK(replay.status.ok() && replay.board == dealt_board && replay.hole_combos == dealt_holes);
  };

  int mono_nat = 0, rain_nat = 0;
  int mono_uni = 0, rain_uni = 0;
  sample_two_flops(FlopDrawMode::kNatural, mono_nat, rain_nat);
  sample_two_flops(FlopDrawMode::kUniform, mono_uni, rain_uni);
  CHECK_EQ(mono_nat + rain_nat, 200);
  CHECK_EQ(mono_uni + rain_uni, 200);
  CHECK(mono_nat > 0 && rain_nat > 0 && rain_nat > mono_nat * 2);
  CHECK(mono_uni >= 65 && rain_uni >= 65);
  CHECK(rain_nat > rain_uni);
}

// ---------------------------------------------------------------------------------------------------------
// 4. Preflop drill with SeatRotation::kRotating and non-root start_path -> equity settlement at flop root.

TEST(api_tr1_preflop_drill_and_rotation) {
  const std::string pf_opts = json{{"tables_dir", equity_tables_dir().string()}, {"value_deals", 1024}}.dump();
  JobRef job;
  SolRef sol = solve_spot(job, make_hu_preflop_floproot_spot(), "pushfold_exact", pf_opts, 15);
  CHECK(bool(sol));
  if (!sol) return;

  // Part A: rotating hero seat from root "-".
  {
    PracticeOptions opts;
    opts.mode = PracticeMode::kPreflopDrill;
    opts.start_path = "-";
    opts.rotation = SeatRotation::kRotating;
    opts.hero_seat = 0;
    opts.seed = 11;
    opts.score_aivat = true;
    opts.aivat_samples = 16;

    Status st;
    PracticeRef tbl(practice_open(sol.p, opts, st));
    CHECK(st.ok() && bool(tbl));
    if (!tbl) return;

    bool saw_root_legal = false;
    for (int h = 0; h < 4; ++h) {
      PracticeState s = tbl->deal();
      CHECK(s.status.ok());
      CHECK_EQ(s.hand_index, uint64_t(h));
      CHECK_EQ(s.hero_seat, h % 2);
      if (s.hero_seat == 1 && !s.hand_over && s.path == "-") {
        saw_root_legal = true;
        CHECK(find_action(s.legal, "F") >= 0);
        CHECK(find_action(s.legal, "C") >= 0);
        CHECK(find_action(s.legal, "R250") >= 0);
      }
      for (int g = 0; g < 16 && !s.hand_over; ++g) {
        CHECK(s.hero_to_act && !s.legal.empty());
        // Prefer fold when available to keep rotation hands instant while still verifying legal play.
        int32_t act_idx = find_action(s.legal, "F");
        if (act_idx < 0) act_idx = 0;
        s = tbl->act(act_idx);
        CHECK(s.status.ok());
        s = tbl->step_to_hero();
      }
      CHECK(s.hand_over);
      const PracticeHandRecord rec = tbl->record();
      CHECK(rec.status.ok());
      CHECK_EQ(rec.hero_seat, h % 2);
      CHECK_EQ(rec.net_chips.size(), size_t(2));
      CHECK_NEAR(rec.net_chips[0] + rec.net_chips[1], 0.0, 1e-6);
    }
    CHECK(saw_root_legal);
    CHECK_EQ(tbl->stats().hands, uint64_t(4));
    CHECK(tbl->reset_stats().ok());
    CHECK_EQ(tbl->stats().hands, uint64_t(0));
  }

  // Part B: non-root start_path "R250" -> BB calls -> equity settlement at flop root "R250/C".
  {
    PracticeOptions opts;
    opts.mode = PracticeMode::kPreflopDrill;
    opts.start_path = "R250";
    opts.rotation = SeatRotation::kFixed;
    opts.hero_seat = 0;  // BB faces SB's 2.5bb raise
    opts.seed = 23;
    opts.score_aivat = true;
    opts.aivat_samples = 16;

    Status st;
    PracticeRef tbl(practice_open(sol.p, opts, st));
    CHECK(st.ok() && bool(tbl));
    if (!tbl) return;

    PracticeState s = tbl->deal();
    CHECK(s.status.ok());
    CHECK(!s.hand_over && s.hero_to_act);
    CHECK_EQ(s.actor, 0);
    CHECK(s.path == "R250");
    const int32_t fold_idx = find_action(s.legal, "F");
    const int32_t call_idx = find_action(s.legal, "C");
    const int32_t allin_idx = find_action(s.legal, "A1000");
    CHECK(fold_idx >= 0 && call_idx >= 0 && allin_idx >= 0);

    s = tbl->act(call_idx);
    CHECK(s.status.ok());
    s = tbl->step_to_hero();
    CHECK(s.status.ok() && s.hand_over);
    CHECK(s.active_source == SourceKind::kEquitySettlement);
    CHECK(s.active_source_label == "settled at equity");

    const PracticeHandRecord rec = tbl->record();
    CHECK(rec.status.ok());
    CHECK(rec.mode == PracticeMode::kPreflopDrill);
    CHECK(rec.start_path == "R250");
    CHECK(rec.settlement_kind == "equity");
    CHECK(rec.pot_type == "srp");
    CHECK_EQ(rec.decisions.size(), size_t(1));
    CHECK(rec.decisions[0].is_hero && rec.decisions[0].path == "R250");
    CHECK_EQ(rec.net_chips.size(), size_t(2));
    CHECK_NEAR(rec.net_chips[0] + rec.net_chips[1], 0.0, 1e-6);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 5. End-to-end drill: blueprint fallback, equity fallback, and projected exact hu_postflop on isomorphic flop.

TEST(api_tr1_e2e_projection_and_fallback) {
  const std::string bp_opts =
      R"({"mode":"deterministic","traversals_per_iteration":512,"batch":64,"seed":5,)"
      R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
      R"("value_deals":512,"metric_deals":512,"showdown":"dealt"})";
  JobRef bp_job;
  SolRef bp = solve_spot(bp_job, make_hu_blueprint_spot(), "nlhe_mccfr", bp_opts, 2);
  CHECK(bool(bp));
  if (!bp) return;

  constexpr uint64_t kHandSeed = 1234567ull;
  std::array<gs::Card, 3> dealt_flop{};

  // Part A: kEndToEnd without postflop override (allow_blueprint_fallback = true) -> blueprint postflop.
  {
    PracticeOptions opts;
    opts.mode = PracticeMode::kEndToEnd;
    opts.start_path = "C";  // SB limped; BB acts with X / R300
    opts.hero_seat = 0;
    opts.allow_blueprint_fallback = true;
    opts.score_aivat = true;
    opts.aivat_samples = 16;

    Status st;
    PracticeRef tbl(practice_open(bp.p, opts, st));
    CHECK(st.ok() && bool(tbl));
    if (!tbl) return;

    PracticeState s = tbl->deal_seed(kHandSeed);
    CHECK(s.status.ok() && !s.hand_over && s.hero_to_act && s.path == "C");
    CHECK(s.active_source == SourceKind::kPreflop && s.active_source_label == "preflop");
    const int32_t x_idx = find_action(s.legal, "X");
    CHECK(x_idx >= 0);

    s = tbl->act(x_idx);
    CHECK(s.status.ok());
    s = tbl->step_to_hero();
    CHECK(s.status.ok() && !s.hand_over && s.hero_to_act);
    CHECK_EQ(s.board.size(), size_t(3));
    CHECK(s.active_source == SourceKind::kBlueprintPostflop && s.active_source_label == "blueprint");
    dealt_flop = {gs::Card(s.board[0]), gs::Card(s.board[1]), gs::Card(s.board[2])};

    for (int g = 0; g < 32 && !s.hand_over; ++g) {
      s = tbl->act(0);
      CHECK(s.status.ok());
      s = tbl->step_to_hero();
    }
    CHECK(s.hand_over);
    const PracticeHandRecord rec = tbl->record();
    CHECK(rec.status.ok());
    bool saw_bp = false;
    for (const auto& d : rec.decisions) {
      if (d.source_kind == SourceKind::kBlueprintPostflop && d.source_label == "blueprint") saw_bp = true;
    }
    CHECK(saw_bp);
  }

  // Part B: kEndToEnd without postflop override and allow_blueprint_fallback = false -> equity settlement.
  {
    PracticeOptions opts;
    opts.mode = PracticeMode::kEndToEnd;
    opts.start_path = "C";
    opts.hero_seat = 0;
    opts.allow_blueprint_fallback = false;
    opts.score_aivat = false;

    Status st;
    PracticeRef tbl(practice_open(bp.p, opts, st));
    CHECK(st.ok() && bool(tbl));
    if (!tbl) return;

    PracticeState s = tbl->deal_seed(kHandSeed);
    CHECK(s.status.ok() && s.hero_to_act);
    const int32_t x_idx = find_action(s.legal, "X");
    CHECK(x_idx >= 0);
    s = tbl->act(x_idx);
    s = tbl->step_to_hero();
    CHECK(s.status.ok() && s.hand_over);
    CHECK(s.active_source == SourceKind::kEquitySettlement);
    const PracticeHandRecord rec = tbl->record();
    CHECK(rec.status.ok() && rec.settlement_kind == "equity");
  }

  // Part C: project an ISOMORPHIC flop (different cards, same canonical spot_key), solve with hu_postflop,
  // attach as postflop override -> verify kEndToEnd switches to "exact" source with transparent suit mapping.
  {
    const std::array<gs::Card, 3> iso_flop = find_non_identity_iso_flop(dealt_flop);
    const gs::CardMask dealt_mask = gs::card_bit(dealt_flop[0]) | gs::card_bit(dealt_flop[1]) | gs::card_bit(dealt_flop[2]);
    const gs::CardMask iso_mask = gs::card_bit(iso_flop[0]) | gs::card_bit(iso_flop[1]) | gs::card_bit(iso_flop[2]);
    CHECK(iso_mask != dealt_mask);

    const Projection dealt_proj = bp->project("C/X/D" + format_flop_sorted(dealt_flop));
    const Projection iso_proj = bp->project("C/X/D" + format_flop_sorted(iso_flop));
    CHECK(dealt_proj.status.ok() && iso_proj.status.ok());
    if (!dealt_proj.status.ok() || !iso_proj.status.ok()) return;
    CHECK(iso_proj.spot_key == dealt_proj.spot_key);

    JobRef hu_job;
    SolRef exact = solve_spot(hu_job, iso_proj.spot_json, "hu_postflop",
                              R"({"backend":"cpu","isomorphism":true})", 3);
    CHECK(bool(exact));
    if (!exact) return;

    PracticeOptions opts;
    opts.mode = PracticeMode::kEndToEnd;
    opts.start_path = "C";
    opts.hero_seat = 0;
    opts.allow_blueprint_fallback = true;
    opts.score_aivat = true;
    opts.aivat_samples = 16;

    Status st;
    PracticeRef tbl(practice_open(bp.p, SolutionPtrVec{exact.p}, opts, st));
    CHECK(st.ok() && bool(tbl));
    if (!tbl) return;

    PracticeState s = tbl->deal_seed(kHandSeed);
    CHECK(s.status.ok() && s.hero_to_act);
    CHECK(s.active_source == SourceKind::kPreflop && s.active_source_label == "preflop");
    const int32_t x_idx = find_action(s.legal, "X");
    CHECK(x_idx >= 0);

    s = tbl->act(x_idx);
    CHECK(s.status.ok());
    s = tbl->step_to_hero();
    CHECK(s.status.ok() && !s.hand_over && s.hero_to_act);
    CHECK_EQ(s.board.size(), size_t(3));
    CHECK_EQ(mask_from_i32_board(s.board), dealt_mask);  // table retains dealt flop suits
    CHECK(s.active_source == SourceKind::kExactHu);
    CHECK(s.active_source_label == "exact");

    const HandRow hr = tbl->hero_row(true);
    CHECK(hr.status.ok());
    CHECK_EQ(hr.combo, s.hole_combos[0]);
    CHECK_EQ(hr.probs.size(), s.legal.size());

    for (int g = 0; g < 32 && !s.hand_over; ++g) {
      s = tbl->act(0);
      CHECK(s.status.ok());
      s = tbl->step_to_hero();
    }
    CHECK(s.hand_over);

    const PracticeHandRecord rec = tbl->record();
    CHECK(rec.status.ok());
    CHECK(rec.settlement_kind == "showdown" || rec.settlement_kind == "fold");
    bool saw_preflop = false;
    bool saw_exact = false;
    for (const auto& d : rec.decisions) {
      if (d.source_kind == SourceKind::kPreflop) saw_preflop = true;
      if (d.source_kind == SourceKind::kExactHu && d.source_label == "exact") saw_exact = true;
    }
    CHECK(saw_preflop && saw_exact);
    CHECK_EQ(rec.net_chips.size(), size_t(2));
    CHECK_NEAR(rec.net_chips[0] + rec.net_chips[1], 0.0, 1e-6);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 6. gs.hand/1 JSON format, plain-text hand history sections, and absence of third-party vendor names.

TEST(api_tr1_formats_and_no_vendor_names) {
  JobRef job;
  SolRef sol = solve_spot(job, make_hu_river_spot(), "hu_postflop",
                          R"({"backend":"cpu","isomorphism":true})", 10);
  CHECK(bool(sol));
  if (!sol) return;

  PracticeOptions opts;
  opts.mode = PracticeMode::kPostflopDrill;
  opts.hero_seat = 0;
  opts.seed = 314;
  opts.score_aivat = true;
  opts.score_ev_loss = true;

  Status st;
  PracticeRef tbl(practice_open(sol.p, opts, st));
  CHECK(st.ok() && bool(tbl));
  if (!tbl) return;

  PracticeState s = tbl->deal();
  CHECK(s.status.ok());
  for (int g = 0; g < 16 && !s.hand_over; ++g) {
    // Check or call so the hand reaches showdown and exercises all sections.
    int32_t idx = find_action(s.legal, "X");
    if (idx < 0) idx = find_action(s.legal, "C");
    if (idx < 0) idx = 0;
    s = tbl->act(idx);
    CHECK(s.status.ok());
    s = tbl->step_to_hero();
  }
  CHECK(s.hand_over);

  const PracticeHandRecord rec = tbl->record();
  CHECK(rec.status.ok());

  const std::string jstr = practice_record_json(rec);
  const std::string tstr = practice_record_text(rec);
  CHECK(!jstr.empty() && !tstr.empty());

  const json j = json::parse(jstr, nullptr, false);
  CHECK(!j.is_discarded() && j.is_object());
  if (!j.is_discarded() && j.is_object()) {
    CHECK(j.value("schema", "") == "gs.hand/1");
    for (const char* key : {"schema", "hand_index", "seed", "mode", "start_path", "num_seats",
                            "hero_seat", "bb", "pot_type", "seats", "board", "decisions",
                            "settlement", "score"}) {
      CHECK(j.contains(key));
    }
    CHECK_EQ(j["hand_index"].get<uint64_t>(), rec.hand_index);
    CHECK_EQ(j["seed"].get<uint64_t>(), rec.seed);
    CHECK(j["mode"] == "postflop_drill");
    CHECK_EQ(j["num_seats"].get<int32_t>(), 2);
    CHECK_EQ(j["hero_seat"].get<int32_t>(), rec.hero_seat);
    CHECK_EQ(j["bb"].get<int64_t>(), rec.bb);

    CHECK(j["seats"].is_array() && j["seats"].size() == 2);
    for (const auto& seat : j["seats"]) {
      for (const char* k : {"index", "id", "is_hero", "starting_stack", "blinds_and_antes", "combo", "hole", "net_chips"}) {
        CHECK(seat.contains(k));
      }
    }

    CHECK(j["board"].is_object());
    CHECK(j["board"].contains("cards") && j["board"]["cards"].size() == 5);
    CHECK(j["board"].contains("indices") && j["board"]["indices"].size() == 5);
    CHECK(j["board"].contains("text") && !j["board"]["text"].get<std::string>().empty());

    CHECK(j["decisions"].is_array() && j["decisions"].size() == rec.decisions.size());
    for (const auto& d : j["decisions"]) {
      for (const char* k : {"street", "seat", "is_hero", "path", "source_label", "source_kind",
                            "chosen_index", "chosen_action", "actions", "probs"}) {
        CHECK(d.contains(k));
      }
    }

    CHECK(j["settlement"].is_object());
    CHECK(j["settlement"].contains("kind") && j["settlement"].contains("rake_paid") &&
          j["settlement"].contains("net_chips"));

    CHECK(j["score"].is_object());
    for (const char* k : {"actual_chips", "actual_bb", "allin_adj_chips", "allin_adj_bb",
                          "aivat_chips", "aivat_bb", "total_ev_loss_chips", "total_ev_loss_bb"}) {
      CHECK(j["score"].contains(k));
    }
  }

  // Plain-text hand history sections.
  CHECK(tstr.find("Hand #") != std::string::npos);
  CHECK(tstr.find("*** HOLE CARDS ***") != std::string::npos);
  CHECK(tstr.find("Dealt to Hero [") != std::string::npos);
  CHECK(tstr.find("*** SUMMARY ***") != std::string::npos);
  CHECK(tstr.find("Total pot ") != std::string::npos);
  CHECK(tstr.find("Score: actual ") != std::string::npos);

  // Neither JSON nor text may contain third-party product / vendor names.
  const std::string jlow = to_lower(jstr);
  const std::string tlow = to_lower(tstr);
  for (const char* vendor : {"pokerstars", "ggpoker", "partypoker", "888poker", "winamax",
                             "americas cardroom", "piosolver", "pio", "gtowizard", "gto wizard",
                             "monkersolver", "simplepostflop", "texasolver", "jesolver",
                             "holdem manager", "pokertracker", "full tilt", "bovada", "ignition"}) {
    CHECK(jlow.find(vendor) == std::string::npos);
    CHECK(tlow.find(vendor) == std::string::npos);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 7. Review regressions:
//    (a) 3-way mw3_postflop with odd starting_pot = 100 (zero uncalled return on check-down).
//    (b) Preflop-only nlhe_mccfr + custom-tree exact hu_postflop override in kEndToEnd.
//    (c) Duplicate flop solution in primary and postflop_solutions deduplicated cleanly.

TEST(api_tr1_review_regressions) {
  // (a) 3-way mw3_postflop spot with odd starting_pot = 100 (not divisible by 3):
  //     check-down winner wins full 100 (net +66 or +67, zero uncalled return).
  {
    json s;
    s["schema"] = "gs.spot/2";
    s["game"] = {{"variant", "nlhe"}, {"bb", 10}, {"chip_unit", 1}};
    s["seats"] = json::array({
        {{"id", "SB"}, {"stack", 50}, {"range", "JJ,TT,99"}},
        {{"id", "BB"}, {"stack", 50}, {"range", "QQ,88"}},
        {{"id", "BTN"}, {"stack", 50}, {"range", "AKs,AQs,KQs"}},
    });
    s["start"] = {{"street", "river"}, {"board", "AsKd7c4h2s"}, {"pot", 100}};
    json sizes = json::array({
        {{"role", "OOP"}, {"bet", "50%"}, {"raise", ""}},
        {{"role", "MID"}, {"bet", "50%"}, {"raise", ""}},
        {{"role", "IP"}, {"bet", "50%"}, {"raise", ""}},
    });
    s["tree"] = {
        {"kind", "sizes"},
        {"syntax", "engine"},
        {"sizes", {{"flop", sizes}, {"turn", sizes}, {"river", sizes}}},
    };

    JobRef job;
    SolRef mw3 = solve_spot(job, s.dump(), "mw3_postflop", "", 5);
    CHECK(bool(mw3));
    if (mw3) {
      PracticeOptions opts;
      opts.mode = PracticeMode::kPostflopDrill;
      opts.start_path = "X/X";  // SB & BB checked; Hero (BTN) closes with X for a pure check-down.
      opts.hero_seat = 2;
      opts.seed = 101;
      opts.score_aivat = false;

      Status st;
      PracticeRef tbl(practice_open(mw3.p, opts, st));
      CHECK(st.ok() && bool(tbl));
      if (tbl) {
        PracticeState ps = tbl->deal();
        CHECK(ps.status.ok() && !ps.hand_over && ps.hero_to_act && ps.actor == 2);
        CHECK_EQ(ps.pot, int64_t(100));
        CHECK_EQ(ps.committed.size(), size_t(3));
        CHECK_EQ(ps.dead.size(), size_t(3));
        CHECK_EQ(ps.committed[0], int64_t(0));
        CHECK_EQ(ps.committed[1], int64_t(0));
        CHECK_EQ(ps.committed[2], int64_t(0));
        CHECK_EQ(ps.dead[0] + ps.dead[1] + ps.dead[2], int64_t(100));

        const int32_t x_idx = find_action(ps.legal, "X");
        CHECK(x_idx >= 0);
        ps = tbl->act(x_idx);
        CHECK(ps.status.ok());
        ps = tbl->step_to_hero();
        CHECK(ps.status.ok() && ps.hand_over);

        const PracticeHandRecord rec = tbl->record();
        CHECK(rec.status.ok() && rec.settlement_kind == "showdown");
        CHECK_EQ(rec.net_chips.size(), size_t(3));
        // BTN (seat 2) holds AKs/AQs/KQs on AsKd7c4h2s and always beats SB (JJ/TT/99) and BB (QQ/88).
        // Dead pot shares are {34, 33, 33}, so BTN wins the full 100 (net +67, zero uncalled return).
        CHECK_NEAR(rec.net_chips[0], -34.0, 1e-6);
        CHECK_NEAR(rec.net_chips[1], -33.0, 1e-6);
        CHECK_NEAR(rec.net_chips[2], 67.0, 1e-6);
        CHECK_NEAR(rec.net_chips[0] + rec.net_chips[1] + rec.net_chips[2], 0.0, 1e-6);
      }
    }
  }

  // (b) Preflop-only nlhe_mccfr solution (no blueprint postflop) + custom-tree exact hu_postflop override
  //     in kEndToEnd successfully matches and switches to "exact".
  {
    json pre_spot = json::parse(make_hu_blueprint_spot());
    pre_spot["tree"].erase("postflop");

    const std::string pf_only_opts =
        R"({"mode":"deterministic","traversals_per_iteration":512,"batch":64,"seed":5,)"
        R"("value_deals":512,"metric_deals":512,"showdown":"dealt"})";
    JobRef pf_job;
    SolRef pre_only = solve_spot(pf_job, pre_spot.dump(), "nlhe_mccfr", pf_only_opts, 2);
    CHECK(bool(pre_only));
    if (pre_only) {
      // Confirm preflop-only solution has no default blueprint postflop tree.
      CHECK(pre_only->project("R250/C/DQsJh2h").status.code == Code::kUnsupported);

      // Probe a seed where R250 -> A1000 -> C reaches all-in showdown to discover the exact dealt flop.
      uint64_t found_seed = 0;
      std::array<gs::Card, 3> dealt_flop{};
      bool found = false;
      {
        PracticeOptions probe_opts;
        probe_opts.mode = PracticeMode::kEndToEnd;
        probe_opts.start_path = "R250";
        probe_opts.hero_seat = 0;
        probe_opts.allow_blueprint_fallback = false;
        probe_opts.score_aivat = false;

        Status pst;
        PracticeRef ptbl(practice_open(pre_only.p, probe_opts, pst));
        CHECK(pst.ok() && bool(ptbl));
        if (ptbl) {
          for (uint64_t seed = 1000; seed < 1200 && !found; ++seed) {
            PracticeState ps = ptbl->deal_seed(seed);
            if (!ps.status.ok() || ps.hand_over || !ps.hero_to_act) continue;
            const int32_t shove_idx = find_action(ps.legal, "A1000");
            if (shove_idx < 0) continue;
            ps = ptbl->act(shove_idx);
            ps = ptbl->step_to_hero();
            if (!ps.hand_over) continue;
            const PracticeHandRecord prec = ptbl->record();
            if (prec.status.ok() && prec.settlement_kind == "showdown" && prec.board.size() >= 3) {
              found_seed = seed;
              dealt_flop = {gs::Card(prec.board[0]), gs::Card(prec.board[1]), gs::Card(prec.board[2])};
              found = true;
            }
          }
        }
      }
      CHECK(found);

      if (found) {
        const std::array<gs::Card, 3> iso_flop = find_non_identity_iso_flop(dealt_flop);
        ProjectQuery pq;
        pq.path = "R250/C/D" + format_flop_sorted(iso_flop);
        pq.tree_json = R"({"kind":"sizes","syntax":"pio","sizes":{)"
                       R"("flop":[{"role":"OOP","bet":"33","raise":""},{"role":"IP","bet":"33","raise":""}],)"
                       R"("turn":[{"role":"OOP","bet":"75","raise":""},{"role":"IP","bet":"75","raise":""}],)"
                       R"("river":[{"role":"OOP","bet":"75","raise":""},{"role":"IP","bet":"75","raise":""}]}})";
        const Projection custom_proj = pre_only->project(pq);
        CHECK(custom_proj.status.ok() && !custom_proj.blueprint_tree);
        if (custom_proj.status.ok()) {
          JobRef hu_job;
          SolRef exact = solve_spot(hu_job, custom_proj.spot_json, "hu_postflop",
                                    R"({"backend":"cpu","isomorphism":true})", 3);
          CHECK(bool(exact));
          if (exact) {
            PracticeOptions opts;
            opts.mode = PracticeMode::kEndToEnd;
            opts.start_path = "R250";
            opts.hero_seat = 0;
            opts.allow_blueprint_fallback = false;
            opts.score_aivat = true;
            opts.aivat_samples = 16;

            Status st;
            PracticeRef tbl(practice_open(pre_only.p, SolutionPtrVec{exact.p}, opts, st));
            CHECK(st.ok() && bool(tbl));
            if (tbl) {
              PracticeState ps = tbl->deal_seed(found_seed);
              CHECK(ps.status.ok() && !ps.hand_over && ps.hero_to_act);
              CHECK(ps.active_source == SourceKind::kPreflop);
              const int32_t call_idx = find_action(ps.legal, "C");
              CHECK(call_idx >= 0);

              ps = tbl->act(call_idx);
              CHECK(ps.status.ok());
              ps = tbl->step_to_hero();
              CHECK(ps.status.ok() && !ps.hand_over && ps.hero_to_act);
              CHECK_EQ(ps.board.size(), size_t(3));
              CHECK(ps.active_source == SourceKind::kExactHu);
              CHECK(ps.active_source_label == "exact");

              for (int g = 0; g < 32 && !ps.hand_over; ++g) {
                ps = tbl->act(0);
                CHECK(ps.status.ok());
                ps = tbl->step_to_hero();
              }
              CHECK(ps.hand_over);

              const PracticeHandRecord rec = tbl->record();
              CHECK(rec.status.ok());
              CHECK(rec.settlement_kind == "showdown" || rec.settlement_kind == "fold");
              bool saw_exact = false;
              for (const auto& d : rec.decisions) {
                if (d.source_kind == SourceKind::kExactHu && d.source_label == "exact") saw_exact = true;
              }
              CHECK(saw_exact);
              CHECK_EQ(rec.net_chips.size(), size_t(2));
              CHECK_NEAR(rec.net_chips[0] + rec.net_chips[1], 0.0, 1e-6);
            }
          }
        }
      }
    }
  }

  // (c) Duplicate flop solution passed in both primary and postflop_solutions is deduplicated cleanly.
  {
    JobRef j1, j2;
    SolRef sol_a = solve_spot(j1, make_hu_flop_spot("AsKd7c"), "hu_postflop",
                              R"({"backend":"cpu","isomorphism":true})", 3);
    SolRef sol_b = solve_spot(j2, make_hu_flop_spot("AsKsQs"), "hu_postflop",
                              R"({"backend":"cpu","isomorphism":true})", 3);
    CHECK(bool(sol_a) && bool(sol_b));
    if (sol_a && sol_b) {
      PracticeOptions opts;
      opts.mode = PracticeMode::kPostflopDrill;
      opts.start_path = "X";
      opts.hero_seat = 1;
      opts.seed = 2025;
      opts.score_aivat = false;

      Status st1, st2;
      PracticeRef ref_tbl(practice_open(sol_a.p, opts, st1));
      PracticeRef dup_tbl(practice_open(sol_a.p, SolutionPtrVec{sol_a.p, sol_a.p}, opts, st2));
      CHECK(st1.ok() && bool(ref_tbl));
      CHECK(st2.ok() && bool(dup_tbl));
      if (ref_tbl && dup_tbl) {
        for (int i = 0; i < 5; ++i) {
          const PracticeState rs = ref_tbl->deal();
          const PracticeState ds = dup_tbl->deal();
          CHECK(rs.status.ok() && ds.status.ok());
          CHECK(ds.path == "X");
          CHECK(ds.board == rs.board);
          CHECK(ds.hole_combos == rs.hole_combos);
        }
      }

      PracticeOptions mopts;
      mopts.mode = PracticeMode::kPostflopDrill;
      mopts.hero_seat = 0;
      mopts.seed = 3030;
      mopts.flop_draw = FlopDrawMode::kUniform;
      mopts.score_aivat = false;

      Status mst1, mst2;
      PracticeRef mref(practice_open(sol_a.p, SolutionPtrVec{sol_b.p}, mopts, mst1));
      PracticeRef mdup(practice_open(sol_a.p, SolutionPtrVec{sol_a.p, sol_b.p, sol_b.p, sol_a.p}, mopts, mst2));
      CHECK(mst1.ok() && bool(mref));
      CHECK(mst2.ok() && bool(mdup));
      if (mref && mdup) {
        for (int i = 0; i < 10; ++i) {
          const PracticeState rs = mref->deal();
          const PracticeState ds = mdup->deal();
          CHECK(rs.status.ok() && ds.status.ok());
          CHECK(ds.board == rs.board);
          CHECK(ds.hole_combos == rs.hole_combos);
        }
      }
    }
  }
}
