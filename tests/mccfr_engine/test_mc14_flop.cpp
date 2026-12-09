// MC14: standalone three-way postflop spots (docs/design/mc14.md §6-§7): check_spot of three-seat gs.spot/2
// files, the FlopGame's payoffs against gs::settle_pots, ES-MCCFR on a small river spot with exact best responses
// (each seat's gain shrinks with training; two seeds agree), and the sampled best-response estimate on a bucketed
// flop spot.
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <thread>
#include <nlohmann/json.hpp>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/flop_game.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

using nlohmann::json;
namespace nlhe = gs::mccfr::nlhe;

namespace {

// Three seats in postflop order, pot 900 (9 bb), the coarse tree (50% pot, raises all-in). MID has no entry
// of its own (plays IP's sizes).
json flop_spot(const std::string& board = "QsJh2h", std::array<int, 3> stacks = {9000, 9000, 9000},
               std::array<std::string, 3> ranges = {"22+,A2s+,K9s+,QTs+,JTs,ATo+,KJo+",
                                                    "22+,A2s+,K5s+,Q8s+,J8s+,T8s+,98s,A8o+,KTo+,QTo+,JTo",
                                                    "22+,A2s+,K2s+,Q5s+,J7s+,T7s+,97s+,87s,A2o+,K9o+,Q9o+,J9o+,T9o"}) {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"bb", 100}, {"chip_unit", 1}};
  const char* ids[3] = {"SB", "BB", "BTN"};
  s["seats"] = json::array();
  for (int i = 0; i < 3; ++i) s["seats"].push_back({{"id", ids[i]}, {"stack", stacks[size_t(i)]}, {"range", ranges[size_t(i)]}});
  const int n = int(board.size()) / 2;
  s["start"] = {{"street", n == 3 ? "flop" : n == 4 ? "turn" : "river"}, {"board", board}, {"pot", 900}};
  json t = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"})
    t["sizes"][st] = {{{"role", "OOP"}, {"bet", "50%"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "50%"}, {"raise", "a"}}};
  s["tree"] = t;
  return s;
}

std::shared_ptr<const nlhe::Bucketing> synthetic(uint32_t b) {
  return std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({b, b, b}));
}

gs::mccfr::TrainerOptions options(uint64_t seed) {
  gs::mccfr::TrainerOptions o;
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = seed;
  o.iterations_per_round = 4096;
  o.batch = 256;
  o.epoch_iterations = o.iterations_per_round;  // linear-style discounting per round
  o.pass_every = 0;
  return o;
}

}  // namespace

// check_spot routes three seats to the multiway checker: normalized (flop sorted, MID's sizes explicit), keyed,
// with the refusals of what a multiway tree cannot do.
TEST(mc14_check_three_seat_spots) {
  json s = flop_spot("2hQsJh");
  const gs::api::SpotCheck c = gs::api::check_spot(s.dump());
  if (!c.status.ok()) std::fprintf(stderr, "check: %s at %s\n", c.status.message.c_str(), c.status.location.c_str());
  CHECK(c.status.ok());
  CHECK(c.spot_key.rfind("3:", 0) == 0);
  const json n = json::parse(c.normalized_json);
  CHECK(n["start"]["board"] == "QsJh2h");
  CHECK(n["seats"].size() == 3 && n["seats"][0]["committed"] == 300);
  CHECK(n["tree"]["sizes"]["flop"].size() == 3 && n["tree"]["sizes"]["flop"][1]["seat"] == "BB");
  CHECK(n["tree"]["sizes"]["flop"][1]["bet"] == n["tree"]["sizes"]["flop"][2]["bet"]);  // MID = IP's sizes
  // Normalization is a fixed point and keys equal.
  const gs::api::SpotCheck c2 = gs::api::check_spot(c.normalized_json);
  CHECK(c2.status.ok() && c2.normalized_json == c.normalized_json && c2.spot_key == c.spot_key);
  // The compiled spot.
  const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(s.dump());
  CHECK(ms.players == 3 && ms.tree.starting_pot == 900 && ms.tree.stack[2] == 9000);
  CHECK(gs::spot::MultiwayTree(ms.tree).size() > 100);
  // Refusals.
  json four = s;
  four["seats"].push_back({{"id", "CO"}, {"stack", 9000}, {"range", "AA"}});
  CHECK(gs::api::check_spot(four.dump()).status.location == "/seats");
  json d3 = s;
  d3["tree"]["sizes"]["flop"][0]["dont_3bet"] = true;
  CHECK(gs::api::check_spot(d3.dump()).status.location == "/tree/sizes/flop/0/dont_3bet");
  json edits = s;
  edits["tree"]["edits"] = json::array({{{"op", "raise_cap"}, {"at", "-"}, {"cap", 1}}});
  CHECK(gs::api::check_spot(edits.dump()).status.location == "/tree/edits");
  json mid = s;
  mid["tree"]["sizes"]["flop"].push_back({{"role", "MID"}, {"bet", "33%"}, {"raise", "a"}});
  const gs::api::SpotCheck cm = gs::api::check_spot(mid.dump());
  CHECK(cm.status.ok() && json::parse(cm.normalized_json)["tree"]["sizes"]["flop"][1]["bet"] == "33%");
  json nochips = s;
  nochips["seats"][0]["stack"] = 0;
  nochips["seats"][1]["stack"] = 0;
  CHECK(gs::api::check_spot(nochips.dump()).status.location == "/seats");
  json dead = s;  // ranges that cannot be dealt together
  dead["seats"][0]["range"] = "AA";
  dead["seats"][1]["range"] = "AA";
  dead["seats"][2]["range"] = "AA";
  CHECK(gs::api::check_spot(dead.dump()).status.location == "/seats");
}

