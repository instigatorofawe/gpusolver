// MC11c step 2, work unit U4 (docs/design/mc11c.md §10.11): the full-width trainer in the mc11c_converge harness.
// The wrapper over a fake trainer core (steps, iterations, the profile, the postflop rows as a TablePolicy the
// flop-set evaluator reads, the schedule), the harness's options per game ((d) needs flop sampling and residency;
// backends; GPU options), the class tables per game; and the real trainer through the harness: bit for bit
// pushfold_exact's DCFR on (a) and (b) with the references' tolerance, and on a tiny game (c) an evaluable postflop
// whose abstract NashConv falls.
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/converge.hpp"
#include "mccfr_engine/converge_fw.hpp"
#include "mccfr_engine/fw_engines.hpp"
#include "mccfr_engine/hu_flops_eval.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace pf = gs::pushfold;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
namespace cv = gs::mccfr::nlhe::converge;
using nlohmann::json;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";
const fs::path kExamples = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2";

// Runs f (a case that needed a work unit's code; every unit is merged, so any exception fails it).
template <class F>
bool unless_pending(const char*, F&& f) {
  f();
  return true;
}

template <class F>
bool throws_invalid(F&& f, const char* needle = nullptr) {
  try {
    f();
  } catch (const std::invalid_argument& e) {
    return !needle || std::string(e.what()).find(needle) != std::string::npos;
  }
  return false;
}

std::array<gs::Card, 3> cards3(const char* s) {
  const auto v = gs::parse_cards(s);
  return {(*v)[0], (*v)[1], (*v)[2]};
}

// Game (c) small: the HU blueprint example at 5 bb (three flop roots), one bet size a street, no raises (raise cap 0:
// bet, call, fold), one flop, synthetic buckets (the tool's reduced smoke, without its raises).
struct SmallReduced {
  std::unique_ptr<rules::PreflopTree> tree;
  nlhe::GameSettings settings;
  std::unique_ptr<nlhe::PreflopGame> game;
  SmallReduced() {
    std::ifstream f(kExamples / "hu_100bb_blueprint.ispot");
    json s = json::parse(f)["spot"];
    const int64_t bb = s["game"].value("bb", int64_t(100));
    for (json& seat : s["seats"]) seat["stack"] = 5 * bb;
    for (json& entry : s["tree"]["postflop"]) {
      json& e = entry["tree"];
      for (const char* st : {"flop", "turn", "river"})
        for (json& r : e["sizes"][st]) {
          r["bet"] = std::string(st) == "flop" ? "50" : "75";
          r["raise"] = "3x";
        }
      e["raise_cap"] = {0, 0, 0};
    }
    const gs::spot::CheckResult cr = gs::spot::check_preflop(s.dump());
    if (const auto* e = cr.first_error()) throw std::runtime_error(e->message);
    rules::CompileResult c = rules::compile_json(cr.normalized_json);
    if (!c.ok) throw std::runtime_error("compile");
    tree = std::make_unique<rules::PreflopTree>(std::move(c.tree));
    settings.blueprint = std::make_shared<const nlhe::Blueprint>(*tree, cr.normalized_json);
    settings.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({4, 4, 4}));
    settings.flops = {{cards3("Kd7h2c"), 1.0}};
    game = std::make_unique<nlhe::PreflopGame>(*tree, settings);
  }
};

// A fake trainer core: a fixed profile and postflop rows, iterate() recorded.
class FakeCore final : public cv::FwCore {
 public:
  FakeCore(std::vector<double> pre, std::vector<float> post, bool has_post)
      : pre_(std::move(pre)), post_(std::move(post)), has_post_(has_post) {}
  void iterate(int64_t n) override {
    calls.push_back(n);
    it_ += n;
  }
  int64_t iterations() const override { return it_; }
  std::vector<double> average_profile() const override { return pre_; }
  bool has_postflop() const override { return has_post_; }
  std::vector<float> average_postflop() const override { return post_; }
  std::vector<int64_t> calls;

 private:
  std::vector<double> pre_;
  std::vector<float> post_;
  bool has_post_;
  int64_t it_ = 0;
};

}  // namespace

