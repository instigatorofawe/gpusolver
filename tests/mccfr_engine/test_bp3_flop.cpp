// 3-way blueprint flop projection, suit-canonical 3-seat spot keys, Store indexing for mw3_postflop,
// mw3_postflop derived_from provenance, and sampled + exact 3-way blueprint flop evaluation.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "api/flop_eval.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "mccfr_engine/bp3_eval.hpp"
#include "mccfr_engine/preflop_backend.hpp"
#include "spot/spot.hpp"
#include "spot/spot_key.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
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
using StoreRef = Ref<Store, gs_api_store_release>;

Progress wait_for(Job& j, JobState s, double seconds = 300) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

fs::path scratch_dir(const std::string& sub) {
  const fs::path d = fs::temp_directory_path() / "gpusolver_bp3_tests" / sub;
  std::error_code ec;
  fs::remove_all(d, ec);
  fs::create_directories(d);
  return d;
}

json read_json_file(const fs::path& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

// Compact 3-handed blueprint spot with a coarse 3-way postflop tree and tight ranges so exact 3-way
// flop evaluation runs quickly in tests.
json tiny_blueprint3_spot(bool narrow_ranges = true, bool with_postflop = true, bool tiered_rake = false) {
  const fs::path ex = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "6max_100bb.ispot";
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  if (tiered_rake) {
    s["game"]["rake"] = {{"pct", 5},
                         {"cap", 200},
                         {"no_flop_no_drop", true},
                         {"cap_tiers",
                          {{"by", "saw_flop"},
                           {"tiers", json::array({{{"players_gte", 2}, {"cap", 50}}, {{"players_gte", 3}, {"cap", 90}}})}}}};
  }
  const std::vector<std::string> ids = {"SB", "BB", "BTN"};
  const std::vector<std::string> ranges = {"AA,KK,QQ,AKs", "QQ,JJ,TT,AQs", "JJ,TT,99,KQs"};
  s["seats"] = json::array();
  for (int i = 0; i < 3; ++i) {
    json seat = {{"id", ids[size_t(i)]}, {"stack", narrow_ranges ? 500 : 1200}};
    if (narrow_ranges) seat["range"] = ranges[size_t(i)];
    s["seats"].push_back(std::move(seat));
  }
  s["start"] = {{"street", "preflop"}};
  json pf = read_json_file(ex)["spot"]["tree"]["preflop"];
  json tree3 = {{"kind", "sizes"},
                {"syntax", "engine"},
                {"sizes",
                 {{"flop", {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}}},
                  {"turn", {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}}},
                  {"river", {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}}}}}};
  json postflop = json::array();
  if (with_postflop) {
    postflop.push_back({{"when", {{"players", 3}}}, {"tree", tree3}});
  }
  s["tree"] = {{"kind", "rules"}, {"max_postflop_players", 3}, {"preflop", pf}, {"postflop", postflop}};
  return s;
}

const std::string kBp3Opts =
    R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":7,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:4,4,4"},"buckets":{"flop":4,"turn":4,"river":4},)"
    R"("value_deals":512,"metric_deals":512,"showdown":"dealt"})";

// Finds the first 3-way flop root preflop path in a normalized blueprint spot.
std::string first_3way_root_path(const std::string& spot_json, int32_t* out_node = nullptr) {
  const gs::spot::CheckResult chk = gs::spot::check_preflop(spot_json);
  if (chk.first_error()) return {};
  const auto cr = gs::mccfr::rules::compile_json(chk.normalized_json);
  if (!cr.ok) return {};
  for (int32_t i = 0; i < int32_t(cr.tree.size()); ++i) {
    const auto& nd = cr.tree.node(i);
    if (nd.kind == gs::mccfr::rules::NodeKind::kFlopRoot && nd.live == 3) {
      if (out_node) *out_node = i;
      return cr.tree.path(i);
    }
  }
  return {};
}

bool build_and_run_bp3(JobRef& job, const std::string& spot_json, uint32_t rounds = 2) {
  Status cs;
  job.p = job_create("nlhe_mccfr", cs);
  if (!job) return false;
  if (!job->build(spot_json, {"nlhe_mccfr", 2, Performance::kBalanced, kBp3Opts}).ok()) return false;
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = rounds;
  job->go(t);
  return wait_for(*job.p, JobState::kFinished).state == JobState::kFinished;
}

std::vector<float> parse_weights(const std::string& text) {
  const RangeParse rp = parse_range(text);
  return std::vector<float>(rp.weights.begin(), rp.weights.end());
}

}  // namespace

TEST(bp3_postflop_root_spot_n_custom_tree) {
  // Project a 3-way root that has NO tree.postflop entry using custom tree_json, with tiered rake.
  const json raw = tiny_blueprint3_spot(/*narrow_ranges=*/false, /*with_postflop=*/false, /*tiered_rake=*/true);
  const gs::spot::CheckResult chk = gs::spot::check_preflop(raw.dump());
  CHECK(chk.ok());
  const auto cr = gs::mccfr::rules::compile_json(chk.normalized_json);
  CHECK(cr.ok);
  int32_t root3 = -1;
  for (int32_t i = 0; i < int32_t(cr.tree.size()); ++i) {
    const auto& nd = cr.tree.node(i);
    if (nd.kind == gs::mccfr::rules::NodeKind::kFlopRoot && nd.live == 3) {
      root3 = i;
      break;
    }
  }
  CHECK(root3 >= 0);
  if (root3 < 0) return;
  CHECK(cr.tree.node(root3).postflop < 0);

  // Without tree_json, projecting a root without a postflop entry must throw.
  bool threw = false;
  try {
    (void)gs::spot::postflop_root_spot_n(chk.normalized_json, cr.tree, root3, "QsJh2h");
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);

  // With custom tree_json and explicit 3 ranges, it succeeds and resolves the 3-player rake cap tier (90).
  const std::string custom_tree =
      R"({"kind":"sizes","syntax":"engine","sizes":{)"
      R"("flop":[{"role":"OOP","bet":"33%","raise":"a"},{"role":"IP","bet":"33%","raise":"a"}],)"
      R"("turn":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}],)"
      R"("river":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}]}})";
  const std::vector<std::string> ranges = {"AA,KK", "QQ,JJ", "TT,99"};
  const std::string projected =
      gs::spot::postflop_root_spot_n(chk.normalized_json, cr.tree, root3, "QsJh2h", &ranges, &custom_tree);
  const gs::spot::CheckResult mw = gs::spot::check_multiway(projected);
  CHECK(mw.ok() && mw.mw.has_value());
  if (!mw.ok() || !mw.mw) return;
  CHECK(mw.mw->players == 3);
  CHECK(mw.mw->pot == double(cr.tree.pot(root3)));
  CHECK(mw.mw->rake_pct == 5.0);
  CHECK(mw.mw->rake_cap.has_value() && *mw.mw->rake_cap == 90.0);
  const json pj = json::parse(mw.normalized_json);
  CHECK(pj["seats"].size() == 3);
  CHECK(!pj["game"]["rake"].contains("cap_tiers"));
}

