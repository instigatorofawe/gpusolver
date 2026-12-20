// MC12a: local best response against heads-up blueprints (docs/design/mc12a.md). Push/fold, where the exact best
// response is the class evaluator's (pushfold::evaluate_exact): with the calling range LBR is the exact best response
// (the blueprint's only other answer to a shove is a fold), with the paper's range equity it is at most that; always
// fold / always shove-and-call profiles match their exact values; a blueprint that always folds (checks when it
// cannot) gives exactly 750 mbb; a flop subgame of a trained blueprint stays under MC11's exact T1 best response;
// the payoff at richer-tree terminals equals the game's; determinism over threads and seeds; Solution::lbr on a
// live job and an opened file, and its errors. Synthetic buckets (no gs.abs/1 file), the committed class table.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/lbr.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
using nlohmann::json;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";

const gs::equity::HuClassTable& class_table() {
  static const gs::equity::HuClassTable t = gs::equity::read_hu_class(kTables / "hu_class.gseq");
  return t;
}

// A profile that plays, at every preflop decision, the first action of `kind` order it finds (one-hot per class).
std::vector<double> one_hot_profile(const rules::PreflopTree& t, std::initializer_list<rules::ActKind> order) {
  std::vector<double> p(size_t(169) * size_t(t.counts().actions), 0.0);
  for (int32_t id : t.decision_nodes()) {
    const rules::Node& nd = t.node(id);
    const auto e = t.edges(id);
    int pick = 0;
    for (rules::ActKind k : order) {
      const auto it = std::find_if(e.begin(), e.end(), [&](const rules::Edge& x) { return x.kind == k; });
      if (it != e.end()) {
        pick = int(it - e.begin());
        break;
      }
    }
    for (int c = 0; c < 169; ++c)
      p[size_t(169) * size_t(t.action_offset(nd.decision)) + size_t(c) * nd.num_edges + size_t(pick)] = 1.0;
  }
  return p;
}

// Heads-up push/fold 10 bb: the game (dealt boards), its class game and the exact evaluation of a profile.
struct PushFold {
  rules::PreflopTree tree;
  gs::pushfold::ClassTables tables;
  std::unique_ptr<gs::pushfold::ClassGame> cg;
  std::unique_ptr<nlhe::PreflopGame> game;
  PushFold() {
    const std::array<double, 2> st{10, 10};
    tree = gs::pushfold::compile_or_throw(gs::pushfold::pushfold_spot(2, st, 0.0));
    tables = gs::pushfold::load_equity_tables_from_dir(2, gs::pushfold::TerminalModel::kTrueGame, kTables);
    cg = std::make_unique<gs::pushfold::ClassGame>(tree, tables, gs::pushfold::TerminalModel::kTrueGame);
    game = std::make_unique<nlhe::PreflopGame>(tree, nlhe::GameSettings{});
  }
};

nlhe::LbrResult run(const nlhe::PreflopGame& g, const std::vector<double>& prof, nlhe::LbrOptions o, int threads,
                    const nlhe::PostflopPolicy* post = nullptr) {
  gs::ThreadPool pool(gs::ThreadPoolOptions{threads, 0, gs::ThreadQos::kUserInitiated});
  return nlhe::local_best_response(g, nlhe::Policy{prof, post}, o, &pool);
}

}  // namespace

