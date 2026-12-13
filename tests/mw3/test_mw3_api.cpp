// Phase 2 integration tests for the gs::api "mw3_postflop" engine and MC14 FlopGame exact cross-check.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/mw3/solver.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/gsol.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/flop_game.hpp"
#include "spot/multiway_tree.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace {

using nlohmann::json;
namespace nlhe = gs::mccfr::nlhe;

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

using JobRef = Ref<gs::api::Job, gs_api_job_release>;
using SolRef = Ref<gs::api::Solution, gs_api_solution_release>;

json make_mw3_spot_json(const std::string& board, int pot, std::array<int, 3> stacks,
                        std::array<std::string, 3> ranges, const std::string& bet = "50%",
                        const std::string& raise = "a") {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"bb", 10}, {"chip_unit", 1}};
  constexpr std::array<const char*, 3> kIds = {"SB", "BB", "BTN"};
  s["seats"] = json::array();
  for (int i = 0; i < 3; ++i) {
    s["seats"].push_back({
        {"id", kIds[static_cast<size_t>(i)]},
        {"stack", stacks[static_cast<size_t>(i)]},
        {"range", ranges[static_cast<size_t>(i)]},
    });
  }
  const size_t ncards = board.size() / 2;
  const char* street_str = (ncards == 3) ? "flop" : (ncards == 4 ? "turn" : "river");
  s["start"] = {{"street", street_str}, {"board", board}, {"pot", pot}};
  json t = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"}) {
    t["sizes"][st] = {
        {{"role", "OOP"}, {"bet", bet}, {"raise", raise}},
        {{"role", "MID"}, {"bet", bet}, {"raise", raise}},
        {{"role", "IP"}, {"bet", bet}, {"raise", raise}},
    };
  }
  s["tree"] = t;
  return s;
}