TEST(bp3_spot_key_and_suit_map) {
  auto make_mw3_spot = [](const std::string& board, const std::array<std::string, 3>& ranges) {
    json s;
    s["schema"] = "gs.spot/2";
    s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
    s["seats"] = json::array({
        {{"id", "SB"}, {"stack", 500}, {"committed", 100}, {"range", ranges[0]}},
        {{"id", "BB"}, {"stack", 500}, {"committed", 100}, {"range", ranges[1]}},
        {{"id", "BTN"}, {"stack", 500}, {"committed", 100}, {"range", ranges[2]}},
    });
    s["start"] = {{"street", "flop"}, {"board", board}, {"pot", 300}};
    s["tree"] = json::parse(gs::spot::kCoarseThreeWayTree);
    return s.dump();
  };

  // Suit-isomorphic 3-way flops: QsJh2h <-> QdJc2c (spade<->diamond, heart<->club).
  const std::string s1 = make_mw3_spot("QsJh2h", {"AhKh,AA", "KhTh,KK", "AsKs,QQ"});
  const std::string s2 = make_mw3_spot("QdJc2c", {"AcKc,AA", "KcTc,KK", "AdKd,QQ"});
  // Different suit texture (monotone) -> must NOT match.
  const std::string s3 = make_mw3_spot("QsJs2s", {"AhKh,AA", "KhTh,KK", "AsKs,QQ"});

  const auto k1 = gs::spot::spot_key(s1);
  const auto k2 = gs::spot::spot_key(s2);
  const auto k3 = gs::spot::spot_key(s3);
  CHECK(k1.status.ok() && k2.status.ok() && k3.status.ok());
  CHECK(k1.spot_key.rfind("3:", 0) == 0);
  CHECK(k1.spot_key == k2.spot_key);
  CHECK(k1.spot_key != k3.spot_key);

  // check_multiway() must return the exact same suit-canonical key.
  const auto c1 = gs::spot::check_multiway(s1);
  const auto c2 = gs::spot::check_multiway(s2);
  CHECK(c1.ok() && c2.ok());
  CHECK(c1.spot_key == k1.spot_key && c2.spot_key == k2.spot_key);

  // Identical spot -> identity suit map.
  const SuitMap m_id = spot_suit_map(s1, s1);
  CHECK(m_id.status.ok() && m_id.map == (U8Vec{0, 1, 2, 3}));

  // Suit-isomorphic 3-seat spots -> valid suit permutation carrying s1's board & ranges onto s2.
  const SuitMap m12 = spot_suit_map(s1, s2);
  CHECK(m12.status.ok() && m12.map.size() == 4);
  if (m12.status.ok() && m12.map.size() == 4) {
    std::array<uint8_t, 4> perm{};
    std::copy(m12.map.begin(), m12.map.end(), perm.begin());
    const auto b1 = *gs::parse_cards("QsJh2h");
    const auto b2 = *gs::parse_cards("QdJc2c");
    gs::CardMask mapped = 0;
    for (gs::Card c : b1) mapped |= gs::card_bit(gs::make_card(gs::rank_of(c), perm[size_t(gs::suit_of(c))]));
    CHECK(mapped == gs::mask_of(b2));
  }

  // Non-isomorphic 3-seat spots -> kInvalidArgument.
  CHECK(spot_suit_map(s1, s3).status.code == Code::kInvalidArgument);
}

