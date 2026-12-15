// TR2 + TR5 (docs/design/tr2_tr5.md):
// Lean strategy-only reader parity against full solution_open for hu_postflop and mw3_postflop,
// background PrefetchLoader concurrency & LRU eviction, and TrainerStore SQLite persistence & exports.
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/practice.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "practice/lean_reader.hpp"
#include "practice/prefetch.hpp"
#include "practice/source.hpp"

using namespace gs::api;
using nlohmann::json;
namespace fs = std::filesystem;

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
using TrainerStoreRef = Ref<TrainerStore, gs_api_trainer_store_release>;

struct TempDir {
  fs::path path;
  explicit TempDir(const std::string& tag) {
    static std::atomic<uint64_t> seq{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() /
           ("gs_tr2_" + tag + "_" + std::to_string(now) + "_" + std::to_string(++seq));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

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

bool solve_and_save(const std::string& spot_json, const char* engine_id, const std::string& engine_json,
                    uint32_t iterations, const fs::path& out_file, int32_t threads = 2) {
  Status st;
  JobRef job(job_create(engine_id, st));
  if (!job || !st.ok()) return false;
  EngineOptions opts;
  opts.engine_id = engine_id;
  opts.threads = threads;
  opts.engine_json = engine_json;
  if (!job->build(spot_json, opts).ok()) return false;
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0.0;
  t.max_iterations = iterations;
  if (!job->go(t).ok()) return false;
  if (wait_for(*job.p, JobState::kFinished).state != JobState::kFinished) return false;
  const SaveResult sr = job->save(out_file.string(), SaveMode::kStandard);
  return sr.status.ok();
}

std::string make_hu_turn_spot() {
  // Clubs and diamonds are both absent from QsJh8h2h -> suit-isomorphic runouts (c <-> d)!
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
         R"("start":{"street":"turn","board":"QsJh8h2h","pot":40},)"
         R"("seats":[{"id":"BB","stack":80,"range":"AA,KK,JTs"},)"
         R"({"id":"BTN","stack":80,"range":"QQ,JJ,98s"}],)"
         R"("tree":{"kind":"sizes","sizes":{"turn":[{"seat":"BB","bet":"50","raise":""},)"
         R"({"seat":"BTN","bet":"50","raise":""}],)"
         R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";
}

std::string make_hu_flop_spot() {
  // Clubs and diamonds absent from QsJh2h -> suit-isomorphic turn and river runouts!
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
         R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
         R"("seats":[{"id":"BB","stack":80,"range":"AA,KK"},)"
         R"({"id":"BTN","stack":80,"range":"QQ,JJ"}],)"
         R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},)"
         R"({"seat":"BTN","bet":"50","raise":""}],)"
         R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
         R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";
}

std::string make_hu_river_spot() {
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
         R"("start":{"street":"river","board":"QsJh8h2h5c","pot":40},)"
         R"("seats":[{"id":"BB","stack":80,"range":"AA,KK,JTs"},)"
         R"({"id":"BTN","stack":80,"range":"QQ,JJ,98s"}],)"
         R"("tree":{"kind":"sizes","sizes":{"river":[{"seat":"BB","bet":"50","raise":""},)"
         R"({"seat":"BTN","bet":"50","raise":""}]}}})";
}

std::string make_mw3_turn_spot() {
  // Clubs and diamonds absent from QsJh8h2h -> 3-way suit-isomorphic river runouts (c <-> d)!
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"bb", 10}, {"chip_unit", 1}};
  s["seats"] = json::array({
      {{"id", "SB"}, {"stack", 50}, {"range", "AA,KK"}},
      {{"id", "BB"}, {"stack", 50}, {"range", "QQ,JJ"}},
      {{"id", "BTN"}, {"stack", 50}, {"range", "TT,99"}},
  });
  s["start"] = {{"street", "turn"}, {"board", "QsJh8h2h"}, {"pot", 30}};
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

