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

#include <filesystem>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/gsol.hpp"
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

// The API: nlhe_mccfr estimates a three-way postflop spot (decisions per street, the bucket store);
// hu_postflop refuses three seats.
TEST(mc14_api_three_way_spot_estimate) {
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
  const gs::api::Estimate hu = gs::api::estimate(s, {"hu_postflop", 0, gs::api::Performance::kBalanced, ""});
  CHECK(!hu.status.ok() && hu.status.location == "/seats");
}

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
using JobRef = Ref<gs::api::Job, gs_api_job_release>;
using SolRef = Ref<gs::api::Solution, gs_api_solution_release>;

gs::api::Progress wait_for(gs::api::Job& j, gs::api::JobState s, double seconds = 300) {
  const auto t0 = std::chrono::steady_clock::now();
  gs::api::Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s || p.state == gs::api::JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) {
      std::fprintf(stderr, "  wait_for(%d) timed out in state %d, phase %s, iteration %u\n", int(s), int(p.state),
                   p.phase.c_str(), p.iteration);
      return p;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}
gs::api::Progress go(gs::api::Job& job, uint32_t rounds) {
  gs::api::Targets t;
  t.target_metric = 0;
  t.max_iterations = rounds;
  job.go(t);
  return wait_for(job, gs::api::JobState::kFinished);
}
const std::string kFlop3Opts =
    R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":5,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"value_deals":8192,"value_seconds":0,"metric_deals":8192})";
// value_seconds 0: no time cap, so every machine draws the same deals (a slow runner under MC19's default 0.75 s cap
// drew fewer, and the root values' comparison with the measure failed on noise).
gs::api::Progress run3(gs::api::Job& job, const std::string& spot, uint32_t rounds) {
  if (!job.build(spot, {"nlhe_mccfr", 2, gs::api::Performance::kBalanced, kFlop3Opts}).ok()) return {};
  const gs::api::Progress p = wait_for(job, gs::api::JobState::kReady);
  return p.state == gs::api::JobState::kReady ? go(job, rounds) : p;
}
gs::api::NavResult nav3(gs::api::Solution& s, const std::string& path,
                        uint32_t fields = gs::api::kStrategy | gs::api::kReach) {
  gs::api::NodeQuery q;
  q.path = path;
  q.fields = fields;
  q.with_line = true;
  return s.navigate(q);
}
const gs::api::Metric* metric3(const gs::api::MetricVec& m, const std::string& id) {
  for (const gs::api::Metric& x : m)
    if (x.id == id) return &x;
  return nullptr;
}
std::filesystem::path scratch3(const std::string& name) {
  const std::filesystem::path d = std::filesystem::temp_directory_path() / "gpusolver_mc14_tests";
  std::filesystem::create_directories(d);
  return d / name;
}
}  // namespace