TEST(bp3_project_three_way_blueprint) {
  const json sp = tiny_blueprint3_spot(/*narrow_ranges=*/true);
  const std::string root_path = first_3way_root_path(sp.dump());
  CHECK(!root_path.empty());
  if (root_path.empty()) return;

  JobRef job;
  CHECK(build_and_run_bp3(job, sp.dump(), 2));
  if (!job) return;
  SolRef live(job->solution());
  CHECK(bool(live));

  const std::string flop_path = root_path + "/DQsJh2h";
  const Projection p = live->project(flop_path);
  if (!p.status.ok()) std::fprintf(stderr, "bp3 project: %s\n", p.status.message.c_str());
  CHECK(p.status.ok());
  if (!p.status.ok()) return;

  CHECK(p.root_path == flop_path);
  CHECK(p.projected_path == "-");
  CHECK(p.blueprint_tree);
  CHECK(p.seats == (I32Vec{0, 1, 2}));
  CHECK(p.seat_ids == (StringVec{"SB", "BB", "BTN"}));
  CHECK(p.combos.size() == 3);
  CHECK(p.spot_key.rfind("3:", 0) == 0);

  // Reaching ranges match NodeView::reach with board blockers stripped.
  NodeQuery nq;
  nq.path = root_path;
  nq.fields = kReach;
  nq.with_line = false;
  const NavResult fr = live->navigate(nq);
  CHECK(fr.status.ok() && fr.node.reach.size() == 3 * size_t(gs::kNumCombos));
  const gs::CardMask bm = gs::mask_of(*gs::parse_cards("QsJh2h"));
  const json ps = json::parse(p.spot_json);
  CHECK(ps["seats"].size() == 3);
  for (int k = 0; k < 3; ++k) {
    const auto w = parse_weights(ps["seats"][size_t(k)]["range"].get<std::string>());
    double sum = 0.0;
    int bad = 0;
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const float want = (gs::combo_mask(c) & bm) ? 0.f : fr.node.reach[size_t(k) * gs::kNumCombos + size_t(c)];
      if (std::abs(w[size_t(c)] - want) > 1e-6f) ++bad;
      sum += want;
    }
    CHECK(bad == 0);
    CHECK_NEAR(p.combos[size_t(k)], sum, 1e-5 * std::max(1.0, sum));
  }

  // derived_from provenance.
  const json df = json::parse(p.derived_from_json);
  CHECK(df["kind"] == "mw3_flop_projection");
  CHECK(df["path"] == flop_path && df["root"] == root_path && df["board"] == "QsJh2h");
  CHECK(df["seats"] == json({0, 1, 2}) && df["seat_ids"] == json({"SB", "BB", "BTN"}));
  CHECK(df["tree"] == "blueprint");
  CHECK(df["translation"]["prefix"] == flop_path && df["translation"]["suit_map"] == json({0, 1, 2, 3}));

  // Unsorted flop card order normalizes to identical spot.
  const Projection p_unsorted = live->project(root_path + "/D2hQsJh");
  CHECK(p_unsorted.status.ok() && p_unsorted.root_path == flop_path && p_unsorted.spot_json == p.spot_json);

  // Suffix on blueprint tree + round-trip path translation (exact and suit-isomorphic flop).
  const Projection p_sub = live->project(flop_path + "/X/X/X/D3c");
  CHECK(p_sub.status.ok() && p_sub.projected_path == "X/X/X/D3c");
  const PathTranslation pt = to_projected_path(p.derived_from_json, flop_path + "/X/X/X/D3c", {});
  CHECK(pt.status.ok() && pt.path == "X/X/X/D3c");
  const PathTranslation bp = to_blueprint_path(p.derived_from_json, pt.path, {});
  CHECK(bp.status.ok() && bp.path == flop_path + "/X/X/X/D3c");

  // Suit-isomorphic flop projection shares spot_key and produces valid suit_map (QdJc2c -> QsJh2h).
  const Projection p_iso = live->project(root_path + "/DQdJc2c");
  CHECK(p_iso.status.ok() && p_iso.spot_key == p.spot_key);
  const SuitMap sm = spot_suit_map(p_iso.spot_json, p.spot_json);
  CHECK(sm.status.ok() && sm.map.size() == 4);
  const PathTranslation pt_iso = to_projected_path(p_iso.derived_from_json, root_path + "/DQdJc2c/X/X/X/D3h", sm.map);
  CHECK(pt_iso.status.ok() && pt_iso.path == "X/X/X/D" + gs::card_string(gs::make_card(1, sm.map[2])));
  const PathTranslation bp_iso = to_blueprint_path(p_iso.derived_from_json, pt_iso.path, sm.map);
  CHECK(bp_iso.status.ok() && bp_iso.path == root_path + "/DQdJc2c/X/X/X/D3h");
  // Empty suit_map against p's derived_from automatically discovers the isomorphic flop permutation.
  const PathTranslation pt_auto = to_projected_path(p.derived_from_json, root_path + "/DQdJc2c/X/X/X/D3h", {});
  CHECK(pt_auto.status.ok());

  // Custom tree_json + suffix validation through projected_node_mw.
  ProjectQuery cq;
  cq.path = flop_path + "/X/X/X/D3c";
  cq.tree_json = R"({"kind":"sizes","syntax":"engine","sizes":{)"
                 R"("flop":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}],)"
                 R"("turn":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}],)"
                 R"("river":[{"role":"OOP","bet":"50%","raise":"a"},{"role":"IP","bet":"50%","raise":"a"}]}})";
  const Projection pc = live->project(cq);
  CHECK(pc.status.ok() && !pc.blueprint_tree && pc.projected_path == "X/X/X/D3c");
  CHECK(json::parse(pc.derived_from_json)["tree"] == "chosen");

  cq.path = flop_path + "/B9999";
  CHECK(live->project(cq).status.code == Code::kNotFound);
  cq.path = flop_path + "/bogus!";
  CHECK(live->project(cq).status.code == Code::kInvalidArgument);
  cq.path = flop_path + "/X/X/X/DQs";  // already on board
  CHECK(live->project(cq).status.code == Code::kNotFound);
}

TEST(bp3_mw3_derived_from_and_store_index) {
  const json sp = tiny_blueprint3_spot(/*narrow_ranges=*/true);
  const std::string root_path = first_3way_root_path(sp.dump());
  CHECK(!root_path.empty());
  if (root_path.empty()) return;

  JobRef bp_job;
  CHECK(build_and_run_bp3(bp_job, sp.dump(), 2));
  if (!bp_job) return;
  SolRef bp_sol(bp_job->solution());
  const Projection proj = bp_sol->project(root_path + "/DQsJh2h");
  CHECK(proj.status.ok());
  if (!proj.status.ok()) return;

  // Build mw3_postflop with derived_from in engine options.
  Status cs;
  JobRef mw_job(job_create("mw3_postflop", cs));
  CHECK(bool(mw_job));
  const json eopts = {{"isomorphism", true}, {"derived_from", json::parse(proj.derived_from_json)}};
  CHECK(mw_job->build(proj.spot_json, {"mw3_postflop", 2, Performance::kBalanced, eopts.dump()}).ok());
  const Progress ready = wait_for(*mw_job.p, JobState::kReady);
  if (ready.state != JobState::kReady) std::fprintf(stderr, "mw3 build failed: %s\n", ready.error.message.c_str());
  CHECK(ready.state == JobState::kReady);
  if (ready.state != JobState::kReady) return;

  // Live provenance carries derived_from at top level (not duplicated inside options).
  {
    SolRef live(mw_job->solution());
    const json prov = json::parse(live->provenance_json());
    CHECK(prov.contains("derived_from") && prov["derived_from"]["kind"] == "mw3_flop_projection");
    CHECK(!prov["options"].contains("derived_from"));
  }

  Targets t;
  t.target_metric = 0;
  t.max_iterations = 10;
  mw_job->go(t);
  CHECK(wait_for(*mw_job.p, JobState::kFinished).state == JobState::kFinished);

  // Save to library folder, reopen, and verify Store indexes it by suit-canonical spot_key.
  const fs::path lib = scratch_dir("store_mw3");
  const fs::path sol_file = lib / "proj3.isol";
  const SaveResult sr = mw_job->save(sol_file.string(), SaveMode::kStandard);
  CHECK(sr.status.ok());
  if (!sr.status.ok()) return;

  {
    Status os;
    SolRef opened(solution_open(sol_file.string(), kLoadDefault, os));
    CHECK(os.ok() && bool(opened));
    if (opened) {
      const json prov = json::parse(opened->provenance_json());
      CHECK(prov.contains("derived_from") && prov["derived_from"]["kind"] == "mw3_flop_projection");
      CHECK(prov["derived_from"]["path"] == proj.root_path);
    }
  }

  // Index in gs::api::Store and query by spot_key (both exact flop and suit-isomorphic flop).
  Status ss;
  StoreRef store(store_open(lib.string(), ss));
  CHECK(ss.ok() && bool(store));
  if (!store) return;
  const StoreScan scan = store->scan("");
  CHECK(scan.status.ok() && scan.added == 1 && scan.failed == 0);

  const Projection proj_iso = bp_sol->project(root_path + "/DQdJc2c");
  CHECK(proj_iso.status.ok() && proj_iso.spot_key == proj.spot_key);

  const json query = {{"schema", "gs.store.query/1"},
                      {"spot_key", proj_iso.spot_key},
                      {"include_missing", false},
                      {"include", json::array({"spot", "provenance"})},
                      {"limit", 10}};
  const json list = json::parse(store->list_json(query.dump()));
  CHECK(list.contains("records") && list["records"].is_array() && list["records"].size() == 1);
  if (list["records"].size() == 1) {
    const json& row = list["records"][0];
    CHECK(row["engine"] == "mw3_postflop");
    CHECK(row["exploitability_pct"].is_number() && std::isfinite(row["exploitability_pct"].get<double>()));
    CHECK(row["provenance"].contains("derived_from") && row["provenance"]["derived_from"]["kind"] == "mw3_flop_projection");
  }
}