// Push/fold: with LbrEquity::kCallingRange and the local rule preflop, LBR is the exact best response (each seat's
// value within 4 standard errors of pushfold::evaluate_exact's best response); with the paper's range equity it is at
// most the best response; a uniform random profile is exploitable by far more than the noise.
TEST(mc12a_lbr_pushfold_matches_exact_best_response) {
  const PushFold pf;
  const double bb = 100;
  struct Case {
    const char* name;
    std::vector<double> prof;
  };
  std::vector<Case> cases;
  cases.push_back({"uniform", gs::pushfold::uniform_profile(pf.tree)});
  cases.push_back({"always fold", one_hot_profile(pf.tree, {rules::ActKind::kFold})});
  cases.push_back({"always shove and call", one_hot_profile(pf.tree, {rules::ActKind::kAllIn, rules::ActKind::kCall})});
  // A mixed profile: shove and call more with aces, pairs, KQ and KJ (the calling range differs from the range).
  {
    std::vector<double> p = one_hot_profile(pf.tree, {rules::ActKind::kFold});
    for (int32_t id : pf.tree.decision_nodes()) {
      const rules::Node& nd = pf.tree.node(id);
      for (int c = 0; c < 169; ++c) {
        const std::string n = gs::hand_class_name(c);
        const bool strong = n[0] == 'A' || n[0] == n[1] || (n[0] == 'K' && (n[1] == 'Q' || n[1] == 'J'));
        double* row = p.data() + size_t(169) * size_t(pf.tree.action_offset(nd.decision)) + size_t(c) * nd.num_edges;
        row[0] = strong ? 0.1 : 0.5;  // fold
        row[1] = 1 - row[0];
      }
    }
    cases.push_back({"mixed", p});
  }
  for (const Case& c : cases) {
    const auto ex = gs::pushfold::evaluate_exact(*pf.cg, c.prof);
    nlhe::LbrOptions o;
    o.deals = 200000;
    o.seed = 11;
    o.preflop = nlhe::LbrPreflop::kLbr;
    o.preflop_table = &class_table();
    o.equity = nlhe::LbrEquity::kCallingRange;
    const nlhe::LbrResult r = run(*pf.game, c.prof, o, 4);
    o.equity = nlhe::LbrEquity::kRange;
    const nlhe::LbrResult p = run(*pf.game, c.prof, o, 4);
    std::printf("  %-22s BR %+.4f / %+.4f bb; LBR calling range %+.4f / %+.4f (se %.4f / %.4f); range %+.4f / %+.4f\n",
                c.name, ex.best_response_bb[0], ex.best_response_bb[1], r.value[0] / bb, r.value[1] / bb,
                r.se[0] / bb, r.se[1] / bb, p.value[0] / bb, p.value[1] / bb);
    CHECK_EQ(r.deals, int64_t(200000));
    CHECK(!r.timed_out);
    CHECK_NEAR(r.bb, bb, 0);
    for (int s = 0; s < 2; ++s) {
      CHECK(std::abs(r.value[size_t(s)] / bb - ex.best_response_bb[size_t(s)]) <= 4 * r.se[size_t(s)] / bb + 1e-9);
      CHECK(p.value[size_t(s)] / bb <= ex.best_response_bb[size_t(s)] + 3 * p.se[size_t(s)] / bb + 1e-9);
    }
    // No rake: the mean over the seats is at most NashConv / 2.
    CHECK(r.lbr / bb <= ex.nash_conv_bb / 2 + 4 * r.lbr_se / bb + 1e-9);
    if (std::string(c.name) == "always fold") {
      // Shoving wins the big blind, the small blind folds: +1 and +0.5 bb, exactly (no showdown, no variance).
      CHECK_NEAR(r.value[0], 50.0, 1e-9);
      CHECK_NEAR(r.value[1], 100.0, 1e-9);
      CHECK_NEAR(r.lbr_se, 0.0, 1e-12);
    }
    if (std::string(c.name) == "uniform") CHECK(r.lbr > 20 * r.lbr_se && p.lbr > 20 * p.lbr_se);
  }
  // Preflop "call" against always fold: the small blind's limp is not offered (push/fold), so it shoves (the
  // passive fallback is the first action that is not a fold); the big blind wins the small blind.
  {
    nlhe::LbrOptions o;
    o.deals = 1000;
    const nlhe::LbrResult r = run(*pf.game, one_hot_profile(pf.tree, {rules::ActKind::kFold}), o, 2);
    CHECK_NEAR(r.value[0], 50.0, 1e-9);
    CHECK_NEAR(r.value[1], 100.0, 1e-9);
  }
  // Extra sizes without a postflop blueprint: ignored, with a warning (the result is the one without them).
  {
    nlhe::LbrOptions o;
    o.deals = 1000;
    const nlhe::LbrResult plain = run(*pf.game, gs::pushfold::uniform_profile(pf.tree), o, 2);
    o.extra_bets = "25,150";
    const nlhe::LbrResult r = run(*pf.game, gs::pushfold::uniform_profile(pf.tree), o, 2);
    CHECK(plain.warnings.empty());
    CHECK_EQ(r.warnings.size(), size_t(1));
    CHECK(!r.warnings.empty() && r.warnings[0].find("ignored") != std::string::npos);
    CHECK(r.lbr == plain.lbr && r.rich_nodes[0] == 0 && r.rich_nodes[1] == 0);
  }
  // Errors: the local rule preflop without the table; a profile of the wrong size; no deals.
  {
    nlhe::LbrOptions o;
    o.preflop = nlhe::LbrPreflop::kLbr;
    bool threw = false;
    try {
      run(*pf.game, gs::pushfold::uniform_profile(pf.tree), o, 1);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
      run(*pf.game, std::vector<double>(7, 0.5), nlhe::LbrOptions{}, 1);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    threw = false;
    nlhe::LbrOptions z;
    z.deals = 0;
    try {
      run(*pf.game, gs::pushfold::uniform_profile(pf.tree), z, 1);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
}

// The same bits for any thread count and for the same seed (over more than one block of deals); another seed gives
// other deals. A time cap with a huge deal count runs in bounded memory.
TEST(mc12a_lbr_deterministic) {
  const PushFold pf;
  const auto prof = gs::pushfold::uniform_profile(pf.tree);
  nlhe::LbrOptions o;
  o.deals = 70000;  // more than one block (65,536 deals)
  o.seed = 3;
  o.preflop = nlhe::LbrPreflop::kLbr;
  o.preflop_table = &class_table();
  const nlhe::LbrResult a = run(*pf.game, prof, o, 1), b = run(*pf.game, prof, o, 4), c = run(*pf.game, prof, o, 3);
  for (int s = 0; s < 2; ++s) {
    CHECK(a.value[size_t(s)] == b.value[size_t(s)] && a.value[size_t(s)] == c.value[size_t(s)]);
    CHECK(a.se[size_t(s)] == b.se[size_t(s)]);
  }
  CHECK(a.lbr == b.lbr && a.lbr_se == b.lbr_se && a.actions == b.actions);
  CHECK_EQ(a.deals, int64_t(70000));
  CHECK(!a.timed_out && !b.timed_out);
  o.seed = 4;
  const nlhe::LbrResult d = run(*pf.game, prof, o, 4);
  CHECK(d.lbr != a.lbr);
  // A time cap stops early (fewer deals, flagged) and still reports. 2^40 deals: memory is per block, not per deal
  // (per-deal arrays for every deal asked for would need 16 TB and throw std::bad_alloc).
  o.deals = int64_t(1) << 40;
  o.max_seconds = 0.2;
  bool threw = false;
  nlhe::LbrResult e;
  try {
    e = run(*pf.game, prof, o, 2);
  } catch (const std::exception& x) {
    std::fprintf(stderr, "  capped run threw: %s\n", x.what());
    threw = true;
  }
  CHECK(!threw);
  CHECK(e.timed_out && e.deals > 0 && e.deals < o.deals);
}

namespace {

// Heads-up 100 bb blueprint example (seats [BB, SB]), the given rake, synthetic buckets.
struct Bp {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  std::unique_ptr<nlhe::PreflopGame> game;
  explicit Bp(double rake_pct = 0, double rake_cap = 0, std::array<uint32_t, 3> buckets = {8, 8, 8}) {
    std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "hu_100bb_blueprint.ispot");
    json doc = json::parse(f);
    json s = doc["spot"];
    if (rake_pct > 0) s["game"]["rake"] = {{"pct", rake_pct}, {"cap", rake_cap}, {"no_flop_no_drop", true}};
    const gs::spot::CheckResult cr = gs::spot::check_preflop(s.dump());
    normalized = cr.normalized_json;
    rules::CompileResult c = rules::compile_json(normalized);
    tree = std::make_unique<rules::PreflopTree>(std::move(c.tree));
    nlhe::GameSettings g;
    g.rake.rate = rake_pct / 100.0;
    if (rake_pct > 0) g.rake.cap = rake_cap;
    g.blueprint = std::make_shared<const nlhe::Blueprint>(*tree, normalized);
    g.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic(buckets));
    game = std::make_unique<nlhe::PreflopGame>(*tree, g);
  }
};

// Postflop: fold when facing a bet, else check (else the first action), for every bucket.
class FoldPolicy final : public nlhe::PostflopPolicy {
 public:
  explicit FoldPolicy(const nlhe::PreflopGame& g) : g_(g) {}
  void row(uint32_t node, uint32_t, double* out) const override {
    const auto [r, t] = g_.blueprint()->locate(node);
    const gs::ActionTree& at = g_.blueprint()->tree_of(r);
    const auto kids = at.children(t);
    int pick = 0;
    for (gs::ActionKind k : {gs::ActionKind::kFold, gs::ActionKind::kCheck}) {
      const auto it = std::find_if(kids.begin(), kids.end(), [&](uint32_t c) { return at.node(c).action.kind == k; });
      if (it != kids.end()) {
        pick = int(it - kids.begin());
        break;
      }
    }
    for (size_t a = 0; a < kids.size(); ++a) out[a] = int(a) == pick ? 1.0 : 0.0;
  }

 private:
  const nlhe::PreflopGame& g_;
};

}  // namespace

// A blueprint that folds whenever it can (checks otherwise): as the small blind it folds at once (+0.5 bb for the
// responder); as the big blind it checks the responder's limp and every street and folds to the first bet (+1 bb).
// So LBR is exactly 750 mbb, with any extra sizes and either preflop rule. Also: the responder never folds there.
TEST(mc12a_lbr_always_fold_blueprint) {
  const Bp bp;
  const FoldPolicy fold(*bp.game);
  const std::vector<double> prof = one_hot_profile(*bp.tree, {rules::ActKind::kFold, rules::ActKind::kCheck});
  for (const char* extra : {"", "40,150"})
    for (const nlhe::LbrPreflop pre : {nlhe::LbrPreflop::kCall, nlhe::LbrPreflop::kLbr}) {
      nlhe::LbrOptions o;
      o.deals = 400;
      o.extra_bets = extra;
      o.preflop = pre;
      o.preflop_table = &class_table();
      const nlhe::LbrResult r = run(*bp.game, prof, o, 3, &fold);
      std::printf("  extra \"%s\", preflop %s: seats %.3f / %.3f bb, flop actions %lld/%lld/%lld, rich %lld/%lld\n", extra,
                  pre == nlhe::LbrPreflop::kLbr ? "lbr" : "call", r.value[0] / 100, r.value[1] / 100,
                  (long long)r.actions[1][0], (long long)r.actions[1][1], (long long)r.actions[1][2],
                  (long long)r.rich_nodes[0], (long long)r.rich_nodes[1]);
      CHECK_NEAR(r.value[0], 50.0, 1e-9);   // BB responder: the small blind folds
      CHECK_NEAR(r.value[1], 100.0, 1e-9);  // SB responder: limps (or raises), bets, the big blind folds
      CHECK_NEAR(r.lbr, 75.0, 1e-9);
      CHECK_EQ(r.unmapped, int64_t(0));
      CHECK(r.unmapped_runs == 0 && r.unmapped_value == 0.0);
      CHECK(r.warnings.empty());
      CHECK_EQ(r.actions[1][0] + r.actions[2][0] + r.actions[3][0], int64_t(0));
      if (*extra) CHECK(r.rich_nodes[0] > 0 && r.rich_nodes[1] > 0);
      else CHECK(r.rich_nodes[0] == 0 && r.rich_nodes[1] == 0);
    }
}

// post_terminal_utility (the payoff the responder's richer trees use) equals PreflopGame::utility at every template
// terminal of every root, both seats, random deals, with rake and without.
TEST(mc12a_lbr_post_terminal_utility_equals_game) {
  for (const double rake : {0.0, 5.0}) {
    const Bp bp(rake, 300);
    const nlhe::Blueprint& b = *bp.game->blueprint();
    gs::mccfr::RngStream rng(17, 0, 0, gs::mccfr::RngPurpose::kValuePass);
    int compared = 0;
    for (int deal = 0; deal < 60; ++deal) {
      nlhe::Deal d{};
      bp.game->deal(rng, d);
      for (int r = 0; r < int(b.roots().size()); ++r) {
        const gs::ActionTree& at = b.tree_of(r);
        for (uint32_t n = 0; n < at.size(); ++n) {
          const gs::NodeKind k = at.node(n).kind;
          if (k != gs::NodeKind::kFold && k != gs::NodeKind::kShowdown) continue;
          for (int s = 0; s < 2; ++s) {
            const double want = bp.game->utility(b.public_id(r, n), s, d);
            const double got = nlhe::post_terminal_utility(*bp.game, r, at, n, s, d);
            if (std::abs(want - got) > 1e-9) {
              std::fprintf(stderr, "  root %d node %u seat %d: %.6f vs %.6f\n", r, n, s, want, got);
              CHECK(false);
            }
            ++compared;
          }
        }
      }
    }
    CHECK(compared > 10000);
  }
}

// ---------------------------------------------------------------------------------------------------------
// Through gs::api: a trained blueprint (live and saved), its flop subgame against MC11's exact T1 best response.

namespace {

using namespace gs::api;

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

// MC11's tiny blueprint: heads-up 6 bb, the HU example's preflop rules, one size a street, synthetic 8/8/8.
std::string tiny_spot() {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "hu_100bb_blueprint.ispot");
  json s = json::parse(f)["spot"];
  for (json& seat : s["seats"]) seat["stack"] = 600;
  json& e = s["tree"]["postflop"][0]["tree"];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : e["sizes"][st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  e["raise_cap"] = {1, 1, 1};
  return s.dump();
}
const std::string kOpts =
    R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":5,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
    R"("value_deals":2048,"metric_deals":2048,"showdown":"dealt"})";
const std::string kFlop = "C/X/DQsJh2h";

bool train(JobRef& job, const std::string& spot, const std::string& opts, uint32_t rounds) {
  Status cs;
  job.p = job_create("nlhe_mccfr", cs);
  if (!job) return false;
  EngineOptions eo{"nlhe_mccfr", 2, Performance::kBalanced, opts};
  if (!job->build(spot, eo).ok()) return false;
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = rounds;
  job->go(t);
  return wait_for(*job.p, JobState::kFinished).state == JobState::kFinished;
}

fs::path scratch(const std::string& name) {
  const fs::path d = fs::temp_directory_path() / "gpusolver_mc12a_tests";
  fs::create_directories(d);
  return d / name;
}

}  // namespace

// Solution::lbr: a live job and its saved file (same report shape; the file twice gives the same bits), a flop
// subgame under MC11's exact best response (T1: the blueprint's rows lifted into the exact engine) for each seat,
// extra sizes, and the errors.
TEST(mc12a_lbr_api_and_exact_subgame) {
  JobRef job;
  CHECK(train(job, tiny_spot(), kOpts, 4));
  if (!job) return;
  SolRef live(job->solution());
  CHECK(bool(live));
  if (!live) return;
  LbrQuery q;
  q.deals = 300;
  q.threads = 3;
  const LbrReport lr = live->lbr(q);
  CHECK(lr.status.ok());
  if (!lr.status.ok()) std::fprintf(stderr, "  live lbr: %s\n", lr.status.message.c_str());
  CHECK_EQ(lr.deals, int64_t(300));
  const json lj = json::parse(lr.report_json.empty() ? "{}" : lr.report_json);
  CHECK(lj.value("schema", "") == "gs.lbr/1");
  CHECK(lj["source"]["engine"] == "nlhe_mccfr" && lj["source"]["iteration"] == 4);
  CHECK(lj["seats"].size() == 2 && lj["seats"][0]["seat"] == "BB" && lj["seats"][1]["seat"] == "SB");
  CHECK_NEAR(lj["lbr_mbb"].get<double>(), lr.lbr_mbb, 1e-9);

  const fs::path file = scratch("tiny_bp.gsol");
  CHECK(job->save(file.string(), SaveMode::kStandard).status.ok());
  Status st;
  SolRef sol(solution_open(file.string(), kLoadBrowseOnly, st));
  CHECK(bool(sol));
  if (!sol) return;
  const LbrReport f1 = sol->lbr(q), f2 = sol->lbr(q);
  CHECK(f1.status.ok() && f2.status.ok());
  CHECK(f1.lbr_mbb == f2.lbr_mbb && f1.se_mbb == f2.se_mbb);
  std::printf("  live: LBR %.0f +- %.0f mbb; file: %.0f +- %.0f mbb (%lld deals, %.1f s)\n", lr.lbr_mbb, lr.se_mbb,
              f1.lbr_mbb, f1.se_mbb, (long long)f1.deals, f1.seconds);
  // Extra sizes and the local rule preflop: richer trees for both positions, a few unmapped decisions.
  {
    LbrQuery x = q;
    x.deals = 1000;  // enough deals to reach a few unmapped decisions
    x.extra_sizes = "25,150";
    x.preflop = "lbr";
    x.equity = "calling_range";
    x.tables_dir = kTables.string();
    const LbrReport r = sol->lbr(x);
    CHECK(r.status.ok());
    if (r.status.ok()) {
      const json j = json::parse(r.report_json);
      CHECK(j["rich_nodes"][0].get<int>() > 0 && j["rich_nodes"][1].get<int>() > 0);
      // Blueprint decisions the translation leaves without a template node (the template's all-in was called, the
      // richer tree's smaller bet leaves chips behind) happen here: a few, not most (a translation that placed
      // nothing would make every blueprint decision unmapped). The blueprint plays them as the template plays the
      // hand out, check or call: never a fold (which would hand the responder pots by construction), never a bet.
      const int64_t um = j["unmapped_decisions"].get<int64_t>();
      const json& ua = j["unmapped_actions"];
      const int64_t runs = j["unmapped_runs"].get<int64_t>();
      std::printf("  extra 25,150, preflop lbr: LBR %.0f +- %.0f mbb, rich trees %d / %d nodes, %lld unmapped visits "
                  "in %lld runs (%.0f mbb of the LBR)\n",
                  r.lbr_mbb, r.se_mbb, j["rich_nodes"][0].get<int>(), j["rich_nodes"][1].get<int>(), (long long)um,
                  (long long)runs, j["unmapped_value_mbb"].get<double>());
      CHECK(um > 0 && um < x.deals / 10);
      CHECK(ua["fold"] == 0 && ua["bet_raise"] == 0 && ua["check_call"].get<int64_t>() == um);
      CHECK(j["unmapped_fallback"] == "check_call");
      CHECK(runs >= 1 && runs <= um);
      CHECK(std::isfinite(j["unmapped_value_mbb"].get<double>()));
      CHECK(j["warnings"].is_array() && j["warnings"].empty());
    }
  }

  // The flop subgame against T1. Values relative to half the root's pot, chips, as the exact engine's. T1
  // reads no exact iteration: a target above any exploitability stops the exact solve before its first.
  FlopEvalQuery fq;
  fq.path = kFlop;
  fq.target_pct = 1e9;
  fq.threads = 4;
  fq.t2_sizes = "";
  const FlopEval fe = sol->evaluate_flop(fq);
  CHECK(fe.status.ok());
  if (!fe.status.ok()) return;
  const json t1 = json::parse(fe.report_json)["t1"];
  LbrQuery sq;
  sq.deals = 1000;
  sq.threads = 4;
  sq.path = kFlop;
  sq.seed = 7;
  const LbrReport sr = sol->lbr(sq);
  CHECK(sr.status.ok());
  if (!sr.status.ok()) {
    std::fprintf(stderr, "  subgame lbr: %s\n", sr.status.message.c_str());
    return;
  }
  const json sj = json::parse(sr.report_json);
  const double to_chips = 100.0 / 1000.0;  // mbb -> chips (bb 100)
  for (int p = 0; p < 2; ++p) {
    const double v = sj["seats"][size_t(p)]["value_mbb"].get<double>() * to_chips;
    const double se = sj["seats"][size_t(p)]["se_mbb"].get<double>() * to_chips;
    const double br = t1["br"][size_t(p)].get<double>(), val = t1["value"][size_t(p)].get<double>();
    std::printf("  subgame seat %d: LBR %.1f +- %.1f chips, T1 best response %.1f, blueprint value %.1f\n", p, v, se,
                br, val);
    CHECK(v <= br + 3 * se + 1e-6);
  }
  // The exploitability bound: (lbr0 + lbr1) / 2 <= T1's exploitability, and the 4-round blueprint is far from safe.
  const double lbr_chips = sr.lbr_mbb * to_chips, lbr_se = sr.se_mbb * to_chips;
  std::printf("  subgame LBR %.1f +- %.1f chips; T1 exploitability %.1f chips\n", lbr_chips, lbr_se,
              t1["exploitability_chips"].get<double>());
  CHECK(lbr_chips <= t1["exploitability_chips"].get<double>() + 3 * lbr_se);
  CHECK(lbr_chips > 3 * lbr_se);
  // The same subgame with preflop "lbr" (one LBR configuration for the whole game and its subgames): a subgame never
  // uses the preflop rule, so it needs no class table (none in this directory) and gives the same bits.
  {
    LbrQuery x = sq;
    x.preflop = "lbr";
    x.tables_dir = scratch("no_tables").string();
    const LbrReport xr = sol->lbr(x);
    CHECK(xr.status.ok());
    if (!xr.status.ok()) std::fprintf(stderr, "  subgame lbr, preflop lbr: %s\n", xr.status.message.c_str());
    CHECK(xr.lbr_mbb == sr.lbr_mbb && xr.se_mbb == sr.se_mbb && xr.deals == sr.deals);
  }

  // Errors.
  {
    LbrQuery b = q;
    b.preflop = "raise";
    CHECK(sol->lbr(b).status.code == Code::kInvalidArgument);
    b = q;
    b.equity = "best";
    CHECK(sol->lbr(b).status.code == Code::kInvalidArgument);
    b = q;
    b.deals = 0;
    CHECK(sol->lbr(b).status.code == Code::kInvalidArgument);
    b = q;
    b.path = "C";  // not a flop decision
    CHECK(!sol->lbr(b).status.ok());
    b.path = kFlop + "/X";  // below the flop decision
    CHECK(sol->lbr(b).status.code == Code::kInvalidArgument);
    b = q;
    b.extra_sizes = "big";
    CHECK(sol->lbr(b).status.code == Code::kInvalidArgument);
    b = q;
    b.preflop = "lbr";
    b.tables_dir = scratch("no_tables").string();
    CHECK(sol->lbr(b).status.code == Code::kUnsupported);
  }
}

namespace {

// A job of `engine` on `spot` with options `opts`, run to `iterations`.
bool run_job(JobRef& job, const std::string& engine, const std::string& spot, const std::string& opts,
             uint32_t iterations) {
  Status cs;
  job.p = job_create(engine, cs);
  if (!job) return false;
  EngineOptions eo{engine, 2, Performance::kBalanced, opts};
  if (!job->build(spot, eo).ok()) return false;
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  job->go(t);
  return wait_for(*job.p, JobState::kFinished).state == JobState::kFinished;
}

std::string hu_pushfold_spot(double bb, double rake_pct = 0) {
  const std::array<double, 2> st{bb, bb};
  json s = json::parse(gs::pushfold::pushfold_spot_json(gs::pushfold::pushfold_spot(2, st, 0.0)));
  if (rake_pct > 0) s["game"]["rake"] = {{"pct", rake_pct}, {"cap", 300}, {"no_flop_no_drop", true}};
  return s.dump();
}

}  // namespace

// Solution::lbr on a pushfold_exact solution (engine.hpp's promise), live and opened: no blueprint (the live
// backend has no MCCFR engine, only its value game), preflop "lbr" with the calling range is the exact best
// response in push/fold, so the mean is at most NashConv / 2 (here: at most the solve's nashconv_mbb) up to its
// error; extra sizes are ignored with a warning.
TEST(mc12a_lbr_pushfold_exact_solution) {
  JobRef job;
  CHECK(run_job(job, "pushfold_exact", hu_pushfold_spot(10), R"({"tables_dir":")" + kTables.string() + "\"}", 200));
  if (!job) return;
  const Progress pr = job->progress(0);
  double nashconv = -1;
  for (const Metric& m : pr.metrics)
    if (m.id == "nashconv_mbb") nashconv = m.value;
  CHECK(nashconv >= 0);
  SolRef live(job->solution());
  CHECK(bool(live));
  if (!live) return;
  LbrQuery q;
  q.deals = 20000;
  q.threads = 3;
  q.preflop = "lbr";
  q.equity = "calling_range";
  q.tables_dir = kTables.string();
  const LbrReport a = live->lbr(q), b = live->lbr(q);
  CHECK(a.status.ok());
  if (!a.status.ok()) {
    std::fprintf(stderr, "  pushfold_exact lbr: %s\n", a.status.message.c_str());
    return;
  }
  CHECK(a.lbr_mbb == b.lbr_mbb && a.se_mbb == b.se_mbb);
  const json j = json::parse(a.report_json);
  CHECK(j["schema"] == "gs.lbr/1" && j["source"]["engine"] == "pushfold_exact");
  CHECK(j["seats"][0]["seat"] == "BB" && j["seats"][1]["seat"] == "SB");
  CHECK(j["raked"] == false && j["warnings"].empty() && j["rich_nodes"][0] == 0);
  std::printf("  pushfold_exact live: LBR %.1f +- %.1f mbb, NashConv %.2f mbb\n", a.lbr_mbb, a.se_mbb, nashconv);
  CHECK(a.lbr_mbb <= nashconv + 4 * a.se_mbb + 1e-9);
  // Extra sizes: ignored, said so.
  {
    LbrQuery x = q;
    x.extra_sizes = "25,150";
    const LbrReport r = live->lbr(x);
    CHECK(r.status.ok() && r.lbr_mbb == a.lbr_mbb);
    const json xj = json::parse(r.report_json.empty() ? "{}" : r.report_json);
    CHECK(xj["warnings"].is_array() && xj["warnings"].size() == 1);
  }
  // Opened: the same strategy (as saved), the same kind of answer.
  const fs::path file = scratch("pf_exact.gsol");
  CHECK(job->save(file.string(), SaveMode::kStandard).status.ok());
  Status st;
  SolRef sol(solution_open(file.string(), kLoadBrowseOnly, st));
  CHECK(bool(sol));
  if (!sol) return;
  const LbrReport f = sol->lbr(q);
  CHECK(f.status.ok());
  if (!f.status.ok()) {
    std::fprintf(stderr, "  opened pushfold_exact lbr: %s\n", f.status.message.c_str());
    return;
  }
  std::printf("  pushfold_exact opened: LBR %.1f +- %.1f mbb\n", f.lbr_mbb, f.se_mbb);
  CHECK(json::parse(f.report_json)["source"]["engine"] == "pushfold_exact");
  CHECK(std::abs(f.lbr_mbb - a.lbr_mbb) <= 3 * (f.se_mbb + a.se_mbb));
  CHECK(f.lbr_mbb <= nashconv + 4 * f.se_mbb + 1e-9);
}