// The wrapper: one step = per_step iterations of the core (at least 1), its profile, the postflop rows as a
// TablePolicy of the game (null without postflop), NaN proxy, no FullWidthTrainer behind a fake; refusals; the
// schedule by iterations; and the flop-set evaluator reading the rows (zero-sum values, finite bounds).
TEST(mc11c_fw_harness_wrapper_with_fake_core) {
  const SmallReduced g;
  const std::vector<double> pre = pf::uniform_profile(*g.tree);
  const uint64_t n_post = nlhe::TablePolicy::size_for(*g.game);
  CHECK(n_post > 0);
  std::vector<float> post(n_post);
  for (uint64_t i = 0; i < n_post; ++i) post[i] = float(1 + i % 3);

  auto core = std::make_unique<FakeCore>(pre, post, true);
  FakeCore* fake = core.get();
  std::unique_ptr<cv::ConvergeTrainer> tr = cv::make_fw_trainer(std::move(core), 5, g.game.get());
  CHECK(tr->name() == "fw");
  CHECK_EQ(tr->iterations(), uint64_t(0));
  CHECK(std::isnan(tr->proxy_mbb()));
  CHECK(cv::full_width_of(*tr) == nullptr);
  const std::vector<double> sched = cv::snapshot_schedule(5, 20, 3);  // 5, 10, 20
  std::vector<uint64_t> at;
  const std::vector<int> points = cv::run_schedule(
      sched, [&] { return double(tr->iterations()); }, [&] { tr->step(); },
      [&](int) { at.push_back(tr->iterations()); });
  CHECK_EQ(points.size(), size_t(3));
  CHECK(at == (std::vector<uint64_t>{5, 10, 20}));
  CHECK_EQ(fake->calls.size(), size_t(4));
  for (int64_t n : fake->calls) CHECK_EQ(n, int64_t(5));
  CHECK(tr->preflop_profile() == pre);
  const nlhe::PostflopPolicy* pol = tr->postflop();
  CHECK(pol != nullptr);
  const auto* tp = dynamic_cast<const nlhe::TablePolicy*>(pol);
  CHECK(tp != nullptr && tp->rows() == post);

  // The evaluator reads the wrapper's policy: the game is zero-sum, the bounds are at or above the values.
  gs::ThreadPool pool(gs::ThreadPoolOptions{2, 0, gs::ThreadQos::kUserInitiated});
  const nlhe::HuFlopsEvaluator ev(*g.game, &pool);
  nlhe::FlopsEvalOptions o;
  o.ir_sweeps = 1;
  const nlhe::FlopsEval e = ev.evaluate(nlhe::Policy{tr->preflop_profile(), pol}, o);
  CHECK_NEAR(e.value[0] + e.value[1], 0.0, 1e-9);
  CHECK(e.nash_conv_ir() > 0 && std::isfinite(e.nash_conv_pr()) && e.nash_conv_pr() >= e.nash_conv_ir() - 1e-9);

  // per_step <= 0 is one iteration; no postflop: null policy, no game needed.
  auto c2 = std::make_unique<FakeCore>(pre, std::vector<float>{}, false);
  FakeCore* f2 = c2.get();
  auto t2 = cv::make_fw_trainer(std::move(c2), 0, nullptr);
  t2->step();
  CHECK(f2->calls == std::vector<int64_t>{1});
  CHECK(t2->postflop() == nullptr);
  // Refused: a postflop without the game; rows of the wrong size (TablePolicy); no core.
  CHECK(throws_invalid([&] { (void)cv::make_fw_trainer(std::make_unique<FakeCore>(pre, post, true), 1, nullptr); },
                       "needs `game`"));
  auto t3 = cv::make_fw_trainer(std::make_unique<FakeCore>(pre, std::vector<float>(n_post - 1), true), 1,
                                g.game.get());
  CHECK(throws_invalid([&] { (void)t3->postflop(); }));
  CHECK(throws_invalid([&] { (void)cv::make_fw_trainer(std::unique_ptr<cv::FwCore>{}, 1, nullptr); }));
}