TEST(bp3_sampled_and_exact_eval_three_way) {
  const json sp = tiny_blueprint3_spot(/*narrow_ranges=*/true);
  const std::string root_path = first_3way_root_path(sp.dump());
  CHECK(!root_path.empty());
  if (root_path.empty()) return;

  JobRef job;
  CHECK(build_and_run_bp3(job, sp.dump(), 2));
  if (!job) return;

  // Save blueprint so we can also test open_preflop_solution + evaluate_sampled_flop3 directly.
  const fs::path dir = scratch_dir("eval_bp3");
  const fs::path bp_file = dir / "bp3.isol";
  CHECK(job->save(bp_file.string(), SaveMode::kStandard).status.ok());

  const std::string flop_path = root_path + "/DQsJh2h";

  // (a) Sampled 3-way blueprint evaluator directly via evaluate_sampled_flop3.
  {
    Status st;
    auto backend = gs::mccfr_engine::open_preflop_solution(bp_file.string(), st);
    CHECK(st.ok() && backend != nullptr);
    if (!backend) return;
    ProjectQuery pq;
    pq.path = flop_path;
    const Projection proj = backend->project(pq);
    CHECK(proj.status.ok() && proj.seats.size() == 3);
    const auto pol = backend->abstract_policy(proj.root_path, st);
    CHECK(st.ok() && pol != nullptr && pol->players == 3);
    if (!pol) return;

    const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(proj.spot_json);
    const auto r1 = gs::mccfr::nlhe::evaluate_sampled_flop3(ms, *pol, {2048, 42});
    const auto r2 = gs::mccfr::nlhe::evaluate_sampled_flop3(ms, *pol, {2048, 42});
    CHECK(r1.deals == 2048 && r1.seed == 42 && r1.pot > 0.0);
    // Deterministic for fixed seed.
    CHECK(r1.nash_conv == r2.nash_conv && r1.value == r2.value);
    // Unraked 3-way EVs sum to starting pot.
    CHECK_NEAR(r1.value[0] + r1.value[1] + r1.value[2], r1.pot, 1e-6 * r1.pot);
    double sum_g = 0.0;
    for (int p = 0; p < 3; ++p) {
      CHECK(r1.gain[size_t(p)] >= 0.0);
      sum_g += r1.gain[size_t(p)];
    }
    CHECK_NEAR(r1.nash_conv, sum_g, 1e-9);
    CHECK_NEAR(r1.mean_gain_pct, r1.nash_conv_pct / 3.0, 1e-9);
  }

  // (b) Exact + sampled 3-way evaluation through Solution::evaluate_flop (live blueprint).
  SolRef live(job->solution());
  FlopEvalQuery eq;
  eq.path = flop_path;
  eq.target_pct = 1.0;
  eq.max_iterations = 20;
  eq.threads = 2;
  eq.isomorphism = true;  // synthetic:mod buckets are not suit-invariant; verify automatic fallback!
  eq.t2_sizes = "";

  const FlopEval ev = live->evaluate_flop(eq);
  if (!ev.status.ok()) std::fprintf(stderr, "bp3 evaluate_flop: %s\n", ev.status.message.c_str());
  CHECK(ev.status.ok());
  if (!ev.status.ok()) return;

  const json r = json::parse(ev.report_json);
  CHECK(r["schema"] == "gs.flop_eval/1");
  CHECK(r["projection"]["players"] == 3);
  CHECK(r["projection"]["seats"].size() == 3);
  CHECK(r["projection"]["hands"].size() == 3);
  // synthetic:mod:4,4,4 is not suit-invariant on QsJh2h (c/d are isomorphic suits for flop, but mod uses card index):
  // verify iso_bucket_mismatch_3p disabled isomorphism safely if mismatch detected.
  if (!r["projection"]["buckets_suit_invariant"].get<bool>()) {
    CHECK(!r["projection"]["isomorphism"].get<bool>());
    CHECK(r["projection"].contains("isomorphism_note"));
  }

  CHECK(r["exact"].is_object());
  const double pot = r["projection"]["pot"].get<double>();
  const auto& ex = r["exact"];
  CHECK(ex["iterations"].get<int>() >= 1);
  CHECK(ex["value"].size() == 3 && ex["br"].size() == 3 && ex["game_value"].size() == 3);
  CHECK_NEAR(ex["value"][0].get<double>() + ex["value"][1].get<double>() + ex["value"][2].get<double>(), pot,
             1e-4 * pot);
  CHECK_NEAR(ex["exploitability_pct"].get<double>(), ex["nash_conv_pct"].get<double>() / 3.0, 1e-9);

  CHECK(r["t1"].is_object());
  const auto& t1 = r["t1"];
  CHECK(t1["gain_pct"].size() == 3 && t1["value"].size() == 3 && t1["br"].size() == 3);
  double sum_gain_pct = 0.0;
  for (int p = 0; p < 3; ++p) {
    const double gp = t1["gain_pct"][size_t(p)].get<double>();
    CHECK(gp >= -1e-6);
    sum_gain_pct += gp;
  }
  CHECK_NEAR(t1["nash_conv_pct"].get<double>(), sum_gain_pct, 1e-5);
  CHECK_NEAR(t1["exploitability_pct"].get<double>(), t1["nash_conv_pct"].get<double>() / 3.0, 1e-9);
  CHECK_NEAR(t1["value"][0].get<double>() + t1["value"][1].get<double>() + t1["value"][2].get<double>(), pot,
             1e-4 * pot);
  CHECK(t1["l1"]["all"].get<double>() >= 0.0 && t1["l1"]["all"].get<double>() <= 2.0 + 1e-6);

  CHECK(r["t2"].is_null());
  CHECK(r["t3"]["seats"].size() == 3);
  for (const auto& s : r["t3"]["seats"]) {
    CHECK(std::isfinite(s["mean_diff_bb"].get<double>()));
    CHECK(std::isfinite(s["mean_abs_diff_bb"].get<double>()));
    CHECK(s["mean_abs_diff_bb"].get<double>() >= 0.0);
  }

  CHECK(r["sampled"].is_object());
  CHECK(r["sampled"]["deals"].get<uint64_t>() > 0);
  CHECK(r["sampled"]["gain_pct"].size() == 3);
  CHECK_NEAR(ev.exact_exploitability_pct, ex["exploitability_pct"].get<double>(), 1e-9);
  CHECK_NEAR(ev.blueprint_exploitability_pct, t1["exploitability_pct"].get<double>(), 1e-9);
}