// With rake the report says that lbr_mbb is the responder's winnings, not a bound (an nlhe_mccfr push/fold job: the
// exact engine refuses rake).
TEST(mc12a_lbr_raked_report) {
  JobRef job;
  CHECK(run_job(job, "nlhe_mccfr", hu_pushfold_spot(10, 5),
                R"({"mode":"deterministic","traversals_per_iteration":256,"batch":64,"showdown":"dealt"})", 2));
  if (!job) return;
  SolRef s(job->solution());
  CHECK(bool(s));
  if (!s) return;
  LbrQuery q;
  q.deals = 500;
  q.threads = 2;
  const LbrReport r = s->lbr(q);
  CHECK(r.status.ok());
  if (!r.status.ok()) {
    std::fprintf(stderr, "  raked lbr: %s\n", r.status.message.c_str());
    return;
  }
  const json j = json::parse(r.report_json);
  CHECK(j["raked"] == true);
  CHECK(j["note"].get<std::string>().find("not a bound") != std::string::npos);
}

// Three seats: MC12b's multiway LBR (mc12b.md §3.3; MC12a refused them with kUnsupported). Extra sizes and subgames
// stay refused there; "range" equity is reported as not applicable.
TEST(mc12a_lbr_three_seats_multiway) {
  const std::array<double, 3> st{10, 10, 10};
  const std::string spot = gs::pushfold::pushfold_spot_json(gs::pushfold::pushfold_spot(3, st, 0.0));
  JobRef job;
  CHECK(train(job, spot, R"({"mode":"deterministic","traversals_per_iteration":256,"batch":64,"showdown":"dealt"})", 1));
  if (!job) return;
  SolRef s(job->solution());
  CHECK(bool(s));
  if (!s) return;
  LbrQuery q;
  q.deals = 300;
  q.threads = 2;
  q.samples = 32;
  q.boards = 4;
  const LbrReport r = s->lbr(q);
  CHECK(r.status.ok());
  if (!r.status.ok()) {
    std::fprintf(stderr, "  3-seat lbr: %s\n", r.status.message.c_str());
    return;
  }
  const json j = json::parse(r.report_json);
  CHECK(j["schema"] == "gs.lbr/1" && j["multiway"] == true && j["seats"].size() == 3);
  CHECK(j["seats"][0].contains("gain_mbb") && j["seats"][0].contains("self_mbb") && j.contains("gain_sum_mbb"));
  CHECK(j["warnings"].size() == 1);  // equity "range" does not apply
  CHECK(std::abs(j["gain_sum_mbb"].get<double>() / 3 - r.lbr_mbb) <= 1e-6 * (1 + std::abs(r.lbr_mbb)));  // no rake
  std::printf("  3 seats: LBR %.0f +- %.0f mbb, gain sum %.0f mbb, %.2f s\n", r.lbr_mbb, r.se_mbb,
              j["gain_sum_mbb"].get<double>(), r.seconds);
  LbrQuery x = q;
  x.extra_sizes = "25";
  CHECK(s->lbr(x).status.code == Code::kUnsupported);
  x = q;
  x.samples = 0;
  CHECK(s->lbr(x).status.code == Code::kInvalidArgument);
  x = q;
  x.samples = 65536;  // samples x boards is capped (each worker keeps that many deals)
  x.boards = 2;
  CHECK(s->lbr(x).status.code == Code::kInvalidArgument);
  x.samples = 1 << 30;
  x.boards = 4096;  // no overflow in the product
  CHECK(s->lbr(x).status.code == Code::kInvalidArgument);
}
