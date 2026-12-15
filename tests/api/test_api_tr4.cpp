// TR4 (docs/design/tr4.md):
// Lean saves (SaveMode::kLean) for hu_postflop and mw3_postflop, preset canonical flop subsets
// (25, 49, 95, 184, all), resumable FlopSetJob batch solving + Store family indexing, and
// blueprint-projected flop-set batch solving.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "../test_framework.hpp"
#include "gpusolver/api/canon.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/practice.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "practice/lean_reader.hpp"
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
using StoreRef = Ref<Store, gs_api_store_release>;
using PracticeRef = Ref<PracticeTable, gs_api_practice_release>;
using FlopSetRef = Ref<FlopSetJob, gs_api_flopset_release>;

struct TempDir {
  fs::path path;
  explicit TempDir(const std::string& tag) {
    static std::atomic<uint64_t> seq{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() /
           ("gs_tr4_" + tag + "_" + std::to_string(now) + "_" + std::to_string(++seq));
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

bool solve_and_save_modes(const std::string& spot_json, const char* engine_id, const std::string& engine_json,
                          uint32_t iterations, const fs::path& std_file, const fs::path& lean_file,
                          std::string* std_id_out = nullptr, std::string* lean_id_out = nullptr) {
  Status st;
  JobRef job(job_create(engine_id, st));
  if (!job || !st.ok()) return false;
  EngineOptions opts;
  opts.engine_id = engine_id;
  opts.threads = 2;
  opts.engine_json = engine_json;
  if (!job->build(spot_json, opts).ok()) return false;
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0.0;
  t.max_iterations = iterations;
  if (!job->go(t).ok()) return false;
  if (wait_for(*job.p, JobState::kFinished).state != JobState::kFinished) return false;

  const SaveResult sr_std = job->save(std_file.string(), SaveMode::kStandard);
  if (!sr_std.status.ok()) return false;
  if (std_id_out) *std_id_out = sr_std.solution_id;

  const SaveResult sr_lean = job->save(lean_file.string(), SaveMode::kLean);
  if (!sr_lean.status.ok()) return false;
  if (lean_id_out) *lean_id_out = sr_lean.solution_id;

  return true;
}

bool solve_and_save_one(const std::string& spot_json, const char* engine_id, const std::string& engine_json,
                        uint32_t iterations, const fs::path& out_file, SaveMode mode) {
  Status st;
  JobRef job(job_create(engine_id, st));
  if (!job || !st.ok()) return false;
  EngineOptions opts;
  opts.engine_id = engine_id;
  opts.threads = 2;
  opts.engine_json = engine_json;
  if (!job->build(spot_json, opts).ok()) return false;
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0.0;
  t.max_iterations = iterations;
  if (!job->go(t).ok()) return false;
  if (wait_for(*job.p, JobState::kFinished).state != JobState::kFinished) return false;
  return job->save(out_file.string(), mode).status.ok();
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

std::string make_tiny_hu_flop_spot(const std::string& board) {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"bb", 2}, {"chip_unit", 1}};
  s["start"] = {{"street", "flop"}, {"board", board}, {"pot", 40}};
  s["seats"] = json::array({
      {{"id", "BB"}, {"stack", 80}, {"range", "AA,KK"}},
      {{"id", "BTN"}, {"stack", 80}, {"range", "QQ,JJ"}},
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

std::string make_tiny_hu_blueprint_spot() {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  // Suit-symmetric compact ranges keep both blueprint training and projected exact solves very fast.
  s["seats"] = json::array({
      {{"id", "BB"}, {"stack", 1000}, {"range", "AA,KK,QQ,JJ,TT,99,88,JTs"}},
      {{"id", "SB"}, {"stack", 1000}, {"range", "AA,KK,QQ,JJ,TT,66,55,KQs"}},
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

std::string format_i32_cards(const I32Vec& cards) {
  std::string out;
  out.reserve(cards.size() * 2);
  for (int32_t c : cards) out += gs::card_string(gs::Card(c));
  return out;
}

FlopSubsetEntry make_custom_entry(const std::string& board, double weight) {
  FlopSubsetEntry e;
  e.board = board;
  e.weight = weight;
  const auto parsed = gs::parse_cards(board);
  CHECK(parsed.has_value() && parsed->size() == 3);
  if (parsed && parsed->size() == 3) {
    const I32Vec cv{int32_t((*parsed)[0]), int32_t((*parsed)[1]), int32_t((*parsed)[2])};
    const CanonicalBoard cb = canonicalize_board(cv);
    CHECK(cb.status.ok());
    e.flop_index = int32_t(cb.index);
  }
  return e;
}

void verify_lean_strategy_parity(Solution& std_sol, Solution& lean_sol, const gs::practice::Source& lean_src,
                                 const std::vector<std::string>& paths) {
  constexpr double kQuantTol = 1.0 / 255.0 + 1e-3;
  for (const std::string& path : paths) {
    NodeQuery nq;
    nq.path = path;
    nq.fields = kStrategy | kReach;
    nq.allow_stale_values = true;
    nq.with_line = false;
    const NodeView ref_nv = std_sol.node(nq);
    const NodeView lean_nv = lean_sol.node(nq);
    CHECK(ref_nv.status.ok());
    CHECK(lean_nv.status.ok());
    if (!ref_nv.status.ok() || !lean_nv.status.ok()) continue;
    CHECK(ref_nv.header.kind == NodeKind::kDecision);
    CHECK(lean_nv.header.kind == NodeKind::kDecision);
    CHECK_EQ(lean_nv.header.actions.size(), ref_nv.header.actions.size());

    const int32_t actor = ref_nv.header.actor;
    const size_t A = ref_nv.header.actions.size();
    const size_t N = size_t(kNumCombos);
    int checked = 0;

    for (int32_t c = 0; c < kNumCombos; ++c) {
      if (ref_nv.present[size_t(actor) * N + size_t(c)] == 0) continue;
      CHECK(lean_nv.present[size_t(actor) * N + size_t(c)] != 0);

      const gs::practice::SourceRow sr = lean_src.query_row(path, uint16_t(c), false);
      CHECK(sr.status.ok());
      CHECK(sr.present);
      CHECK_EQ(sr.probs.size(), A);

      double sum_sol = 0.0;
      double sum_src = 0.0;
      for (size_t a = 0; a < A; ++a) {
        const float p_std = ref_nv.strategy[a * N + size_t(c)];
        const float p_lean_sol = lean_nv.strategy[a * N + size_t(c)];
        CHECK_NEAR(p_lean_sol, p_std, kQuantTol);
        sum_sol += double(p_lean_sol);
        if (a < sr.probs.size()) {
          CHECK_NEAR(sr.probs[a], p_std, kQuantTol);
          CHECK_NEAR(sr.probs[a], p_lean_sol, 1e-5);
          sum_src += double(sr.probs[a]);
        }
      }
      CHECK_NEAR(sum_sol, 1.0, 1e-3);
      CHECK_NEAR(sum_src, 1.0, 1e-3);
      ++checked;
    }
    CHECK(checked > 0);
  }
}

void play_practice_hands(PracticeTable& tbl, int num_hands) {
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
  }
  CHECK_EQ(tbl.stats().hands, uint64_t(num_hands));
}

struct TextureDist {
  double rainbow = 0.0;
  double two_tone = 0.0;
  double monotone = 0.0;
  double unpaired = 0.0;
  double paired = 0.0;
  double trips = 0.0;
};

TextureDist measure_texture_dist(const FlopSubsetEntryVec& flops) {
  TextureDist d;
  for (const FlopSubsetEntry& e : flops) {
    const auto cards = gs::parse_cards(e.board);
    if (!cards || cards->size() != 3) continue;
    const I32Vec cv{int32_t((*cards)[0]), int32_t((*cards)[1]), int32_t((*cards)[2])};
    const BoardTexture tex = board_texture(cv);
    if (!tex.status.ok()) continue;
    switch (tex.suitedness) {
      case Suitedness::kRainbow: d.rainbow += e.weight; break;
      case Suitedness::kTwoTone: d.two_tone += e.weight; break;
      case Suitedness::kMonotone: d.monotone += e.weight; break;
      case Suitedness::kDoubleSuited:
      case Suitedness::kThreeFlush:
      case Suitedness::kFourFlush: break;
    }
    switch (tex.pairedness) {
      case Pairedness::kUnpaired: d.unpaired += e.weight; break;
      case Pairedness::kPaired: d.paired += e.weight; break;
      case Pairedness::kTrips: d.trips += e.weight; break;
      case Pairedness::kTwoPair:
      case Pairedness::kFullHouse:
      case Pairedness::kQuads: break;
    }
  }
  return d;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// 1. SaveMode::kLean for hu_postflop (turn) and mw3_postflop (river): file size, probe, full & lean open,
//    8-bit quantization accuracy, PracticeTable playback, and Store indexing with mode:lean search.

TEST(api_tr4_lean_save_hu_and_mw3) {
  TempDir tmp("lean_save");
  const fs::path hu_std = tmp.path / "hu_turn_std.isol";
  const fs::path hu_lean = tmp.path / "hu_turn_lean.isol";
  const fs::path mw3_std = tmp.path / "mw3_river_std.isol";
  const fs::path mw3_lean = tmp.path / "mw3_river_lean.isol";
  const fs::path lib_dir = tmp.path / "library";

  std::string hu_std_id, hu_lean_id, mw3_std_id, mw3_lean_id;
  CHECK(solve_and_save_modes(make_hu_turn_spot(), "hu_postflop", R"({"backend":"cpu","isomorphism":true})", 15,
                             hu_std, hu_lean, &hu_std_id, &hu_lean_id));
  CHECK(solve_and_save_modes(make_mw3_river_spot(), "mw3_postflop", R"({"isomorphism":true})", 15, mw3_std,
                             mw3_lean, &mw3_std_id, &mw3_lean_id));
  CHECK(!hu_std_id.empty() && !hu_lean_id.empty() && hu_std_id != hu_lean_id);
  CHECK(!mw3_std_id.empty() && !mw3_lean_id.empty() && mw3_std_id != mw3_lean_id);

  // File size check: lean must be strictly smaller than standard for both engines.
  CHECK(fs::exists(hu_std) && fs::exists(hu_lean));
  CHECK(fs::exists(mw3_std) && fs::exists(mw3_lean));
  CHECK(fs::file_size(hu_lean) < fs::file_size(hu_std));
  CHECK(fs::file_size(mw3_lean) < fs::file_size(mw3_std));

  // Probe checks.
  const SolutionProbe hu_pr = probe_solution(hu_lean.string());
  CHECK(hu_pr.status.ok());
  CHECK(hu_pr.save_mode == "lean");
  CHECK(!hu_pr.resumable);

  const SolutionProbe mw3_pr = probe_solution(mw3_lean.string());
  CHECK(mw3_pr.status.ok());
  CHECK(mw3_pr.save_mode == "lean");
  CHECK(!mw3_pr.resumable);

  // HU turn: solution_open + open_lean_source parity + practice_open_files playback.
  {
    Status st_std, st_lean, st_src;
    SolRef s_std(solution_open(hu_std.string(), kLoadBrowseOnly, st_std));
    SolRef s_lean(solution_open(hu_lean.string(), kLoadBrowseOnly, st_lean));
    auto lean_src = gs::practice::open_lean_source(hu_lean.string(), st_src);
    CHECK(st_std.ok() && bool(s_std));
    CHECK(st_lean.ok() && bool(s_lean));
    CHECK(st_src.ok() && bool(lean_src));
    if (s_std && s_lean && lean_src) {
      verify_lean_strategy_parity(*s_std.p, *s_lean.p, *lean_src, {"-", "X", "B20", "X/X/D9c", "X/X/D9d"});
    }

    PracticeOptions popts;
    popts.mode = PracticeMode::kPostflopDrill;
    popts.hero_seat = 0;
    popts.seed = 42;
    popts.score_aivat = true;
    popts.score_ev_loss = true;
    popts.aivat_samples = 16;
    Status st_pt;
    PracticeRef tbl(practice_open_files(hu_lean.string(), {}, popts, st_pt));
    CHECK(st_pt.ok() && bool(tbl));
    if (tbl) play_practice_hands(*tbl.p, 10);
  }

  // MW3 river: solution_open + open_lean_source parity + practice_open_files playback.
  {
    Status st_std, st_lean, st_src;
    SolRef s_std(solution_open(mw3_std.string(), kLoadBrowseOnly, st_std));
    SolRef s_lean(solution_open(mw3_lean.string(), kLoadBrowseOnly, st_lean));
    auto lean_src = gs::practice::open_lean_source(mw3_lean.string(), st_src);
    CHECK(st_std.ok() && bool(s_std));
    CHECK(st_lean.ok() && bool(s_lean));
    CHECK(st_src.ok() && bool(lean_src));
    if (s_std && s_lean && lean_src) {
      verify_lean_strategy_parity(*s_std.p, *s_lean.p, *lean_src, {"-", "X", "X/X", "B15"});
    }

    PracticeOptions popts;
    popts.mode = PracticeMode::kPostflopDrill;
    popts.hero_seat = 1;
    popts.seed = 77;
    popts.score_aivat = true;
    popts.score_ev_loss = true;
    popts.aivat_samples = 16;
    Status st_pt;
    PracticeRef tbl(practice_open_files(mw3_lean.string(), {}, popts, st_pt));
    CHECK(st_pt.ok() && bool(tbl));
    if (tbl) play_practice_hands(*tbl.p, 10);
  }

  // Store indexes lean files cleanly and matches mode:lean (and excludes mode:standard).
  {
    Status st;
    StoreRef store(store_open(lib_dir.string(), st));
    CHECK(st.ok() && bool(store));
    if (!store) return;

    CHECK(store->add_file(hu_std.string()).ok());
    CHECK(store->add_file(hu_lean.string()).ok());
    CHECK(store->add_file(mw3_std.string()).ok());
    CHECK(store->add_file(mw3_lean.string()).ok());

    const json lean_res = json::parse(store->list_json(R"({"schema":"gs.store.query/1","text":"mode:lean"})"));
    CHECK(lean_res["status"]["code"] == "ok");
    CHECK_EQ(lean_res["total"].get<int>(), 2);
    std::unordered_set<std::string> found_lean_ids;
    for (const auto& rec : lean_res["records"]) {
      CHECK(rec["save_mode"] == "lean");
      found_lean_ids.insert(rec["solution_id"].get<std::string>());
    }
    CHECK(found_lean_ids.count(hu_lean_id) == 1);
    CHECK(found_lean_ids.count(mw3_lean_id) == 1);

    const json std_res = json::parse(store->list_json(R"({"schema":"gs.store.query/1","text":"mode:standard"})"));
    CHECK(std_res["status"]["code"] == "ok");
    CHECK_EQ(std_res["total"].get<int>(), 2);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 2. Preset flop subsets: counts, Waugh canonicality, uniqueness, weight normalization, invalid ID error,
//    and texture distribution parity for 95 and 184 against the full 1,755-flop natural distribution.

TEST(api_tr4_flop_subset_presets) {
  const FlopSubsetPresetVec presets = flop_subset_presets();
  const std::vector<std::pair<std::string, int32_t>> expected = {
      {"25", 25}, {"49", 49}, {"95", 95}, {"184", 184}, {"all", 1755},
  };
  CHECK_EQ(presets.size(), expected.size());

  FlopSubsetPreset preset_95, preset_184, preset_all;

  for (size_t i = 0; i < expected.size() && i < presets.size(); ++i) {
    const std::string& exp_id = expected[i].first;
    const int32_t exp_count = expected[i].second;

    CHECK(presets[i].status.ok());
    CHECK(presets[i].id == exp_id);
    CHECK(!presets[i].label.empty());
    CHECK_EQ(presets[i].count, exp_count);
    CHECK_EQ(presets[i].flops.size(), size_t(exp_count));

    Status pst;
    const FlopSubsetPreset single = flop_subset_preset(exp_id, pst);
    CHECK(pst.ok());
    CHECK(single.status.ok());
    CHECK(single.id == exp_id);
    CHECK_EQ(single.count, exp_count);
    CHECK_EQ(single.flops.size(), size_t(exp_count));

    std::unordered_set<std::string> seen_boards;
    std::unordered_set<int32_t> seen_indices;
    double weight_sum = 0.0;

    for (const FlopSubsetEntry& e : single.flops) {
      CHECK_EQ(e.board.size(), size_t(6));
      CHECK(e.weight > 0.0 && std::isfinite(e.weight));
      weight_sum += e.weight;

      const auto cards = gs::parse_cards(e.board);
      CHECK(cards.has_value() && cards->size() == 3);
      if (cards && cards->size() == 3) {
        const I32Vec cv{int32_t((*cards)[0]), int32_t((*cards)[1]), int32_t((*cards)[2])};
        const CanonicalBoard cb = canonicalize_board(cv);
        CHECK(cb.status.ok());
        CHECK(format_i32_cards(cb.canonical) == e.board);
        CHECK_EQ(e.flop_index, int32_t(cb.index));
        CHECK(e.flop_index >= 0 && e.flop_index < kNumCanonicalFlops);
      }
      CHECK(seen_boards.insert(e.board).second);
      CHECK(seen_indices.insert(e.flop_index).second);
    }
    CHECK_NEAR(weight_sum, 1.0, 1e-6);

    if (exp_id == "95") preset_95 = single;
    if (exp_id == "184") preset_184 = single;
    if (exp_id == "all") preset_all = single;
  }

  // Unknown preset IDs must return Code::kInvalidArgument.
  {
    Status st_bad;
    const FlopSubsetPreset bad = flop_subset_preset("unknown_subset", st_bad);
    CHECK(st_bad.code == Code::kInvalidArgument);
    CHECK(bad.status.code == Code::kInvalidArgument);

    Status st_empty;
    const FlopSubsetPreset empty = flop_subset_preset("", st_empty);
    CHECK(st_empty.code == Code::kInvalidArgument);
    CHECK(empty.status.code == Code::kInvalidArgument);
  }

  // Verify "all" weights match natural 22,100 multiplicities and "95"/"184" match its texture distribution.
  for (const FlopSubsetEntry& e : preset_all.flops) {
    CHECK_NEAR(e.weight, double(flop_weight(e.flop_index)) / double(kNumRawFlops), 1e-9);
  }

  const TextureDist d_all = measure_texture_dist(preset_all.flops);
  const TextureDist d_95 = measure_texture_dist(preset_95.flops);
  const TextureDist d_184 = measure_texture_dist(preset_184.flops);

  constexpr double kTexTol = 0.05;
  CHECK_NEAR(d_95.rainbow, d_all.rainbow, kTexTol);
  CHECK_NEAR(d_95.two_tone, d_all.two_tone, kTexTol);
  CHECK_NEAR(d_95.monotone, d_all.monotone, kTexTol);
  CHECK_NEAR(d_95.unpaired, d_all.unpaired, kTexTol);
  CHECK_NEAR(d_95.paired, d_all.paired, kTexTol);

  CHECK_NEAR(d_184.rainbow, d_all.rainbow, kTexTol);
  CHECK_NEAR(d_184.two_tone, d_all.two_tone, kTexTol);
  CHECK_NEAR(d_184.monotone, d_all.monotone, kTexTol);
  CHECK_NEAR(d_184.unpaired, d_all.unpaired, kTexTol);
  CHECK_NEAR(d_184.paired, d_all.paired, kTexTol);
}

// ---------------------------------------------------------------------------------------------------------
// 3. FlopSetJob batch solving on a 3-flop custom subset with SaveMode::kLean, Store family grouping,
//    PracticeTable playback over the lean flop set, and incremental --resume after deleting one .isol.

TEST(api_tr4_flopset_batch_and_resume) {
  TempDir tmp("batch_resume");
  const fs::path out_dir = tmp.path / "batch";
  const fs::path lib_dir = tmp.path / "library";

  FlopSetRequest req;
  req.spot_json = make_tiny_hu_flop_spot("AsKd7c");
  req.subset_id = "custom";
  req.custom_flops = {
      make_custom_entry("AsKd7c", 1.0 / 3.0),
      make_custom_entry("QsJh2h", 1.0 / 3.0),
      make_custom_entry("9s6s3s", 1.0 / 3.0),
  };
  req.out_dir = out_dir.string();
  req.library_root = lib_dir.string();
  req.engine_id = "hu_postflop";
  req.engine_options.engine_id = "hu_postflop";
  req.engine_options.threads = 2;
  req.engine_options.engine_json = R"({"backend":"cpu","isomorphism":true})";
  req.targets.target_metric = 0.0;
  req.targets.max_iterations = 20;
  req.save_mode = SaveMode::kLean;
  req.resume = true;

  // Initial batch solve of all 3 flops.
  {
    Status st;
    FlopSetRef job(flopset_create(req, st));
    CHECK(st.ok() && bool(job));
    if (!job) return;

    CHECK(job->start().ok());
    const FlopSetProgress p = job->wait();
    CHECK(p.status.ok());
    CHECK(p.finished && !p.cancelled);
    CHECK_EQ(p.total, 3);
    CHECK_EQ(p.done, 3);
    CHECK_EQ(p.failed, 0);
    CHECK_EQ(p.skipped, 0);
    CHECK_EQ(p.items.size(), size_t(3));
    for (const FlopSetItem& item : p.items) {
      CHECK(item.state == FlopItemState::kDone);
      CHECK(!item.file.empty());
      CHECK(fs::exists(item.file));
    }
  }

  const fs::path f1 = out_dir / "AsKd7c.isol";
  const fs::path f2 = out_dir / "QsJh2h.isol";
  const fs::path f3 = out_dir / "9s6s3s.isol";
  CHECK(fs::exists(f1) && fs::exists(f2) && fs::exists(f3));
  CHECK(probe_solution(f1.string()).save_mode == "lean");
  CHECK(probe_solution(f2.string()).save_mode == "lean");
  CHECK(probe_solution(f3.string()).save_mode == "lean");

  // Manifest load check.
  {
    const FlopSetProgress m = flopset_load_manifest(out_dir.string());
    CHECK(m.status.ok());
    CHECK_EQ(m.total, 3);
    CHECK_EQ(m.done, 3);
    CHECK_EQ(m.failed, 0);
    CHECK_EQ(m.items.size(), size_t(3));
  }

  // Store::families_json() groups all 3 flops under 1 family with flops_covered == 3.
  {
    Status st;
    StoreRef store(store_open(lib_dir.string(), st));
    CHECK(st.ok() && bool(store));
    if (store) {
      const json fam_doc = json::parse(store->families_json());
      CHECK(fam_doc["status"]["code"] == "ok");
      CHECK(fam_doc["schema"] == "gs.store.families/1");
      CHECK_EQ(fam_doc["families"].size(), size_t(1));
      if (fam_doc["families"].size() == 1) {
        CHECK_EQ(fam_doc["families"][0]["flops_covered"].get<int>(), 3);
      }
    }
  }

  // practice_open_files plays 20 hands cleanly over the resulting lean 3-flop set.
  {
    PracticeOptions popts;
    popts.mode = PracticeMode::kPostflopDrill;
    popts.hero_seat = 0;
    popts.seed = 1234;
    popts.flop_draw = FlopDrawMode::kNatural;
    popts.score_aivat = true;
    popts.score_ev_loss = true;
    popts.aivat_samples = 16;

    Status st;
    PracticeRef tbl(practice_open_files(f1.string(), StringVec{f2.string(), f3.string()}, popts, st));
    CHECK(st.ok() && bool(tbl));
    if (tbl) play_practice_hands(*tbl.p, 20);
  }

  // Delete one .isol file (9s6s3s.isol) and resume: first 2 must be kSkipped, deleted 3rd re-solved to kDone.
  CHECK(fs::remove(f3));
  CHECK(!fs::exists(f3));

  {
    Status st;
    FlopSetRef job2(flopset_create(req, st));
    CHECK(st.ok() && bool(job2));
    if (!job2) return;

    CHECK(job2->start().ok());
    const FlopSetProgress p2 = job2->wait();
    CHECK(p2.status.ok());
    CHECK(p2.finished && !p2.cancelled);
    CHECK_EQ(p2.total, 3);
    CHECK_EQ(p2.failed, 0);
    CHECK_EQ(p2.skipped, 2);
    CHECK(p2.done == 1 || p2.done == 3);
    CHECK_EQ(p2.items.size(), size_t(3));
    if (p2.items.size() == 3) {
      CHECK(p2.items[0].board == "AsKd7c" && p2.items[0].state == FlopItemState::kSkipped);
      CHECK(p2.items[1].board == "QsJh2h" && p2.items[1].state == FlopItemState::kSkipped);
      CHECK(p2.items[2].board == "9s6s3s" && p2.items[2].state == FlopItemState::kDone);
    }
    CHECK(fs::exists(f3));
    CHECK(probe_solution(f3.string()).save_mode == "lean");
  }
}

// ---------------------------------------------------------------------------------------------------------
// 4. FlopSetJob from a blueprint (nlhe_mccfr) + preflop flop-root path ("C/X") over a 2-flop custom subset.

TEST(api_tr4_flopset_from_blueprint) {
  TempDir tmp("from_bp");
  const fs::path bp_file = tmp.path / "bp.isol";
  const fs::path out_dir = tmp.path / "bp_batch";

  const std::string bp_opts =
      R"({"mode":"deterministic","traversals_per_iteration":512,"batch":64,"seed":5,)"
      R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
      R"("value_deals":256,"metric_deals":256,"showdown":"dealt"})";
  CHECK(solve_and_save_one(make_tiny_hu_blueprint_spot(), "nlhe_mccfr", bp_opts, 2, bp_file, SaveMode::kStandard));
  CHECK(fs::exists(bp_file));

  FlopSetRequest req;
  req.blueprint_file = bp_file.string();
  req.blueprint_path = "C/X";
  req.subset_id = "custom";
  req.custom_flops = {
      make_custom_entry("AsKd7c", 0.5),
      make_custom_entry("QsJh2h", 0.5),
  };
  req.out_dir = out_dir.string();
  req.engine_id = "";  // auto-detects hu_postflop from 2-way projection
  req.engine_options.threads = 2;
  req.engine_options.engine_json = R"({"backend":"cpu","isomorphism":true})";
  req.targets.target_metric = 0.0;
  req.targets.max_iterations = 15;
  req.save_mode = SaveMode::kLean;
  req.resume = true;

  {
    Status st;
    FlopSetRef job(flopset_create(req, st));
    CHECK(st.ok() && bool(job));
    if (!job) return;

    CHECK(job->start().ok());
    const FlopSetProgress p = job->wait();
    CHECK(p.status.ok());
    CHECK(p.finished && !p.cancelled);
    CHECK_EQ(p.total, 2);
    CHECK_EQ(p.done, 2);
    CHECK_EQ(p.failed, 0);
    CHECK_EQ(p.items.size(), size_t(2));
    for (const FlopSetItem& item : p.items) {
      CHECK(item.state == FlopItemState::kDone);
      CHECK(!item.file.empty());
      CHECK(fs::exists(item.file));
      const SolutionProbe pr = probe_solution(item.file);
      CHECK(pr.status.ok());
      CHECK(pr.save_mode == "lean");
    }
  }

  const FlopSetProgress m = flopset_load_manifest(out_dir.string());
  CHECK(m.status.ok());
  CHECK_EQ(m.total, 2);
  CHECK_EQ(m.done, 2);
  CHECK_EQ(m.failed, 0);
}

// ---------------------------------------------------------------------------------------------------------
// 5. TR4 review regressions:
//    (a) Resume validation rejects mismatched spot/family_key, mismatched SaveMode, and corrupt manifests.
//    (b) engine_options persists in flopset.json across write/load.
//    (c) Blueprint-projected batch .isol files carry provenance.derived_from (and blueprint resume preserves
//        a deterministic family_key).
//    (d) Unsorted duplicate custom flops (AsKd7c vs KdAs7c) and mixed positive/zero weights are rejected;
//        positive custom weights normalize to 1.0 and cards are sorted descending.

TEST(api_tr4_review_regressions) {
  TempDir tmp("review_regressions");

  // (d) Unsorted duplicate flops, mixed weights, non-flop start.street, and positive weight normalization.
  {
    FlopSetRequest dup_req;
    dup_req.spot_json = make_tiny_hu_flop_spot("AsKd7c");
    dup_req.subset_id = "custom";
    dup_req.custom_flops = {
        make_custom_entry("AsKd7c", 1.0),
        make_custom_entry("KdAs7c", 1.0),
    };
    dup_req.out_dir = (tmp.path / "dup_flops").string();
    Status st;
    FlopSetRef job(flopset_create(dup_req, st));
    CHECK(!job);
    CHECK(st.code == Code::kInvalidArgument);
  }
  {
    FlopSetRequest mix_req;
    mix_req.spot_json = make_tiny_hu_flop_spot("AsKd7c");
    mix_req.subset_id = "custom";
    mix_req.custom_flops = {
        make_custom_entry("AsKd7c", 2.0),
        make_custom_entry("QsJh2h", 0.0),
    };
    mix_req.out_dir = (tmp.path / "mix_weights").string();
    Status st;
    FlopSetRef job(flopset_create(mix_req, st));
    CHECK(!job);
    CHECK(st.code == Code::kInvalidArgument);
  }
  {
    FlopSetRequest turn_req;
    turn_req.spot_json = make_hu_turn_spot();
    turn_req.subset_id = "custom";
    turn_req.custom_flops = {make_custom_entry("AsKd7c", 1.0)};
    turn_req.out_dir = (tmp.path / "turn_spot").string();
    Status st;
    FlopSetRef job(flopset_create(turn_req, st));
    CHECK(!job);
    CHECK(st.code == Code::kInvalidArgument);
  }
  {
    FlopSetRequest norm_req;
    norm_req.spot_json = make_tiny_hu_flop_spot("AsKd7c");
    norm_req.subset_id = "custom";
    norm_req.custom_flops = {
        make_custom_entry("7cAsKd", 2.0),
        make_custom_entry("2hQsJh", 6.0),
    };
    norm_req.out_dir = (tmp.path / "norm_weights").string();
    Status st;
    FlopSetRef job(flopset_create(norm_req, st));
    CHECK(st.ok() && bool(job));
    if (job) {
      const FlopSetProgress p = job->progress();
      CHECK_EQ(p.items.size(), size_t(2));
      if (p.items.size() == 2) {
        CHECK(p.items[0].board == "AsKd7c");
        CHECK(p.items[1].board == "QsJh2h");
        CHECK_NEAR(p.items[0].weight, 0.25, 1e-9);
        CHECK_NEAR(p.items[1].weight, 0.75, 1e-9);
        CHECK_NEAR(p.items[0].weight + p.items[1].weight, 1.0, 1e-9);
      }
    }
  }

  // (a) & (b) engine_options persistence in flopset.json + resume mismatch / corrupt manifest checks.
  const fs::path guard_dir = tmp.path / "resume_guard";
  FlopSetRequest req;
  req.spot_json = make_tiny_hu_flop_spot("AsKd7c");
  req.subset_id = "custom";
  req.custom_flops = {make_custom_entry("AsKd7c", 1.0)};
  req.out_dir = guard_dir.string();
  req.engine_id = "hu_postflop";
  req.engine_options.engine_id = "hu_postflop";
  req.engine_options.threads = 2;
  req.engine_options.perf = Performance::kMax;
  req.engine_options.engine_json = R"({"backend":"cpu","isomorphism":false})";
  req.targets.target_metric = 0.0;
  req.targets.max_iterations = 10;
  req.save_mode = SaveMode::kLean;
  req.resume = true;

  {
    Status st;
    FlopSetRef job(flopset_create(req, st));
    CHECK(st.ok() && bool(job));
    if (!job) return;
    CHECK(job->start().ok());
    const FlopSetProgress p = job->wait();
    CHECK(p.status.ok());
    CHECK(p.finished && !p.cancelled);
    CHECK_EQ(p.done, 1);
  }

  // (b) Verify engine_options persisted in flopset.json.
  {
    std::ifstream ifs(guard_dir / "flopset.json");
    CHECK(ifs.good());
    const json mf = json::parse(ifs);
    CHECK(mf.contains("engine_options") && mf["engine_options"].is_object());
    if (mf.contains("engine_options") && mf["engine_options"].is_object()) {
      const auto& eo = mf["engine_options"];
      CHECK(eo["engine_id"] == "hu_postflop");
      CHECK_EQ(eo["threads"].get<int32_t>(), 2);
      CHECK(eo["perf"] == "max");
      CHECK(eo["engine_json"] == R"({"backend":"cpu","isomorphism":false})");
    }
    CHECK(mf["finished"].get<bool>());
  }

  // (a1) Resuming into guard_dir with a different spot returns Code::kInvalidArgument.
  {
    FlopSetRequest diff_spot = req;
    json sp = json::parse(req.spot_json);
    sp["start"]["pot"] = 60;
    diff_spot.spot_json = sp.dump();
    diff_spot.resume = true;
    Status st;
    FlopSetRef job(flopset_create(diff_spot, st));
    CHECK(!job);
    CHECK(st.code == Code::kInvalidArgument);
  }

  // (a2) Resuming into guard_dir with a different SaveMode returns Code::kInvalidArgument.
  {
    FlopSetRequest diff_mode = req;
    diff_mode.save_mode = SaveMode::kStandard;
    diff_mode.resume = true;
    Status st;
    FlopSetRef job(flopset_create(diff_mode, st));
    CHECK(!job);
    CHECK(st.code == Code::kInvalidArgument);
  }

  // (a3) Resuming over a corrupt manifest returns its format error instead of silently proceeding.
  {
    const fs::path corrupt_dir = tmp.path / "corrupt_manifest";
    fs::create_directories(corrupt_dir);
    {
      std::ofstream ofs(corrupt_dir / "flopset.json", std::ios::binary | std::ios::trunc);
      ofs << "{not valid json";
    }
    FlopSetRequest corrupt_req = req;
    corrupt_req.out_dir = corrupt_dir.string();
    corrupt_req.resume = true;
    Status st;
    FlopSetRef job(flopset_create(corrupt_req, st));
    CHECK(!job);
    CHECK(st.code == Code::kFormat);
  }

  // (c) Blueprint-projected batch .isol files carry provenance.derived_from and keep a stable family_key on resume.
  {
    const fs::path bp_file = tmp.path / "bp_reg.isol";
    const fs::path bp_out = tmp.path / "bp_reg_batch";
    const std::string bp_opts =
        R"({"mode":"deterministic","traversals_per_iteration":512,"batch":64,"seed":5,)"
        R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
        R"("value_deals":256,"metric_deals":256,"showdown":"dealt"})";
    CHECK(solve_and_save_one(make_tiny_hu_blueprint_spot(), "nlhe_mccfr", bp_opts, 2, bp_file, SaveMode::kStandard));
    CHECK(fs::exists(bp_file));

    FlopSetRequest bp_req;
    bp_req.blueprint_file = bp_file.string();
    bp_req.blueprint_path = "C/X";
    bp_req.subset_id = "custom";
    bp_req.custom_flops = {make_custom_entry("AsKd7c", 1.0)};
    bp_req.out_dir = bp_out.string();
    bp_req.engine_id = "";
    bp_req.engine_options.threads = 2;
    bp_req.engine_options.engine_json = R"({"backend":"cpu","isomorphism":true})";
    bp_req.targets.target_metric = 0.0;
    bp_req.targets.max_iterations = 10;
    bp_req.save_mode = SaveMode::kLean;
    bp_req.resume = true;

    std::string first_family_key;
    {
      Status st;
      FlopSetRef job(flopset_create(bp_req, st));
      CHECK(st.ok() && bool(job));
      if (!job) return;
      CHECK(job->start().ok());
      const FlopSetProgress p = job->wait();
      CHECK(p.status.ok());
      CHECK(p.finished && !p.cancelled);
      CHECK_EQ(p.done, 1);
      first_family_key = p.family_key;
      CHECK(!first_family_key.empty());

      const fs::path solved = bp_out / "AsKd7c.isol";
      CHECK(fs::exists(solved));
      const SolutionProbe pr = probe_solution(solved.string());
      CHECK(pr.status.ok());
      const json hdr = json::parse(pr.header_json);
      CHECK(hdr.contains("provenance") && hdr["provenance"].is_object());
      CHECK(hdr["provenance"].contains("derived_from") && hdr["provenance"]["derived_from"].is_object());
      if (hdr.contains("provenance") && hdr["provenance"].contains("derived_from") &&
          hdr["provenance"]["derived_from"].is_object()) {
        CHECK(hdr["provenance"]["derived_from"]["path"] == "C/X/DAsKd7c");
      }

      Status open_st;
      SolRef sol(solution_open(solved.string(), kLoadBrowseOnly, open_st));
      CHECK(open_st.ok() && bool(sol));
      if (sol) {
        const json prov = json::parse(sol->provenance_json());
        CHECK(prov.contains("derived_from") && prov["derived_from"].is_object());
        if (prov.contains("derived_from") && prov["derived_from"].is_object()) {
          CHECK(prov["derived_from"]["path"] == "C/X/DAsKd7c");
        }
      }
    }

    // Resuming the same blueprint batch succeeds with the exact same stable family_key and skips the done flop.
    {
      Status st;
      FlopSetRef job2(flopset_create(bp_req, st));
      CHECK(st.ok() && bool(job2));
      if (job2) {
        const FlopSetProgress p2 = job2->progress();
        CHECK(p2.family_key == first_family_key);
        CHECK_EQ(p2.skipped, 1);
      }
    }
  }
}