TEST(bp3_policy_parity_bounds_and_store_fractional_chip_unit) {
  // (a) check_mw3_policy_parity rejects malformed/truncated AbstractRootPolicy with std::invalid_argument.
  const json sp = tiny_blueprint3_spot(/*narrow_ranges=*/true);
  const std::string root_path = first_3way_root_path(sp.dump());
  CHECK(!root_path.empty());
  if (root_path.empty()) return;

  JobRef job;
  CHECK(build_and_run_bp3(job, sp.dump(), 1));
  if (!job) return;
  const fs::path dir = scratch_dir("parity_bounds");
  const fs::path bp_file = dir / "bp3.isol";
  CHECK(job->save(bp_file.string(), SaveMode::kStandard).status.ok());

  Status st;
  auto backend = gs::mccfr_engine::open_preflop_solution(bp_file.string(), st);
  CHECK(st.ok() && backend != nullptr);
  if (!backend) return;
  const Projection proj = backend->project({root_path + "/DQsJh2h", ""});
  CHECK(proj.status.ok());
  const auto valid_pol = backend->abstract_policy(proj.root_path, st);
  CHECK(st.ok() && valid_pol != nullptr);
  if (!valid_pol) return;
  const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(proj.spot_json);
  const gs::spot::MultiwayTree tree(ms.tree);

  auto expects_invalid = [&](const gs::session::AbstractRootPolicy& bad) {
    bool threw = false;
    try {
      gs::mccfr::nlhe::check_mw3_policy_parity(tree, bad);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    return threw;
  };

  // Valid policy passes.
  CHECK(!expects_invalid(*valid_pol));

  // Wrong first.size().
  {
    auto bad = *valid_pol;
    bad.first.pop_back();
    CHECK(expects_invalid(bad));
  }
  // Sentinel offset (~uint64_t(0)) on a decision node (overflow-safe rejection).
  {
    auto bad = *valid_pol;
    bad.first[0] = ~uint64_t(0);
    CHECK(expects_invalid(bad));
  }
  // Truncated rows (missing 1 float).
  {
    auto bad = *valid_pol;
    CHECK(!bad.rows.empty());
    bad.rows.pop_back();
    CHECK(expects_invalid(bad));
  }
  // Zero buckets on a decision street.
  {
    auto bad = *valid_pol;
    bad.buckets[0] = 0;
    CHECK(expects_invalid(bad));
  }

  // (b) Store indexing of an mw3_postflop solution with fractional chip_unit (0.01, pot 7.50 -> 750 engine chips).
  json frac;
  frac["schema"] = "gs.spot/2";
  frac["game"] = {{"variant", "nlhe"}, {"chip_unit", 0.01}, {"bb", 1.0}, {"sb", 0.5}};
  frac["seats"] = json::array({
      {{"id", "SB"}, {"stack", 5.0}, {"committed", 2.5}, {"range", "AA,KK"}},
      {{"id", "BB"}, {"stack", 5.0}, {"committed", 2.5}, {"range", "QQ,JJ"}},
      {{"id", "BTN"}, {"stack", 5.0}, {"committed", 2.5}, {"range", "TT,99"}},
  });
  frac["start"] = {{"street", "flop"}, {"board", "QsJh2h"}, {"pot", 7.50}};
  frac["tree"] = {{"kind", "sizes"},
                  {"syntax", "engine"},
                  {"sizes",
                   {{"flop", {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}}},
                    {"turn", {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}}},
                    {"river", {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}}}}}};

  Status cs;
  JobRef mw(job_create("mw3_postflop", cs));
  CHECK(cs.ok() && bool(mw));
  CHECK(mw->build(frac.dump(), {"mw3_postflop", 2, Performance::kBalanced, R"({"isomorphism":true})"}).ok());
  CHECK(wait_for(*mw.p, JobState::kReady).state == JobState::kReady);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 4;
  mw->go(t);
  CHECK(wait_for(*mw.p, JobState::kFinished).state == JobState::kFinished);

  const fs::path lib = scratch_dir("store_mw3_frac");
  const fs::path sol_file = lib / "frac3.isol";
  CHECK(mw->save(sol_file.string(), SaveMode::kStandard).status.ok());

  Status ss;
  StoreRef store(store_open(lib.string(), ss));
  CHECK(ss.ok() && bool(store));
  if (!store) return;
  const StoreScan scan = store->scan("");
  CHECK(scan.status.ok() && scan.added == 1 && scan.failed == 0);

  const json q = {{"schema", "gs.store.query/1"}, {"include", json::array({"nodes"})}, {"limit", 10}};
  const json list = json::parse(store->list_json(q.dump()));
  CHECK(list["records"].size() == 1);
  if (list["records"].size() == 1) {
    const json& rec = list["records"][0];
    CHECK_NEAR(rec["pot"].get<double>(), 7.50, 1e-9);
    CHECK(rec["nodes"].is_array() && !rec["nodes"].empty());
    if (!rec["nodes"].empty()) {
      CHECK(rec["nodes"][0]["path"] == "-");
      CHECK_EQ(int64_t(std::llround(rec["nodes"][0]["pot"].get<double>())), int64_t(750));
    }
  }
}