void verify_lean_matches_full_at_paths(Solution& full_sol, const gs::practice::Source& lean,
                                       const std::vector<std::string>& paths, bool check_values_at_root) {
  for (const std::string& path : paths) {
    NodeQuery nq;
    nq.path = path;
    nq.fields = kStrategy | kReach;
    nq.allow_stale_values = true;
    nq.with_line = false;
    const NodeView nv = full_sol.node(nq);
    CHECK(nv.status.ok());
    if (!nv.status.ok()) continue;

    const gs::practice::SourceNode sn = lean.inspect(path);
    CHECK(sn.status.ok());
    if (!sn.status.ok()) continue;
    CHECK(sn.kind == nv.header.kind);
    CHECK_EQ(sn.street, int(nv.header.street));
    CHECK_EQ(sn.actor, nv.header.actor);
    CHECK_EQ(sn.pot, nv.header.pot);
    CHECK_EQ(sn.actions.size(), nv.header.actions.size());
    for (size_t a = 0; a < sn.actions.size() && a < nv.header.actions.size(); ++a) {
      CHECK(sn.actions[a].token == nv.header.actions[a].token);
      CHECK(sn.actions[a].kind == nv.header.actions[a].kind);
    }

    // Verify seat_reach_at matches NodeView::reach for every seat.
    for (int s = 0; s < lean.num_seats(); ++s) {
      const std::vector<float> r = lean.seat_reach_at(path, s);
      CHECK_EQ(r.size(), size_t(kNumCombos));
      for (int c = 0; c < kNumCombos; ++c) {
        const float expected_r = nv.reach[size_t(s) * size_t(kNumCombos) + size_t(c)];
        CHECK_NEAR(r[size_t(c)], expected_r, 1e-4);
      }
    }

    if (nv.header.kind != NodeKind::kDecision) continue;

    // Collect present, absent, and blocked combos.
    gs::CardMask bm = 0;
    for (int32_t c : nv.header.board) bm |= gs::card_bit(gs::Card(c));

    std::vector<uint16_t> test_combos;
    int n_present = 0, n_absent = 0, n_blocked = 0;
    const int actor = nv.header.actor;
    for (int c = 0; c < kNumCombos; ++c) {
      const bool blocked = gs::overlaps(gs::combo_mask(c), bm);
      const bool present = nv.present[size_t(actor) * size_t(kNumCombos) + size_t(c)] != 0;
      if (blocked && n_blocked < 6) {
        test_combos.push_back(uint16_t(c));
        ++n_blocked;
      } else if (!blocked && present && n_present < 16) {
        test_combos.push_back(uint16_t(c));
        ++n_present;
      } else if (!blocked && !present && n_absent < 6) {
        test_combos.push_back(uint16_t(c));
        ++n_absent;
      }
    }
    CHECK(n_present > 0);
    CHECK(n_blocked > 0);

    const bool want_val = check_values_at_root && (path == "-");
    for (uint16_t c : test_combos) {
      const HandRow ref = full_sol.hand_row(path, int32_t(c), want_val);
      const gs::practice::SourceRow got = lean.query_row(path, c, want_val);
      CHECK(ref.status.ok());
      CHECK(got.status.ok());
      CHECK(got.present == ref.present);
      CHECK_EQ(got.probs.size(), ref.probs.size());
      for (size_t a = 0; a < got.probs.size() && a < ref.probs.size(); ++a) {
        CHECK_NEAR(got.probs[a], ref.probs[a], 1e-4);
      }
      if (want_val && ref.has_ev && got.has_ev) {
        // values/* uses i16 quantization (~1e-3 relative tolerance).
        CHECK_NEAR(got.ev, double(ref.ev), std::max(0.05, std::abs(double(ref.ev)) * 1e-3));
      }
    }
  }
}

void play_hands_hero_solver(PracticeTable& tbl, int num_hands, std::vector<PracticeHandRecord>* out_recs = nullptr) {
  for (int h = 0; h < num_hands; ++h) {
    PracticeState ps = tbl.deal();
    CHECK(ps.status.ok());
    int guard = 0;
    while (!ps.hand_over && guard++ < 64) {
      if (!ps.hero_to_act) {
        ps = tbl.step_to_hero();
        CHECK(ps.status.ok());
        continue;
      }
      CHECK(!ps.legal.empty());
      const HandRow hr = tbl.hero_row(false);
      CHECK(hr.status.ok());
      CHECK_EQ(hr.probs.size(), ps.legal.size());
      // Pick highest-probability legal action deterministically.
      int32_t best = 0;
      float best_p = -1.0f;
      for (size_t i = 0; i < hr.probs.size(); ++i) {
        if (hr.probs[i] > best_p) {
          best_p = hr.probs[i];
          best = int32_t(i);
        }
      }
      ps = tbl.act(best);
      CHECK(ps.status.ok());
      if (!ps.hand_over) {
        ps = tbl.step_to_hero();
        CHECK(ps.status.ok());
      }
    }
    CHECK(ps.hand_over);
    const PracticeHandRecord rec = tbl.record();
    CHECK(rec.status.ok());
    if (out_recs) out_recs->push_back(rec);
  }
  const PracticeSessionStats stats = tbl.stats();
  CHECK_EQ(stats.hands, uint64_t(num_hands));
}