// The harness's options per game: defaults, the backend and GPU options, flop sampling and residency ((d) needs
// both and its flop set; the class games refuse them), the seed of the draw, the preflop algorithm.
TEST(mc11c_fw_harness_options) {
  using G = cv::FwGame;
  const std::vector<nlhe::GameSettings::Flop> flops = {{cards3("Kd7h2c"), 12.0}, {cards3("2c3d4h"), 24.0}};
  cv::FwArgs a;
  const nlhe::FwOptions d = cv::fw_options(G::kFlopSet, a, 7);
  CHECK(d.preflop.algorithm == pf::Algorithm::kDcfr);
  CHECK_EQ(d.preflop.alpha, 1.5);
  CHECK_EQ(d.preflop.gamma, 2.0);
  CHECK(d.postflop.engines.backend == "cpu");
  CHECK_EQ(d.postflop.flops_per_iteration, 0);
  CHECK_EQ(d.postflop.resident, 0);
  CHECK_EQ(d.postflop.seed, uint64_t(7));
  CHECK(d.postflop.all_flops.empty());
  CHECK(cv::fw_options(G::kFlopSet, a, 7, flops).postflop.all_flops.empty());  // (c) uses the game's own flops
  CHECK_EQ(cv::fw_options(G::kClass, a, 1).postflop.flops_per_iteration, 0);

  // (d): m and R required, both positive, and the flop set.
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFull, a, 1, flops); }, "--flops-per-iter"));
  a.flops_per_iteration = 4;
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFull, a, 1, flops); }, "--resident"));
  a.resident = 2;
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFull, a, 1, {}); }, "flop set"));
  a.threads = 3;
  const nlhe::FwOptions full = cv::fw_options(G::kFull, a, 9, flops);
  CHECK_EQ(full.postflop.flops_per_iteration, 4);
  CHECK_EQ(full.postflop.resident, 2);
  CHECK_EQ(full.postflop.seed, uint64_t(9));
  CHECK_EQ(full.postflop.threads, 3);
  CHECK_EQ(full.postflop.engines.threads, 3);
  CHECK_EQ(full.postflop.all_flops.size(), size_t(2));
  CHECK_EQ(full.postflop.all_flops[1].weight, 24.0);
  // (c) may sample too; the class games have no postflop to sample.
  CHECK_EQ(cv::fw_options(G::kFlopSet, a, 1).postflop.flops_per_iteration, 4);
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kClass, a, 1); }, "no postflop"));
  a.flops_per_iteration = -1;
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, a, 1); }));

  // Preflop algorithm, postflop averaging mode, backend, GPU options.
  cv::FwArgs b;
  b.preflop = "cfr+";
  CHECK(cv::fw_options(G::kClass, b, 1).preflop.algorithm == pf::Algorithm::kCfrPlus);
  b.preflop = "cfr";
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kClass, b, 1); }, "--fw-preflop"));
  {
    cv::FwArgs pa;
    CHECK(cv::fw_options(G::kFlopSet, pa, 1).postflop.average_mode == gs::TiedAverageMode::kReachWeighted);
    CHECK_EQ(cv::fw_options(G::kFlopSet, pa, 1).postflop.dcfr.gamma, 2.0);
    CHECK(!cv::fw_options(G::kFlopSet, pa, 1).postflop.dcfr.reset_at_powers_of_4);
    pa.postflop_avg = "legacy";
    const nlhe::FwOptions leg = cv::fw_options(G::kFlopSet, pa, 1);
    CHECK(leg.postflop.average_mode == gs::TiedAverageMode::kLegacyUnweighted);
    CHECK_EQ(leg.postflop.dcfr.gamma, 3.0);
    CHECK(leg.postflop.dcfr.reset_at_powers_of_4);
    pa.postflop_avg = "linear";
    CHECK(cv::fw_options(G::kFlopSet, pa, 1).postflop.average_mode == gs::TiedAverageMode::kLinear);
    pa.postflop_avg = "dcfr";
    CHECK(cv::fw_options(G::kFlopSet, pa, 1).postflop.average_mode == gs::TiedAverageMode::kDcfrWeighted);
    pa.postflop_avg = "bogus";
    CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, pa, 1); }, "--fw-postflop-avg"));
  }
  cv::FwArgs c;
  c.backend = "cuda";
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, c, 1); }, "--backend"));
  c.backend = "cpu";
  c.gpu_fraction = 0.5;
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, c, 1); }, "need --backend hybrid"));
  c.gpu_fraction = std::nan("");  // NaN passes neither check silently
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, c, 1); }, "--gpu-fraction"));
  c.gpu_fraction = -1;
  c.gpu_memory_gb = 4;
  CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, c, 1); }, "need --backend hybrid"));
  c.backend = "hybrid";
  if (nlhe::fw_backend_available("hybrid")) {
    c.gpu_fraction = 0.75;
    const nlhe::FwOptions h = cv::fw_options(G::kFlopSet, c, 1);
    CHECK(h.postflop.engines.backend == "hybrid");
    CHECK_EQ(h.postflop.engines.gpu_fraction, 0.75);
    CHECK_EQ(h.postflop.engines.gpu_memory_gb, 4.0);
    c.gpu_fraction = 1.5;
    CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, c, 1); }, "--gpu-fraction"));
    c.gpu_fraction = std::nan("");
    CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, c, 1); }, "--gpu-fraction"));
    // The class games have no engines: the GPU options are refused, not ignored.
    c.gpu_fraction = 0.5;
    CHECK(throws_invalid([&] { (void)cv::fw_options(G::kClass, c, 1); }, "no postflop engines"));
    c.gpu_fraction = -1;
    c.gpu_memory_gb = 0;
    CHECK(throws_invalid([&] { (void)cv::fw_options(G::kClass, c, 1); }, "no postflop engines"));
  } else {
    CHECK(throws_invalid([&] { (void)cv::fw_options(G::kFlopSet, c, 1); }, "no GPU device"));
  }
}