TEST(bp3_eval_cross_check_iso_c16_and_oom) {
  // Build a controlled 3-way spot + suit-invariant bucket policy (pure rank-based bucketing):
  //  1. Cross-check evaluate_sampled_flop3() EVs against evaluate_flop_mw3() T1 exact lifted EVs.
  //  2. Verify board_buckets-only fallback (single_bucket == nullptr) matches single_bucket bitwise.
  //  3. Verify evaluate_flop_mw3() with suit-invariant buckets keeps isomorphism=true and matches isomorphism=false.
  //  4. Verify evaluate_flop_mw3() c16 selection (c16 <= avail < f32) and OOM sampled-only fallback (avail < c16).
  const json sp = tiny_blueprint3_spot(/*narrow_ranges=*/true);
  const std::string root_path = first_3way_root_path(sp.dump());
  CHECK(!root_path.empty());
  if (root_path.empty()) return;

  JobRef job;
  CHECK(build_and_run_bp3(job, sp.dump(), 2));
  if (!job) return;
  const fs::path dir = scratch_dir("eval_crosscheck");
  const fs::path bp_file = dir / "bp3.isol";
  CHECK(job->save(bp_file.string(), SaveMode::kStandard).status.ok());

  Status st;
  auto backend = gs::mccfr_engine::open_preflop_solution(bp_file.string(), st);
  CHECK(st.ok() && backend != nullptr);
  if (!backend) return;
  const Projection proj = backend->project({root_path + "/DQsJh2h", ""});
  CHECK(proj.status.ok());
  const auto base_pol = backend->abstract_policy(proj.root_path, st);
  CHECK(st.ok() && base_pol != nullptr);
  if (!base_pol) return;

  // Replace the synthetic:mod bucket callbacks with a purely rank-based (100% suit-invariant) bucket map.
  gs::session::AbstractRootPolicy inv_pol = *base_pol;
  const auto rank_bucket = [](int slot, gs::Hole h, const gs::Card* board) -> uint16_t {
    uint32_t acc = uint32_t(gs::rank_of(h.c1)) + uint32_t(gs::rank_of(h.c2));
    for (int i = 0; i < slot + 3; ++i) acc += uint32_t(gs::rank_of(board[i]));
    return uint16_t(acc % 4u);
  };
  inv_pol.fingerprint = "test:rank_invariant:4,4,4";
  inv_pol.single_bucket = rank_bucket;
  inv_pol.board_buckets = [rank_bucket](std::span<const gs::Card> board, std::span<uint16_t> out) {
    const int slot = int(board.size()) - 3;
    gs::CardMask bm = 0;
    for (gs::Card c : board) bm |= gs::card_bit(c);
    for (int c = 0; c < gs::kNumCombos; ++c) {
      out[size_t(c)] = (gs::combo_mask(c) & bm) ? uint16_t(0xFFFF) : rank_bucket(slot, gs::combo_hole(c), board.data());
    }
  };

  // (1) Evaluate exact with isomorphism=true and isomorphism=false; verify suit-invariant buckets keep iso=true
  //     and both produce matching exact and T1 lifted EVs / NashConv.
  FlopEvalQuery q_iso;
  q_iso.path = proj.root_path;
  q_iso.target_pct = 0.05;
  q_iso.max_iterations = 40;
  q_iso.threads = 2;
  q_iso.isomorphism = true;
  q_iso.t2_sizes = "";

  FlopEvalQuery q_noiso = q_iso;
  q_noiso.isomorphism = false;

  const FlopEval ev_iso = gs::api::detail::evaluate_flop_mw3(proj, inv_pol, q_iso);
  const FlopEval ev_noiso = gs::api::detail::evaluate_flop_mw3(proj, inv_pol, q_noiso);
  CHECK(ev_iso.status.ok() && ev_noiso.status.ok());

  const json r_iso = json::parse(ev_iso.report_json);
  const json r_noiso = json::parse(ev_noiso.report_json);
  CHECK(r_iso["projection"]["buckets_suit_invariant"] == true);
  CHECK(r_iso["projection"]["isomorphism"] == true);
  CHECK(!r_iso["projection"].contains("isomorphism_note"));
  CHECK(r_noiso["projection"]["isomorphism"] == false);

  const double pot = r_iso["projection"]["pot"].get<double>();
  for (int p = 0; p < 3; ++p) {
    CHECK_NEAR(r_iso["t1"]["value"][size_t(p)].get<double>(), r_noiso["t1"]["value"][size_t(p)].get<double>(),
               1e-3 * pot);
    CHECK_NEAR(r_iso["t1"]["br"][size_t(p)].get<double>(), r_noiso["t1"]["br"][size_t(p)].get<double>(), 1e-3 * pot);
    CHECK_NEAR(r_iso["exact"]["value"][size_t(p)].get<double>(), r_noiso["exact"]["value"][size_t(p)].get<double>(),
               1e-2 * pot);
  }
  CHECK_NEAR(r_iso["t1"]["nash_conv_pct"].get<double>(), r_noiso["t1"]["nash_conv_pct"].get<double>(), 1e-2);

  // (2) Cross-check evaluate_sampled_flop3() per-seat EVs against T1 exact lifted EVs, and test board_buckets-only
  //     fallback when single_bucket is empty.
  const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(proj.spot_json);
  const auto sr_fast = gs::mccfr::nlhe::evaluate_sampled_flop3(ms, inv_pol, {32768, 17});
  gs::session::AbstractRootPolicy bb_only_pol = inv_pol;
  bb_only_pol.single_bucket = nullptr;
  const auto sr_fallback = gs::mccfr::nlhe::evaluate_sampled_flop3(ms, bb_only_pol, {32768, 17});
  CHECK(sr_fast.value == sr_fallback.value);
  CHECK(sr_fast.best_response == sr_fallback.best_response);
  CHECK(sr_fast.nash_conv == sr_fallback.nash_conv);

  for (int p = 0; p < 3; ++p) {
    const double exact_t1_ev = r_iso["t1"]["value"][size_t(p)].get<double>();
    // Unbiased Monte Carlo EV over 32,768 deals matches exact T1 lifted EV closely.
    CHECK_NEAR(sr_fast.value[size_t(p)], exact_t1_ev, 0.025 * pot);
  }

  // (3) Controlled single-combo flop-decision-only spot (turn/river check down, 1 combo per seat, 1 bucket):
  //     the abstract game has identical information sets to the exact game, so sampled EVs, BR, and NashConv
  //     all cross-check against exact T1 EVs, BR, and NashConv.
  {
    json tiny;
    tiny["schema"] = "gs.spot/2";
    tiny["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
    tiny["seats"] = json::array({
        {{"id", "SB"}, {"stack", 200}, {"committed", 100}, {"range", "AsAh"}},
        {{"id", "BB"}, {"stack", 200}, {"committed", 100}, {"range", "KdKc"}},
        {{"id", "BTN"}, {"stack", 200}, {"committed", 100}, {"range", "TdTc"}},
    });
    tiny["start"] = {{"street", "flop"}, {"board", "QsJh2h"}, {"pot", 300}};
    tiny["tree"] = {{"kind", "sizes"},
                    {"syntax", "engine"},
                    {"sizes",
                     {{"flop", {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}}},
                      {"turn", json::array()},
                      {"river", json::array()}}}};
    const gs::spot::CheckResult chk = gs::spot::check_multiway(tiny.dump());
    CHECK(chk.ok() && chk.mw.has_value());
    const gs::spot::MultiwayTree mt(chk.mw->tree);

    // Uniform 1-bucket policy matching mt node-for-node.
    gs::session::AbstractRootPolicy u_pol;
    u_pol.players = 3;
    u_pol.buckets = {1, 1, 1};
    u_pol.fingerprint = "test:const1";
    u_pol.mw_nodes.resize(mt.size());
    u_pol.first.assign(mt.size(), ~uint64_t(0));
    for (uint32_t n = 0; n < mt.size(); ++n) {
      const auto& a = mt.node(n);
      auto& b = u_pol.mw_nodes[n];
      b.kind = a.kind;
      b.street = a.street;
      b.player = a.player;
      b.num_children = a.num_children;
      b.parent = a.parent;
      b.action = a.action;
      for (int s = 0; s < 3; ++s) b.commit[size_t(s)] = a.commit[size_t(s)];
      if (a.kind == gs::NodeKind::kDecision) {
        u_pol.first[n] = u_pol.rows.size();
        for (int k = 0; k < a.num_children; ++k) u_pol.rows.push_back(1.f / float(a.num_children));
      }
    }
    u_pol.single_bucket = [](int, gs::Hole, const gs::Card*) -> uint16_t { return 0; };
    u_pol.board_buckets = [](std::span<const gs::Card> board, std::span<uint16_t> out) {
      gs::CardMask bm = 0;
      for (gs::Card c : board) bm |= gs::card_bit(c);
      for (int c = 0; c < gs::kNumCombos; ++c) out[size_t(c)] = (gs::combo_mask(c) & bm) ? uint16_t(0xFFFF) : 0;
    };

    Projection p_ctrl;
    p_ctrl.spot_json = chk.normalized_json;
    p_ctrl.spot_key = chk.spot_key;
    p_ctrl.root_path = "-/DQsJh2h";
    p_ctrl.seats = {0, 1, 2};
    p_ctrl.seat_ids = {"SB", "BB", "BTN"};
    p_ctrl.combos = {1.0, 1.0, 1.0};
    p_ctrl.pot = 300;
    p_ctrl.stack = 200;
    p_ctrl.derived_from_json = R"({"kind":"mw3_flop_projection","path":"-/DQsJh2h"})";

    const auto s_ctrl = gs::mccfr::nlhe::evaluate_sampled_flop3(*chk.mw, u_pol, {32768, 99});
    FlopEvalQuery q_ctrl;
    q_ctrl.path = p_ctrl.root_path;
    q_ctrl.target_pct = 0.01;
    q_ctrl.max_iterations = 20;
    q_ctrl.threads = 2;
    q_ctrl.isomorphism = true;
    const FlopEval e_ctrl = gs::api::detail::evaluate_flop_mw3(p_ctrl, u_pol, q_ctrl, &s_ctrl);
    CHECK(e_ctrl.status.ok());
    const json r_ctrl = json::parse(e_ctrl.report_json);
    for (int p = 0; p < 3; ++p) {
      CHECK_NEAR(s_ctrl.value[size_t(p)], r_ctrl["t1"]["value"][size_t(p)].get<double>(), 0.025 * 300.0);
    }
    // Single-combo spot: sampled NashConv matches exact T1 NashConv closely (small upward finite-sample bias).
    CHECK_NEAR(s_ctrl.nash_conv_pct, r_ctrl["t1"]["nash_conv_pct"].get<double>(), 2.5);
    // Precomputed sampled result was reused directly without re-running.
    CHECK(r_ctrl["sampled"]["deals"] == 32768 && r_ctrl["sampled"]["seed"] == 99);
  }

  // (4) c16 selection when c16_bytes <= avail < f32_bytes, and OOM sampled-only fallback when avail < c16_bytes.
  const Estimate est_mw = estimate(proj.spot_json, {"mw3_postflop", 0, Performance::kBalanced, R"({"isomorphism":true})"});
  CHECK(est_mw.status.ok());
  const json est_d = json::parse(est_mw.details_json);
  const uint64_t f32_bytes = est_d["arena_f32_bytes"].get<uint64_t>() + est_d["rank_bytes"].get<uint64_t>();
  const uint64_t c16_bytes = est_d["arena_c16_bytes"].get<uint64_t>() + est_d["rank_bytes"].get<uint64_t>();
  CHECK(c16_bytes > 0 && c16_bytes < f32_bytes);

  const uint64_t mid_avail = c16_bytes + (f32_bytes - c16_bytes) / 2;
  const FlopEval ev_c16 = gs::api::detail::evaluate_flop_mw3(proj, inv_pol, q_iso, &sr_fast, mid_avail);
  CHECK(ev_c16.status.ok());
  const json r_c16 = json::parse(ev_c16.report_json);
  CHECK(r_c16["exact"].is_object());
  CHECK(r_c16["projection"]["compressed_16bit"] == true);
  for (int p = 0; p < 3; ++p) {
    CHECK_NEAR(r_c16["t1"]["value"][size_t(p)].get<double>(), r_iso["t1"]["value"][size_t(p)].get<double>(), 1e-2 * pot);
  }

  const FlopEval ev_oom = gs::api::detail::evaluate_flop_mw3(proj, inv_pol, q_iso, nullptr, /*avail=*/1);
  CHECK(ev_oom.status.ok());
  const json r_oom = json::parse(ev_oom.report_json);
  CHECK(r_oom["exact"].is_null());
  CHECK(r_oom["t1"].is_null());
  CHECK(r_oom["t3"].is_null());
  CHECK(r_oom["exact_skipped_reason"].is_string() &&
        r_oom["exact_skipped_reason"].get<std::string>().find("exceeding available") != std::string::npos);
  CHECK(r_oom["sampled"].is_object() && r_oom["sampled"]["deals"] == 16384);
  CHECK(r_oom["peak_memory_bytes"] == 0);
  CHECK(ev_oom.exact_exploitability_pct == 0.0);
  CHECK_NEAR(ev_oom.blueprint_exploitability_pct, r_oom["sampled"]["mean_gain_pct"].get<double>(), 1e-9);
}