// Minimal dummy Source for fast deterministic PrefetchLoader tests.
class DummySource final : public gs::practice::Source {
 public:
  explicit DummySource(std::string key) : key_(std::move(key)) {}
  SourceKind kind() const override { return SourceKind::kExactHu; }
  std::string label() const override { return "dummy"; }
  int num_seats() const override { return 2; }
  std::vector<std::string> seat_ids() const override { return {"BB", "BTN"}; }
  std::array<int64_t, 10> starting_stacks() const override { return {100, 100}; }
  std::array<int64_t, 10> blinds_and_antes() const override { return {10, 10}; }
  std::array<int64_t, 10> dead_antes() const override { return {10, 10}; }
  int64_t bb() const override { return 2; }
  int64_t starting_pot() const override { return 20; }
  int initial_street() const override { return 3; }
  std::vector<gs::Card> initial_board() const override { return {}; }
  gs::RakeRule rake() const override { return {}; }
  std::string spot_key() const override { return key_; }
  std::string spot_json() const override { return "{}"; }
  std::vector<float> seat_reach_at(const std::string&, int) const override { return {}; }
  gs::practice::SourceNode inspect(const std::string&) const override { return {}; }
  gs::practice::SourceRow query_row(const std::string&, uint16_t, bool) const override { return {}; }
  std::string chance_child_path(const std::string& p, std::span<const gs::Card>) const override { return p; }

 private:
  std::string key_;
};

}  // namespace

TEST(api_tr2_lean_matches_full_hu) {
  TempDir tmp("hu");

  // 1) Turn-rooted HU spot with suit-isomorphic river runouts (c <-> d).
  const fs::path turn_file = tmp.path / "hu_turn.isol";
  CHECK(solve_and_save(make_hu_turn_spot(), "hu_postflop", R"({"backend":"cpu","isomorphism":true})", 20, turn_file));
  CHECK(gs::practice::can_open_lean(turn_file.string()));

  {
    Status st_full, st_lean;
    SolRef full_sol(solution_open(turn_file.string(), kLoadBrowseOnly, st_full));
    auto lean = gs::practice::open_lean_source(turn_file.string(), st_lean);
    CHECK(st_full.ok() && bool(full_sol));
    CHECK(st_lean.ok() && bool(lean));
    if (full_sol && lean) {
      CHECK(lean->kind() == SourceKind::kExactHu);
      CHECK_EQ(lean->num_seats(), 2);
      CHECK_EQ(lean->initial_street(), 2);
      CHECK_EQ(lean->starting_pot(), int64_t(40));

      // Check turn paths, canonical river (D9c), and suit-isomorphic river (D9d) + blocked combos.
      verify_lean_matches_full_at_paths(
          *full_sol.p, *lean,
          {"-", "X", "B20", "X/B20", "X/X/D9c", "X/X/D9c/X", "X/X/D9d", "X/X/D9d/X", "B20/C/D5d", "B20/C/D5c"},
          /*check_values_at_root=*/true);
    }

    // Regression (HIGH #1): LeanSource closes its FD after init() and survives LRU chunk misses by opening
    // local streams on demand — verify 1-chunk cache thrashing AND >256 simultaneous open LeanSource instances.
    gs::practice::LeanReaderOptions tiny_opts;
    tiny_opts.max_cached_chunks = 1;
    Status st_tiny;
    auto tiny_lean = gs::practice::open_lean_source(turn_file.string(), st_tiny, tiny_opts);
    CHECK(st_tiny.ok() && bool(tiny_lean));
    if (full_sol && tiny_lean) {
      // Interleave turn strategy, river strategy, and turn values to force repeated LRU evictions & re-reads.
      verify_lean_matches_full_at_paths(*full_sol.p, *tiny_lean, {"-", "X/X/D9c", "-", "X/X/D9d", "B20/C/D5c"},
                                        /*check_values_at_root=*/true);
    }

    std::vector<std::shared_ptr<gs::practice::Source>> many_sources;
    many_sources.reserve(300);
    for (int i = 0; i < 300; ++i) {
      Status ms;
      auto src = gs::practice::open_lean_source(turn_file.string(), ms, tiny_opts);
      CHECK(ms.ok() && bool(src));
      if (src) many_sources.push_back(std::move(src));
    }
    CHECK_EQ(many_sources.size(), size_t(300));
    if (!many_sources.empty()) {
      const gs::practice::SourceNode n0 = many_sources.front()->inspect("X/X/D9c");
      const gs::practice::SourceNode n1 = many_sources.back()->inspect("X/X/D9d");
      CHECK(n0.status.ok() && n1.status.ok());
      const gs::practice::SourceRow r0 = many_sources.front()->query_row("-", 0, false);
      const gs::practice::SourceRow r1 = many_sources.back()->query_row("X/X/D9d", 0, false);
      CHECK(r0.status.ok() && r1.status.ok());
    }
  }

  // 2) Flop-rooted HU spot covering flop, turn, AND river paths + double suit-isomorphic runouts.
  const fs::path flop_file = tmp.path / "hu_flop.isol";
  CHECK(solve_and_save(make_hu_flop_spot(), "hu_postflop", R"({"backend":"cpu","isomorphism":true})", 10, flop_file));
  CHECK(gs::practice::can_open_lean(flop_file.string()));

  {
    Status st_full, st_lean;
    SolRef full_sol(solution_open(flop_file.string(), kLoadBrowseOnly, st_full));
    auto lean = gs::practice::open_lean_source(flop_file.string(), st_lean);
    CHECK(st_full.ok() && bool(full_sol));
    CHECK(st_lean.ok() && bool(lean));
    if (full_sol && lean) {
      verify_lean_matches_full_at_paths(
          *full_sol.p, *lean,
          {"-", "X", "B20", "X/X/D9c", "X/X/D9d", "X/X/D9c/X/X/D5c", "X/X/D9d/X/X/D5c", "X/X/D9d/X/X/D5d"},
          /*check_values_at_root=*/true);
    }
  }

  // 3) Verify practice_open_files runs hero=solver cleanly on the lean HU file!
  {
    PracticeOptions opts;
    opts.mode = PracticeMode::kPostflopDrill;
    opts.hero_seat = 0;
    opts.seed = 42;
    opts.score_aivat = true;
    opts.score_ev_loss = true;

    Status st;
    PracticeRef tbl(practice_open_files(turn_file.string(), {}, opts, st));
    CHECK(st.ok() && bool(tbl));
    if (tbl) {
      play_hands_hero_solver(*tbl.p, 15);
    }
  }
}