// The class tables per game: the full deck's (a copy) on the class games and (d), refused without them or with a
// flop-restricted deal; the flop set's on (c) (once U2 is merged: their scale and the evaluator's deal weights).
TEST(mc11c_fw_harness_tables) {
  using G = cv::FwGame;
  const pf::ClassTables deck = pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, kTables);
  const nlhe::GameSettings none;
  for (G g : {G::kClass, G::kFull}) {
    const pf::ClassTables t = cv::fw_class_tables(g, none, &deck, nullptr);
    CHECK_EQ(t.classes, 169);
    CHECK(t.w2 == deck.w2 && t.eq2 == deck.eq2);
    CHECK(throws_invalid([&] { (void)cv::fw_class_tables(g, none, nullptr, nullptr); }, "full deck"));
  }
  const SmallReduced g;
  CHECK(throws_invalid([&] { (void)cv::fw_class_tables(G::kFull, g.settings, &deck, nullptr); }, "restrict"));
  CHECK(throws_invalid([&] { (void)cv::fw_class_tables(G::kFlopSet, none, &deck, nullptr); }, "no flops"));
  CHECK(std::string(cv::fw_game_name(G::kFlopSet)) == "flop-set");

  gs::ThreadPool pool(gs::ThreadPoolOptions{2, 0, gs::ThreadQos::kUserInitiated});
  unless_pending("flop_set_class_tables (U2)", [&] {
    const pf::ClassTables t = cv::fw_class_tables(G::kFlopSet, g.settings, nullptr, &pool);
    CHECK_EQ(t.classes, 169);
    CHECK_EQ(t.w2.size(), size_t(169 * 169));
    const nlhe::HuFlopsEvaluator ev(*g.game, &pool);
    const std::vector<double>& p = ev.class_pair_prob();
    double sum = 0, worst = 0;
    for (size_t i = 0; i < t.w2.size(); ++i) {
      sum += t.w2[i];
      worst = std::max(worst, std::abs(t.w2[i] / (1326.0 * 1225.0) - p[i]));
    }
    CHECK_NEAR(sum / (1326.0 * 1225.0), 1.0, 1e-12);
    CHECK(worst < 1e-12);
  });
}