gs::api::Progress wait_for(gs::api::Job& job, gs::api::JobState target, double timeout_s = 120.0) {
  const auto t0 = std::chrono::steady_clock::now();
  gs::api::Progress p;
  for (;;) {
    p = job.progress(0);
    if (p.state == target || p.state == gs::api::JobState::kFailed) return p;
    const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (dt > timeout_s) {
      std::fprintf(stderr, "  mw3 wait_for(%d) timed out in state %d, phase='%s', iter=%u\n", static_cast<int>(target),
                   static_cast<int>(p.state), p.phase.c_str(), p.iteration);
      return p;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

const gs::api::Metric* find_metric(const gs::api::MetricVec& metrics, std::string_view id) {
  for (const gs::api::Metric& m : metrics) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

gs::api::NavResult nav_at(gs::api::Solution& sol, const std::string& path,
                          uint32_t fields = gs::api::kStrategy | gs::api::kReach) {
  gs::api::NodeQuery q;
  q.path = path;
  q.fields = fields;
  q.with_line = true;
  return sol.navigate(q);
}

void check_node_view_valid(const gs::api::NodeView& v, size_t expected_board_cards) {
  CHECK(v.status.ok());
  if (!v.status.ok()) return;
  CHECK_EQ(v.seats.size(), size_t{3});
  CHECK(!v.flags.abstracted);
  CHECK_EQ(v.flags.pot_players, 3);
  CHECK_EQ(v.header.board.size(), expected_board_cards);

  const size_t N = static_cast<size_t>(gs::api::kNumCombos);
  CHECK_EQ(v.present.size(), 3 * N);
  CHECK_EQ(v.reach.size(), 3 * N);
  for (size_t s = 0; s < 3; ++s) {
    for (size_t c = 0; c < N; ++c) {
      const size_t idx = s * N + c;
      if (v.present[idx]) {
        CHECK(std::isfinite(v.reach[idx]) && v.reach[idx] >= 0.0f);
      } else {
        CHECK_EQ(v.reach[idx], 0.0f);
      }
    }
  }

  if (v.header.kind == gs::api::NodeKind::kDecision) {
    const size_t A = v.header.actions.size();
    CHECK(A >= 2);
    CHECK(v.header.actor >= 0 && v.header.actor < 3);
    CHECK_EQ(v.strategy.size(), A * N);
    const size_t actor = static_cast<size_t>(v.header.actor);
    int live_combos = 0;
    for (size_t c = 0; c < N; ++c) {
      if (!v.present[actor * N + c]) continue;
      ++live_combos;
      double sum = 0.0;
      for (size_t a = 0; a < A; ++a) {
        const float p = v.strategy[a * N + c];
        CHECK(std::isfinite(p) && p >= -1e-5f && p <= 1.0f + 1e-5f);
        sum += static_cast<double>(p);
      }
      CHECK_NEAR(sum, 1.0, 1e-4);
    }
    CHECK(live_combos > 0);
  }
}

std::filesystem::path scratch_file(const std::string& name) {
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "gpusolver_mw3_api_tests";
  std::filesystem::create_directories(dir);
  return dir / name;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// 1. Registry entry, f32 vs c16 estimate, and invalid engine_json rejection.

TEST(mw3_api_registry_and_estimate) {
  using namespace gs::api;

  // Check "mw3_postflop" is registered in gs::api::engines().
  const EngineInfoVec list = engines();
  const EngineInfo* mw3 = nullptr;
  for (const EngineInfo& e : list) {
    if (e.id == "mw3_postflop") {
      mw3 = &e;
      break;
    }
  }
  CHECK(mw3 != nullptr);
  if (mw3) {
    CHECK(mw3->caps.multiway);
    CHECK_EQ(mw3->caps.max_seats, 3);
    CHECK(mw3->caps.exact_values);
    CHECK(mw3->caps.exploitability);
    CHECK(!mw3->caps.card_abstraction);
    CHECK(!mw3->caps.sampled);
    CHECK((mw3->caps.save_modes & (1u << static_cast<uint32_t>(SaveMode::kStandard))) != 0u);
    CHECK(!mw3->primary_metric.empty());
    CHECK(!mw3->metrics.empty());
    CHECK(!mw3->options_schema_json.empty());
    const json schema = json::parse(mw3->options_schema_json);
    CHECK(schema.is_object());
  }

  // Turn spot with enough hands/boards that c16 estimate is strictly smaller than f32 estimate.
  const std::string spot =
      make_mw3_spot_json("Ks7s2s5h", 100, {200, 200, 200},
                         {"AA,QQ,JJ,AQs,QJs,JTs", "JJ,TT,99,AJs,KQs,T9s", "KK,TT,99,AKs,AQs,98s"})
          .dump();

  const Estimate f32_est = estimate(spot, {"mw3_postflop", 0, Performance::kBalanced, ""});
  const Estimate c16_est =
      estimate(spot, {"mw3_postflop", 0, Performance::kBalanced, R"({"compressed_16bit":true})"});

  if (!f32_est.status.ok()) std::fprintf(stderr, "f32 estimate: %s\n", f32_est.status.message.c_str());
  if (!c16_est.status.ok()) std::fprintf(stderr, "c16 estimate: %s\n", c16_est.status.message.c_str());

  CHECK(f32_est.status.ok());
  CHECK(c16_est.status.ok());
  CHECK(!f32_est.streets.empty());
  CHECK(!c16_est.streets.empty());
  CHECK(f32_est.bytes > 0);
  CHECK(c16_est.bytes > 0);
  CHECK(c16_est.bytes < f32_est.bytes);

  // Bad engine option JSON must return Code::kInvalidArgument.
  for (const std::string& bad :
       {std::string("{bad json"), std::string(R"({"unknown_option":true})"),
        std::string(R"({"compressed_16bit":"yes"})"), std::string(R"({"isomorphism":123})")}) {
    const Estimate e = estimate(spot, {"mw3_postflop", 0, Performance::kBalanced, bad});
    CHECK_EQ(static_cast<int>(e.status.code), static_cast<int>(Code::kInvalidArgument));
  }
}

// ---------------------------------------------------------------------------------------------------------
// 2. Memory preflight check: fails with kOutOfMemory when over budget, succeeds when memory_check is false.

TEST(mw3_api_memory_check) {
  using namespace gs::api;

  const std::string spot =
      make_mw3_spot_json("QsJh2h7c4d", 100, {200, 200, 200},
                         {"AA,QQ,AQs,QJs,JTs", "KK,JJ,AJs,KQs,T9s", "TT,99,AKs,QTs,98s"})
          .dump();

  // Default memory_check=true with tiny simulated RAM -> fails with kOutOfMemory.
  {
    Status cs;
    JobRef job(job_create("mw3_postflop", cs));
    CHECK(cs.ok() && bool(job));
    if (!job) return;
    const Status bs = job->build(spot, {"mw3_postflop", 2, Performance::kBalanced, R"({"_test_available_bytes":1024})"});
    CHECK(bs.ok());
    const Progress p = wait_for(*job.p, JobState::kReady);
    CHECK_EQ(static_cast<int>(p.state), static_cast<int>(JobState::kFailed));
    CHECK_EQ(static_cast<int>(p.error.code), static_cast<int>(Code::kOutOfMemory));
  }

  // memory_check=false bypasses the RAM guard and builds cleanly.
  {
    Status cs;
    JobRef job(job_create("mw3_postflop", cs));
    CHECK(cs.ok() && bool(job));
    if (!job) return;
    const Status bs = job->build(
        spot, {"mw3_postflop", 2, Performance::kBalanced, R"({"memory_check":false,"_test_available_bytes":1024})"});
    CHECK(bs.ok());
    const Progress p = wait_for(*job.p, JobState::kReady);
    if (p.state != JobState::kReady) {
      std::fprintf(stderr, "memory_check=false build failed: %s\n", p.error.message.c_str());
    }
    CHECK_EQ(static_cast<int>(p.state), static_cast<int>(JobState::kReady));
  }
}

// ---------------------------------------------------------------------------------------------------------
// 3. Full API lifecycle (build -> go -> metrics -> navigate/line/node/chance -> save -> solution_open)
//    on BOTH a river spot and an isomorphic turn spot.

TEST(mw3_api_solve_query_save_reopen) {
  using namespace gs::api;

  // ---- (a) River spot ----
  {
    const std::string spot =
        make_mw3_spot_json("QsJh2h7c4d", 100, {200, 200, 200},
                           {"QQ-88,AQs,KQs,QJs,JTs,A5s", "JJ-77,AJs,KJs,QJs,T9s,98s", "AA-TT,AKs,AQs,AJs,KQs,T9s"})
            .dump();

    Status cs;
    JobRef job(job_create("mw3_postflop", cs));
    CHECK(cs.ok() && bool(job));
    if (!job) return;

    CHECK(job->build(spot, {"mw3_postflop", 2, Performance::kBalanced, ""}).ok());
    const Progress pr = wait_for(*job.p, JobState::kReady);
    CHECK_EQ(static_cast<int>(pr.state), static_cast<int>(JobState::kReady));
    if (pr.state != JobState::kReady) return;

    Targets targets;
    targets.target_metric = 0.0;
    targets.max_iterations = 80;
    CHECK(job->go(targets).ok());
    const Progress pf = wait_for(*job.p, JobState::kFinished);
    if (pf.state != JobState::kFinished) {
      std::fprintf(stderr, "river go failed: %s\n", pf.error.message.c_str());
    }
    CHECK_EQ(static_cast<int>(pf.state), static_cast<int>(JobState::kFinished));
    if (pf.state != JobState::kFinished) return;

    const Metric* expl = find_metric(pf.metrics, "exploitability_pct");
    const Metric* nash = find_metric(pf.metrics, "nash_conv_pct");
    const Metric* ev0 = find_metric(pf.metrics, "ev_seat0");
    const Metric* ev1 = find_metric(pf.metrics, "ev_seat1");
    const Metric* ev2 = find_metric(pf.metrics, "ev_seat2");
    CHECK(expl != nullptr && std::isfinite(expl->value) && expl->value >= 0.0 && expl->value < 2.0);
    CHECK(nash != nullptr && std::isfinite(nash->value) && nash->value >= 0.0);
    if (expl && nash) {
      CHECK_NEAR(nash->value, 3.0 * expl->value, 1e-3);
    }
    CHECK(ev0 != nullptr && ev1 != nullptr && ev2 != nullptr);
    if (ev0 && ev1 && ev2) {
      CHECK_NEAR(ev0->value + ev1->value + ev2->value, 100.0, 0.1);
    }

    SolRef live(job->solution());
    CHECK(bool(live));
    if (!live) return;

    const NavResult nav_root = nav_at(*live.p, "-");
    check_node_view_valid(nav_root.node, 5);
    CHECK_EQ(nav_root.line.size(), size_t{1});

    const LineResult line_x = live->line("X");
    CHECK(line_x.status.ok() && line_x.nodes.size() == 2);

    NodeQuery nq;
    nq.path = "-";
    nq.fields = kStrategy | kReach;
    nq.with_line = false;
    const NodeView nv_root = live->node(nq);
    check_node_view_valid(nv_root, 5);
    CHECK_EQ(nv_root.strategy.size(), nav_root.node.strategy.size());

    // Save Standard .isol and reopen via solution_open.
    const std::filesystem::path path = scratch_file("mw3_river_std.isol");
    const SaveResult sr = job->save(path.string(), SaveMode::kStandard);
    if (!sr.status.ok()) std::fprintf(stderr, "river save: %s\n", sr.status.message.c_str());
    CHECK(sr.status.ok() && sr.bytes > 0);

    const SolutionProbe probe = probe_solution(path.string());
    CHECK(probe.status.ok());

    Status os;
    SolRef opened(solution_open(path.string(), kLoadDefault, os));
    if (!os.ok()) std::fprintf(stderr, "river open: %s\n", os.message.c_str());
    CHECK(os.ok() && bool(opened));
    if (opened) {
      CHECK(opened->spot_json() == live->spot_json());
      const Capabilities lc = live->capabilities();
      const Capabilities oc = opened->capabilities();
      CHECK(oc.multiway && oc.max_seats == 3 && !oc.card_abstraction && !oc.sampled);
      CHECK(oc.isomorphism == lc.isomorphism);
      CHECK(oc.variants == lc.variants && oc.limits == lc.limits);

      const NavResult opened_root = nav_at(*opened.p, "-");
      check_node_view_valid(opened_root.node, 5);
      CHECK_EQ(opened_root.node.iteration, nav_root.node.iteration);
      CHECK_EQ(opened_root.node.strategy.size(), nav_root.node.strategy.size());
      double max_diff = 0.0;
      for (size_t i = 0; i < nav_root.node.strategy.size(); ++i) {
        max_diff = std::max(max_diff, std::fabs(static_cast<double>(opened_root.node.strategy[i]) -
                                                static_cast<double>(nav_root.node.strategy[i])));
      }
      CHECK(max_diff <= 2e-4);
    }

    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  // ---- (b) Turn spot with isomorphism: true ----
  {
    // Ks7s2s5h has clubs and diamonds completely off-board; suit-symmetric ranges collapse d -> c.
    const std::string spot =
        make_mw3_spot_json("Ks7s2s5h", 100, {200, 200, 200},
                           {"AA,QQ,AQs,QJs,JTs", "JJ,TT,AJs,KQs,T9s", "KK,99,AKs,AQs,98s"})
            .dump();

    Status cs;
    JobRef job(job_create("mw3_postflop", cs));
    CHECK(cs.ok() && bool(job));
    if (!job) return;

    CHECK(job->build(spot, {"mw3_postflop", 2, Performance::kBalanced, R"({"isomorphism":true})"}).ok());
    const Progress pr = wait_for(*job.p, JobState::kReady);
    CHECK_EQ(static_cast<int>(pr.state), static_cast<int>(JobState::kReady));
    if (pr.state != JobState::kReady) return;

    Targets targets;
    targets.target_metric = 0.0;
    targets.max_iterations = 40;
    CHECK(job->go(targets).ok());
    const Progress pf = wait_for(*job.p, JobState::kFinished);
    if (pf.state != JobState::kFinished) {
      std::fprintf(stderr, "turn go failed: %s\n", pf.error.message.c_str());
    }
    CHECK_EQ(static_cast<int>(pf.state), static_cast<int>(JobState::kFinished));
    if (pf.state != JobState::kFinished) return;

    const Metric* expl = find_metric(pf.metrics, "exploitability_pct");
    const Metric* nash = find_metric(pf.metrics, "nash_conv_pct");
    const Metric* ev0 = find_metric(pf.metrics, "ev_seat0");
    const Metric* ev1 = find_metric(pf.metrics, "ev_seat1");
    const Metric* ev2 = find_metric(pf.metrics, "ev_seat2");
    CHECK(expl != nullptr && std::isfinite(expl->value) && expl->value >= 0.0);
    CHECK(nash != nullptr && std::isfinite(nash->value) && nash->value >= 0.0);
    if (expl && nash) {
      CHECK_NEAR(nash->value, 3.0 * expl->value, 1e-3);
    }
    CHECK(ev0 != nullptr && ev1 != nullptr && ev2 != nullptr);
    if (ev0 && ev1 && ev2) {
      CHECK_NEAR(ev0->value + ev1->value + ev2->value, 100.0, 0.1);
    }

    SolRef live(job->solution());
    CHECK(bool(live));
    if (!live) return;

    const NavResult live_root = nav_at(*live.p, "-");
    check_node_view_valid(live_root.node, 4);

    // Query chance("X/X/X") and verify canonical + isomorphic river cards.
    const ChanceView ch = live->chance("X/X/X");
    CHECK(ch.status.ok());
    CHECK_EQ(static_cast<int>(ch.street), static_cast<int>(Street::kRiver));
    CHECK_EQ(ch.cards.size(), size_t{52});

    int dead_cnt = 0;
    int dealt_cnt = 0;
    int iso_cnt = 0;
    int iso_card = -1;
    int canon_card = -1;
    for (const CardOutcome& co : ch.cards) {
      if (co.state == CardState::kDead) {
        ++dead_cnt;
      } else if (co.state == CardState::kDealt) {
        ++dealt_cnt;
      } else if (co.state == CardState::kIsomorphic) {
        ++iso_cnt;
        CHECK(co.representative >= 0 && co.representative < 52 && co.representative != co.card);
        if (iso_card < 0) {
          iso_card = co.card;
          canon_card = co.representative;
        }
      }
    }
    CHECK_EQ(dead_cnt, 4);
    CHECK(dealt_cnt > 0 && iso_cnt > 0);
    CHECK(canon_card >= 0 && iso_card >= 0);
    if (canon_card < 0 || iso_card < 0) return;

    const std::string canon_path = "X/X/X/D" + gs::card_string(static_cast<gs::Card>(canon_card));
    const std::string iso_path = "X/X/X/D" + gs::card_string(static_cast<gs::Card>(iso_card));

    const NavResult live_canon = nav_at(*live.p, canon_path);
    const NavResult live_iso = nav_at(*live.p, iso_path);
    check_node_view_valid(live_canon.node, 5);
    check_node_view_valid(live_iso.node, 5);
    CHECK_EQ(live_canon.line.size(), size_t{5});
    CHECK_EQ(live_iso.line.size(), size_t{5});

    // Verify suit-transposition symmetry between canonical river card and isomorphic river card.
    const auto swap_perm = gs::suit_swap(gs::suit_of(static_cast<gs::Card>(canon_card)),
                                         gs::suit_of(static_cast<gs::Card>(iso_card)));
    const size_t N = static_cast<size_t>(kNumCombos);
    const size_t A = live_canon.node.header.actions.size();
    const size_t actor = static_cast<size_t>(live_canon.node.header.actor);
    CHECK_EQ(A, live_iso.node.header.actions.size());
    for (int c = 0; c < kNumCombos; ++c) {
      if (!live_iso.node.present[actor * N + static_cast<size_t>(c)]) continue;
      const int mapped_c = gs::combo_index(gs::permute_suit(gs::combo_hole(c), swap_perm));
      CHECK(live_canon.node.present[actor * N + static_cast<size_t>(mapped_c)] != 0);
      for (size_t a = 0; a < A; ++a) {
        CHECK_NEAR(live_iso.node.strategy[a * N + static_cast<size_t>(c)],
                   live_canon.node.strategy[a * N + static_cast<size_t>(mapped_c)], 1e-4);
      }
    }

    // Save Standard .isol and reopen via solution_open; verify root + canonical + isomorphic turn children.
    const std::filesystem::path path = scratch_file("mw3_turn_iso_std.isol");
    const SaveResult sr = job->save(path.string(), SaveMode::kStandard);
    if (!sr.status.ok()) std::fprintf(stderr, "turn save: %s\n", sr.status.message.c_str());
    CHECK(sr.status.ok() && sr.bytes > 0);

    Status os;
    SolRef opened(solution_open(path.string(), kLoadDefault, os));
    if (!os.ok()) std::fprintf(stderr, "turn open: %s\n", os.message.c_str());
    CHECK(os.ok() && bool(opened));
    if (opened) {
      CHECK(opened->spot_json() == live->spot_json());
      const Capabilities lc = live->capabilities();
      const Capabilities oc = opened->capabilities();
      CHECK(oc.multiway && oc.max_seats == 3 && !oc.card_abstraction && !oc.sampled);
      CHECK(oc.isomorphism == lc.isomorphism);

      for (const auto& [query_path, ref_nav] :
           {std::pair{std::string("-"), &live_root}, std::pair{canon_path, &live_canon},
            std::pair{iso_path, &live_iso}}) {
        const NavResult on = nav_at(*opened.p, query_path);
        check_node_view_valid(on.node, ref_nav->node.header.board.size());
        CHECK_EQ(on.node.iteration, ref_nav->node.iteration);
        CHECK_EQ(on.node.strategy.size(), ref_nav->node.strategy.size());
        double max_diff = 0.0;
        for (size_t i = 0; i < ref_nav->node.strategy.size(); ++i) {
          max_diff = std::max(max_diff, std::fabs(static_cast<double>(on.node.strategy[i]) -
                                                  static_cast<double>(ref_nav->node.strategy[i])));
        }
        CHECK(max_diff <= 2e-4);
      }
    }

    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 4. Exact river cross-check between gs::mw3::Mw3Solver::evaluate() and MC14 mccfr::evaluate_exact() on
//    FlopGame(Classes::kCombos) — proves 100% payoff / side-pot / rake / card-removal agreement.

TEST(mw3_mc14_river_crosscheck) {
  for (bool with_rake : {false, true}) {
    json spot_doc =
        make_mw3_spot_json("QsJh2h7c3d", 90, {60, 140, 200},
                           {"AA,QQ,AQs,JTs", "KK,JJ,KQs,T9s", "TT,99,AJs,QJs"}, "50%", "a");
    if (with_rake) {
      spot_doc["game"]["rake"] = {{"pct", 5}, {"cap", 10}};
    }

    const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(spot_doc.dump());
    const gs::spot::MultiwayTree tree(ms.tree);

    // 1. Train MC14 briefly on a 16-bucket synthetic abstraction to obtain a rich non-uniform mixed strategy.
    const auto bk = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load("synthetic:mod:16,16,16"));
    const nlhe::FlopGame bucket_game(ms, bk, nlhe::FlopGame::Classes::kBuckets);
    const nlhe::FlopGame exact_game(ms, nullptr, nlhe::FlopGame::Classes::kCombos);

    gs::ThreadPoolOptions pool_opts;
    pool_opts.num_threads = 2;
    gs::ThreadPool pool(pool_opts);

    gs::mccfr::TrainerOptions tr_opts;
    tr_opts.mode = gs::mccfr::Mode::kDeterministic;
    tr_opts.seed = with_rake ? 23 : 17;
    tr_opts.iterations_per_round = 1024;
    tr_opts.batch = 128;
    tr_opts.epoch_iterations = 1024;
    tr_opts.pass_every = 0;

    gs::mccfr::Trainer<nlhe::FlopGame> trainer(bucket_game, tr_opts, pool);
    trainer.run_rounds(3);

    // Precompute the bucket of every combo on the 5-card river board.
    std::array<uint16_t, gs::kNumCombos> bkt_buf{};
    bk->board_buckets(std::span<const gs::Card>(ms.board.data(), ms.board.size()), bkt_buf);

    // 2. Construct Mw3Solver on the EXACT same spot/tree/ranges/rake and load the exact per-combo strategy.
    const gs::CardMask bmask = gs::mask_of(ms.board);
    std::array<gs::PrivateHands, gs::mw3::kPlayers> private_h;
    for (int p = 0; p < gs::mw3::kPlayers; ++p) {
      private_h[static_cast<size_t>(p)] = gs::private_hands(ms.ranges[static_cast<size_t>(p)], bmask);
    }

    gs::mw3::Mw3SolverOptions sopts;
    sopts.use_isomorphism = false;
    sopts.compressed_16bit = false;
    sopts.num_threads = 1;
    sopts.rake = exact_game.rake();

    gs::mw3::Mw3Solver mw3_solver(tree, ms.board, private_h, sopts);

    std::vector<double> row;
    std::vector<float> strat;
    for (uint32_t node = 0; node < static_cast<uint32_t>(tree.size()); ++node) {
      const gs::spot::MwNode& nd = tree.node(node);
      if (nd.kind != gs::NodeKind::kDecision) continue;
      const int actor = static_cast<int>(nd.player);
      const int k = static_cast<int>(nd.num_children);
      const auto& actor_hands = mw3_solver.hands(actor);
      const int nh = static_cast<int>(actor_hands.size());
      row.resize(static_cast<size_t>(k));
      strat.resize(static_cast<size_t>(k) * static_cast<size_t>(nh));
      const float unif = 1.0f / static_cast<float>(k);
      for (int i = 0; i < nh; ++i) {
        const uint16_t bkt = bkt_buf[static_cast<size_t>(gs::combo_index(actor_hands[static_cast<size_t>(i)]))];
        if (bkt == gs::cardabs::kNoBucket) {
          for (int a = 0; a < k; ++a) {
            strat[static_cast<size_t>(a) * static_cast<size_t>(nh) + static_cast<size_t>(i)] = unif;
          }
        } else {
          trainer.average_strategy(node, bkt, row.data());
          for (int a = 0; a < k; ++a) {
            strat[static_cast<size_t>(a) * static_cast<size_t>(nh) + static_cast<size_t>(i)] =
                static_cast<float>(row[static_cast<size_t>(a)]);
          }
        }
      }
      mw3_solver.set_average_strategy(node, 0, strat.data());
    }

    // 3. Evaluate the exact same per-combo strategy in BOTH Mw3Solver and MC14 evaluate_exact(FlopGame::kCombos).
    const gs::mw3::Mw3EvalResult mw3_eval = mw3_solver.evaluate();
    const gs::mccfr::ExactResult mc14_exact = gs::mccfr::evaluate_exact(
        exact_game, [&](uint32_t node, uint32_t combo, double* out) {
          const uint16_t bkt = bkt_buf[static_cast<size_t>(combo)];
          if (bkt == gs::cardabs::kNoBucket) {
            const uint32_t k = exact_game.tree().node(node).num_children;
            for (uint32_t a = 0; a < k; ++a) out[a] = 1.0 / static_cast<double>(k);
          } else {
            trainer.average_strategy(node, bkt, out);
          }
        });

    for (int p = 0; p < gs::mw3::kPlayers; ++p) {
      const size_t sp = static_cast<size_t>(p);
      CHECK_NEAR(mw3_eval.current_values[sp], mc14_exact.value[sp], 1e-3);
      CHECK_NEAR(mw3_eval.best_response_values[sp], mc14_exact.best_response[sp], 1e-3);
    }
    CHECK_NEAR(mw3_eval.nash_conv, mc14_exact.nash_conv, 1e-3);
  }
}

namespace {

gs::api::NodeQuery full_fields_query(const std::string& path) {
  gs::api::NodeQuery q;
  q.path = path;
  q.fields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues | gs::api::kActionValues |
             gs::api::kEquity | gs::api::kMatchups;
  q.allow_stale_values = false;
  q.with_line = false;
  return q;
}

void verify_contested_node_view(const gs::api::NodeView& v, double expected_total_pot) {
  const size_t N = size_t(gs::kNumCombos);
  CHECK(v.status.ok());
  CHECK(!v.values_stale);
  CHECK(!v.values_estimated);
  CHECK_EQ(v.seats.size(), size_t{3});
  CHECK(v.live_seats.size() >= 2);
  CHECK_EQ(v.ev.size(), 3 * N);
  CHECK_EQ(v.seat_ev.size(), size_t{3});
  CHECK_EQ(v.matchups.size(), 3 * N);
  CHECK_EQ(v.equity.size(), 3 * N);
  CHECK_EQ(v.seat_equity.size(), size_t{3});
  CHECK_EQ(v.eqr.size(), 3 * N);
  CHECK_EQ(v.seat_eqr.size(), size_t{3});

  std::array<bool, 3> live{false, false, false};
  for (int s : v.live_seats) live[size_t(s)] = true;

  // Conservation of EV and showdown equity.
  double ev_sum = 0.0;
  double eq_sum = 0.0;
  const double header_pot = double(v.header.pot);
  for (int s = 0; s < 3; ++s) {
    ev_sum += v.seat_ev[size_t(s)];
    eq_sum += v.seat_equity[size_t(s)];
    if (!live[size_t(s)]) {
      CHECK_EQ(v.seat_ev[size_t(s)], 0.0);
      CHECK_EQ(v.seat_equity[size_t(s)], 0.0);
      CHECK_EQ(v.seat_eqr[size_t(s)], 0.0);
      for (size_t c = 0; c < N; ++c) {
        CHECK_EQ(v.ev[size_t(s) * N + c], 0.f);
        CHECK_EQ(v.matchups[size_t(s) * N + c], 0.f);
        CHECK_EQ(v.equity[size_t(s) * N + c], 0.f);
        CHECK_EQ(v.eqr[size_t(s) * N + c], 0.f);
      }
    } else if (v.seat_equity[size_t(s)] > 0.0 && header_pot > 0.0) {
      CHECK_NEAR(v.seat_eqr[size_t(s)], v.seat_ev[size_t(s)] / (v.seat_equity[size_t(s)] * header_pot), 1e-6);
    }
  }
  CHECK_NEAR(ev_sum, expected_total_pot, 1e-2);
  CHECK_NEAR(eq_sum, 1.0, 1e-4);

  // Per-hand EQR definition.
  for (size_t i = 0; i < 3 * N; ++i) {
    CHECK(std::isfinite(v.ev[i]) && std::isfinite(v.equity[i]) && std::isfinite(v.eqr[i]) &&
          std::isfinite(v.matchups[i]));
    if (v.equity[i] > 0.f && header_pot > 0.0) {
      CHECK_NEAR(double(v.eqr[i]), double(v.ev[i]) / (double(v.equity[i]) * header_pot), 1e-4);
    } else {
      CHECK_EQ(v.eqr[i], 0.f);
    }
  }

  // Decision node Bellman identities.
  if (v.header.kind == gs::api::NodeKind::kDecision) {
    const int A = int(v.header.actions.size());
    const int actor = v.header.actor;
    CHECK(A > 0 && actor >= 0 && actor < 3);
    CHECK_EQ(v.action_ev.size(), size_t(A) * N);
    CHECK_EQ(v.action_ev_avg.size(), size_t(A));
    CHECK_EQ(v.action_freq_real.size(), size_t(A));

    double real_freq_sum = 0.0;
    double range_ev = 0.0;
    for (int a = 0; a < A; ++a) {
      real_freq_sum += v.action_freq_real[size_t(a)];
      range_ev += v.action_freq_real[size_t(a)] * v.action_ev_avg[size_t(a)];
      if (v.header.actions[size_t(a)].kind == gs::api::ActionKind::kFold) {
        CHECK_EQ(v.action_ev_avg[size_t(a)], 0.0);
      }
    }
    CHECK_NEAR(real_freq_sum, 1.0, 1e-5);
    CHECK_NEAR(range_ev, v.seat_ev[size_t(actor)], 1e-3);

    for (size_t c = 0; c < N; ++c) {
      if (!v.present[size_t(actor) * N + c]) continue;
      double b = 0.0;
      for (int a = 0; a < A; ++a) {
        if (v.header.actions[size_t(a)].kind == gs::api::ActionKind::kFold) {
          CHECK_EQ(v.action_ev[size_t(a) * N + c], 0.f);
        }
        b += double(v.strategy[size_t(a) * N + c]) * double(v.action_ev[size_t(a) * N + c]);
      }
      CHECK_NEAR(b, double(v.ev[size_t(actor) * N + c]), 1e-3);
    }
  }
}

void verify_fold_terminal_node_view(const gs::api::NodeView& v, int winner_seat, double expected_winner_ev) {
  const size_t N = size_t(gs::kNumCombos);
  CHECK(v.status.ok());
  CHECK_EQ(static_cast<int>(v.header.kind), static_cast<int>(gs::api::NodeKind::kTerminalFold));
  CHECK_EQ(v.live_seats.size(), size_t{1});
  CHECK_EQ(v.live_seats[0], winner_seat);
  CHECK_EQ(v.ev.size(), 3 * N);
  CHECK_EQ(v.seat_ev.size(), size_t{3});
  // UA4 contract: showdown fields MUST remain empty when only 1 seat is live.
  CHECK(v.matchups.empty());
  CHECK(v.equity.empty());
  CHECK(v.seat_equity.empty());
  CHECK(v.eqr.empty());
  CHECK(v.seat_eqr.empty());
  CHECK(v.action_freq_real.empty());

  for (int s = 0; s < 3; ++s) {
    if (s == winner_seat) {
      CHECK_NEAR(v.seat_ev[size_t(s)], expected_winner_ev, 1e-2);
    } else {
      CHECK_EQ(v.seat_ev[size_t(s)], 0.0);
      for (size_t c = 0; c < N; ++c) CHECK_EQ(v.ev[size_t(s) * N + c], 0.f);
    }
  }
}

void compare_node_views_near(const gs::api::NodeView& a, const gs::api::NodeView& b, double ev_tol, double eq_tol) {
  CHECK_EQ(a.ev.size(), b.ev.size());
  CHECK_EQ(a.seat_ev.size(), b.seat_ev.size());
  CHECK_EQ(a.action_ev.size(), b.action_ev.size());
  CHECK_EQ(a.action_ev_avg.size(), b.action_ev_avg.size());
  CHECK_EQ(a.matchups.size(), b.matchups.size());
  CHECK_EQ(a.equity.size(), b.equity.size());
  CHECK_EQ(a.seat_equity.size(), b.seat_equity.size());
  CHECK_EQ(a.eqr.size(), b.eqr.size());
  CHECK_EQ(a.seat_eqr.size(), b.seat_eqr.size());
  CHECK_EQ(a.action_freq_real.size(), b.action_freq_real.size());

  for (size_t i = 0; i < a.seat_ev.size(); ++i) CHECK_NEAR(a.seat_ev[i], b.seat_ev[i], ev_tol);
  for (size_t i = 0; i < a.action_ev_avg.size(); ++i) CHECK_NEAR(a.action_ev_avg[i], b.action_ev_avg[i], ev_tol);
  for (size_t i = 0; i < a.seat_equity.size(); ++i) CHECK_NEAR(a.seat_equity[i], b.seat_equity[i], eq_tol);
  for (size_t i = 0; i < a.action_freq_real.size(); ++i) {
    CHECK_NEAR(a.action_freq_real[i], b.action_freq_real[i], eq_tol);
  }
  for (size_t i = 0; i < a.ev.size(); ++i) CHECK_NEAR(double(a.ev[i]), double(b.ev[i]), ev_tol);
  for (size_t i = 0; i < a.equity.size(); ++i) CHECK_NEAR(double(a.equity[i]), double(b.equity[i]), eq_tol);
  for (size_t i = 0; i < a.matchups.size(); ++i) CHECK_NEAR(double(a.matchups[i]), double(b.matchups[i]), 1e-2);
}

bool bitwise_equal_f64(double a, double b) {
  uint64_t ua = 0, ub = 0;
  std::memcpy(&ua, &a, sizeof(double));
  std::memcpy(&ub, &b, sizeof(double));
  return ua == ub;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// 5. Deliverable 1 API test: per-node EVs, action EVs, 3-way equity, matchups, EQR, action_freq_real,
//    suit-isomorphism symmetry, 1-live fold terminal UA4 contract, and Standard save + reopen parity.

TEST(mw3_api_node_values_equity_eqr_live_and_opened) {
  using namespace gs::api;

  // Turn spot with suit isomorphism: QsJh2h7c (suit c and d? Wait: Qs, Jh, 2h, 7c -> spades/hearts/clubs on board,
  // diamonds off board; use QhJh2h7h -> c, d, s are all isomorphic!).
  const std::string spot =
      make_mw3_spot_json("QhJh2h7h", 100, {150, 150, 150},
                         {"AA,QQ,JTs,98s", "KK,JJ,AQs,T9s", "TT,88,KQs,76s"}, "50%", "a")
          .dump();

  Status cs;
  JobRef job(job_create("mw3_postflop", cs));
  CHECK(cs.ok() && bool(job));
  if (!job) return;

  CHECK(job->build(spot, {"mw3_postflop", 2, Performance::kBalanced, R"({"isomorphism":true})"}).ok());
  const Progress pr = wait_for(*job.p, JobState::kReady);
  CHECK_EQ(static_cast<int>(pr.state), static_cast<int>(JobState::kReady));
  if (pr.state != JobState::kReady) return;

  Targets targets;
  targets.target_metric = 0.0;
  targets.max_iterations = 20;
  CHECK(job->go(targets).ok());
  const Progress pf = wait_for(*job.p, JobState::kFinished);
  CHECK_EQ(static_cast<int>(pf.state), static_cast<int>(JobState::kFinished));
  if (pf.state != JobState::kFinished) return;

  SolRef live(job->solution());
  CHECK(bool(live));
  if (!live) return;

  // Query root (-), inner 3-way decision (X), post-fold 2-way decision (X/B50/F),
  // 1-live fold terminal (X/B50/F/F), chance node (X/X/X), canonical + isomorphic river nodes, and showdown terminal.
  const NodeView v_root = live->node(full_fields_query("-"));
  verify_contested_node_view(v_root, 100.0);

  const NodeView v_x = live->node(full_fields_query("X"));
  verify_contested_node_view(v_x, 100.0);

  // Find bet token at X.
  std::string bet_tok;
  for (const Action& a : v_x.header.actions) {
    if (a.kind == ActionKind::kBet) {
      bet_tok = a.token;
      break;
    }
  }
  CHECK(!bet_tok.empty());

  const std::string path_2way = "X/" + bet_tok + "/F";
  const NodeView v_2way = live->node(full_fields_query(path_2way));
  // Seat 1 bet 50, seat 2 folded -> uncalled 50 is still in tree.pot = 150.
  verify_contested_node_view(v_2way, 150.0);

  const std::string path_fold_term = "X/" + bet_tok + "/F/F";
  const NodeView v_fold = live->node(full_fields_query(path_fold_term));
  verify_fold_terminal_node_view(v_fold, /*winner_seat=*/1, /*expected_winner_ev=*/150.0);

  const NodeView v_chance = live->node(full_fields_query("X/X/X"));
  verify_contested_node_view(v_chance, 100.0);

  const ChanceView cv = live->chance("X/X/X");
  CHECK(cv.status.ok());
  int iso_card = -1, canon_card = -1;
  for (const CardOutcome& co : cv.cards) {
    if (co.state == CardState::kIsomorphic && co.representative >= 0) {
      iso_card = co.card;
      canon_card = co.representative;
      break;
    }
  }
  CHECK(iso_card >= 0 && canon_card >= 0);

  const std::string path_canon = "X/X/X/D" + gs::card_string(gs::Card(canon_card));
  const std::string path_iso = "X/X/X/D" + gs::card_string(gs::Card(iso_card));
  const NodeView v_canon = live->node(full_fields_query(path_canon));
  const NodeView v_iso = live->node(full_fields_query(path_iso));
  verify_contested_node_view(v_canon, 100.0);
  verify_contested_node_view(v_iso, 100.0);
  CHECK(v_iso.resolved_path == path_canon);

  // Verify exact suit-transposition symmetry on ev, action_ev, equity, matchups, eqr.
  const auto smap = gs::suit_swap(gs::suit_of(gs::Card(canon_card)), gs::suit_of(gs::Card(iso_card)));
  const size_t N = size_t(gs::kNumCombos);
  for (int s = 0; s < 3; ++s) {
    CHECK_NEAR(v_iso.seat_ev[size_t(s)], v_canon.seat_ev[size_t(s)], 1e-6);
    CHECK_NEAR(v_iso.seat_equity[size_t(s)], v_canon.seat_equity[size_t(s)], 1e-6);
    CHECK_NEAR(v_iso.seat_eqr[size_t(s)], v_canon.seat_eqr[size_t(s)], 1e-6);
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const int mc = gs::combo_index(gs::permute_suit(gs::combo_hole(c), smap));
      CHECK_NEAR(double(v_iso.ev[size_t(s) * N + size_t(c)]), double(v_canon.ev[size_t(s) * N + size_t(mc)]), 1e-5);
      CHECK_NEAR(double(v_iso.equity[size_t(s) * N + size_t(c)]), double(v_canon.equity[size_t(s) * N + size_t(mc)]),
                 1e-6);
      CHECK_NEAR(double(v_iso.matchups[size_t(s) * N + size_t(c)]),
                 double(v_canon.matchups[size_t(s) * N + size_t(mc)]), 1e-5);
      CHECK_NEAR(double(v_iso.eqr[size_t(s) * N + size_t(c)]), double(v_canon.eqr[size_t(s) * N + size_t(mc)]), 1e-5);
    }
  }
  const int A_rev = int(v_canon.header.actions.size());
  for (int a = 0; a < A_rev; ++a) {
    CHECK_NEAR(v_iso.action_ev_avg[size_t(a)], v_canon.action_ev_avg[size_t(a)], 1e-6);
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const int mc = gs::combo_index(gs::permute_suit(gs::combo_hole(c), smap));
      CHECK_NEAR(double(v_iso.action_ev[size_t(a) * N + size_t(c)]),
                 double(v_canon.action_ev[size_t(a) * N + size_t(mc)]), 1e-5);
    }
  }

  const std::string path_sd = path_canon + "/X/X/X";
  const NodeView v_sd = live->node(full_fields_query(path_sd));
  CHECK_EQ(static_cast<int>(v_sd.header.kind), static_cast<int>(NodeKind::kTerminalShowdown));
  verify_contested_node_view(v_sd, 100.0);

  // Save Standard .isol and reopen with BOTH kLoadDefault and kLoadBrowseOnly.
  const std::string path = (std::filesystem::temp_directory_path() / "test_mw3_d1_values_std.isol").string();
  const SaveResult sr = job->save(path, SaveMode::kStandard);
  CHECK(sr.status.ok());

  for (int32_t load_mode : {kLoadDefault, kLoadBrowseOnly}) {
    Status os;
    SolRef opened(solution_open(path, load_mode, os));
    CHECK(os.ok() && bool(opened));
    if (!opened) continue;

    compare_node_views_near(opened->node(full_fields_query("-")), v_root, 0.15, 2e-3);
    compare_node_views_near(opened->node(full_fields_query("X")), v_x, 0.15, 2e-3);
    compare_node_views_near(opened->node(full_fields_query(path_2way)), v_2way, 0.15, 2e-3);
    compare_node_views_near(opened->node(full_fields_query(path_canon)), v_canon, 0.15, 2e-3);
    compare_node_views_near(opened->node(full_fields_query(path_iso)), v_iso, 0.15, 2e-3);
    compare_node_views_near(opened->node(full_fields_query(path_sd)), v_sd, 0.15, 2e-3);
    verify_fold_terminal_node_view(opened->node(full_fields_query(path_fold_term)), 1, 150.0);
  }

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

// ---------------------------------------------------------------------------------------------------------
// 6. Deliverable 2 API test: SaveMode::kFull & bitwise-deterministic resume on BOTH f32 and c16,
//    Save As Full / Standard on opened file, and error handling (mismatch & CRC-32 corruption).

TEST(mw3_api_full_save_and_bitwise_resume) {
  using namespace gs::api;

  const std::string spot =
      make_mw3_spot_json("QsJh2h7c", 80, {120, 120, 120},
                         {"AA,QQ,JTs", "KK,JJ,AQs", "TT,99,KQs"}, "50%", "a")
          .dump();

  for (bool c16 : {false, true}) {
    const std::string eng_opts = c16 ? R"({"isomorphism":true,"compressed_16bit":true})"
                                     : R"({"isomorphism":true,"compressed_16bit":false})";
    const std::string tag = c16 ? "c16" : "f32";
    const std::string full_path =
        (std::filesystem::temp_directory_path() / ("test_mw3_full_" + tag + ".isol")).string();
    const std::string saveas_full_path =
        (std::filesystem::temp_directory_path() / ("test_mw3_saveas_full_" + tag + ".isol")).string();
    const std::string saveas_std_path =
        (std::filesystem::temp_directory_path() / ("test_mw3_saveas_std_" + tag + ".isol")).string();
    const std::string corrupt_path =
        (std::filesystem::temp_directory_path() / ("test_mw3_corrupt_" + tag + ".isol")).string();

    // Job A: uninterrupted 30 iterations.
    Status csA;
    JobRef jobA(job_create("mw3_postflop", csA));
    CHECK(csA.ok() && bool(jobA));
    if (!jobA) return;
    CHECK(jobA->build(spot, {"mw3_postflop", 2, Performance::kBalanced, eng_opts}).ok());
    CHECK_EQ(static_cast<int>(wait_for(*jobA.p, JobState::kReady).state), static_cast<int>(JobState::kReady));
    Targets t30;
    t30.target_metric = 0.0;
    t30.max_iterations = 30;
    CHECK(jobA->go(t30).ok());
    const Progress pA = wait_for(*jobA.p, JobState::kFinished);
    CHECK_EQ(static_cast<int>(pA.state), static_cast<int>(JobState::kFinished));
    CHECK_EQ(pA.iteration, 30u);

    // Job B: 15 iterations -> SaveMode::kFull.
    Status csB;
    JobRef jobB(job_create("mw3_postflop", csB));
    CHECK(csB.ok() && bool(jobB));
    if (!jobB) return;
    CHECK(jobB->build(spot, {"mw3_postflop", 2, Performance::kBalanced, eng_opts}).ok());
    CHECK_EQ(static_cast<int>(wait_for(*jobB.p, JobState::kReady).state), static_cast<int>(JobState::kReady));
    Targets t15;
    t15.target_metric = 0.0;
    t15.max_iterations = 15;
    CHECK(jobB->go(t15).ok());
    const Progress pB = wait_for(*jobB.p, JobState::kFinished);
    CHECK_EQ(static_cast<int>(pB.state), static_cast<int>(JobState::kFinished));
    CHECK_EQ(pB.iteration, 15u);

    const SaveResult sr_full = jobB->save(full_path, SaveMode::kFull);
    if (!sr_full.status.ok()) {
      std::fprintf(stderr, "full save (%s) failed: %s\n", tag.c_str(), sr_full.status.message.c_str());
    }
    CHECK(sr_full.status.ok());

    // Probe must report save_mode == "full", resumable == true, browse_bytes <= open_bytes.
    const SolutionProbe probe = probe_solution(full_path);
    CHECK(probe.status.ok());
    CHECK(probe.save_mode == "full");
    CHECK(probe.resumable);
    CHECK(probe.browse_bytes > 0 && probe.open_bytes > 0);
    CHECK(probe.browse_bytes <= probe.open_bytes);

    // Job C: resume from full_path -> run to iteration 30.
    Status csC;
    JobRef jobC(job_create("mw3_postflop", csC));
    CHECK(csC.ok() && bool(jobC));
    if (!jobC) return;
    CHECK(jobC->build_from_file(full_path, {"mw3_postflop", 2, Performance::kBalanced, ""}).ok());
    const Progress pC_ready = wait_for(*jobC.p, JobState::kReady);
    if (pC_ready.state != JobState::kReady) {
      std::fprintf(stderr, "resume (%s) failed: %s\n", tag.c_str(), pC_ready.error.message.c_str());
    }
    CHECK_EQ(static_cast<int>(pC_ready.state), static_cast<int>(JobState::kReady));
    CHECK_EQ(pC_ready.iteration, 15u);

    CHECK(jobC->go(t30).ok());
    const Progress pC = wait_for(*jobC.p, JobState::kFinished);
    CHECK_EQ(static_cast<int>(pC.state), static_cast<int>(JobState::kFinished));
    CHECK_EQ(pC.iteration, 30u);

    // Assert BITWISE-IDENTICAL metrics, strategies, and root/inner node EVs between Job A and Job C!
    for (const char* mid : {"exploitability_pct", "nash_conv_pct", "ev_seat0", "ev_seat1", "ev_seat2"}) {
      const Metric* mA = find_metric(pA.metrics, mid);
      const Metric* mC = find_metric(pC.metrics, mid);
      CHECK(mA != nullptr && mC != nullptr);
      if (mA && mC) CHECK(bitwise_equal_f64(mA->value, mC->value));
    }

    SolRef solA(jobA->solution());
    SolRef solC(jobC->solution());
    CHECK(bool(solA) && bool(solC));
    for (const std::string& qpath : {std::string("-"), std::string("X"), std::string("X/X/X")}) {
      const NodeView vA = solA->node(full_fields_query(qpath));
      const NodeView vC = solC->node(full_fields_query(qpath));
      CHECK_EQ(vA.strategy.size(), vC.strategy.size());
      if (!vA.strategy.empty()) {
        CHECK_EQ(std::memcmp(vA.strategy.data(), vC.strategy.data(), vA.strategy.size() * sizeof(float)), 0);
      }
      CHECK_EQ(vA.ev.size(), vC.ev.size());
      CHECK_EQ(std::memcmp(vA.ev.data(), vC.ev.data(), vA.ev.size() * sizeof(float)), 0);
      for (int s = 0; s < 3; ++s) CHECK(bitwise_equal_f64(vA.seat_ev[size_t(s)], vC.seat_ev[size_t(s)]));
    }

    // Open Full save -> check capabilities & Save As Full + Save As Standard.
    {
      Status os;
      SolRef opened(solution_open(full_path, kLoadBrowseOnly, os));
      CHECK(os.ok() && bool(opened));
      if (opened) {
        const Capabilities oc = opened->capabilities();
        CHECK(oc.resumable);
        CHECK((oc.save_modes & (1u << uint32_t(SaveMode::kFull))) != 0u);
        CHECK((oc.save_modes & (1u << uint32_t(SaveMode::kStandard))) != 0u);

        CHECK(opened->save(saveas_full_path, SaveMode::kFull).status.ok());
        CHECK(opened->save(saveas_std_path, SaveMode::kStandard).status.ok());
      }

      // Re-opened Save As Full can be resumed to exact same 30-iter result.
      Status csD;
      JobRef jobD(job_create("mw3_postflop", csD));
      CHECK(csD.ok() && bool(jobD));
      CHECK(jobD->build_from_file(saveas_full_path, {"mw3_postflop", 2, Performance::kBalanced, ""}).ok());
      CHECK_EQ(static_cast<int>(wait_for(*jobD.p, JobState::kReady).state), static_cast<int>(JobState::kReady));
      CHECK(jobD->go(t30).ok());
      const Progress pD = wait_for(*jobD.p, JobState::kFinished);
      CHECK_EQ(static_cast<int>(pD.state), static_cast<int>(JobState::kFinished));
      const Metric* mA = find_metric(pA.metrics, "nash_conv_pct");
      const Metric* mD = find_metric(pD.metrics, "nash_conv_pct");
      CHECK(mA && mD && bitwise_equal_f64(mA->value, mD->value));

      // Re-opened Save As Standard has resumable == false, refuses Save As Full, and build_from_file fails kUnsupported.
      Status os_std;
      SolRef opened_std(solution_open(saveas_std_path, kLoadDefault, os_std));
      CHECK(os_std.ok() && bool(opened_std));
      if (opened_std) {
        CHECK(!opened_std->capabilities().resumable);
        const SaveResult bad_full = opened_std->save(saveas_full_path, SaveMode::kFull);
        CHECK_EQ(static_cast<int>(bad_full.status.code), static_cast<int>(Code::kUnsupported));
      }
      Status csE;
      JobRef jobE(job_create("mw3_postflop", csE));
      CHECK(csE.ok() && bool(jobE));
      CHECK(jobE->build_from_file(saveas_std_path, {"mw3_postflop", 2, Performance::kBalanced, ""}).ok());
      const Progress pE = wait_for(*jobE.p, JobState::kReady);
      CHECK_EQ(static_cast<int>(pE.state), static_cast<int>(JobState::kFailed));
      CHECK_EQ(static_cast<int>(pE.error.code), static_cast<int>(Code::kUnsupported));
    }

    // Error handling: mismatched compressed_16bit -> kUnsupported.
    {
      const std::string wrong_c16 = c16 ? R"({"compressed_16bit":false})" : R"({"compressed_16bit":true})";
      Status csF;
      JobRef jobF(job_create("mw3_postflop", csF));
      CHECK(csF.ok() && bool(jobF));
      CHECK(jobF->build_from_file(full_path, {"mw3_postflop", 2, Performance::kBalanced, wrong_c16}).ok());
      const Progress pF = wait_for(*jobF.p, JobState::kReady);
      CHECK_EQ(static_cast<int>(pF.state), static_cast<int>(JobState::kFailed));
      CHECK_EQ(static_cast<int>(pF.error.code), static_cast<int>(Code::kUnsupported));
    }

    // Error handling: flip a byte inside state/regrets -> CRC-32 check fails with kFormat.
    {
      std::ifstream in(full_path, std::ios::binary);
      std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      in.close();
      CHECK(raw.size() > 64);

      uint64_t hdr_len = 0;
      std::memcpy(&hdr_len, raw.data() + 10, 8);
      const uint64_t data_start = (18 + hdr_len + 63) / 64 * 64;
      const json hdr = json::parse(raw.substr(18, size_t(hdr_len)));
      uint64_t reg_off = 0, reg_len = 0;
      for (const auto& sec : hdr["sections"]) {
        if (sec["name"] == "state/regrets") {
          reg_off = sec["offset"].get<uint64_t>();
          reg_len = sec["length"].get<uint64_t>();
          break;
        }
      }
      CHECK(reg_len > 32);
      // Corrupt the last byte of state/regrets chunk payload.
      raw[size_t(data_start + reg_off + reg_len - 1)] ^= char(0x5A);
      std::ofstream out(corrupt_path, std::ios::binary | std::ios::trunc);
      out.write(raw.data(), std::streamsize(raw.size()));
      out.close();

      Status csG;
      JobRef jobG(job_create("mw3_postflop", csG));
      CHECK(csG.ok() && bool(jobG));
      CHECK(jobG->build_from_file(corrupt_path, {"mw3_postflop", 2, Performance::kBalanced, ""}).ok());
      const Progress pG = wait_for(*jobG.p, JobState::kReady);
      CHECK_EQ(static_cast<int>(pG.state), static_cast<int>(JobState::kFailed));
      CHECK_EQ(static_cast<int>(pG.error.code), static_cast<int>(Code::kFormat));
    }

    std::error_code ec;
    std::filesystem::remove(full_path, ec);
    std::filesystem::remove(saveas_full_path, ec);
    std::filesystem::remove(saveas_std_path, ec);
    std::filesystem::remove(corrupt_path, ec);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 7. Deliverable 2 API test: derived_from provenance round-trip across live, Standard save, Save As,
//    Full save, resume, and schema / validation checks.

TEST(mw3_api_derived_from_roundtrip) {
  using namespace gs::api;

  // Verify engine info schema and capabilities advertise derived_from + Full save + resumable.
  const EngineInfoVec list = engines();
  const EngineInfo* mw3 = nullptr;
  for (const EngineInfo& e : list) {
    if (e.id == "mw3_postflop") {
      mw3 = &e;
      break;
    }
  }
  CHECK(mw3 != nullptr);
  if (mw3) {
    CHECK(mw3->caps.resumable);
    CHECK((mw3->caps.save_modes & (1u << uint32_t(SaveMode::kFull))) != 0u);
    const json schema = json::parse(mw3->options_schema_json);
    CHECK(schema["properties"].contains("derived_from"));
    CHECK(schema["properties"]["derived_from"]["type"].get<std::string>() == "object");
  }

  const std::string spot =
      make_mw3_spot_json("QsJh2h7c4d", 80, {120, 120, 120},
                         {"AA,QQ,JTs", "KK,JJ,AQs", "TT,99,KQs"}, "50%", "a")
          .dump();

  // Reject non-object derived_from.
  for (const std::string& bad : {std::string(R"({"derived_from":"bp-123"})"),
                                 std::string(R"({"derived_from":42})"),
                                 std::string(R"({"derived_from":[1,2]})")}) {
    const Estimate est = estimate(spot, {"mw3_postflop", 0, Performance::kBalanced, bad});
    CHECK_EQ(static_cast<int>(est.status.code), static_cast<int>(Code::kInvalidArgument));
  }

  const json expected_df = {
      {"solution_id", "bp-123"},
      {"path", "R250/C/C/DQsJh2h"},
      {"game", "nlhe_blueprint"},
  };
  const std::string eng_json = json{{"derived_from", expected_df}}.dump();

  const std::string std_path = (std::filesystem::temp_directory_path() / "test_mw3_df_std.isol").string();
  const std::string saveas_path = (std::filesystem::temp_directory_path() / "test_mw3_df_saveas.isol").string();
  const std::string full_path = (std::filesystem::temp_directory_path() / "test_mw3_df_full.isol").string();
  const std::string resumed_path = (std::filesystem::temp_directory_path() / "test_mw3_df_resumed.isol").string();

  Status cs;
  JobRef job(job_create("mw3_postflop", cs));
  CHECK(cs.ok() && bool(job));
  if (!job) return;
  CHECK(job->build(spot, {"mw3_postflop", 1, Performance::kBalanced, eng_json}).ok());
  CHECK_EQ(static_cast<int>(wait_for(*job.p, JobState::kReady).state), static_cast<int>(JobState::kReady));

  Targets t;
  t.target_metric = 0.0;
  t.max_iterations = 10;
  CHECK(job->go(t).ok());
  CHECK_EQ(static_cast<int>(wait_for(*job.p, JobState::kFinished).state), static_cast<int>(JobState::kFinished));

  // 1. Live provenance has derived_from.
  {
    SolRef live(job->solution());
    CHECK(bool(live));
    const json prov = json::parse(live->provenance_json());
    CHECK(prov.contains("derived_from"));
    CHECK(prov["derived_from"] == expected_df);
  }

  // 2. Standard save + reopen preserves derived_from; Save As sets parent_solution_id and preserves derived_from.
  const SaveResult sr_std = job->save(std_path, SaveMode::kStandard);
  CHECK(sr_std.status.ok());
  {
    Status os;
    SolRef opened(solution_open(std_path, kLoadDefault, os));
    CHECK(os.ok() && bool(opened));
    const json prov = json::parse(opened->provenance_json());
    CHECK(prov["derived_from"] == expected_df);

    const SaveResult sr_sa = opened->save(saveas_path, SaveMode::kStandard);
    CHECK(sr_sa.status.ok());
    Status os2;
    SolRef opened2(solution_open(saveas_path, kLoadDefault, os2));
    CHECK(os2.ok() && bool(opened2));
    const json prov2 = json::parse(opened2->provenance_json());
    CHECK(prov2["derived_from"] == expected_df);
    CHECK(prov2["parent_solution_id"].get<std::string>() == sr_std.solution_id);
  }

  // 3. Full save + resume inherits derived_from and sets parent_solution_id, preserved on re-save.
  const SaveResult sr_full = job->save(full_path, SaveMode::kFull);
  CHECK(sr_full.status.ok());
  {
    Status cs2;
    JobRef job2(job_create("mw3_postflop", cs2));
    CHECK(cs2.ok() && bool(job2));
    CHECK(job2->build_from_file(full_path, {"mw3_postflop", 1, Performance::kBalanced, ""}).ok());
    CHECK_EQ(static_cast<int>(wait_for(*job2.p, JobState::kReady).state), static_cast<int>(JobState::kReady));

    SolRef live2(job2->solution());
    CHECK(bool(live2));
    const json prov_live2 = json::parse(live2->provenance_json());
    CHECK(prov_live2["derived_from"] == expected_df);
    CHECK(prov_live2["parent_solution_id"].get<std::string>() == sr_full.solution_id);

    Targets t2;
    t2.target_metric = 0.0;
    t2.max_iterations = 15;
    CHECK(job2->go(t2).ok());
    CHECK_EQ(static_cast<int>(wait_for(*job2.p, JobState::kFinished).state), static_cast<int>(JobState::kFinished));

    const SaveResult sr_res = job2->save(resumed_path, SaveMode::kStandard);
    CHECK(sr_res.status.ok());
    Status os3;
    SolRef opened3(solution_open(resumed_path, kLoadDefault, os3));
    CHECK(os3.ok() && bool(opened3));
    const json prov3 = json::parse(opened3->provenance_json());
    CHECK(prov3["derived_from"] == expected_df);
    CHECK(prov3["parent_solution_id"].get<std::string>() == sr_full.solution_id);
  }

  std::error_code ec;
  std::filesystem::remove(std_path, ec);
  std::filesystem::remove(saveas_path, ec);
  std::filesystem::remove(full_path, ec);
  std::filesystem::remove(resumed_path, ec);
}

// ---------------------------------------------------------------------------------------------------------
// 8. Full save validation, corrupt/truncated files, probe/open/resume error codes, NaN/Inf/negative payloads,
//    mismatched isomorphism resume, and accurate 12 B/hand rank_bytes + browse/open RAM estimates.

TEST(mw3_api_full_save_validation_and_corrupt_files) {
  using namespace gs::api;
  namespace sjson = gs::solfile::json;

  // Turn spot with isomorphism (c/d off-board) for full validation coverage.
  const json spot_doc =
      make_mw3_spot_json("Ks7s2s5h", 80, {120, 120, 120}, {"AA,QQ", "KK,JJ", "TT,99"}, "50%", "a");
  const std::string spot = spot_doc.dump();

  // Check estimate() rank_bytes uses 12 B/hand (rank 2B + sorted 2B + Mw3SortedHand 8B).
  {
    const Estimate est = estimate(spot, {"mw3_postflop", 0, Performance::kBalanced, R"({"isomorphism":true})"});
    CHECK(est.status.ok());
    const json d = json::parse(est.details_json);
    const uint64_t rboards = d["boards"][2].get<uint64_t>();
    const uint64_t nh_sum = d["hands"][0].get<uint64_t>() + d["hands"][1].get<uint64_t>() + d["hands"][2].get<uint64_t>();
    CHECK_EQ(d["rank_bytes"].get<uint64_t>(), rboards * nh_sum * 12u);
  }

  auto build_and_save_full = [&](bool c16, const std::string& out_path) {
    const std::string eng =
        c16 ? R"({"isomorphism":true,"compressed_16bit":true})" : R"({"isomorphism":true,"compressed_16bit":false})";
    Status cs;
    JobRef job(job_create("mw3_postflop", cs));
    CHECK(cs.ok() && bool(job));
    CHECK(job->build(spot, {"mw3_postflop", 2, Performance::kBalanced, eng}).ok());
    CHECK_EQ(static_cast<int>(wait_for(*job.p, JobState::kReady).state), static_cast<int>(JobState::kReady));
    Targets t;
    t.target_metric = 0.0;
    t.max_iterations = 6;
    CHECK(job->go(t).ok());
    CHECK_EQ(static_cast<int>(wait_for(*job.p, JobState::kFinished).state), static_cast<int>(JobState::kFinished));
    const SaveResult sr = job->save(out_path, SaveMode::kFull);
    CHECK(sr.status.ok());
  };

  auto check_all_three_kformat = [&](const std::string& bad_path) {
    const SolutionProbe pr = probe_solution(bad_path);
    CHECK_EQ(static_cast<int>(pr.status.code), static_cast<int>(Code::kFormat));
    CHECK_EQ(pr.open_bytes, uint64_t{0});

    Status os;
    SolRef opened(solution_open(bad_path, kLoadDefault, os));
    CHECK(!opened);
    CHECK_EQ(static_cast<int>(os.code), static_cast<int>(Code::kFormat));

    Status cs;
    JobRef job(job_create("mw3_postflop", cs));
    CHECK(cs.ok() && bool(job));
    CHECK(job->build_from_file(bad_path, {"mw3_postflop", 1, Performance::kBalanced, ""}).ok());
    const Progress prog = wait_for(*job.p, JobState::kReady);
    CHECK_EQ(static_cast<int>(prog.state), static_cast<int>(JobState::kFailed));
    CHECK_EQ(static_cast<int>(prog.error.code), static_cast<int>(Code::kFormat));
  };

  auto check_resume_kformat = [&](const std::string& bad_path) {
    Status cs;
    JobRef job(job_create("mw3_postflop", cs));
    CHECK(cs.ok() && bool(job));
    CHECK(job->build_from_file(bad_path, {"mw3_postflop", 1, Performance::kBalanced, ""}).ok());
    const Progress prog = wait_for(*job.p, JobState::kReady);
    CHECK_EQ(static_cast<int>(prog.state), static_cast<int>(JobState::kFailed));
    CHECK_EQ(static_cast<int>(prog.error.code), static_cast<int>(Code::kFormat));
  };

  auto rewrite_container = [&](const std::string& src_path, const std::string& dst_path,
                               const std::function<void(json&)>& mutate_hdr,
                               const std::function<void(std::vector<gs::solfile::ContainerSection>&)>& mutate_secs) {
    const gs::solfile::FileInfo fi = gs::solfile::read_container(src_path, [](const std::string&) { return true; });
    json hdr = json::parse(fi.header_text);
    hdr.erase("sections");
    std::vector<gs::solfile::ContainerSection> secs;
    secs.reserve(fi.sections.size());
    for (const gs::solfile::SectionRef& s : fi.sections) {
      secs.push_back({s.name, s.codec, s.street, gs::solfile::read_section(fi, s), s.required});
    }
    if (mutate_hdr) mutate_hdr(hdr);
    if (mutate_secs) mutate_secs(secs);
    const std::string out_bytes = gs::solfile::container_bytes(sjson::parse(hdr.dump()), secs);
    std::ofstream out(dst_path, std::ios::binary | std::ios::trunc);
    out.write(out_bytes.data(), std::streamsize(out_bytes.size()));
    out.close();
  };

  const std::string base_f32 = scratch_file("val_base_f32.isol").string();
  const std::string base_c16 = scratch_file("val_base_c16.isol").string();
  const std::string mut_path = scratch_file("val_mutated.isol").string();
  build_and_save_full(false, base_f32);
  build_and_save_full(true, base_c16);

  // Valid probe: open_bytes == browse_bytes (opened mw3 always uses cum-only c16 arena).
  for (const std::string& p : {base_f32, base_c16}) {
    const SolutionProbe pr = probe_solution(p);
    CHECK(pr.status.ok());
    CHECK(pr.open_bytes > 0);
    CHECK_EQ(pr.open_bytes, pr.browse_bytes);
  }

  // (1a) Truncated Full save (sections past EOF).
  {
    std::ifstream in(base_f32, std::ios::binary);
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    CHECK(raw.size() > 64);
    raw.resize(raw.size() - 32);
    std::ofstream out(mut_path, std::ios::binary | std::ios::trunc);
    out.write(raw.data(), std::streamsize(raw.size()));
    out.close();
    check_all_three_kformat(mut_path);
  }

  // (1b) Missing header "state" on Full save.
  rewrite_container(base_f32, mut_path, [](json& h) { h.erase("state"); }, nullptr);
  check_all_three_kformat(mut_path);

  // (1c) Missing each of state/meta, state/regrets, state/cum_strategy.
  for (const std::string& drop_sec : {std::string("state/meta"), std::string("state/regrets"),
                                      std::string("state/cum_strategy")}) {
    rewrite_container(
        base_f32, mut_path, nullptr,
        [&](std::vector<gs::solfile::ContainerSection>& secs) {
          secs.erase(std::remove_if(secs.begin(), secs.end(),
                                    [&](const gs::solfile::ContainerSection& s) { return s.name == drop_sec; }),
                     secs.end());
        });
    check_all_three_kformat(mut_path);
  }

  // (1d) Wrong codec on state/meta ("raw" instead of "json").
  rewrite_container(
      base_f32, mut_path, nullptr,
      [](std::vector<gs::solfile::ContainerSection>& secs) {
        for (auto& s : secs) {
          if (s.name == "state/meta") s.codec = "raw";
        }
      });
  check_all_three_kformat(mut_path);

  // (1e) Header-vs-state/meta mismatches: iteration, compressed_16bit, dtype, dcfr.alpha.
  rewrite_container(base_f32, mut_path, [](json& h) { h["state"]["iteration"] = 999; }, nullptr);
  check_all_three_kformat(mut_path);

  rewrite_container(
      base_f32, mut_path,
      [](json& h) {
        h["state"]["compressed_16bit"] = true;
        h["state"]["dtype"] = "c16";
      },
      nullptr);
  check_all_three_kformat(mut_path);

  rewrite_container(base_f32, mut_path, [](json& h) { h["state"]["dtype"] = "c16"; }, nullptr);
  check_all_three_kformat(mut_path);

  rewrite_container(base_f32, mut_path, [](json& h) { h["state"]["dcfr"]["alpha"] = 2.5; }, nullptr);
  check_all_three_kformat(mut_path);

  // (1f) Non-finite DCFR parameter after float conversion (1e300 overflows to +inf).
  rewrite_container(
      base_f32, mut_path,
      [](json& h) { h["state"]["dcfr"]["alpha"] = 1e300; },
      [](std::vector<gs::solfile::ContainerSection>& secs) {
        for (auto& s : secs) {
          if (s.name == "state/meta") {
            json m = json::parse(s.bytes);
            m["dcfr"]["alpha"] = 1e300;
            s.bytes = m.dump();
          }
        }
      });
  check_all_three_kformat(mut_path);

  // (1g) NaN / Inf / negative payloads inside state/regrets & state/cum_strategy (with valid recomputed CRC-32).
  // Re-encode the chunked state section via gs::solfile::read_chunked + gs::solfile::chunked_section.
  {
    const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(spot);
    const gs::spot::MultiwayTree tree(ms.tree);
    const gs::CardMask bm = gs::mask_of(ms.board);
    std::array<gs::PrivateHands, gs::mw3::kPlayers> ph;
    for (int p = 0; p < gs::mw3::kPlayers; ++p) ph[size_t(p)] = gs::private_hands(ms.ranges[size_t(p)], bm);
    gs::mw3::Mw3SolverOptions so;
    so.use_isomorphism = true;
    so.num_threads = 1;
    gs::mw3::Mw3Solver tmp_solver(tree, ms.board, ph, so);
    const gs::mw3::Mw3Layout& L = tmp_solver.layout();

    struct RecInfo {
      uint32_t node;
      int board;
    };
    std::vector<RecInfo> recs;
    for (gs::Street st : {gs::Street::kFlop, gs::Street::kTurn, gs::Street::kRiver}) {
      const int nb = L.num_boards(st);
      for (uint32_t n = 0; n < tree.size(); ++n) {
        if (tree.node(n).kind == gs::NodeKind::kDecision && tree.node(n).street == st) {
          for (int b = 0; b < nb; ++b) recs.push_back({n, b});
        }
      }
    }

    auto inject_bad_float_in_state = [&](const std::string& src_path, bool c16, const std::string& sec_name,
                                         float bad_val) {
      const gs::solfile::FileInfo fi = gs::solfile::read_container(src_path, [](const std::string&) { return true; });
      const uint8_t kind = c16 ? uint8_t(7) : gs::solfile::kChunkKindState;
      auto rec_size = [&](uint64_t idx) -> size_t {
        const gs::spot::MwNode& nd = tree.node(recs[size_t(idx)].node);
        const size_t k = size_t(nd.num_children);
        const size_t nh = size_t(tmp_solver.num_hands(int(nd.player)));
        return c16 ? (sizeof(float) + k * nh * sizeof(int16_t)) : (k * nh * sizeof(float));
      };
      std::vector<std::string> raw_recs(recs.size());
      gs::solfile::read_chunked(
          fi, *fi.find(sec_name), kind, uint64_t(recs.size()), rec_size,
          [&](uint64_t idx, const char* bytes) { raw_recs[size_t(idx)].assign(bytes, rec_size(idx)); },
          /*require_checksum=*/true);
      // Overwrite the first float (first regret/cum entry for f32, or 4-byte scale header for c16).
      std::memcpy(raw_recs[0].data(), &bad_val, sizeof(float));
      const std::string rebuilt = gs::solfile::chunked_section(
          kind, uint64_t(raw_recs.size()),
          [&](uint64_t idx, std::string& out) { out.append(raw_recs[size_t(idx)]); }, gs::solfile::kZstdLevelState,
          /*checksum=*/true);
      rewrite_container(
          src_path, mut_path, nullptr,
          [&](std::vector<gs::solfile::ContainerSection>& secs) {
            for (auto& s : secs) {
              if (s.name == sec_name) s.bytes = rebuilt;
            }
          });
      check_resume_kformat(mut_path);
    };

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float neg = -1.0f;

    // f32: NaN/Inf in regrets; NaN/Inf/negative in cum_strategy.
    inject_bad_float_in_state(base_f32, false, "state/regrets", qnan);
    inject_bad_float_in_state(base_f32, false, "state/regrets", pinf);
    inject_bad_float_in_state(base_f32, false, "state/cum_strategy", qnan);
    inject_bad_float_in_state(base_f32, false, "state/cum_strategy", pinf);
    inject_bad_float_in_state(base_f32, false, "state/cum_strategy", neg);

    // c16: NaN/Inf/negative in 4-byte block scale header of regrets and cum_strategy.
    inject_bad_float_in_state(base_c16, true, "state/regrets", qnan);
    inject_bad_float_in_state(base_c16, true, "state/regrets", pinf);
    inject_bad_float_in_state(base_c16, true, "state/regrets", neg);
    inject_bad_float_in_state(base_c16, true, "state/cum_strategy", qnan);
    inject_bad_float_in_state(base_c16, true, "state/cum_strategy", pinf);
    inject_bad_float_in_state(base_c16, true, "state/cum_strategy", neg);
  }

  // (2) Resuming a Full save with mismatched isomorphism option -> Code::kUnsupported.
  {
    Status cs;
    JobRef job(job_create("mw3_postflop", cs));
    CHECK(cs.ok() && bool(job));
    CHECK(job->build_from_file(base_f32, {"mw3_postflop", 1, Performance::kBalanced, R"({"isomorphism":false})"}).ok());
    const Progress prog = wait_for(*job.p, JobState::kReady);
    CHECK_EQ(static_cast<int>(prog.state), static_cast<int>(JobState::kFailed));
    CHECK_EQ(static_cast<int>(prog.error.code), static_cast<int>(Code::kUnsupported));
  }

  // (3) Corrupt file whose stored spot has 0 compatible 3-hand triples -> Code::kFormat (not Code::kIo).
  {
    const json zero_triple_spot =
        make_mw3_spot_json("QsJh2h7c4d", 80, {120, 120, 120}, {"AsKs", "AsKs", "AsKs"}, "50%", "a");
    rewrite_container(base_f32, mut_path, [&](json& h) { h["spot"] = zero_triple_spot; }, nullptr);
    check_all_three_kformat(mut_path);
  }

  std::error_code ec;
  std::filesystem::remove(base_f32, ec);
  std::filesystem::remove(base_c16, ec);
  std::filesystem::remove(mut_path, ec);
}

// ---------------------------------------------------------------------------------------------------------
// 9. Overwriting an opened Full file with SaveMode::kStandard (dropping resumable & kFull) and
//    Save As Full after external modification on disk (Code::kIo).

TEST(mw3_api_overwrite_full_and_disk_modification) {
  using namespace gs::api;

  const std::string spot =
      make_mw3_spot_json("QsJh2h7c4d", 80, {120, 120, 120}, {"AA,QQ", "KK,JJ", "TT,99"}, "50%", "a").dump();
  const std::string path1 = scratch_file("mw3_overwrite_full1.isol").string();
  const std::string path2 = scratch_file("mw3_overwrite_full2.isol").string();
  const std::string other_path = scratch_file("mw3_overwrite_other.isol").string();

  Status cs;
  JobRef job(job_create("mw3_postflop", cs));
  CHECK(cs.ok() && bool(job));
  if (!job) return;
  CHECK(job->build(spot, {"mw3_postflop", 1, Performance::kBalanced, ""}).ok());
  CHECK_EQ(static_cast<int>(wait_for(*job.p, JobState::kReady).state), static_cast<int>(JobState::kReady));
  Targets t;
  t.target_metric = 0.0;
  t.max_iterations = 8;
  CHECK(job->go(t).ok());
  CHECK_EQ(static_cast<int>(wait_for(*job.p, JobState::kFinished).state), static_cast<int>(JobState::kFinished));

  CHECK(job->save(path1, SaveMode::kFull).status.ok());
  CHECK(job->save(path2, SaveMode::kFull).status.ok());

  // (a) Open path1 (Full) -> overwrite path1 in place with SaveMode::kStandard -> drops resumable & kFull.
  {
    Status os;
    SolRef opened(solution_open(path1, kLoadDefault, os));
    CHECK(os.ok() && bool(opened));
    if (!opened) return;
    CHECK(opened->capabilities().resumable);
    CHECK((opened->capabilities().save_modes & (1u << uint32_t(SaveMode::kFull))) != 0u);

    const SaveResult sr = opened->save(path1, SaveMode::kStandard);
    CHECK(sr.status.ok());

    const Capabilities after = opened->capabilities();
    CHECK(!after.resumable);
    CHECK((after.save_modes & (1u << uint32_t(SaveMode::kFull))) == 0u);
    CHECK((after.save_modes & (1u << uint32_t(SaveMode::kStandard))) != 0u);

    const SaveResult bad_full = opened->save(other_path, SaveMode::kFull);
    CHECK_EQ(static_cast<int>(bad_full.status.code), static_cast<int>(Code::kUnsupported));

    const SolutionProbe pr = probe_solution(path1);
    CHECK(pr.status.ok());
    CHECK(pr.save_mode == "standard");
    CHECK(!pr.resumable);
  }

  // (b) Open path2 (Full) -> modify path2 on disk -> Save As Full must fail with Code::kIo.
  {
    Status os;
    SolRef opened(solution_open(path2, kLoadDefault, os));
    CHECK(os.ok() && bool(opened));
    if (!opened) return;

    // Modify path2 on disk (append extra bytes so file_size changes).
    {
      std::ofstream app(path2, std::ios::binary | std::ios::app);
      const char extra[16] = {};
      app.write(extra, sizeof extra);
      app.close();
    }

    const SaveResult sr = opened->save(other_path, SaveMode::kFull);
    CHECK_EQ(static_cast<int>(sr.status.code), static_cast<int>(Code::kIo));
  }

  std::error_code ec;
  std::filesystem::remove(path1, ec);
  std::filesystem::remove(path2, ec);
  std::filesystem::remove(other_path, ec);
}

// ---------------------------------------------------------------------------------------------------------
// 10. Concurrent opened->memory_bytes() racing with first Turn opened->node(kValues) lazy thread-pool resize.

TEST(mw3_api_concurrent_memory_bytes_and_first_turn_query) {
  using namespace gs::api;

  const std::string spot =
      make_mw3_spot_json("Ks7s2s5h", 80, {120, 120, 120}, {"AA,QQ,JTs", "KK,JJ,AQs", "TT,99,KQs"}, "50%", "a").dump();
  const std::string path = scratch_file("mw3_concurrent_turn.isol").string();

  Status cs;
  JobRef job(job_create("mw3_postflop", cs));
  CHECK(cs.ok() && bool(job));
  if (!job) return;
  CHECK(job->build(spot, {"mw3_postflop", 2, Performance::kBalanced, R"({"isomorphism":true})"}).ok());
  CHECK_EQ(static_cast<int>(wait_for(*job.p, JobState::kReady).state), static_cast<int>(JobState::kReady));
  Targets t;
  t.target_metric = 0.0;
  t.max_iterations = 6;
  CHECK(job->go(t).ok());
  CHECK_EQ(static_cast<int>(wait_for(*job.p, JobState::kFinished).state), static_cast<int>(JobState::kFinished));
  CHECK(job->save(path, SaveMode::kStandard).status.ok());

  for (int round = 0; round < 6; ++round) {
    Status os;
    SolRef opened(solution_open(path, kLoadDefault, os));
    CHECK(os.ok() && bool(opened));
    if (!opened) break;

    std::atomic<bool> stop{false};
    std::atomic<bool> start_query{false};
    std::atomic<uint64_t> min_mem{UINT64_MAX};
    std::atomic<uint64_t> reads{0};

    std::thread reader([&] {
      start_query.store(true, std::memory_order_release);
      while (!stop.load(std::memory_order_acquire)) {
        const uint64_t m = opened->memory_bytes();
        uint64_t cur = min_mem.load(std::memory_order_relaxed);
        while (m < cur && !min_mem.compare_exchange_weak(cur, m, std::memory_order_relaxed)) {}
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });

    while (!start_query.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    NodeQuery q;
    q.path = "-";
    q.fields = kValues | kEquity;
    q.allow_stale_values = false;
    const NodeView nv = opened->node(q);
    stop.store(true, std::memory_order_release);
    reader.join();

    CHECK(nv.status.ok());
    CHECK(reads.load() > 0);
    CHECK(min_mem.load() > 0 && min_mem.load() != UINT64_MAX);
    CHECK(opened->memory_bytes() >= min_mem.load());
  }

  std::error_code ec;
  std::filesystem::remove(path, ec);
}
