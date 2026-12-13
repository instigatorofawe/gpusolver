// Contract C1 (facade over the W0 stub, engine id "hu_postflop_stub") and C8 (JobCore driven through the
// facade). api_engine_hu_* drive the real HU engine ("hu_postflop") end to end.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <thread>

#include "../temp_dir.hpp"
#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "test_spot_util.hpp"

using namespace gs::api;

namespace {

// RAII holder mirroring Swift's ARC for the factories' +1 references.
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
using StoreRef = Ref<Store, gs_api_store_release>;

Progress wait_for(Job& j, JobState s, double seconds = 10) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

std::string tmp_path(const char* name) {
  static const gs::test::ScopedTempDir d("gpusolver_api_test");
  return d.file(name);
}

}  // namespace

TEST(api_engines_registry) {
  const auto es = engines();
  CHECK_EQ(es.size(), size_t(5));  // MC6 + PL4b + mw3_postflop
  CHECK(es[0].id == "hu_postflop");
  CHECK(es[0].primary_metric == "exploitability_pct");
  CHECK(!es[0].metrics.empty());
  CHECK(es[1].id == "nlhe_mccfr" && es[1].primary_metric == "avg_pos_regret_mbb" && es[1].caps.preflop);
  CHECK(es[1].caps.max_seats == 10 && es[1].caps.resumable && es[1].caps.sampled);
  CHECK(es[2].id == "pushfold_exact" && es[2].primary_metric == "nashconv_mbb" && es[2].caps.exact_values);
  CHECK(es[2].caps.max_seats == 3 && !es[2].caps.resumable);
  CHECK(es[4].id == "mw3_postflop");
  Status st;
  CHECK(job_create("no_such_engine", st) == nullptr);
  CHECK(st.code == Code::kNotFound);
}

TEST(api_job_lifecycle_build_go_stop) {
  Status st;
  JobRef job(job_create("hu_postflop_stub", st));
  CHECK(st.ok());
  CHECK(bool(job));
  if (!job) return;
  CHECK(job->solution() == nullptr);  // Empty: no solution (D34)
  CHECK(job->go({}).code == Code::kInvalidArgument);
  CHECK(job->build("", {}).ok());  // empty spot -> the stub's default S3 QsJh2h
  Progress p = wait_for(*job.p, JobState::kReady);
  CHECK(p.state == JobState::kReady);
  CHECK(p.memory_bytes > 0);
  bool ok_line = false;
  for (const auto& l : p.log) ok_line |= l == "Build tree OK!";
  CHECK(ok_line);
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (!sol) return;
  SolRef same(job->solution());
  CHECK(same.p == sol.p);  // same object for the life of the build

  // Ready is browsable with uniform strategies.
  NodeQuery q;
  q.path = "-";
  NavResult nav = sol->navigate(q);
  CHECK(nav.status.ok());
  CHECK_EQ(nav.line.size(), size_t(1));
  CHECK(nav.node.header.actor == 0);
  const size_t A = nav.node.header.actions.size();
  CHECK_EQ(nav.node.strategy.size(), A * size_t(kNumCombos));
  for (size_t a = 0; a < A; ++a) CHECK_NEAR(nav.node.action_freq[a], 1.0 / double(A), 1e-6);

  Targets t;
  t.target_metric = 0.5;
  t.max_iterations = 100000;
  CHECK(job->go(t).ok());
  p = wait_for(*job.p, JobState::kRunning, 2);
  // Browse while running: queries are served between batches.
  q.path = "X";
  nav = sol->navigate(q);
  CHECK(nav.status.ok());
  CHECK_EQ(nav.line.size(), size_t(2));
  CHECK(nav.line[0].taken == 0);
  CHECK(job->stop().ok());
  p = wait_for(*job.p, JobState::kStopped);
  CHECK(p.state == JobState::kStopped);
  CHECK(p.stop_reason == "user");
  CHECK(p.values_iteration == p.iteration);  // the value pass ran at Stop
  CHECK(!p.metrics.empty());
  CHECK(!p.trace_value.empty() || p.iteration < 10);

  // Continue to the target: Finished with a reason.
  CHECK(job->go(t).ok());
  p = wait_for(*job.p, JobState::kFinished, 20);
  CHECK(p.state == JobState::kFinished);
  CHECK(p.stop_reason == "accuracy reached");
  CHECK(p.metrics[0].value <= 0.5);

  // Values after the value pass.
  q.path = "X/B18";
  q.fields = kStrategy | kReach | kValues | kActionValues | kEquity;
  NodeView v = sol->node(q);
  CHECK(v.status.ok());
  CHECK(!v.values_stale);
  CHECK_EQ(v.ev.size(), size_t(2 * kNumCombos));
  CHECK_EQ(v.equity.size(), size_t(2 * kNumCombos));
  CHECK_EQ(v.action_ev.size(), v.header.actions.size() * size_t(kNumCombos));
  CHECK_EQ(v.present.size(), size_t(2 * kNumCombos));
  CHECK(v.header.actor == 0);  // OOP faces IP's bet
  CHECK(v.header.pio_id == "r:0:c:b18");

  // Rebuild: the old Solution is stale; a new one is handed out.
  CHECK(job->build("", {}).ok());
  CHECK(sol->navigate(q).status.code == Code::kStale);
  wait_for(*job.p, JobState::kReady);
  SolRef sol2(job->solution());
  CHECK(sol2.p != sol.p);
  CHECK(sol2->navigate(q).status.ok());

  CHECK(job->close().ok());
  CHECK(job->solution() == nullptr);
  CHECK(sol2->navigate(q).status.code == Code::kStale);
  CHECK(job->go(t).code == Code::kStale);
}