// (a), (b) through the harness (U1): fw is pushfold_exact's DCFR bit for bit (class-cfr's trainer at the same
// steps), and on (a) it reaches the reference's tolerance (NashConv <= 1e-6 bb) at 1,000 iterations.
TEST(mc11c_fw_harness_class_games_match_class_cfr) {
  const pf::ClassTables deck = pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, kTables);
  // (a) push/fold 10 bb; (b) the HU example's preflop at 100 bb with EQR leaves.
  std::vector<std::unique_ptr<rules::PreflopTree>> trees;
  const std::array<double, 2> st{10, 10};
  trees.push_back(std::make_unique<rules::PreflopTree>(pf::compile_or_throw(pf::pushfold_spot(2, st, 0.0))));
  {
    std::ifstream f(kExamples / "hu_100bb_blueprint.ispot");
    json s = json::parse(f)["spot"];
    const int64_t bb = s["game"].value("bb", int64_t(100));
    s["seats"] = json::array({{{"id", "BB"}, {"stack", 100 * bb}}, {{"id", "SB"}, {"stack", 100 * bb}}});
    s["tree"]["max_postflop_players"] = 2;
    s["tree"]["leaf_model"] = {{"kind", "eqr"}};
    s["tree"].erase("postflop");
    rules::CompileResult c = rules::compile_json(s.dump());
    CHECK(c.ok);
    if (!c.ok) return;
    trees.push_back(std::make_unique<rules::PreflopTree>(std::move(c.tree)));
  }
  for (size_t gi = 0; gi < trees.size(); ++gi) {
    const rules::PreflopTree& tree = *trees[gi];
    const pf::ClassGame cg(tree, deck, pf::TerminalModel::kTrueGame);
    unless_pending(gi == 0 ? "fw on (a) (U1)" : "fw on (b) (U1)", [&] {
      const nlhe::FwOptions o = cv::fw_options(cv::FwGame::kClass, cv::FwArgs{}, 1);
      auto fw = cv::make_fw_trainer(tree, nlhe::GameSettings{}, cv::fw_class_tables(cv::FwGame::kClass, {}, &deck,
                                                                                    nullptr),
                                    o, 50, nullptr);
      const pf::SolveOptions so;
      auto cc = cv::make_class_cfr_trainer(cg, so, 50);
      const nlhe::FullWidthTrainer* t = cv::full_width_of(*fw);
      CHECK(t != nullptr && !t->has_postflop() && t->postflop() == nullptr);
      if (t) {
        const std::string line = cv::fw_describe(*t, o);
        std::printf("  %s\n", line.c_str());
        CHECK(line.find("no postflop") != std::string::npos);
        CHECK(t->memory_bytes() >= 3 * cg.profile_size() * sizeof(double));
      }
      CHECK(fw->postflop() == nullptr);
      const int steps = gi == 0 ? 20 : 4;
      for (int i = 0; i < steps; ++i) {
        fw->step();
        cc->step();
        CHECK_EQ(fw->iterations(), cc->iterations());
        CHECK(fw->preflop_profile() == cc->preflop_profile());
      }
      if (gi == 0) {
        const pf::Evaluation ev = pf::evaluate_exact(cg, fw->preflop_profile());
        std::printf("  (a) fw at %llu iterations: NashConv %.3g bb\n", (unsigned long long)fw->iterations(),
                    ev.nash_conv_bb);
        CHECK(ev.nash_conv_bb <= 1e-6);
      }
    });
  }
}

// (c) through the harness (U1 + U2): the tiny reduced game at full width over its flop, the flop set's class
// tables, the postflop rows read by the flop-set evaluator; the abstract (IR) NashConv falls from 2 to 20
// iterations; the setup line names the roots and flops.
TEST(mc11c_fw_harness_reduced_game) {
  const SmallReduced g;
  gs::ThreadPool pool(gs::ThreadPoolOptions{2, 0, gs::ThreadQos::kUserInitiated});
  unless_pending("fw on (c) (U1, U2)", [&] {
    cv::FwArgs a;
    a.threads = 2;
    const nlhe::FwOptions o = cv::fw_options(cv::FwGame::kFlopSet, a, 1);
    auto fw = cv::make_fw_trainer(*g.tree, g.settings, cv::fw_class_tables(cv::FwGame::kFlopSet, g.settings, nullptr,
                                                                           &pool),
                                  o, 2, g.game.get());
    const nlhe::FullWidthTrainer* t = cv::full_width_of(*fw);
    CHECK(t != nullptr && t->has_postflop() && t->postflop() != nullptr);
    if (t && t->postflop()) {
      const std::string line = cv::fw_describe(*t, o);
      std::printf("  %s\n", line.c_str());
      CHECK(line.find(" x 1 flops") != std::string::npos);
      CHECK_EQ(t->postflop()->flops(), 1);
    }
    const nlhe::HuFlopsEvaluator ev(*g.game, &pool);
    nlhe::FlopsEvalOptions eo;
    eo.pr_best_response = false;
    eo.ir_sweeps = 1;
    double first = 0, last = 0;
    for (int s = 1; s <= 10; ++s) {
      fw->step();
      if (s != 1 && s != 10) continue;
      const std::vector<double> pre = fw->preflop_profile();
      const nlhe::PostflopPolicy* post = fw->postflop();
      CHECK(post != nullptr);
      const nlhe::FlopsEval e = ev.evaluate(nlhe::Policy{pre, post}, eo);
      (s == 1 ? first : last) = e.nash_conv_ir();
      std::printf("  (c) fw %llu iterations: IR NashConv %.6g chips\n", (unsigned long long)fw->iterations(),
                  e.nash_conv_ir());
      CHECK_NEAR(e.value[0] + e.value[1], 0.0, 1e-9);
    }
    CHECK_EQ(fw->iterations(), uint64_t(20));
    CHECK(last < first);
  });
}