TEST(bp3_project_edge_cases_and_tiered_rake) {
  // (a) Dead / board-blocked seat range via Solution::project() returns kInvalidArgument:
  //     seat 1 holds only QQ; on flop QsQhQd all 6 QQ combos touch the board -> 0 combos left.
  {
    json sp = tiny_blueprint3_spot(/*narrow_ranges=*/true);
    sp["seats"][1]["range"] = "QQ";
    const std::string root_path = first_3way_root_path(sp.dump());
    CHECK(!root_path.empty());
    JobRef job;
    CHECK(build_and_run_bp3(job, sp.dump(), 1));
    if (job) {
      SolRef live(job->solution());
      const Projection p = live->project(root_path + "/DQsQhQd");
      CHECK(p.status.code == Code::kInvalidArgument);
      CHECK(p.status.message.find("never reaches this flop") != std::string::npos);
    }
  }

  // (b) 3-way flop root with nd.postflop < 0 via Solution::project():
  //     kUnsupported without tree_json, succeeds with custom tree_json.
  {
    const json sp = tiny_blueprint3_spot(/*narrow_ranges=*/true, /*with_postflop=*/false);
    const std::string root_path = first_3way_root_path(sp.dump());
    CHECK(!root_path.empty());
    JobRef job;
    CHECK(build_and_run_bp3(job, sp.dump(), 1));
    if (job) {
      SolRef live(job->solution());
      const Projection p_no_tree = live->project(root_path + "/DQsJh2h");
      CHECK(p_no_tree.status.code == Code::kUnsupported);

      ProjectQuery cq;
      cq.path = root_path + "/DQsJh2h";
      cq.tree_json = R"({"kind":"sizes","syntax":"engine","sizes":{)"
                     R"("flop":[{"role":"OOP","bet":"a","raise":"a"},{"role":"IP","bet":"a","raise":"a"}],)"
                     R"("turn":[{"role":"OOP","bet":"a","raise":"a"},{"role":"IP","bet":"a","raise":"a"}],)"
                     R"("river":[{"role":"OOP","bet":"a","raise":"a"},{"role":"IP","bet":"a","raise":"a"}]}})";
      const Projection p_custom = live->project(cq);
      CHECK(p_custom.status.ok() && !p_custom.blueprint_tree && p_custom.seats.size() == 3);
      CHECK(json::parse(p_custom.derived_from_json)["tree"] == "chosen");
    }
  }

  // (c) 4-way flop root refusal (kUnsupported) via Solution::project().
  {
    const fs::path ex = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "6max_100bb.ispot";
    json s;
    s["schema"] = "gs.spot/2";
    s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
    s["seats"] = json::array({{{"id", "SB"}, {"stack", 500}},
                              {{"id", "BB"}, {"stack", 500}},
                              {{"id", "CO"}, {"stack", 500}},
                              {{"id", "BTN"}, {"stack", 500}}});
    s["start"] = {{"street", "preflop"}};
    s["tree"] = {{"kind", "rules"},
                 {"max_postflop_players", 4},
                 {"preflop", read_json_file(ex)["spot"]["tree"]["preflop"]},
                 {"postflop", json::array()}};
    const gs::spot::CheckResult chk = gs::spot::check_preflop(s.dump());
    CHECK(chk.ok());
    const auto cr = gs::mccfr::rules::compile_json(chk.normalized_json);
    CHECK(cr.ok);
    std::string root4;
    for (int32_t i = 0; i < int32_t(cr.tree.size()); ++i) {
      const auto& nd = cr.tree.node(i);
      if (nd.kind == gs::mccfr::rules::NodeKind::kFlopRoot && nd.live == 4) {
        root4 = cr.tree.path(i);
        break;
      }
    }
    CHECK(!root4.empty());
    if (!root4.empty()) {
      JobRef job;
      CHECK(build_and_run_bp3(job, s.dump(), 1));
      if (job) {
        SolRef live(job->solution());
        const Projection p4 = live->project(root4 + "/DQsJh2h");
        CHECK(p4.status.code == Code::kUnsupported);
      }
    }
  }

  // (d) Tiered rake end-to-end through Solution::project(), evaluate_sampled_flop3(), and evaluate_flop_mw3().
  {
    const json sp = tiny_blueprint3_spot(/*narrow_ranges=*/true, /*with_postflop=*/true, /*tiered_rake=*/true);
    const std::string root_path = first_3way_root_path(sp.dump());
    CHECK(!root_path.empty());
    JobRef job;
    CHECK(build_and_run_bp3(job, sp.dump(), 2));
    if (!job) return;
    SolRef live(job->solution());

    const std::string flop_path = root_path + "/DQsJh2h";
    const Projection proj = live->project(flop_path);
    CHECK(proj.status.ok());
    if (!proj.status.ok()) return;

    const json ps = json::parse(proj.spot_json);
    CHECK_NEAR(ps["game"]["rake"]["pct"].get<double>(), 5.0, 1e-9);
    CHECK_NEAR(ps["game"]["rake"]["cap"].get<double>(), 90.0, 1e-9);  // 3-player tier resolved
    CHECK(!ps["game"]["rake"].contains("cap_tiers"));

    const json df = json::parse(proj.derived_from_json);
    CHECK(df.contains("rake") && df["rake"].contains("cap_tiers"));

    FlopEvalQuery eq;
    eq.path = flop_path;
    eq.target_pct = 1.0;
    eq.max_iterations = 15;
    eq.threads = 2;
    eq.isomorphism = false;
    eq.t2_sizes = "";

    const FlopEval ev = live->evaluate_flop(eq);
    CHECK(ev.status.ok());
    if (!ev.status.ok()) return;
    const json r = json::parse(ev.report_json);
    const double pot = r["projection"]["pot"].get<double>();
    const double exact_sum = r["exact"]["value"][0].get<double>() + r["exact"]["value"][1].get<double>() +
                             r["exact"]["value"][2].get<double>();
    const double t1_sum =
        r["t1"]["value"][0].get<double>() + r["t1"]["value"][1].get<double>() + r["t1"]["value"][2].get<double>();
    const double sampled_sum = r["sampled"]["value"][0].get<double>() + r["sampled"]["value"][1].get<double>() +
                               r["sampled"]["value"][2].get<double>();
    CHECK(exact_sum < pot - 1.0);
    CHECK(t1_sum < pot - 1.0);
    CHECK(sampled_sum < pot - 1.0);
  }
}