TEST(api_job_build_failure) {
  Status st;
  JobRef job(job_create("hu_postflop_stub", st));
  CHECK(job->build(R"({"schema":"gs.spot/2","start":{"board":"QsQs2h"}})", {}).ok());
  Progress p = wait_for(*job.p, JobState::kFailed);
  CHECK(p.state == JobState::kFailed);
  CHECK(!p.error.ok());
  CHECK(job->solution() == nullptr);
  CHECK(job->build("", {}).ok());  // Failed -> Building is allowed
  CHECK(wait_for(*job.p, JobState::kReady).state == JobState::kReady);
}

TEST(api_job_build_rejects_malformed_spot) {
  // The stub's tolerant scanner must not fall back to the default spot on garbage: U3's error UI needs Failed.
  for (const char* bad : {"{not json", "[1,2]", R"({"schema":"gs.spot/2")", R"({"start":{"board":"QsJh2h"}})",
                          R"({"schema":"gs.spot/2"} trailing)"}) {
    Status st;
    JobRef job(job_create("hu_postflop_stub", st));
    CHECK(job->build(bad, {}).ok());  // accepted; the worker fails the build
    Progress p = wait_for(*job.p, JobState::kFailed);
    CHECK(p.state == JobState::kFailed);
    CHECK(!p.error.ok());
    CHECK(job->solution() == nullptr);
  }
}