// Every terminal pays what gs::settle_pots pays (the root pot as dead money, added back for seat 0, which
// carries it in the PotInput), with side pots from unequal stacks and rake.
TEST(mc14_flop_game_payoffs_equal_settle_pots) {
  for (bool rake : {false, true}) {
    json s = flop_spot("QsJh2h", {9000, 2500, 6000});
    if (rake) s["game"]["rake"] = {{"pct", 5}, {"cap", 300}};
    const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(s.dump());
    const nlhe::FlopGame g(ms, synthetic(8));
    const auto& pt = g.tree();
    nlhe::FlopGame::Deal d{};
    int checked = 0, side = 0;
    for (uint32_t node = 0; node < pt.size(); ++node) {
      if (pt.nodes[node].kind != gs::mccfr::NodeKind::kTerminal) continue;
      const gs::PotInput in = g.pot_input(node);
      side += gs::build_pots(in).count > 1;
      for (int k = 0; k < 3; ++k) {
        gs::mccfr::RngStream rng(31, node, uint32_t(k), gs::mccfr::RngPurpose::kTraversal);
        g.deal(rng, d);
        std::array<gs::HandRank, gs::kMaxSeats> ranks{};
        for (int p = 0; p < 3; ++p) {
          std::array<gs::Card, 7> cards{d.hole[size_t(p)].c1, d.hole[size_t(p)].c2};
          std::copy(d.board.begin(), d.board.end(), cards.begin() + 2);
          ranks[size_t(p)] = gs::evaluate_hand(std::span<const gs::Card>(cards.data(), 7));
        }
        const gs::Settlement st = gs::settle_pots(in, std::span<const gs::HandRank>(ranks.data(), 3), g.rake());
        for (int p = 0; p < 3; ++p) {
          const double want = st.net[size_t(p)] + (p == 0 ? double(in.dead[0]) : 0.0);
          const double got = g.utility(node, p, d);
          if (std::abs(want - got) > 1e-9) {
            std::fprintf(stderr, "node %u seat %d: %.6f vs settle_pots %.6f\n", node, p, got, want);
            CHECK(false);
          }
        }
        ++checked;
      }
    }
    CHECK(checked > 500 && side > 20);
  }
}

