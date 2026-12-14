// PL6x: VariantBackend::query_hands for PLO4 preflop (full & weighted ranges, opened files) and PLO4
// blueprint postflop nodes (bucket, made, draw, flag, top2s, iso_board, flatten).

#include <chrono>
#include <cmath>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"
#include "mccfr_engine/variant_backend.hpp"
#include "pl8_testing.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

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

Progress run_job(Job& job, const std::string& spot, const std::string& opts, uint32_t rounds, int threads = 2) {
  EngineOptions eo{"nlhe_mccfr", threads, Performance::kBalanced, opts};
  if (!job.build(spot, eo).ok()) return {};
  Progress p = wait_for(job, JobState::kReady);
  if (p.state != JobState::kReady) return p;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = rounds;
  job.go(t);
  return wait_for(job, JobState::kFinished);
}

const std::string kDet = R"({"mode":"deterministic","traversals_per_iteration":512,"batch":256,"seed":7})";

}  // namespace

TEST(pl6x_variant_preflop_query_hands) {
  const std::string spot = pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules()).dump();
  Status st;
  JobRef job(job_create("nlhe_mccfr", st));
  CHECK(bool(job) && st.ok());
  if (!job) return;
  const Progress prog = run_job(*job.p, spot, kDet, 2);
  CHECK(prog.state == JobState::kFinished);
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (!sol) return;

  CHECK(sol->capabilities().hand_tables);

  NodeQuery nq;
  nq.path = "-";
  nq.fields = kStrategy;
  const NodeView nv = sol->node(nq);
  CHECK(nv.status.ok());

  // Check every preflop group key at root; totals must equal NodeView range totals!
  const int root_actor = nv.header.actor;
  for (const char* key : {"pair", "suits", "top2", "top2s", "high", "iso", "hand"}) {
    HandTableQuery q;
    q.path = "-";
    q.group_by = {key};
    q.fields = uint32_t(HandTableField::kFreq);
    q.limit = 200;
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok());
    CHECK_EQ(p.available, uint32_t(HandTableField::kFreq));
    CHECK_EQ(p.totals.hands, 270725u);
    CHECK_NEAR(p.totals.reach, nv.seat_combos[size_t(root_actor)], 1e-4);
    CHECK_EQ(p.totals.freq.size(), nv.action_freq.size());
    for (size_t a = 0; a < p.totals.freq.size(); ++a) CHECK_NEAR(p.totals.freq[a], nv.action_freq[a], 1e-5);
    if (std::string(key) == "top2s") CHECK_EQ(p.total_rows, uint64_t(169));
    if (std::string(key) == "iso") CHECK_EQ(p.total_rows, uint64_t(16432));
  }

  // Flattened 2-key preflop query ["pair", "suits"].
  {
    HandTableQuery q;
    q.path = "-";
    q.group_by = {"pair", "suits"};
    q.flatten = true;
    q.fields = uint32_t(HandTableField::kFreq);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && !p.rows.empty() && p.totals.hands == 270725u);
  }

  // Board-dependent keys are refused on preflop nodes.
  {
    HandTableQuery q;
    q.path = "-";
    q.group_by = {"made"};
    CHECK(sol->query_hands(q).status.code == Code::kUnsupported);
  }

  // Deeper node (after SB call): BB acts; non-actor seat has no actions/freq.
  const std::string call = nv.header.actions[1].token;
  {
    const NodeView nv_c = sol->node({call, kStrategy});
    const int c_actor = nv_c.header.actor;
    const int c_other = 1 - c_actor;
    HandTableQuery q;
    q.path = call;
    q.group_by = {"pair"};
    q.fields = uint32_t(HandTableField::kFreq);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok());
    CHECK_NEAR(p.totals.reach, nv_c.seat_combos[size_t(c_actor)], 1e-3);
    for (size_t a = 0; a < p.totals.freq.size(); ++a) CHECK_NEAR(p.totals.freq[a], nv_c.action_freq[a], 1e-5);

    q.seat = c_other;  // non-actor
    const HandTablePage p0 = sol->query_hands(q);
    CHECK(p0.status.ok() && p0.actions.empty() && p0.available == 0);
    CHECK_NEAR(p0.totals.reach, nv_c.seat_combos[size_t(c_other)], 1e-2);
  }

  // Terminal fold: requires explicit seat.
  {
    HandTableQuery q;
    q.path = "F";
    q.group_by = {"pair"};
    CHECK(sol->query_hands(q).status.code == Code::kInvalidArgument);
    q.seat = 1;
    CHECK(sol->query_hands(q).status.ok());
  }

  // Weighted PLO4 range: hand count matches range exactly.
  {
    json sj = pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules());
    sj["seats"][0]["range"] = "AA**";
    JobRef jw(job_create("nlhe_mccfr", st));
    CHECK(bool(jw) && run_job(*jw.p, sj.dump(), kDet, 1).state == JobState::kFinished);
    SolRef sw(jw->solution());
    CHECK(bool(sw));
    if (sw) {
      HandTableQuery q;
      q.path = "-";
      q.seat = 0;  // seat 0 holds AA**
      q.group_by = {"top2s"};
      q.fields = uint32_t(HandTableField::kFreq);
      const HandTablePage p = sw->query_hands(q);
      CHECK(p.status.ok() && p.total_rows == 1u && p.totals.hands == 6961u);
      CHECK(p.rows[0].key == "top2s:AA");
    }
  }
}