// Review scope gap (UA4): a standalone three-way flop spot builds and solves through the API (nlhe_mccfr routes it
// to the three-way postflop backend): the sampled best-response metrics, three-seat node views (live_seats 3, then
// 2 after a fold with pot_players 3 and the folded seat's values 0), chance nodes, Full and Standard saves that
// reopen with the same strategy, and a Full save that continues bit for bit.
TEST(mc14_api_three_way_flop_solve_save_open) {
  using namespace gs::api;
  const std::string spot = flop_spot().dump();
  Status cs;
  {  // No abstraction: refused.
    JobRef j(job_create("nlhe_mccfr", cs));
    CHECK(j->build(spot, {"nlhe_mccfr", 2, Performance::kBalanced, R"({"mode":"deterministic"})"}).ok());
    const Progress p = wait_for(*j.p, JobState::kReady);
    CHECK(p.state == JobState::kFailed && p.error.message.find("abstraction") != std::string::npos);
  }
  JobRef job(job_create("nlhe_mccfr", cs));
  const Progress p = run3(*job.p, spot, 3);
  if (p.state != JobState::kFinished) std::fprintf(stderr, "job: %s\n", p.error.message.c_str());
  CHECK(p.state == JobState::kFinished);
  if (p.state != JobState::kFinished) return;
  for (const char* id : {"exploitability_pct", "exploitability_chips", "gain_pct_seat0", "gain_pct_seat1",
                         "gain_pct_seat2", "ev_seat0", "ev_seat2", "avg_pos_regret_mbb"}) {
    const Metric* m = metric3(p.metrics, id);
    CHECK(m != nullptr);
    if (m) CHECK(std::isfinite(m->value));
  }
  const Metric* ex = metric3(p.metrics, "exploitability_pct");
  CHECK(ex && ex->value >= 0);
  std::printf("  three-way flop spot via the API, 3 rounds: exploitability %.2f%% pot (sampled, 8192 deals)\n",
              ex ? ex->value : -1.0);
  SolRef live(job->solution());
  const Capabilities caps = live->capabilities();
  CHECK(caps.card_abstraction && !caps.runouts && caps.max_seats == 3 && caps.resumable);

  // The root: seat 0 (SB, OOP) acts; three seats live; strategy rows sum to 1; values for each seat.
  const uint32_t all = kStrategy | kReach | kValues | kActionValues;
  const NavResult r = nav3(*live.p, "-", all);
  CHECK(r.status.ok());
  const NodeView& v = r.node;
  CHECK(v.header.kind == NodeKind::kDecision && v.header.street == Street::kFlop && v.header.actor == 0);
  CHECK(v.header.pot == 900 && v.header.board.size() == 3);
  CHECK(v.seats.size() == 3 && v.live_seats == (I32Vec{0, 1, 2}) && v.flags.pot_players == 3);
  CHECK(v.flags.abstracted && !v.flags.runouts);
  const size_t A = v.header.actions.size(), N = size_t(gs::kNumCombos);
  CHECK(A == 2 && v.header.actions[0].token == "X" && v.header.actions[1].token == "B450");
  CHECK(v.strategy.size() == A * N && v.bucket.size() == N);
  CHECK(v.ev.size() == 3 * N && v.ev_se.size() == 3 * N && v.action_ev.size() == A * N);
  CHECK(v.seat_ev.size() == 3 && v.action_freq.size() == A);
  for (size_t c = 0; c < N; ++c) {
    if (!v.present[c]) continue;
    double sum = 0;
    for (size_t a = 0; a < A; ++a) sum += v.strategy[a * N + c];
    CHECK(std::abs(sum - 1) < 1e-4);
  }
  // Seat values: chips won from the pot (each seat's average in [0, pot + what it can win]); they add up to about
  // the pot (the game is zero-sum on top of it).
  double total = 0;
  for (int s = 0; s < 3; ++s) total += v.seat_ev[size_t(s)];
  CHECK(std::abs(total - 900) < 120);
  // The measure's values (ev_seat<s>, mbb/hand of a 100-chip big blind: chips x 10, relative to the root as these)
  // on another sample: the same within the noise of a few thousand deals.
  for (int s = 0; s < 3; ++s) {
    const Metric* m = metric3(p.metrics, "ev_seat" + std::to_string(s));
    CHECK(m && std::abs(m->value / 10 - v.seat_ev[size_t(s)]) < 250);
  }
  std::printf("  root seat values %.0f / %.0f / %.0f (pot 900); measured %.0f / %.0f / %.0f\n", v.seat_ev[0],
              v.seat_ev[1], v.seat_ev[2], metric3(p.metrics, "ev_seat0")->value / 10,
              metric3(p.metrics, "ev_seat1")->value / 10, metric3(p.metrics, "ev_seat2")->value / 10);
  CHECK(live_seat_view(v).live_seats == v.live_seats);  // three-way: unchanged
  // UA4 (gui_contracts.md §4.21): the pot's seats, joint weights and three-way equity; the equities are shares of one
  // joint distribution (they add up to 1), and a combo's equity is a probability.
  {
    const NavResult e = nav3(*live.p, "-", kReach | kEquity | kMatchups | kStrategy);
    CHECK(e.status.ok() && e.node.pot_seats == (I32Vec{0, 1, 2}));
    CHECK(e.node.equity.size() == 3 * N && e.node.matchups.size() == 3 * N && e.node.seat_equity.size() == 3);
    CHECK(e.node.action_freq_real.size() == e.node.header.actions.size());
    if (e.node.seat_equity.size() == 3) {
      CHECK_NEAR(e.node.seat_equity[0] + e.node.seat_equity[1] + e.node.seat_equity[2], 1.0, 1e-3);
      for (double x : e.node.seat_equity) CHECK(x > 0.1 && x < 0.6);
    }
    for (size_t i = 0; i < e.node.equity.size(); ++i) CHECK(e.node.equity[i] >= 0.f && e.node.equity[i] <= 1.f);
  }

  // A fold: SB checks, BB bets, BTN folds: two seats live in a three-way pot; BTN's values are 0.
  const NavResult f = nav3(*live.p, "X/B450/F", all);
  CHECK(f.status.ok() && f.line.size() == 4);
  CHECK(f.node.header.actor == 0 && f.node.live_seats == (I32Vec{0, 1}) && f.node.flags.pot_players == 3);
  CHECK(f.node.header.pot == 1350);
  for (size_t c = 0; c < N; ++c) CHECK(f.node.ev[2 * N + c] == 0.f);
  const NodeView fv = live_seat_view(f.node);
  CHECK(fv.live_seats == f.node.live_seats && fv.ev.size() == 3 * N);  // not mapped to two seats
  CHECK(nav3(*live.p, "SB:X/BB:B450/BTN:F").status.ok());
  // UA4 review fix: SB folds too: a fold terminal with one seat left. It browses as in MC14 for any fields (no
  // showdown: no joint weights or equity, nothing thrown); the opened files below read it as well.
  for (const uint32_t fields : {0u, uint32_t(kStrategy), all | kEquity | kMatchups | kCategories}) {
    const NavResult ff = nav3(*live.p, "X/B450/F/F", fields);
    if (!ff.status.ok()) std::fprintf(stderr, "fold-fold (%u): %s\n", fields, ff.status.message.c_str());
    CHECK(ff.status.ok() && ff.node.header.kind == NodeKind::kTerminalFold);
    CHECK(ff.node.live_seats == (I32Vec{1}) && ff.node.pot_seats == (I32Vec{0, 1, 2}) && ff.node.flags.pot_players == 3);
    CHECK(ff.node.matchups.empty() && ff.node.equity.empty() && ff.node.seat_equity.empty() && ff.node.eqr.empty());
    CHECK(ff.node.header.actions.empty() && ff.node.action_freq_real.empty());
  }
  CHECK(nav3(*live.p, "BB:X").status.code == Code::kInvalidArgument);
  CHECK(nav3(*live.p, "B999").status.code == Code::kNotFound);
  CHECK(nav3(*live.p, "Q").status.code == Code::kInvalidArgument);

  // Chance: after three checks the turn card; a turn decision with four board cards.
  const ChanceView ch = live->chance("X/X/X");
  CHECK(ch.status.ok() && ch.street == Street::kTurn && ch.cards.size() == 52);
  int dead = 0;
  for (const auto& c : ch.cards) dead += c.state == CardState::kDead;
  CHECK(dead == 3);
  const NavResult t = nav3(*live.p, "X/X/X/D3c", all);
  CHECK(t.status.ok() && t.node.header.street == Street::kTurn && t.node.header.board.size() == 4);
  CHECK(nav3(*live.p, "X/X/X/DQs").status.code == Code::kNotFound);
  Status st;
  CHECK(live->canonical_path("X/X/X/D3c", st) == "X/X/X/D3c" && st.ok());

  // Saves.
  const std::filesystem::path full = scratch3("flop3_full.gsol"), stdf = scratch3("flop3_std.gsol");
  CHECK(job->save(full.string(), SaveMode::kFull).status.ok());
  CHECK(job->save(stdf.string(), SaveMode::kStandard).status.ok());
  {
    const gs::solfile::FileInfo fi = gs::solfile::read_container(full.string(), [](const std::string&) { return true; });
    CHECK(fi.header["game"].as_string("game") == "nlhe_postflop3" && fi.header["seats"].as_int("s") == 3);
    CHECK(fi.find("tree/mw") && fi.find("strategy/flop/buckets") && fi.find("strategy/river/buckets"));
    CHECK(fi.find("state/regrets") && fi.find("state/averages"));
    const gs::solfile::FileInfo si = gs::solfile::read_container(stdf.string(), [](const std::string&) { return true; });
    CHECK(!si.find("state/regrets"));
  }
  const SolutionProbe pr = probe_solution(stdf.string());
  CHECK(pr.status.ok() && pr.abstraction_available && !pr.resumable);
  CHECK(probe_solution(full.string()).resumable);
  for (const std::filesystem::path& file : {stdf, full}) {
    Status os;
    SolRef opened(solution_open(file.string(), kLoadDefault, os));
    if (!os.ok()) std::fprintf(stderr, "open: %s\n", os.message.c_str());
    CHECK(os.ok() && bool(opened));
    if (!opened) continue;
    CHECK(opened->capabilities().resumable == (file == full));
    CHECK(nav3(*opened.p, "X/B450/F/F", kStrategy | kReach | kEquity | kMatchups).status.ok());  // UA4 review fix
    for (const std::string& path : {std::string("-"), std::string("X/X/X/D3c"), std::string("X/B450/F")}) {
      const NavResult a = nav3(*live.p, path), b = nav3(*opened.p, path);
      CHECK(b.status.ok() && b.node.strategy.size() == a.node.strategy.size());
      double maxd = 0;
      for (size_t i = 0; i < a.node.strategy.size(); ++i)
        maxd = std::max(maxd, double(std::abs(a.node.strategy[i] - b.node.strategy[i])));
      CHECK(maxd < 1e-6);
      CHECK(b.node.live_seats == a.node.live_seats && b.node.flags.pot_players == 3);
    }
    const NavResult bv = nav3(*opened.p, "-", kValues);
    CHECK(bv.status.ok() && bv.node.ev.size() == 3 * N);
    // Save As of the opened file (Standard) reopens the same.
    const std::filesystem::path again = scratch3("flop3_again.gsol");
    CHECK(opened->save(again.string(), SaveMode::kStandard).status.ok());
    SolRef o2(solution_open(again.string(), kLoadDefault, os));
    CHECK(os.ok() && bool(o2) && nav3(*o2.p, "-").node.strategy == nav3(*opened.p, "-").node.strategy);
  }

  // A Full save continues bit for bit (deterministic mode): 3 + 3 rounds = 6 rounds.
  JobRef b(job_create("nlhe_mccfr", cs));
  CHECK(b->build_from_file(full.string(), {"nlhe_mccfr", 2, Performance::kBalanced, ""}).ok());
  const Progress pb = wait_for(*b.p, JobState::kReady);
  if (pb.state != JobState::kReady) std::fprintf(stderr, "resume: %s\n", pb.error.message.c_str());
  CHECK(pb.state == JobState::kReady);
  CHECK(go(*b.p, 6).state == JobState::kFinished);
  JobRef c(job_create("nlhe_mccfr", cs));
  CHECK(run3(*c.p, spot, 6).state == JobState::kFinished);
  SolRef sb(b->solution()), sc(c->solution());
  for (const std::string& path : {std::string("-"), std::string("X/X/X/D3c"), std::string("X/B450/F")}) {
    const NavResult x = nav3(*sb.p, path), y = nav3(*sc.p, path);
    CHECK(x.status.ok() && y.status.ok() && x.node.strategy == y.node.strategy);
  }
  // A Standard save does not continue.
  JobRef d(job_create("nlhe_mccfr", cs));
  CHECK(d->build_from_file(stdf.string(), {"nlhe_mccfr", 2, Performance::kBalanced, ""}).ok());
  CHECK(wait_for(*d.p, JobState::kReady).state == JobState::kFailed);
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

// UA5: a three-way postflop spot with cap tiers by players who saw the flop: the tier for three is its one cap
// (normalized with the tiers kept), the FlopGame settles with it; tiers by players dealt in are refused there.
TEST(mc14_ua5_rake_cap_tiers_three_way) {
  json s = flop_spot("QsJh2h", {9000, 2500, 6000});
  s["game"]["rake"] = {{"pct", 5},
                       {"cap", 400},
                       {"cap_tiers", {{"by", "saw_flop"},
                                      {"tiers", {{{"players_gte", 2}, {"cap", 100}}, {{"players_gte", 3}, {"cap", 200}}}}}}};
  const gs::api::SpotCheck c = gs::api::check_spot(s.dump());
  CHECK(c.status.ok());
  if (!c.status.ok()) std::fprintf(stderr, "check: %s at %s\n", c.status.message.c_str(), c.status.location.c_str());
  const json n = json::parse(c.normalized_json.empty() ? "{}" : c.normalized_json);
  CHECK(n["game"]["rake"]["cap"] == 400 && n["game"]["rake"]["cap_tiers"]["tiers"].size() == 2);
  const gs::spot::MultiwaySpot ms = gs::spot::compile_multiway(s.dump());
  CHECK(ms.rake_cap && *ms.rake_cap == 200);
  const nlhe::FlopGame g(ms, synthetic(8));
  CHECK(g.rake().cap == 200 && g.rake().rate == 0.05);
  json dealt = s;
  dealt["game"]["rake"]["cap_tiers"]["by"] = "dealt";
  CHECK(gs::api::check_spot(dealt.dump()).status.location == "/game/rake/cap_tiers/by");
  // A tier cap of 0 for three players with a rake: the spot is solved rake-free, and the check says so at the tier.
  json zero = s;
  zero["game"]["rake"]["cap_tiers"]["tiers"][1]["cap"] = 0;
  const gs::api::SpotCheck cz = gs::api::check_spot(zero.dump());
  bool warned = false;
  for (const auto& d : cz.diagnostics)
    warned = warned || (d.pointer == "/game/rake/cap_tiers/tiers/1/cap" && d.severity == 1);
  CHECK(cz.status.ok() && warned);
  CHECK(*gs::spot::compile_multiway(zero.dump()).rake_cap == 0);
}