// A small river spot solved by ES-MCCFR with combo classes (exact information), measured exactly: each seat's
// best-response gain shrinks with training, two seeds land on close values.
TEST(mc14_river_exact_best_response) {
  const json s = flop_spot("QsJh2h7c3d", {6000, 6000, 6000}, {"AQ,KQ,JT,99", "QJ,KJ,22,A7s", "AA,QT,T9,77"});
  const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(s.dump());
  const nlhe::FlopGame g(ms, nullptr, nlhe::FlopGame::Classes::kCombos);
  gs::ThreadPoolOptions po;
  po.num_threads = 4;
  gs::ThreadPool pool(po);
  std::array<std::vector<double>, 2> values;
  std::array<double, 2> final_nc{};
  for (int run = 0; run < 2; ++run) {
    gs::mccfr::Trainer<nlhe::FlopGame> tr(g, options(11 + uint64_t(run)), pool);
    auto pol = [&](uint32_t node, uint32_t cls, double* out) { tr.average_strategy(node, cls, out); };
    tr.run_rounds(1);
    const gs::mccfr::ExactResult early = gs::mccfr::evaluate_exact(g, pol);
    tr.run_rounds(39);
    const gs::mccfr::ExactResult late = gs::mccfr::evaluate_exact(g, pol);
    std::printf("  seed %d: NashConv %.1f -> %.1f chips (pot 900); gains", 11 + run, early.nash_conv, late.nash_conv);
    for (int p = 0; p < 3; ++p) std::printf(" %.1f", late.best_response[size_t(p)] - late.value[size_t(p)]);
    std::printf("; values %.1f %.1f %.1f\n", late.value[0], late.value[1], late.value[2]);
    CHECK(late.nash_conv < early.nash_conv);
    CHECK(late.nash_conv < 0.05 * 900);
    for (int p = 0; p < 3; ++p) CHECK(late.best_response[size_t(p)] >= late.value[size_t(p)] - 1e-9);
    values[size_t(run)] = late.value;
    final_nc[size_t(run)] = late.nash_conv;
  }
  // Stability across seeds: values within the larger NashConv (an epsilon-equilibrium's values are not unique
  // in a three-player game; this checks the two runs land in the same region, not uniqueness).
  for (int p = 0; p < 3; ++p)
    CHECK(std::abs(values[0][size_t(p)] - values[1][size_t(p)]) <= std::max(final_nc[0], final_nc[1]) + 0.02 * 900);
}

// A bucketed flop spot: training runs (deterministic: the same store hash twice) and the sampled best-response
// estimate gives each seat a gain >= 0 that falls with training.
TEST(mc14_flop_sampled_best_response) {
  const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(flop_spot().dump());
  const nlhe::FlopGame g(ms, synthetic(8));
  gs::ThreadPoolOptions po;
  po.num_threads = 4;
  gs::ThreadPool pool(po);
  gs::mccfr::Trainer<nlhe::FlopGame> tr(g, options(5), pool), again(g, options(5), pool);
  tr.run_rounds(2);
  again.run_rounds(2);
  CHECK(tr.store().hash() == again.store().hash());
  const nlhe::SampledFlopGame sample(g, 20000, 99);
  auto pol = [&](uint32_t node, uint32_t cls, double* out) { tr.average_strategy(node, cls, out); };
  const gs::mccfr::ExactResult early = gs::mccfr::evaluate_exact(sample, pol);
  tr.run_rounds(14);
  const gs::mccfr::ExactResult late = gs::mccfr::evaluate_exact(sample, pol);
  std::printf("  sampled (20000 deals) gains, 2 -> 16 rounds:");
  for (int p = 0; p < 3; ++p)
    std::printf(" %.1f->%.1f", early.best_response[size_t(p)] - early.value[size_t(p)],
                late.best_response[size_t(p)] - late.value[size_t(p)]);
  std::printf(" chips (pot 900)\n");
  for (int p = 0; p < 3; ++p) CHECK(late.best_response[size_t(p)] >= late.value[size_t(p)] - 1e-9);
  CHECK(late.nash_conv < early.nash_conv);
}