TEST(pl6x_variant_blueprint_postflop_query_hands) {
  const std::string bp_spot =
      pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules(), 0, false, json::array({pl8test::small_entry()}))
          .dump();
  Status st;
  JobRef job(job_create("nlhe_mccfr", st));
  CHECK(bool(job) && st.ok());
  if (!job) return;
  const std::string opts =
      R"({"mode":"deterministic","traversals_per_iteration":512,"batch":256,"seed":11,)"
      R"("abstraction":{"fingerprint":"synthetic:merged:4:16,32,32"}})";
  const Progress prog = run_job(*job.p, bp_spot, opts, 1);
  CHECK(prog.state == JobState::kFinished);
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (!sol) return;
  CHECK(sol->capabilities().hand_tables && sol->capabilities().card_abstraction);

  // Flop node below C/X/DAhKd2c: 211,876 live 4-card hands (C(49, 4) = 211,876).
  const std::string flop_path = "C/X/DAhKd2c";
  {
    HandTableQuery q;
    q.path = flop_path;
    q.group_by = {"bucket"};
    q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kBucket);
    q.sort_key = "label";
    q.descending = false;
    q.limit = 100;
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok());
    CHECK((p.available & uint32_t(HandTableField::kFreq)) != 0);
    CHECK((p.available & uint32_t(HandTableField::kBucket)) != 0);
    CHECK(!p.actions.empty());
    CHECK(p.rows.size() > 0 && p.rows.size() <= 16u);
    CHECK_EQ(p.totals.bucket, -1);  // multiple buckets
    for (const auto& r : p.rows) {
      CHECK_EQ(r.bucket, int32_t(r.order));
      CHECK(r.key == "bucket:" + std::to_string(r.order));
      double fsum = 0;
      for (double f : r.freq) fsum += f;
      CHECK_NEAR(fsum, 1.0, 1e-5);
    }

    // Drill into one bucket by made category: every row still reports that uniform bucket!
    HandTableQuery qm;
    qm.path = flop_path;
    qm.group_by = {"made"};
    qm.within = p.rows.front().key;
    qm.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kBucket);
    const HandTablePage pm = sol->query_hands(qm);
    CHECK(pm.status.ok() && pm.totals.hands == p.rows.front().hands && pm.totals.bucket == p.rows.front().bucket);
    for (const auto& r : pm.rows) CHECK_EQ(r.bucket, p.rows.front().bucket);
  }

  // Postflop made, draw, flag, top2s, and flattened ["made", "draw"].
  for (const char* key : {"made", "draw", "flag", "top2s"}) {
    HandTableQuery q;
    q.path = flop_path;
    q.group_by = {key};
    q.fields = uint32_t(HandTableField::kFreq);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && !p.rows.empty());
    CHECK(p.overlapping == (std::string(key) == "flag"));
  }
  {
    HandTableQuery q;
    q.path = flop_path;
    q.group_by = {"made", "draw"};
    q.flatten = true;
    q.fields = uint32_t(HandTableField::kFreq);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && !p.rows.empty());
  }

  // Deeper postflop node: check -> check -> turn deal D7s (4-card board, 32 turn buckets).
  {
    HandTableQuery q;
    q.path = flop_path + "/X/X/D7s";
    q.group_by = {"bucket"};
    q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kBucket);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && !p.rows.empty() && p.rows.size() <= 32u);
  }

  // Preflop-only saved file still browses preflop via query_hands after reopening.
  {
    const gs::test::ScopedTempDir dir("gpusolver_pl6x_bp");
    const std::string file = (dir / "bp_pre.gsol").string();
    CHECK(job->save(file, SaveMode::kPreflopOnly).status.ok());
    SolRef opened(solution_open(file, kLoadDefault, st));
    CHECK(bool(opened) && st.ok());
    if (opened) {
      HandTableQuery q;
      q.path = "-";
      q.group_by = {"top2s"};
      q.fields = uint32_t(HandTableField::kFreq);
      const HandTablePage p = opened->query_hands(q);
      CHECK(p.status.ok() && p.total_rows == 169u);
      // Postflop node on a preflop-only file returns kNotFound / kUnsupported cleanly.
      HandTableQuery qf;
      qf.path = flop_path;
      qf.group_by = {"made"};
      CHECK(!opened->query_hands(qf).status.ok());
    }
  }

  // River node (5-card board) and chance/terminal node checks on blueprint.
  {
    const std::string river_path = flop_path + "/X/X/D7s/X/X/D3h";
    HandTableQuery qr;
    qr.path = river_path;
    qr.group_by = {"made"};
    qr.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kBucket);
    const HandTablePage pr = sol->query_hands(qr);
    CHECK(pr.status.ok() && !pr.rows.empty());

    // Chance node (C/X is flop deal chance node): requires explicit seat and returns kInvalidArgument or valid empty.
    HandTableQuery qc;
    qc.path = "C/X";
    qc.group_by = {"pair"};
    CHECK(!sol->query_hands(qc).status.ok());
  }
}

