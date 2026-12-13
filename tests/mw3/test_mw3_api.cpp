// Phase 2 integration tests for the gs::api "mw3_postflop" engine and MC14 FlopGame exact cross-check.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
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