TEST(api_tr2_lean_matches_full_mw3) {
  TempDir tmp("mw3");
  const fs::path mw3_file = tmp.path / "mw3_turn.isol";
  CHECK(solve_and_save(make_mw3_turn_spot(), "mw3_postflop", R"({"isomorphism":true})", 15, mw3_file));
  CHECK(gs::practice::can_open_lean(mw3_file.string()));

  {
    Status st_full, st_lean;
    SolRef full_sol(solution_open(mw3_file.string(), kLoadBrowseOnly, st_full));
    auto lean = gs::practice::open_lean_source(mw3_file.string(), st_lean);
    CHECK(st_full.ok() && bool(full_sol));
    CHECK(st_lean.ok() && bool(lean));
    if (full_sol && lean) {
      CHECK(lean->kind() == SourceKind::kExactMw3);
      CHECK_EQ(lean->num_seats(), 3);
      CHECK_EQ(lean->initial_street(), 2);
      CHECK_EQ(lean->starting_pot(), int64_t(30));

      // Check turn actions, fold-to-2-way, canonical river (D9c), and isomorphic river (D9d).
      verify_lean_matches_full_at_paths(
          *full_sol.p, *lean,
          {"-", "X", "X/X", "B15", "B15/F", "B15/C", "X/X/X/D9c", "X/X/X/D9c/X", "X/X/X/D9d", "X/X/X/D9d/X"},
          /*check_values_at_root=*/false);
    }
  }

  // Verify practice_open_files runs cleanly on the 3-way lean file!
  {
    PracticeOptions opts;
    opts.mode = PracticeMode::kPostflopDrill;
    opts.hero_seat = 1;
    opts.seed = 77;
    opts.score_aivat = true;
    opts.score_ev_loss = true;

    Status st;
    PracticeRef tbl(practice_open_files(mw3_file.string(), {}, opts, st));
    CHECK(st.ok() && bool(tbl));
    if (tbl) {
      play_hands_hero_solver(*tbl.p, 12);
    }
  }
}