TEST(api_job_warming_phase_and_max_iterations) {
  Status st;
  JobRef job(job_create("hu_postflop_stub_warmup", st));
  CHECK(job->build("", {}).ok());
  wait_for(*job.p, JobState::kReady);
  Targets t;
  t.target_metric = 0;  // unreachable
  t.max_iterations = 7;
  CHECK(job->go(t).ok());
  bool saw_warming = false;
  for (int i = 0; i < 2000 && !saw_warming; ++i) {
    saw_warming = job->progress(0).phase == "warming GPU";
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  CHECK(saw_warming);
  Progress p = wait_for(*job.p, JobState::kFinished);
  CHECK(p.stop_reason == "max iterations");
  CHECK_EQ(p.iteration, uint32_t(7));
}

TEST(api_solution_queries_and_paths) {
  Status st;
  JobRef job(job_create("hu_postflop_stub", st));
  job->build("", {});
  wait_for(*job.p, JobState::kReady);
  SolRef sol(job->solution());
  // Line through a turn card; 8d is isomorphic to 8c on QsJh2h (clubs and diamonds interchangeable).
  NodeQuery q;
  q.path = "X/X/D8d";
  NavResult nav = sol->navigate(q);
  CHECK(nav.status.ok());
  CHECK(nav.node.resolved_path == "X/X/D8c");
  CHECK(nav.node.header.pio_id == "r:0:c:c:8d");
  CHECK_EQ(nav.node.header.board.size(), size_t(4));
  CHECK(nav.line.size() == 4);
  CHECK(nav.line[2].kind == NodeKind::kChance);
  ChanceView cv = sol->chance("X/X");
  CHECK(cv.status.ok());
  CHECK_EQ(cv.cards.size(), size_t(52));
  CHECK(cv.street == Street::kTurn);
  int dead = 0, iso = 0;
  for (const auto& c : cv.cards) {
    dead += c.state == CardState::kDead;
    iso += c.state == CardState::kIsomorphic;
  }
  CHECK_EQ(dead, 3);
  CHECK_EQ(iso, 13);
  // Pio id <-> canonical
  Status ps;
  CHECK(sol->canonical_path("r:0:c:b18:c:8d", ps) == "X/B18/C/D8d");
  CHECK(ps.ok());
  CHECK(sol->canonical_path("isolver://open?sol=x&path=X/B18", ps) == "X/B18");
  sol->canonical_path("X/B99", ps);
  CHECK(ps.code == Code::kNotFound);
  CHECK(ps.location == "B99");
  // Unknown path through navigate
  q.path = "X/Q";
  CHECK(sol->navigate(q).status.code == Code::kNotFound);
  // Watermark: a query below it is cancelled immediately.
  sol->cancel_before(10);
  CHECK_EQ(sol->cancel_watermark(), uint64_t(10));
  q.path = "-";
  q.epoch = 9;
  CHECK(sol->navigate(q).status.code == Code::kCancelled);
  q.epoch = 10;
  CHECK(sol->navigate(q).status.ok());
  // v0.2 (E9; semantics in test_api_e9.cpp)
  CHECK(sol->runouts("X/X/D*", kStrategy).status.ok());
  CHECK(sol->outline("-", 2).status.ok());
  CHECK(sol->memory_bytes() == 0);  // live view
}

// The stub serves an isomorphic card as the engine does: the node is its solved instance (the representative's
// node) in the display suits, so frequencies and seat values agree and each display combo carries the data of
// its suit-swapped twin (8d's node: clubs <-> diamonds). The e2e scenario's e2e-iso-compare relies on it.
TEST(api_stub_isomorphic_card_is_its_representative) {
  Status st;
  JobRef job(job_create("hu_postflop_stub", st));
  job->build("", {});
  wait_for(*job.p, JobState::kReady);
  Targets t;
  t.max_iterations = 30;
  job->go(t);
  wait_for(*job.p, JobState::kFinished);
  SolRef sol(job->solution());
  NodeQuery q;
  q.fields = kStrategy | kReach | kValues | kEquity | kActionValues | kMatchups | kCategories;
  q.path = "X/X/D8d";
  const NavResult iso = sol->navigate(q);
  q.path = "X/X/D8c";
  const NavResult rep = sol->navigate(q);
  CHECK(iso.status.ok() && rep.status.ok());
  CHECK(iso.node.resolved_path == "X/X/D8c");
  CHECK(iso.node.header.path == "X/X/D8d");  // the display path and board stay the dealt card's
  CHECK(iso.node.header.board.back() == int(gs::make_card(6, 1)));
  CHECK(iso.node.header.action_freq == rep.node.header.action_freq);
  CHECK(iso.node.seat_ev == rep.node.seat_ev && !iso.node.seat_ev.empty());
  CHECK(iso.node.seat_equity == rep.node.seat_equity);
  CHECK(iso.node.action_freq == rep.node.action_freq);
  CHECK_EQ(iso.line.size(), rep.line.size());
  for (size_t i = 0; i < iso.line.size(); ++i) CHECK(iso.line[i].action_freq == rep.line[i].action_freq);
  // Per combo: display combo c at 8d = combo swap(c) at 8c (suits 0 clubs and 1 diamonds exchanged).
  const auto swap = gs::suit_swap(0, 1);
  int mismatches = 0;
  auto per_combo = [&](const auto& a, const auto& b) {
    CHECK_EQ(a.size(), b.size());
    for (size_t row = 0; row + gs::kNumCombos <= a.size(); row += gs::kNumCombos)
      for (int c = 0; c < gs::kNumCombos; ++c)
        mismatches += a[row + size_t(c)] != b[row + size_t(gs::combo_index(gs::permute_suit(gs::combo_hole(c), swap)))];
  };
  per_combo(iso.node.present, rep.node.present);
  per_combo(iso.node.reach, rep.node.reach);
  per_combo(iso.node.strategy, rep.node.strategy);
  per_combo(iso.node.ev, rep.node.ev);
  per_combo(iso.node.equity, rep.node.equity);
  per_combo(iso.node.action_ev, rep.node.action_ev);
  per_combo(iso.node.matchups, rep.node.matchups);
  per_combo(iso.node.made_category, rep.node.made_category);
  CHECK_EQ(mismatches, 0);
  // 8d's own combos are blocked at 8d (not at 8c): the display arrays are the display board's.
  const int c8d8h = gs::combo_index(gs::make_card(6, 1), gs::make_card(6, 2));
  CHECK(iso.node.present[size_t(c8d8h)] == 0);
}

TEST(api_save_probe_open) {
  Status st;
  JobRef job(job_create("hu_postflop_stub", st));
  job->build("", {});
  wait_for(*job.p, JobState::kReady);
  const std::string file = tmp_path("s.isol");
  CHECK(job->save(file, SaveMode::kStandard).status.code == Code::kInvalidArgument);  // Ready: not solved
  Targets t;
  t.max_iterations = 12;
  t.target_metric = 0;
  job->go(t);
  wait_for(*job.p, JobState::kFinished);
  SaveResult r = job->save(file, SaveMode::kStandard);
  CHECK(r.status.ok());
  CHECK(r.bytes > 0);
  CHECK(r.solution_id.size() == 36);
  CHECK(job->save(file, SaveMode::kNoRivers).status.code == Code::kUnsupported);
  const std::string full_file = tmp_path("s_full.isol");
  CHECK(job->save(full_file, SaveMode::kFull).status.ok());
  std::remove(full_file.c_str());
  SolutionProbe pr = probe_solution(file);
  CHECK(pr.status.ok());
  CHECK(pr.header_json.find("gs.sol/2") != std::string::npos);
  CHECK(pr.open_bytes > 0);
  SolRef loaded(solution_open(file, 0, st));
  CHECK(st.ok());
  CHECK(bool(loaded));
  if (loaded) {
    CHECK(!loaded->capabilities().resumable);
    NodeQuery q;
    q.path = "X";
    q.fields = kStrategy | kValues;
    auto v = loaded->node(q);
    CHECK(v.status.ok());
    CHECK(!v.ev.empty());
    CHECK(loaded->memory_bytes() > 0);
    loaded->cancel_before(5);
    q.epoch = 4;
    CHECK(loaded->node(q).status.code == Code::kCancelled);
  }
  CHECK(probe_solution("/nonexistent/x.isol").status.code == Code::kIo);
  const std::string bad = tmp_path("bad.isol");
  if (FILE* f = std::fopen(bad.c_str(), "wb")) {
    std::fputs("not a solution", f);
    std::fclose(f);
  }
  CHECK(solution_open(bad, 0, st) == nullptr);
  CHECK(st.code == Code::kFormat);
  std::remove(file.c_str());
  std::remove(bad.c_str());
}

// The facade's "hu_postflop" is the HU engine: Build -> Go -> Finished -> Standard save (E7a writer, atomic)
// -> probe -> solution_open, on the tiny river spot of the gs.sol goldens. Default backend (hybrid: Metal where
// built, else the logged cpu fallback).
TEST(api_engine_hu_solve_save_open) {
  std::string spot;
  {
    std::FILE* f = std::fopen(GPUSOLVER_SOURCE_DIR "/tests/fixtures/gsol/golden_river.spot.json", "rb");
    CHECK(f != nullptr);
    if (!f) return;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) spot.append(buf, n);
    std::fclose(f);
  }
  Status st;
  JobRef job(job_create("hu_postflop", st));
  CHECK(st.ok() && bool(job));
  if (!job) return;
  CHECK(job->build(spot, {}).ok());
  Progress p = wait_for(*job.p, JobState::kReady, 60);
  CHECK(p.state == JobState::kReady);
  CHECK(p.backend == "cpu" || p.backend == "hybrid");
  SolRef live(job->solution());
  CHECK(bool(live) && (live->capabilities().save_modes & (1u << uint32_t(SaveMode::kStandard))) != 0);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 40;
  CHECK(job->go(t).ok());
  p = wait_for(*job.p, JobState::kFinished, 60);
  CHECK(p.state == JobState::kFinished);
  CHECK_EQ(p.iteration, uint32_t(40));
  CHECK(p.stop_reason == "max iterations");
  const std::string file = tmp_path("engine.isol");
  CHECK(job->save(file, SaveMode::kNoRivers).status.code == Code::kUnsupported);
  const SaveResult r = job->save(file, SaveMode::kStandard);
  CHECK(r.status.ok());
  if (!r.status.ok()) std::fprintf(stderr, "  save: %s\n", r.status.message.c_str());
  CHECK(r.bytes > 0 && r.solution_id.size() == 36);
  const SolutionProbe pr = probe_solution(file);
  CHECK(pr.status.ok());
  CHECK(pr.header_json.find("\"spot_key\":\"3:") != std::string::npos);
  CHECK(pr.header_json.find("\"iterations\":40") != std::string::npos);
  SolRef loaded(solution_open(file, 0, st));
  CHECK(st.ok() && bool(loaded));
  if (loaded) {
    NodeQuery q;
    q.path = "-";
    const NavResult a = live->navigate(q), b = loaded->navigate(q);
    CHECK(a.status.ok() && b.status.ok());
    CHECK_EQ(a.node.strategy.size(), b.node.strategy.size());
    for (size_t i = 0; i < a.node.strategy.size() && i < b.node.strategy.size(); ++i)
      CHECK(std::fabs(a.node.strategy[i] - b.node.strategy[i]) <= 1.0 / 65535 + 1e-6);
  }
  std::remove(file.c_str());
}