// The API: nlhe_mccfr estimates a three-way postflop spot (decisions per street, the bucket store); the build
// refuses it cleanly (kUnsupported) until a backend serves these spots; hu_postflop refuses three seats.
TEST(mc14_api_three_way_spot_estimate_and_build) {
  const std::string s = flop_spot().dump();
  const gs::api::Estimate e = gs::api::estimate(
      s, {"nlhe_mccfr", 0, gs::api::Performance::kBalanced, R"({"buckets":{"flop":200,"turn":200,"river":200}})"});
  if (!e.status.ok()) std::fprintf(stderr, "estimate: %s\n", e.status.message.c_str());
  CHECK(e.status.ok() && e.streets.size() == 3 && e.streets[0].decisions > 0 && e.bytes > 0);
  if (!e.status.ok()) return;
  const json d = json::parse(e.details_json);
  CHECK(d["seats"] == 3 && d["buckets"][0] == 200);
  std::printf("  coarse three-way flop spot: %s, store %.2f MB at 200 buckets\n", e.details_json.c_str(),
              double(e.bytes) / 1e6);
  gs::api::Status cs;
  gs::api::Job* job = gs::api::job_create("nlhe_mccfr", cs);
  CHECK(job != nullptr);
  if (job) {
    const gs::api::Status b = job->build(s, {"nlhe_mccfr", 2, gs::api::Performance::kBalanced, "{}"});
    bool refused = b.code == gs::api::Code::kUnsupported;
    for (int i = 0; i < 5000 && b.ok() && !refused; ++i) {  // an asynchronous build reports through progress
      const gs::api::Progress p = job->progress(0);
      if (p.state == gs::api::JobState::kFailed) refused = p.error.code == gs::api::Code::kUnsupported;
      if (p.state == gs::api::JobState::kFailed || p.state == gs::api::JobState::kReady) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(refused);
    gs_api_job_release(job);
  }
  const gs::api::Estimate hu = gs::api::estimate(s, {"hu_postflop", 0, gs::api::Performance::kBalanced, ""});
  CHECK(!hu.status.ok() && hu.status.location == "/seats");
}

// Review fix: FlopGame refuses ranges it cannot deal (as its header says, and as PreflopGame's check_dealable):
// no deal with the board at all, and ranges that deal but so rarely that no trial deal succeeds (deal() would spin
// for 2^26 tries and then throw inside training).
TEST(mc14_flop_game_dealability) {
  const gs::spot::MultiwaySpot base = gs::spot::compile_multiway(flop_spot().dump());
  bool built = true;
  try {
    nlhe::FlopGame g(base, synthetic(4));
  } catch (const std::exception&) {
    built = false;
  }
  CHECK(built);
  const auto refused = [](const gs::spot::MultiwaySpot& s, const char* what) {
    try {
      nlhe::FlopGame g(s, synthetic(4));
    } catch (const std::invalid_argument& e) {
      const bool named = std::string(e.what()).find(what) != std::string::npos;
      if (!named) std::fprintf(stderr, "  refused: %s\n", e.what());
      return named;
    }
    return false;
  };
  const auto only = [](std::initializer_list<std::pair<const char*, float>> combos) {
    gs::Range r;
    for (const auto& [text, w] : combos) {
      const gs::Range one = gs::Range::parse(text);
      for (int c = 0; c < gs::kNumCombos; ++c)
        if (one.weight(c) > 0) r.set_weight(c, w);
    }
    return r;
  };
  // No deal: every seat holds AsAh or AdAc (two combos, three seats).
  gs::spot::MultiwaySpot none = base;
  for (int s = 0; s < 3; ++s) none.ranges[size_t(s)] = only({{"AsAh", 1.f}, {"AdAc", 1.f}});
  CHECK(refused(none, "cannot be dealt"));
  // A deal exists (seat 0 KsKh or seat 1 TsTh), but at weight 1e-9 against AsAh: about 2e-9 of the draws, so the
  // 2^20 trial deals almost surely find none.
  gs::spot::MultiwaySpot rare = base;
  rare.ranges[0] = only({{"AsAh", 1.f}, {"KsKh", 1e-9f}});
  rare.ranges[1] = only({{"AsAh", 1.f}, {"TsTh", 1e-9f}});
  rare.ranges[2] = only({{"9s9h", 1.f}});
  CHECK(refused(rare, "almost never deal"));
  // Narrow but fine: seat 0 and 1 overlap on half their draws.
  gs::spot::MultiwaySpot narrow = rare;
  narrow.ranges[0] = only({{"AsAh", 1.f}, {"KsKh", 1.f}});
  narrow.ranges[1] = only({{"AsAh", 1.f}, {"TsTh", 1.f}});
  built = true;
  try {
    nlhe::FlopGame g(narrow, synthetic(4));
    gs::mccfr::RngStream rng(1, 0, 0, gs::mccfr::RngPurpose::kTraversal);
    nlhe::FlopGame::Deal d{};
    g.deal(rng, d);
    CHECK(!(gs::combo_mask(d.combo[0]) & gs::combo_mask(d.combo[1])));
  } catch (const std::exception&) {
    built = false;
  }
  CHECK(built);
}