TEST(api_tr2_prefetch_loader) {
  std::mutex mu;
  std::condition_variable cv;
  std::unordered_map<std::string, int> load_counts;
  bool block_k2 = true;
  bool k2_started = false;
  bool k1_done = false;

  gs::practice::SourceLoaderFn loader = [&](const std::string& path, Status& out) -> std::shared_ptr<gs::practice::Source> {
    out = {};
    {
      std::unique_lock<std::mutex> lk(mu);
      ++load_counts[path];
      if (path == "k2") {
        k2_started = true;
        cv.notify_all();
        cv.wait(lk, [&] { return !block_k2; });
      }
    }
    auto src = std::make_shared<DummySource>(path);
    if (path == "k1") {
      std::lock_guard<std::mutex> lk(mu);
      k1_done = true;
      cv.notify_all();
    }
    return src;
  };

  gs::practice::PrefetchLoader pf(/*capacity=*/2, loader);

  // 1) Background prefetch("k1"), wait for it to finish, then get("k1") is a hit.
  pf.prefetch("k1");
  {
    std::unique_lock<std::mutex> lk(mu);
    cv.wait_for(lk, std::chrono::seconds(5), [&] { return k1_done; });
  }
  CHECK(k1_done);

  Status st;
  auto s1 = pf.get("k1", st);
  CHECK(st.ok() && bool(s1));
  CHECK(s1->spot_key() == "k1");
  {
    const auto stats = pf.stats();
    CHECK_EQ(stats.hits, uint64_t(1));
    CHECK_EQ(stats.misses, uint64_t(0));
    CHECK_EQ(stats.prefetches, uint64_t(1));
    CHECK_EQ(stats.cached_sources, size_t(1));
  }

  // 2) Concurrent get("k2") while prefetch("k2") is in flight: joins without double-loading!
  pf.prefetch("k2");
  {
    std::unique_lock<std::mutex> lk(mu);
    cv.wait_for(lk, std::chrono::seconds(5), [&] { return k2_started; });
  }
  CHECK(k2_started);

  std::shared_ptr<gs::practice::Source> s2_from_thread;
  Status st2;
  std::thread getter([&] { s2_from_thread = pf.get("k2", st2); });

  // Give getter a brief moment to enter the in-flight wait, then release k2 load.
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  {
    std::lock_guard<std::mutex> lk(mu);
    block_k2 = false;
  }
  cv.notify_all();
  getter.join();

  CHECK(st2.ok() && bool(s2_from_thread));
  CHECK(s2_from_thread->spot_key() == "k2");
  {
    std::lock_guard<std::mutex> lk(mu);
    CHECK_EQ(load_counts["k1"], 1);
    CHECK_EQ(load_counts["k2"], 1);
  }

  // 3) LRU eviction (capacity = 2): touch "k1" (making "k2" LRU), then load "k3" -> evicts "k2".
  auto s1_again = pf.get("k1", st);
  CHECK(st.ok() && s1_again.get() == s1.get());

  auto s3 = pf.get("k3", st);
  CHECK(st.ok() && bool(s3));
  CHECK(s3->spot_key() == "k3");
  CHECK_EQ(pf.stats().cached_sources, size_t(2));

  // "k1" must still be cached (hit); "k2" must have been evicted (miss -> reload).
  const uint64_t hits_before = pf.stats().hits;
  const uint64_t misses_before = pf.stats().misses;
  auto s1_hit = pf.get("k1", st);
  CHECK(st.ok() && s1_hit.get() == s1.get());
  CHECK_EQ(pf.stats().hits, hits_before + 1);

  auto s2_reloaded = pf.get("k2", st);
  CHECK(st.ok() && bool(s2_reloaded));
  CHECK_EQ(pf.stats().misses, misses_before + 1);
  {
    std::lock_guard<std::mutex> lk(mu);
    CHECK_EQ(load_counts["k2"], 2);
  }

  // 4) evict_all clears cache.
  pf.evict_all();
  CHECK_EQ(pf.stats().cached_sources, size_t(0));

  // 5) Regression (HIGH #4/#5 + MED #10): evict_all() drains queued items, get() promotes queued paths
  // without head-of-line blocking, and null source with ok status reports kInternal (not kCancelled).
  {
    std::mutex qmu;
    std::condition_variable qcv;
    bool block_slow = true;
    bool slow_started = false;
    bool slow_finished = false;
    std::unordered_map<std::string, int> qcounts;

    gs::practice::SourceLoaderFn qloader = [&](const std::string& path,
                                               Status& out) -> std::shared_ptr<gs::practice::Source> {
      out = {};
      if (path == "null_src") {
        return nullptr;  // leaves out.ok() == true; invoke_loader must map this to kInternal
      }
      {
        std::unique_lock<std::mutex> lk(qmu);
        ++qcounts[path];
        if (path == "slow") {
          slow_started = true;
          qcv.notify_all();
          qcv.wait(lk, [&] { return !block_slow; });
          slow_finished = true;
          qcv.notify_all();
        }
      }
      return std::make_shared<DummySource>(path);
    };

    gs::practice::PrefetchLoader qpf(/*capacity=*/2, qloader);

    // Null source with ok status -> kInternal (never kCancelled when not stopped).
    Status st_null;
    auto s_null = qpf.get("null_src", st_null);
    CHECK(!s_null);
    CHECK(st_null.code == Code::kInternal);

    // Block worker on "slow", queue "q_promote", "q_cancel1", "q_cancel2".
    qpf.prefetch("slow");
    {
      std::unique_lock<std::mutex> lk(qmu);
      qcv.wait_for(lk, std::chrono::seconds(5), [&] { return slow_started; });
    }
    CHECK(slow_started);

    qpf.prefetch("q_promote");
    qpf.prefetch("q_cancel1");
    qpf.prefetch("q_cancel2");

    // get("q_promote") must promote and load immediately while "slow" is STILL blocked!
    Status st_prom;
    auto s_prom = qpf.get("q_promote", st_prom);
    CHECK(st_prom.ok() && bool(s_prom));
    CHECK(s_prom->spot_key() == "q_promote");

    // evict_all() drains queued items ("q_cancel1", "q_cancel2") and clears cache.
    qpf.evict_all();
    CHECK_EQ(qpf.stats().cached_sources, size_t(0));

    // Release "slow" and wait for it to finish.
    {
      std::lock_guard<std::mutex> lk(qmu);
      block_slow = false;
    }
    qcv.notify_all();
    {
      std::unique_lock<std::mutex> lk(qmu);
      qcv.wait_for(lk, std::chrono::seconds(5), [&] { return slow_finished; });
    }
    CHECK(slow_finished);

    // Give worker a brief moment to settle, then confirm drained items were never loaded and "slow" was not cached.
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    CHECK_EQ(qpf.stats().cached_sources, size_t(0));
    {
      std::lock_guard<std::mutex> lk(qmu);
      CHECK_EQ(qcounts["slow"], 1);
      CHECK_EQ(qcounts["q_promote"], 1);
      CHECK_EQ(qcounts["q_cancel1"], 0);
      CHECK_EQ(qcounts["q_cancel2"], 0);
    }
  }
}