TEST(api_store_open) {
  Status st;
  const gs::test::ScopedTempDir tmp("gpusolver_api_store_open");
  const std::string root = tmp.path().string();
  StoreRef s(store_open(root, st));
  CHECK(st.ok());
  CHECK(bool(s));
  if (s) CHECK(s->rescan().ok());
  if (s) CHECK(!s->list_json("{}").empty());
  StoreRef none(store_open("", st));
  CHECK(!none && st.code == Code::kInvalidArgument);
}

// estimate() is real since E4 (the W0 stub accepted "" as the default spot); tests/api/test_spot.cpp has more.
TEST(api_estimate) {
  Estimate e = estimate(gs::test_spot::s3_spot_json(), {});
  CHECK(e.status.ok());
  CHECK_EQ(e.streets.size(), size_t(3));
  CHECK(e.streets[0].street == Street::kFlop && e.streets[0].boards == 1);
  CHECK(e.bytes > 0);
  Estimate bad = estimate(R"({"start":{"board":"Xx"}})", {});
  CHECK(bad.status.code == Code::kInvalidArgument);
}

// Release from another thread than the creator while running: no join on the releasing thread, no crash.
TEST(api_job_release_while_running) {
  Status st;
  Job* j = job_create("hu_postflop_stub", st);
  j->build("", {});
  wait_for(*j, JobState::kReady);
  Solution* s = j->solution();
  Targets t;
  t.target_metric = 0;
  j->go(t);
  std::thread([j] { gs_api_job_release(j); }).join();
  NodeQuery q;
  q.path = "-";
  // The job is gone: the solution answers kStale (possibly after the worker exits).
  Code c = Code::kOk;
  for (int i = 0; i < 1000 && c != Code::kStale; ++i) {
    c = s->navigate(q).status.code;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(c == Code::kStale);
  gs_api_solution_release(s);
}

TEST(api_poker_services) {
  RangeParse r = parse_range("AA,AKs:0.5");
  CHECK(r.status.ok());
  CHECK_NEAR(r.combos, 8.0, 1e-9);
  CHECK(format_range(r.weights) == r.normalized);
  RangeParse bad = parse_range("AA,ZZ");
  CHECK(bad.status.code == Code::kParseError);
  CHECK(!bad.status.message.empty());
  const auto cls = class_of_combo();
  const auto names = class_names();
  CHECK_EQ(cls.size(), size_t(kNumCombos));
  CHECK_EQ(names.size(), size_t(kNumClasses));
  CHECK(names[0] == "AA" && names[1] == "AKs" && names[13] == "AKo" && names[168] == "22");
  CHECK(names[12] == "A2s" && names[156] == "A2o" && names[167] == "32o");
  std::vector<int> per(kNumClasses, 0);
  for (int c : cls) ++per[size_t(c)];
  CHECK_EQ(per[0], 6);
  CHECK_EQ(per[1], 4);
  CHECK_EQ(per[13], 12);
  SizeParse sp = parse_sizes("33, 75, a", false, true);
  CHECK(sp.status.ok());
  CHECK(sp.normalized == "33%, 75%, a");
  SizeParse se = parse_sizes("33, 7q", false, true);
  CHECK(se.status.code == Code::kParseError);
  CHECK_EQ(se.error_pos, 4);
  Status ps;
  CHECK(convert_path("", "X/B18/C/D8d", kPathCanonical, kPathPio, ps) == "r:0:c:b18:c:8d");
  CHECK(convert_path("", "r:0:c:b18", kPathPio, kPathCanonical, ps) == "X/B18");
  convert_path("", "X", kPathPio, kPathCanonical, ps);
  CHECK(ps.code == Code::kParseError);
  SpotCheck sc = check_spot("{}");
  CHECK(!sc.status.ok());
  CHECK(sc.diagnostics[0].pointer == "/schema");
  CHECK(classify_board({0, 1, 2}).status.ok());                                  // E6
  CHECK(classify_board({0, 1}).status.code == Code::kInvalidArgument);
}