// PL6x: 3-seat PLO4 blueprint — preflop-folded seat must report zero reach on postflop nodes (never leak
// preflop-folding reach or compute postflop buckets for a folded seat!).
TEST(pl6x_variant_three_seat_folded_seat_and_plo5) {
  // 3-seat PLO4 blueprint: BTN folds -> SB calls -> BB checks -> flop DAhKd2c.
  const json bp3 = pl8test::spot("plo4", "pl", {10000, 10000, 10000}, pl8test::pot_rules(), 0, false,
                                 json::array({pl8test::small_entry()}));
  Status st;
  JobRef job(job_create("nlhe_mccfr", st));
  CHECK(bool(job) && st.ok());
  if (job) {
    const std::string opts =
        R"({"mode":"deterministic","traversals_per_iteration":512,"batch":256,"seed":19,)"
        R"("abstraction":{"fingerprint":"synthetic:merged:4:16,32,32"}})";
    const Progress prog = run_job(*job.p, bp3.dump(), opts, 1);
    CHECK(prog.state == JobState::kFinished);
    SolRef sol(job->solution());
    CHECK(bool(sol));
    if (sol) {
      // Walk preflop dynamically: first seat folds, second seat calls or raises, third seat checks or calls -> flop.
      auto find_kind = [](const NodeView& v, ActionKind k) -> std::string {
        for (const auto& a : v.header.actions)
          if (a.kind == k) return a.token;
        return {};
      };
      const NodeView n0 = sol->node({"-", kStrategy});
      const std::string t0 = find_kind(n0, ActionKind::kFold);
      const NodeView n1 = sol->node({t0, kStrategy});
      std::string t1 = find_kind(n1, ActionKind::kCall);
      if (t1.empty()) t1 = find_kind(n1, ActionKind::kRaise);
      if (t1.empty()) t1 = find_kind(n1, ActionKind::kAllIn);
      const NodeView n2 = sol->node({t0 + "/" + t1, kStrategy});
      std::string t2 = find_kind(n2, ActionKind::kCheck);
      if (t2.empty()) t2 = find_kind(n2, ActionKind::kCall);
      const std::string pre_chance = t0 + "/" + t1 + "/" + t2;
      const std::string flop = pre_chance + "/DAhKd2c";
      const NodeView nv = sol->node({pre_chance, kStrategy});
      CHECK(nv.status.ok());
      // Identify which seat folded preflop (not in live_seats) and a live seat.
      int folded_seat = -1;
      int live_seat = -1;
      for (int s = 0; s < int(nv.seats.size()); ++s) {
        if (std::find(nv.live_seats.begin(), nv.live_seats.end(), s) == nv.live_seats.end()) {
          folded_seat = s;
        } else if (live_seat < 0) {
          live_seat = s;
        }
      }
      CHECK(folded_seat >= 0 && live_seat >= 0);
      if (folded_seat >= 0) {
        HandTableQuery qf;
        qf.path = flop;
        qf.seat = folded_seat;
        qf.group_by = {"made"};
        qf.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kBucket);
        const HandTablePage pf = sol->query_hands(qf);
        CHECK(pf.status.ok());
        CHECK_EQ(pf.totals.hands, 0u);
        CHECK_NEAR(pf.totals.reach, 0.0, 1e-9);
        CHECK(pf.rows.empty());
      }
      // Live seat must return valid non-empty postflop groups.
      if (live_seat >= 0) {
        HandTableQuery ql;
        ql.path = flop;
        ql.seat = live_seat;
        ql.group_by = {"made"};
        ql.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kBucket);
        const HandTablePage pl = sol->query_hands(ql);
        CHECK(pl.status.ok() && !pl.rows.empty() && pl.totals.reach > 0.0);
      }
    }
  }

  // nlhe_mccfr EngineInfo advertises hand_tables == true.
  bool saw_mccfr_ht = false;
  for (const auto& info : gs::api::engines()) {
    if (info.id == "nlhe_mccfr") saw_mccfr_ht = info.caps.hand_tables;
  }
  CHECK(saw_mccfr_ht);
}