TEST(api_tr2_trainer_store_persistence) {
  TempDir tmp("store");
  const fs::path river_file = tmp.path / "hu_river.isol";
  CHECK(solve_and_save(make_hu_river_spot(), "hu_postflop", R"({"backend":"cpu","isomorphism":false})", 20, river_file));

  // Generate 5 real PracticeHandRecords using practice_open_files.
  std::vector<PracticeHandRecord> orig_recs;
  {
    PracticeOptions opts;
    opts.mode = PracticeMode::kPostflopDrill;
    opts.hero_seat = 0;
    opts.seed = 9001;
    opts.score_aivat = true;
    opts.score_ev_loss = true;

    Status st;
    PracticeRef tbl(practice_open_files(river_file.string(), {}, opts, st));
    CHECK(st.ok() && bool(tbl));
    if (!tbl) return;
    play_hands_hero_solver(*tbl.p, 5, &orig_recs);
  }
  CHECK_EQ(orig_recs.size(), size_t(5));

  const fs::path db_path = tmp.path / "trainer.sqlite";
  double expected_actual = 0.0, expected_allin = 0.0, expected_aivat = 0.0, expected_ev_loss = 0.0;
  for (const auto& r : orig_recs) {
    expected_actual += r.score.actual_bb;
    expected_allin += r.score.allin_adj_bb;
    if (r.score.has_aivat) expected_aivat += r.score.aivat_bb;
    if (r.score.has_ev_loss) expected_ev_loss += r.score.total_ev_loss_bb;
  }

  // 1) Open, save sessions, append hands, update session metadata (must NOT cascade-delete hands!), then close.
  {
    Status st;
    TrainerStoreRef store(trainer_store_open(db_path.string(), st));
    CHECK(st.ok() && bool(store));
    if (!store) return;
    CHECK(store->db_path() == db_path.string());

    TrainerSessionMeta s1;
    s1.session_id = "sess-001";
    s1.created = "2026-12-14T10:00:00Z";
    s1.name = "Initial Session";
    s1.mode = PracticeMode::kPostflopDrill;
    s1.primary_path = river_file.string();
    s1.postflop_paths = {river_file.string()};
    s1.start_path = "-";
    s1.rotation = SeatRotation::kFixed;
    s1.hero_seat = 0;
    s1.seed = 9001;
    s1.feedback_mode = "practice";
    s1.flop_draw = FlopDrawMode::kNatural;
    CHECK(store->save_session(s1).ok());

    for (const auto& rec : orig_recs) {
      CHECK(store->append_hand(s1.session_id, rec).ok());
    }

    // Verify append_hand updated session running totals automatically before any second save_session call.
    {
      Status lst;
      const TrainerSessionMetaVec pre_rename = store->list_sessions(lst);
      CHECK(lst.ok());
      CHECK_EQ(pre_rename.size(), size_t(1));
      if (pre_rename.size() == 1) {
        CHECK_EQ(pre_rename[0].hands, uint64_t(5));
        CHECK_NEAR(pre_rename[0].actual_bb, expected_actual, 1e-6);
        CHECK_NEAR(pre_rename[0].allin_adj_bb, expected_allin, 1e-6);
        CHECK_NEAR(pre_rename[0].aivat_bb, expected_aivat, 1e-6);
        CHECK_NEAR(pre_rename[0].ev_loss_bb, expected_ev_loss, 1e-6);
      }
    }

    // Re-save s1 with updated name & totals to confirm ON CONFLICT DO UPDATE preserves child hands.
    s1.name = "Renamed Session";
    s1.hands = 5;
    s1.actual_bb = expected_actual;
    s1.allin_adj_bb = expected_allin;
    s1.aivat_bb = expected_aivat;
    s1.ev_loss_bb = expected_ev_loss;
    CHECK(store->save_session(s1).ok());

    // Save a newer session to test created DESC ordering.
    TrainerSessionMeta s2;
    s2.session_id = "sess-002";
    s2.created = "2026-12-14T12:00:00Z";
    s2.name = "Newer Session";
    s2.mode = PracticeMode::kPreflopDrill;
    s2.primary_path = "/tmp/other.isol";
    s2.feedback_mode = "play";
    CHECK(store->save_session(s2).ok());
  }

  // 2) Reopen database and verify full persistence, round-trip, exports, and cascading delete.
  {
    Status st;
    TrainerStoreRef store(trainer_store_open(db_path.string(), st));
    CHECK(st.ok() && bool(store));
    if (!store) return;

    const TrainerSessionMetaVec sessions = store->list_sessions(st);
    CHECK(st.ok());
    CHECK_EQ(sessions.size(), size_t(2));
    if (sessions.size() == 2) {
      CHECK(sessions[0].session_id == "sess-002");
      CHECK(sessions[1].session_id == "sess-001");
      CHECK(sessions[1].name == "Renamed Session");
      CHECK(sessions[1].mode == PracticeMode::kPostflopDrill);
      CHECK(sessions[1].primary_path == river_file.string());
      CHECK_EQ(sessions[1].postflop_paths.size(), size_t(1));
      CHECK(sessions[1].postflop_paths[0] == river_file.string());
      CHECK_EQ(sessions[1].hands, uint64_t(5));
      CHECK_NEAR(sessions[1].actual_bb, expected_actual, 1e-6);
      CHECK_NEAR(sessions[1].allin_adj_bb, expected_allin, 1e-6);
      CHECK_NEAR(sessions[1].aivat_bb, expected_aivat, 1e-6);
      CHECK_NEAR(sessions[1].ev_loss_bb, expected_ev_loss, 1e-6);
    }

    const PracticeHandRecordVec loaded = store->load_hands("sess-001", st);
    CHECK(st.ok());
    CHECK_EQ(loaded.size(), orig_recs.size());
    for (size_t i = 0; i < loaded.size() && i < orig_recs.size(); ++i) {
      const auto& a = orig_recs[i];
      const auto& b = loaded[i];
      CHECK_EQ(b.hand_index, a.hand_index);
      CHECK_EQ(b.seed, a.seed);
      CHECK(b.mode == a.mode);
      CHECK(b.start_path == a.start_path);
      CHECK_EQ(b.num_seats, a.num_seats);
      CHECK_EQ(b.hero_seat, a.hero_seat);
      CHECK_EQ(b.bb, a.bb);
      CHECK(b.seat_ids == a.seat_ids);
      CHECK(b.starting_stacks == a.starting_stacks);
      CHECK(b.blinds_and_antes == a.blinds_and_antes);
      CHECK(b.hole_combos == a.hole_combos);
      CHECK(b.board == a.board);
      CHECK(b.settlement_kind == a.settlement_kind);
      CHECK(b.pot_type == a.pot_type);
      CHECK_EQ(b.net_chips.size(), a.net_chips.size());
      for (size_t s = 0; s < b.net_chips.size() && s < a.net_chips.size(); ++s) {
        CHECK_NEAR(b.net_chips[s], a.net_chips[s], 1e-6);
      }
      CHECK_EQ(b.decisions.size(), a.decisions.size());
      for (size_t d = 0; d < b.decisions.size() && d < a.decisions.size(); ++d) {
        CHECK_EQ(b.decisions[d].street, a.decisions[d].street);
        CHECK_EQ(b.decisions[d].seat, a.decisions[d].seat);
        CHECK(b.decisions[d].is_hero == a.decisions[d].is_hero);
        CHECK(b.decisions[d].path == a.decisions[d].path);
        CHECK_EQ(b.decisions[d].chosen_index, a.decisions[d].chosen_index);
        CHECK(b.decisions[d].chosen_action.token == a.decisions[d].chosen_action.token);
        CHECK(b.decisions[d].chosen_action.bucket == a.decisions[d].chosen_action.bucket);
        CHECK_EQ(b.decisions[d].actions.size(), a.decisions[d].actions.size());
        for (size_t ai = 0; ai < b.decisions[d].actions.size() && ai < a.decisions[d].actions.size(); ++ai) {
          CHECK(b.decisions[d].actions[ai].bucket == a.decisions[d].actions[ai].bucket);
        }
        CHECK_EQ(b.decisions[d].probs.size(), a.decisions[d].probs.size());
        for (size_t p = 0; p < b.decisions[d].probs.size() && p < a.decisions[d].probs.size(); ++p) {
          CHECK_NEAR(b.decisions[d].probs[p], a.decisions[d].probs[p], 1e-6);
        }
      }
      CHECK_NEAR(b.score.actual_bb, a.score.actual_bb, 1e-6);
      CHECK_NEAR(b.score.allin_adj_bb, a.score.allin_adj_bb, 1e-6);
      CHECK(b.score.has_aivat == a.score.has_aivat);
      if (a.score.has_aivat) CHECK_NEAR(b.score.aivat_bb, a.score.aivat_bb, 1e-6);
      CHECK(b.score.has_ev_loss == a.score.has_ev_loss);
      if (a.score.has_ev_loss) CHECK_NEAR(b.score.total_ev_loss_bb, a.score.total_ev_loss_bb, 1e-6);
    }

    // Export JSONL and verify 5 valid gs.hand/1 lines.
    const fs::path jsonl_path = tmp.path / "out.jsonl";
    CHECK(store->export_jsonl("sess-001", jsonl_path.string()).ok());
    {
      std::ifstream ifs(jsonl_path);
      std::string line;
      int count = 0;
      while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        const json j = json::parse(line);
        CHECK(j.value("schema", "") == "gs.hand/1");
        CHECK_EQ(j.value("hand_index", uint64_t(999)), uint64_t(count));
        ++count;
      }
      CHECK_EQ(count, 5);
    }

    // Export HH and verify generic brand-free hand history format.
    const fs::path hh_path = tmp.path / "out.hh.txt";
    CHECK(store->export_hh("sess-001", hh_path.string()).ok());
    {
      std::ifstream ifs(hh_path);
      std::ostringstream oss;
      oss << ifs.rdbuf();
      const std::string text = oss.str();
      CHECK(text.find("Hand #1") != std::string::npos);
      CHECK(text.find("Hand #5") != std::string::npos);
      CHECK(text.find("Table 'Practice'") != std::string::npos);
      CHECK(text.find("*** SUMMARY ***") != std::string::npos);
    }

    // Export JSONL/HH for a missing session_id must return Code::kNotFound and not create files.
    const fs::path missing_jsonl = tmp.path / "missing.jsonl";
    const fs::path missing_hh = tmp.path / "missing.hh.txt";
    CHECK(store->export_jsonl("no-such-session", missing_jsonl.string()).code == Code::kNotFound);
    CHECK(store->export_hh("no-such-session", missing_hh.string()).code == Code::kNotFound);
    CHECK(!fs::exists(missing_jsonl));
    CHECK(!fs::exists(missing_hh));

    // Regression (HIGH #7 + MED #13):
    // 1) save_session with empty created preserves existing created timestamp on ON CONFLICT.
    // 2) append_hand with has_aivat == false accumulates actual_bb into sessions.aivat_bb (matching SessionAccumulator).
    {
      TrainerSessionMeta s_upd;
      s_upd.session_id = "sess-002";
      s_upd.created = "";  // empty: must preserve "2026-12-14T12:00:00Z"
      s_upd.name = "Updated Newer Session";
      s_upd.mode = PracticeMode::kPreflopDrill;
      s_upd.primary_path = "/tmp/other.isol";
      s_upd.feedback_mode = "play";
      CHECK(store->save_session(s_upd).ok());

      PracticeHandRecord no_aivat_rec = orig_recs.front();
      no_aivat_rec.hand_index = 0;
      no_aivat_rec.score.actual_bb = 3.5;
      no_aivat_rec.score.allin_adj_bb = 2.25;
      no_aivat_rec.score.has_aivat = false;
      no_aivat_rec.score.aivat_bb = 99.0;  // must be ignored since has_aivat == false
      CHECK(store->append_hand("sess-002", no_aivat_rec).ok());

      const PracticeHandRecordVec single_vec{no_aivat_rec};
      const PracticeSessionStats agg = practice_aggregate(single_vec);

      Status lst;
      const TrainerSessionMetaVec sess_after = store->list_sessions(lst);
      CHECK(lst.ok());
      bool found_s2 = false;
      for (const auto& sm : sess_after) {
        if (sm.session_id == "sess-002") {
          found_s2 = true;
          CHECK(sm.created == "2026-12-14T12:00:00Z");
          CHECK(sm.name == "Updated Newer Session");
          CHECK_EQ(sm.hands, uint64_t(1));
          CHECK_NEAR(sm.actual_bb, 3.5, 1e-6);
          CHECK_NEAR(sm.aivat_bb, 3.5, 1e-6);
          CHECK_NEAR(sm.aivat_bb, agg.aivat.total_bb, 1e-6);
        }
      }
      CHECK(found_s2);
    }

    // Delete sess-001 and verify ON DELETE CASCADE removes its hands.
    CHECK(store->delete_session("sess-001").ok());
    const TrainerSessionMetaVec after_del = store->list_sessions(st);
    CHECK(st.ok());
    CHECK_EQ(after_del.size(), size_t(1));
    CHECK(after_del[0].session_id == "sess-002");

    const PracticeHandRecordVec after_hands = store->load_hands("sess-001", st);
    CHECK(st.ok());
    CHECK(after_hands.empty());
  }

  // Confirm directly via SQLite that 0 orphaned hands remain in the hands table.
  sqlite3* raw_db = nullptr;
  CHECK_EQ(sqlite3_open_v2(db_path.c_str(), &raw_db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
  if (raw_db) {
    sqlite3_stmt* stmt = nullptr;
    CHECK_EQ(sqlite3_prepare_v2(raw_db, "SELECT count(*) FROM hands WHERE session_id = 'sess-001'", -1, &stmt, nullptr),
             SQLITE_OK);
    if (stmt) {
      CHECK_EQ(sqlite3_step(stmt), SQLITE_ROW);
      CHECK_EQ(sqlite3_column_int64(stmt, 0), int64_t(0));
      sqlite3_finalize(stmt);
    }
    sqlite3_close_v2(raw_db);
  }
}
