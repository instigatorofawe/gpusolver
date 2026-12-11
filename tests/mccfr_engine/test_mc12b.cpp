// MC12b: AIVAT head-to-head and the multiway local best response (docs/design/mc12b.md §5).
//
// AIVAT: against exact head-to-head values (heads-up push/fold, pushfold::evaluate_exact on the merged profile) and
// sampled ones (3-way push/fold, root_values of the merged profile); plain - AIVAT has mean 0 (the unbiasedness
// check) on push/fold and on blueprints (heads-up, other buckets, three-way postflop); A = B gives 0; the variance
// falls; determinism over threads; games that differ are refused.
// Multiway LBR: the responder's realized push/fold policy (every combo's decision) evaluated exactly against the
// exact best response, heads-up and through V8's seat reduction on 3-way push/fold; sampled values within error of
// both; exact values against an always-fold profile; a heads-up blueprint against MC12a's LBR (postflop beliefs); a
// three-way blueprint (MC14) end to end; rake (AIVAT and the multiway LBR).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/aivat.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/lbr.hpp"
#include "mccfr_engine/lbr_multiway.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
namespace pf = gs::pushfold;
using nlohmann::json;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";
const fs::path kExamples = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2";

json read_json(const fs::path& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

double* row_of(std::vector<double>& p, const rules::PreflopTree& t, int32_t id, int c) {
  const rules::Node& nd = t.node(id);
  return p.data() + size_t(169) * size_t(t.action_offset(nd.decision)) + size_t(c) * nd.num_edges;
}

// Every decision plays the first action of `order` it offers (one-hot).
std::vector<double> one_hot(const rules::PreflopTree& t, std::initializer_list<rules::ActKind> order) {
  std::vector<double> p(size_t(169) * size_t(t.counts().actions), 0.0);
  for (int32_t id : t.decision_nodes()) {
    const auto e = t.edges(id);
    int pick = 0;
    for (rules::ActKind k : order) {
      const auto it = std::find_if(e.begin(), e.end(), [&](const rules::Edge& x) { return x.kind == k; });
      if (it != e.end()) {
        pick = int(it - e.begin());
        break;
      }
    }
    for (int c = 0; c < 169; ++c) row_of(p, t, id, c)[pick] = 1.0;
  }
  return p;
}

// Push/fold mixes: fold `strong_fold` with aces, pairs, KQ, KJ and `weak_fold` otherwise (two-action decisions).
std::vector<double> mixed(const rules::PreflopTree& t, double strong_fold, double weak_fold) {
  std::vector<double> p(size_t(169) * size_t(t.counts().actions), 0.0);
  for (int32_t id : t.decision_nodes())
    for (int c = 0; c < 169; ++c) {
      const std::string n = gs::hand_class_name(c);
      const bool strong = n[0] == 'A' || n[0] == n[1] || (n[0] == 'K' && (n[1] == 'Q' || n[1] == 'J'));
      double* row = row_of(p, t, id, c);
      row[0] = strong ? strong_fold : weak_fold;  // fold
      row[1] = 1 - row[0];
    }
  return p;
}

// A's rows at `hero`'s decisions, B's elsewhere: the profile of one rotation.
std::vector<double> merged(const rules::PreflopTree& t, const std::vector<double>& a, const std::vector<double>& b,
                           int hero) {
  std::vector<double> p = b;
  for (int32_t id : t.decision_nodes()) {
    if (t.node(id).actor != hero) continue;
    for (int c = 0; c < 169; ++c) {
      const double* src = a.data() + (row_of(p, t, id, c) - p.data());
      std::copy(src, src + t.node(id).num_edges, row_of(p, t, id, c));
    }
  }
  return p;
}

struct PushFold {
  rules::PreflopTree tree;
  std::unique_ptr<pf::ClassTables> tables;
  std::unique_ptr<pf::ClassGame> cg;
  std::unique_ptr<nlhe::PreflopGame> game;
  PushFold(int seats, double stack_bb) {
    const std::vector<double> st(size_t(seats), stack_bb);
    tree = pf::compile_or_throw(pf::pushfold_spot(seats, st, 0.0));
    if (seats == 2) {
      tables = std::make_unique<pf::ClassTables>(pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, kTables));
      cg = std::make_unique<pf::ClassGame>(tree, *tables, pf::TerminalModel::kTrueGame);
    }
    game = std::make_unique<nlhe::PreflopGame>(tree, nlhe::GameSettings{});
  }
};

gs::ThreadPool& pool4() {
  static gs::ThreadPool p(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  return p;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// AIVAT

// Heads-up push/fold: per hero seat, AIVAT and plain Monte Carlo against the exact head-to-head value; plain - AIVAT
// has mean 0; the one-step look-ahead is the exact rest of the hand here, so the variance falls by a large factor.
TEST(mc12b_aivat_pushfold_exact) {
  const PushFold pf2(2, 10);
  const double bb = 100;
  struct Pair {
    const char* name;
    std::vector<double> a, b;
  };
  std::vector<Pair> pairs;
  pairs.push_back({"mixed vs uniform", mixed(pf2.tree, 0.1, 0.5), pf::uniform_profile(pf2.tree)});
  pairs.push_back({"tight vs loose", mixed(pf2.tree, 0.0, 0.9), mixed(pf2.tree, 0.3, 0.2)});
  for (const Pair& pr : pairs) {
    nlhe::H2hOptions o;
    o.deals = 100000;
    o.seed = 7;
    const nlhe::H2hResult r = nlhe::head_to_head({pf2.game.get(), {pr.a, nullptr}}, {pf2.game.get(), {pr.b, nullptr}},
                                                 o, &pool4());
    CHECK_EQ(r.deals, int64_t(100000));
    CHECK(!r.timed_out && !r.raked);
    double exact_mean = 0;
    for (int k = 0; k < 2; ++k) {
      const auto ex = pf::evaluate_exact(*pf2.cg, merged(pf2.tree, pr.a, pr.b, k));
      const double want = ex.value_bb[size_t(k)];
      exact_mean += want / 2;
      std::printf("  %-18s seat %d: exact %+.4f bb; AIVAT %+.4f +- %.4f; plain %+.4f +- %.4f; factor %.1f\n", pr.name, k,
                  want, r.value[size_t(k)] / bb, r.se[size_t(k)] / bb, r.plain[size_t(k)] / bb, r.plain_se[size_t(k)] / bb,
                  r.variance_factor_seat[size_t(k)]);
      CHECK(std::abs(r.value[size_t(k)] / bb - want) <= 4 * r.se[size_t(k)] / bb);
      CHECK(std::abs(r.plain[size_t(k)] / bb - want) <= 4 * r.plain_se[size_t(k)] / bb);
    }
    std::printf("  %-18s mean: exact %+.4f; AIVAT %+.4f +- %.4f; plain %+.4f +- %.4f; diff z %+.2f; factor %.1f\n",
                pr.name, exact_mean, r.mean / bb, r.mean_se / bb, r.plain_mean / bb, r.plain_mean_se / bb,
                r.diff / r.diff_se, r.variance_factor);
    CHECK(std::abs(r.mean / bb - exact_mean) <= 4 * r.mean_se / bb);
    CHECK(std::abs(r.diff) <= 4 * r.diff_se);
    CHECK(r.variance_factor >= 5);
  }
}

// 3-way push/fold (true game, dealt boards): per hero seat against root_values of the merged profile on many
// independent deals; plain - AIVAT has mean 0; the variance falls.
TEST(mc12b_aivat_three_way) {
  const PushFold pf3(3, 10);
  const std::vector<double> a = mixed(pf3.tree, 0.1, 0.7), b = pf::uniform_profile(pf3.tree);
  nlhe::H2hOptions o;
  o.deals = 40000;
  o.seed = 3;
  const nlhe::H2hResult r =
      nlhe::head_to_head({pf3.game.get(), {a, nullptr}}, {pf3.game.get(), {b, nullptr}}, o, &pool4());
  const double bb = r.bb;
  for (int k = 0; k < 3; ++k) {
    const auto ref = nlhe::root_values(*pf3.game, merged(pf3.tree, a, b, k), int64_t(1) << 21, 99, &pool4());
    const double se = std::sqrt(r.se[size_t(k)] * r.se[size_t(k)] + ref.se[size_t(k)] * ref.se[size_t(k)]);
    std::printf("  seat %d: reference %+.4f +- %.4f bb; AIVAT %+.4f +- %.4f; plain %+.4f +- %.4f; factor %.1f\n", k,
                ref.mean[size_t(k)] / bb, ref.se[size_t(k)] / bb, r.value[size_t(k)] / bb, r.se[size_t(k)] / bb,
                r.plain[size_t(k)] / bb, r.plain_se[size_t(k)] / bb, r.variance_factor_seat[size_t(k)]);
    CHECK(std::abs(r.value[size_t(k)] - ref.mean[size_t(k)]) <= 4 * se);
  }
  std::printf("  mean AIVAT %+.4f +- %.4f bb, plain %+.4f +- %.4f, diff z %+.2f, factor %.2f, %.1f s\n", r.mean / bb,
              r.mean_se / bb, r.plain_mean / bb, r.plain_mean_se / bb, r.diff / r.diff_se, r.variance_factor, r.seconds);
  CHECK(std::abs(r.diff) <= 4 * r.diff_se);
  CHECK(r.variance_factor > 1);
}

namespace {

// The heads-up 100 bb blueprint example (MC11's tiny variant: 20 bb, one size a street), synthetic buckets.
struct HuBp {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  std::shared_ptr<const nlhe::Blueprint> bp;
  explicit HuBp(int stack_bb = 20, double rake_pct = 0) {
    json s = read_json(kExamples / "hu_100bb_blueprint.ispot")["spot"];
    for (json& seat : s["seats"]) seat["stack"] = stack_bb * 100;
    json& e = s["tree"]["postflop"][0]["tree"];
    for (const char* st : {"flop", "turn", "river"})
      for (json& r : e["sizes"][st]) {
        r["bet"] = std::string(st) == "flop" ? "50" : "75";
        r["raise"] = "3x";
      }
    e["raise_cap"] = {1, 1, 1};
    if (rake_pct > 0) s["game"]["rake"] = {{"pct", rake_pct}, {"cap", 300}, {"no_flop_no_drop", true}};
    build(s);
  }
  explicit HuBp(const json& s) { build(s); }
  void build(const json& s) {
    const gs::spot::CheckResult cr = gs::spot::check_preflop(s.dump());
    if (const auto* e = cr.first_error()) throw std::runtime_error(e->pointer + ": " + e->message);
    normalized = cr.normalized_json;
    rules::CompileResult c = rules::compile_json(normalized);
    tree = std::make_unique<rules::PreflopTree>(std::move(c.tree));
    bp = std::make_shared<const nlhe::Blueprint>(*tree, normalized);
  }
};

std::unique_ptr<nlhe::Engine> engine(const HuBp& b, std::array<uint32_t, 3> buckets, uint64_t seed, double rake_pct = 0) {
  nlhe::GameSettings s;
  s.blueprint = b.bp;
  s.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic(buckets));
  if (rake_pct > 0) {
    s.rake.rate = rake_pct / 100;
    s.rake.cap = 300;
  }
  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = seed;
  o.iterations_per_round = 2048;
  o.batch = 128;
  o.epoch_iterations = 4 * o.iterations_per_round;
  return std::make_unique<nlhe::Engine>(rules::PreflopTree(*b.tree), s, nullptr, o, 2);
}

// A frozen copy of an engine's strategy.
struct Snapshot {
  std::vector<double> profile;
  std::unique_ptr<nlhe::PostflopPolicy> post;
  explicit Snapshot(const nlhe::Engine& e)
      : profile(e.average_profile()), post(nlhe::copy_postflop_policy(e.game(), e.postflop_policy())) {}
  nlhe::Policy policy() const { return {profile, post.get()}; }
};

// Three seats [SB, BB, BTN] at 30 bb with the 6-max preflop rules and three-way flops (MC14's test spot): heads-up
// pots one size a street, three-way pots the coarse tree (one bet 50%, raises all-in).
json spot3() {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  s["seats"] = json::array();
  for (const char* id : {"SB", "BB", "BTN"}) s["seats"].push_back({{"id", id}, {"stack", 3000}});
  s["start"] = {{"street", "preflop"}};
  json hu = read_json(kExamples / "hu_100bb_blueprint.ispot")["spot"]["tree"]["postflop"][0];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : hu["tree"]["sizes"][st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  hu["tree"]["raise_cap"] = {1, 1, 1};
  hu["when"]["players"] = 2;
  json t3 = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"})
    t3["sizes"][st] = {{{"role", "OOP"}, {"bet", "50%"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "50%"}, {"raise", "a"}}};
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 3},
               {"preflop", read_json(kExamples / "6max_100bb.ispot")["spot"]["tree"]["preflop"]},
               {"postflop", json::array({hu, {{"when", {{"players", 3}}}, {"tree", t3}}})}};
  return s;
}

void print_h2h(const char* name, const nlhe::H2hResult& r) {
  const double m = 1000 / r.bb;
  std::printf("  %-28s AIVAT %+8.1f +- %6.1f mbb; plain %+8.1f +- %6.1f; diff z %+.2f; factor %.2f; %lld deals %.1f s\n",
              name, r.mean * m, r.mean_se * m, r.plain_mean * m, r.plain_mean_se * m,
              r.diff_se > 0 ? r.diff / r.diff_se : 0.0, r.variance_factor, (long long)r.deals, r.seconds);
}

}  // namespace

// Blueprints: a heads-up blueprint after 4 rounds against itself after 1 round, against one over other buckets
// (4/4/4, the same tree), and against itself (0 within the error). plain - AIVAT has mean 0; 1 and 4 threads give
// the same bits.
TEST(mc12b_aivat_blueprints) {
  const HuBp hb;
  auto e1 = engine(hb, {8, 8, 8}, 5);
  e1->run_rounds(1);
  const Snapshot early(*e1);
  e1->run_rounds(3);
  const Snapshot late(*e1);
  auto e2 = engine(hb, {4, 4, 4}, 9);
  e2->run_rounds(4);
  const Snapshot other(*e2);
  nlhe::H2hOptions o;
  o.deals = 6000;
  o.seed = 11;
  const nlhe::H2hResult r1 =
      nlhe::head_to_head({&e1->game(), late.policy()}, {&e1->game(), early.policy()}, o, &pool4());
  print_h2h("4 rounds vs 1 round", r1);
  CHECK(std::abs(r1.diff) <= 4 * r1.diff_se);
  CHECK(r1.variance_factor > 1);
  const nlhe::H2hResult r2 =
      nlhe::head_to_head({&e1->game(), late.policy()}, {&e2->game(), other.policy()}, o, &pool4());
  print_h2h("8/8/8 vs 4/4/4 buckets", r2);
  CHECK(std::abs(r2.diff) <= 4 * r2.diff_se);
  CHECK(r2.variance_factor > 1);
  const nlhe::H2hResult r3 = nlhe::head_to_head({&e1->game(), late.policy()}, {&e1->game(), late.policy()}, o, &pool4());
  print_h2h("self", r3);
  CHECK(std::abs(r3.mean) <= 4 * r3.mean_se);
  CHECK(std::abs(r3.plain_mean) <= 4 * r3.plain_mean_se);
  // Determinism: 1 thread and 4 threads, the same bits.
  nlhe::H2hOptions o2 = o;
  o2.deals = 700;
  const nlhe::H2hResult a = nlhe::head_to_head({&e1->game(), late.policy()}, {&e2->game(), other.policy()}, o2, nullptr);
  const nlhe::H2hResult b = nlhe::head_to_head({&e1->game(), late.policy()}, {&e2->game(), other.policy()}, o2, &pool4());
  CHECK(a.mean == b.mean && a.mean_se == b.mean_se && a.plain_mean == b.plain_mean && a.diff == b.diff);
  CHECK(a.value == b.value && a.plain == b.plain);
}

// The MC14 three-way blueprint (3 seats at 30 bb, three-way flops with the coarse tree): 3 rounds against 1 round.
TEST(mc12b_aivat_three_way_blueprint) {
  const json s = spot3();
  const HuBp b3(s);
  CHECK(b3.bp->has_multiway());
  auto e = engine(b3, {6, 6, 6}, 3);
  e->run_rounds(1);
  const Snapshot early(*e);
  e->run_rounds(2);
  const Snapshot late(*e);
  nlhe::H2hOptions o;
  o.deals = 3000;
  o.seed = 5;
  const nlhe::H2hResult r = nlhe::head_to_head({&e->game(), late.policy()}, {&e->game(), early.policy()}, o, &pool4());
  print_h2h("3-way: 3 rounds vs 1 round", r);
  for (int k = 0; k < 3; ++k)
    std::printf("    seat %d: AIVAT %+.1f +- %.1f, plain %+.1f +- %.1f mbb, factor %.2f\n", k,
                r.value[size_t(k)] * 1000 / r.bb, r.se[size_t(k)] * 1000 / r.bb, r.plain[size_t(k)] * 1000 / r.bb,
                r.plain_se[size_t(k)] * 1000 / r.bb, r.variance_factor_seat[size_t(k)]);
  CHECK(std::abs(r.diff) <= 4 * r.diff_se);
  CHECK(r.variance_factor > 1);
}

// Games that are not the same game, and bad options, are refused.
TEST(mc12b_aivat_refuses) {
  const PushFold a(2, 10), b(2, 12), c(3, 10);
  const std::vector<double> pa = pf::uniform_profile(a.tree), pb = pf::uniform_profile(b.tree),
                            pc = pf::uniform_profile(c.tree);
  auto refused = [](auto&& f) {
    try {
      f();
    } catch (const std::invalid_argument& e) {
      std::printf("  refused: %s\n", e.what());
      return true;
    }
    return false;
  };
  CHECK(refused([&] { nlhe::head_to_head({a.game.get(), {pa, nullptr}}, {b.game.get(), {pb, nullptr}}, {}, nullptr); }));
  CHECK(refused([&] { nlhe::head_to_head({a.game.get(), {pa, nullptr}}, {c.game.get(), {pc, nullptr}}, {}, nullptr); }));
  CHECK(refused([&] { nlhe::head_to_head({a.game.get(), {pa, nullptr}}, {a.game.get(), {pc, nullptr}}, {}, nullptr); }));
  nlhe::H2hOptions o;
  o.hero_seats = {2};
  CHECK(refused([&] { nlhe::head_to_head({a.game.get(), {pa, nullptr}}, {a.game.get(), {pa, nullptr}}, o, nullptr); }));
  o.hero_seats = {};
  o.deals = 0;
  CHECK(refused([&] { nlhe::head_to_head({a.game.get(), {pa, nullptr}}, {a.game.get(), {pa, nullptr}}, o, nullptr); }));
  o.deals = 10;
  o.preflop_boards = nlhe::kH2hMaxPreflopBoards + 1;
  CHECK(refused([&] { nlhe::head_to_head({a.game.get(), {pa, nullptr}}, {a.game.get(), {pa, nullptr}}, o, nullptr); }));
  // Different games are their own kind of refusal (the API reports kUnsupported for them, kInvalidArgument else).
  bool different = false;
  try {
    nlhe::head_to_head({a.game.get(), {pa, nullptr}}, {b.game.get(), {pb, nullptr}}, {}, nullptr);
  } catch (const nlhe::DifferentGame&) {
    different = true;
  }
  CHECK(different);
  // The multiway LBR's sampling sizes are capped.
  nlhe::MwLbrOptions m;
  m.deals = 10;
  m.samples = int(nlhe::kMwLbrMaxTupleBoards);
  m.boards = 2;
  CHECK(refused([&] { nlhe::multiway_local_best_response(*a.game, {pa, nullptr}, m, nullptr); }));
  m.samples = 1 << 30;
  m.boards = 4096;
  CHECK(refused([&] { nlhe::multiway_local_best_response(*a.game, {pa, nullptr}, m, nullptr); }));
}

// A blueprint game over a restricted flop set (MC11c) is not the game's deal: refused.
TEST(mc12b_aivat_refuses_restricted_flops) {
  const HuBp hb;
  auto e = engine(hb, {4, 4, 4}, 1);
  e->run_rounds(1);
  const Snapshot snap(*e);
  nlhe::GameSettings st;
  st.blueprint = hb.bp;
  st.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({4, 4, 4}));
  nlhe::GameSettings::Flop f;
  f.cards = {gs::Card(0), gs::Card(17), gs::Card(34)};
  st.flops = {f};
  const nlhe::PreflopGame restricted(*hb.tree, st);
  CHECK(restricted.restricted_flops());
  nlhe::H2hOptions o;
  o.deals = 10;
  bool threw = false;
  try {
    nlhe::head_to_head({&restricted, snap.policy()}, {&restricted, snap.policy()}, o, nullptr);
  } catch (const std::invalid_argument& x) {
    std::printf("  refused: %s\n", x.what());
    threw = std::string(x.what()).find("restricted flop set") != std::string::npos;
  }
  CHECK(threw);
}

// ---------------------------------------------------------------------------------------------------------
// Multiway LBR

namespace {
nlhe::MwLbrResult mw(const nlhe::PreflopGame& g, const nlhe::Policy& p, int64_t deals, uint64_t seed, int samples = 256,
                     gs::ThreadPool* pool = &pool4()) {
  nlhe::MwLbrOptions o;
  o.deals = deals;
  o.seed = seed;
  o.samples = samples;
  return nlhe::multiway_local_best_response(g, p, o, pool);
}

// The multiway responder's realized policy at push/fold decision `id` (rules tree t of game g; the responder in the
// decision's seat, the profile `prof` everywhere else, its sampling as in mw()): every combo decides once (its own
// stream), and each class's row is the share of its combos that plays each action. Written over out's rows there.
void realize(const nlhe::PreflopGame& g, const rules::PreflopTree& t, const std::vector<double>& prof, int32_t id,
             std::vector<double>& out, uint64_t seed) {
  std::vector<int> line;
  for (int32_t x = id; t.node(x).parent >= 0; x = t.node(x).parent) line.push_back(t.node(x).index_in_parent);
  std::reverse(line.begin(), line.end());
  const int seat = t.node(id).actor, k = t.node(id).num_edges;
  nlhe::MwLbrOptions o;
  o.seed = seed;
  std::vector<int> act(size_t(gs::kNumCombos), -1);
  pool4().parallel_for(0, size_t(gs::kNumCombos), 1, [&](size_t c, int) {
    nlhe::Deal d{};
    d.hole[size_t(seat)] = gs::combo_hole(int(c));
    d.cls[size_t(seat)] = uint8_t(gs::hand_class_of_combo(int(c)));
    act[c] = nlhe::multiway_lbr_action(g, {prof, nullptr}, o, seat, d, line, uint64_t(c));
  });
  std::array<int, 169> n{};
  for (int h = 0; h < 169; ++h) std::fill_n(row_of(out, t, id, h), k, 0.0);
  for (int c = 0; c < gs::kNumCombos; ++c) {
    const int h = gs::hand_class_of_combo(c);
    row_of(out, t, id, h)[act[size_t(c)]] += 1;
    ++n[size_t(h)];
  }
  for (int h = 0; h < 169; ++h)
    for (int a = 0; a < k; ++a) row_of(out, t, id, h)[a] /= n[size_t(h)];
}

// How far the responder's realized push/fold policy may fall short of the exact best response (bb per hand): its
// estimates are sampled (256 opponent hands x 16 boards), so hands near indifference sometimes take the other action.
constexpr double kRealizedGapBb = 0.01;
// The share of MC12a's LBR value the multiway responder keeps on a heads-up blueprint (mc12b_mwlbr_hu_blueprint_vs_mc12a).
constexpr double kMc12aShare = 0.7;
}  // namespace

// Heads-up push/fold: the multiway responder (sampled equities, the local rule preflop) against the exact best
// response. Its realized policy (every combo's decision at both decisions), evaluated exactly, is at most the best
// response and within kRealizedGapBb of it; the sampled evaluation is within its error of that exact value (so the
// play does not peek at the opponent's cards), self-play of the profile's exact values.
TEST(mc12b_mwlbr_hu_pushfold_br) {
  const PushFold pf2(2, 10);
  const double bb = 100;
  struct Case {
    const char* name;
    std::vector<double> prof;
  };
  std::vector<Case> cases;
  cases.push_back({"uniform", pf::uniform_profile(pf2.tree)});
  cases.push_back({"always fold", one_hot(pf2.tree, {rules::ActKind::kFold})});
  cases.push_back({"always shove and call", one_hot(pf2.tree, {rules::ActKind::kAllIn, rules::ActKind::kCall})});
  cases.push_back({"mixed", mixed(pf2.tree, 0.1, 0.5)});
  for (const Case& c : cases) {
    const auto ex = pf::evaluate_exact(*pf2.cg, c.prof);
    std::vector<double> real = c.prof;
    for (int32_t id : pf2.tree.decision_nodes()) realize(*pf2.game, pf2.tree, c.prof, id, real, 31);
    const nlhe::MwLbrResult r = mw(*pf2.game, {c.prof, nullptr}, 8000, 13);
    std::printf("  %-22s gain sum %+.4f +- %.4f (NashConv %.4f)\n", c.name, r.gain_sum / bb, r.gain_sum_se / bb,
                ex.nash_conv_bb);
    for (int s = 0; s < 2; ++s) {
      const double v = pf::evaluate_exact(*pf2.cg, merged(pf2.tree, real, c.prof, s)).value_bb[size_t(s)];
      const double br = ex.best_response_bb[size_t(s)];
      std::printf("    seat %d: BR %+.4f bb; realized policy %+.4f (gap %.4f); sampled %+.4f +- %.4f; self %+.4f "
                  "(exact %+.4f)\n",
                  s, br, v, br - v, r.value[size_t(s)] / bb, r.se[size_t(s)] / bb, r.self[size_t(s)] / bb,
                  ex.value_bb[size_t(s)]);
      CHECK(v <= br + 1e-9);
      CHECK(br - v <= kRealizedGapBb);
      CHECK(std::abs(r.value[size_t(s)] / bb - v) <= 4 * r.se[size_t(s)] / bb + kRealizedGapBb);
      CHECK(r.value[size_t(s)] / bb <= br + 4 * r.se[size_t(s)] / bb + 1e-9);
      CHECK(std::abs(r.self[size_t(s)] / bb - ex.value_bb[size_t(s)]) <= 4 * r.self_se[size_t(s)] / bb + 1e-9);
    }
    CHECK(r.gain_sum / bb <= ex.nash_conv_bb + 4 * r.gain_sum_se / bb + 1e-9);
    CHECK(std::abs(r.lbr - r.gain_sum / 2) <= 1e-9 * (1 + std::abs(r.lbr)));  // zero-sum, every seat
    CHECK_EQ(r.tuples_dropped, int64_t(0));
  }
}

// V8's seat reduction for the LBR: 3-way push/fold where the button always folds and the blinds play a heads-up
// profile is the heads-up game with two dead cards uniformly random. The responder's realized policy in SB / BB
// (every combo's decision, the button's hand in its beliefs), evaluated exactly in the heads-up game, is within
// kRealizedGapBb of the heads-up best response; the sampled values are within error of it, self-play of the
// heads-up exact values.
TEST(mc12b_mwlbr_seat_reduction) {
  const PushFold pf2(2, 10), pf3(3, 10);
  const std::vector<double> hu = mixed(pf2.tree, 0.1, 0.5);
  const auto ex = pf::evaluate_exact(*pf2.cg, hu);
  std::vector<double> p3 = pf::uniform_profile(pf3.tree);
  std::array<int, 3> hu_seat{-1, -1, -1};  // 3-way seat -> heads-up seat
  std::vector<std::pair<int32_t, int32_t>> nodes;  // (3-way decision, heads-up decision) on the button-folds line
  const int btn = pf3.tree.node(0).actor;
  for (int32_t id : pf3.tree.decision_nodes()) {
    const std::string path = pf3.tree.path(id);
    const int actor = pf3.tree.node(id).actor;
    if (id == 0) {
      for (int c = 0; c < 169; ++c) {
        double* row = row_of(p3, pf3.tree, id, c);
        row[0] = 1;
        row[1] = 0;
      }
      continue;
    }
    if (path.rfind("F", 0) != 0) continue;  // after the button's shove: never reached
    const std::string hp = path == "F" ? "-" : path.substr(2);
    const auto w = pf2.tree.walk(hp);
    CHECK(w.error == rules::PathWalk::kOk);
    const int32_t hid = w.line.back();
    hu_seat[size_t(actor)] = pf2.tree.node(hid).actor;
    nodes.push_back({id, hid});
    std::vector<double> tmp = hu;
    for (int c = 0; c < 169; ++c)
      std::copy(row_of(tmp, pf2.tree, hid, c), row_of(tmp, pf2.tree, hid, c) + 2, row_of(p3, pf3.tree, id, c));
  }
  // The realized policy at the 3-way decisions, as a heads-up profile.
  std::vector<double> real3 = p3, real = hu;
  for (const auto& [id, hid] : nodes) {
    realize(*pf3.game, pf3.tree, p3, id, real3, 37);
    for (int c = 0; c < 169; ++c)
      std::copy(row_of(real3, pf3.tree, id, c), row_of(real3, pf3.tree, id, c) + 2, row_of(real, pf2.tree, hid, c));
  }
  const nlhe::MwLbrResult r = mw(*pf3.game, {p3, nullptr}, 10000, 17);
  const double bb = r.bb;
  for (int s = 0; s < 3; ++s) {
    std::printf("  seat %d%s: LBR %+.4f +- %.4f bb, self %+.4f +- %.4f, gain %+.4f +- %.4f", s, s == btn ? " (button)" : "",
                r.value[size_t(s)] / bb, r.se[size_t(s)] / bb, r.self[size_t(s)] / bb, r.self_se[size_t(s)] / bb,
                r.gain[size_t(s)] / bb, r.gain_se[size_t(s)] / bb);
    if (s == btn) {
      std::printf("\n");
      continue;
    }
    const int h = hu_seat[size_t(s)];
    CHECK(h >= 0);
    if (h < 0) continue;
    const double v = pf::evaluate_exact(*pf2.cg, merged(pf2.tree, real, hu, h)).value_bb[size_t(h)];
    const double br = ex.best_response_bb[size_t(h)];
    std::printf("; heads-up BR %+.4f, realized policy %+.4f (gap %.4f), value %+.4f\n", br, v, br - v,
                ex.value_bb[size_t(h)]);
    CHECK(v <= br + 1e-9);
    CHECK(br - v <= kRealizedGapBb);
    CHECK(std::abs(r.value[size_t(s)] / bb - v) <= 4 * r.se[size_t(s)] / bb + kRealizedGapBb);
    CHECK(std::abs(r.self[size_t(s)] / bb - ex.value_bb[size_t(h)]) <= 4 * r.self_se[size_t(s)] / bb + 1e-9);
  }
}

// An always-fold profile at 3 seats: the responder takes the blinds (button +1.5 bb, small blind +1 bb), the big
// blind gets the small blind's 0.5 bb without a decision; exact, with no error.
TEST(mc12b_mwlbr_always_fold) {
  const PushFold pf3(3, 10);
  const std::vector<double> p = one_hot(pf3.tree, {rules::ActKind::kFold, rules::ActKind::kCheck});
  const nlhe::MwLbrResult r = mw(*pf3.game, {p, nullptr}, 300, 1, 32);
  const double bb = r.bb;
  const int btn = pf3.tree.node(0).actor;
  const int sb = 0, bbs = 1;  // seats in postflop order, the button last
  std::printf("  button %d, sb %d, bb %d: values %.3f / %.3f / %.3f bb, self %.3f / %.3f / %.3f\n", btn, sb, bbs,
              r.value[0] / bb, r.value[1] / bb, r.value[2] / bb, r.self[0] / bb, r.self[1] / bb, r.self[2] / bb);
  CHECK_NEAR(r.value[size_t(btn)] / bb, 1.5, 1e-12);
  CHECK_NEAR(r.value[size_t(sb)] / bb, 1.0, 1e-12);
  CHECK_NEAR(r.value[size_t(bbs)] / bb, 0.5, 1e-12);
  CHECK_NEAR(r.self[size_t(btn)] / bb, 0.0, 1e-12);
  CHECK_NEAR(r.self[size_t(sb)] / bb, -0.5, 1e-12);
  CHECK_NEAR(r.self[size_t(bbs)] / bb, 0.5, 1e-12);
  CHECK_NEAR(r.gain_sum / bb, 3.0, 1e-12);
  CHECK_NEAR(r.lbr / bb, 1.0, 1e-12);
  for (int s = 0; s < 3; ++s) CHECK_NEAR(r.se[size_t(s)], 0.0, 1e-12);
}

// The MC14 three-way blueprint: the responder plays postflop (heads-up and three-way pots), the gains are bounds
// (positive against a young blueprint), no rake: lbr = gain_sum / 3 on every deal; 1 and 3 threads the same bits.
TEST(mc12b_mwlbr_three_way_blueprint) {
  const json s = spot3();
  const HuBp b3(s);
  auto e = engine(b3, {6, 6, 6}, 3);
  e->run_rounds(3);
  const Snapshot snap(*e);
  const nlhe::MwLbrResult r = mw(e->game(), snap.policy(), 400, 21, 64);
  const double m = 1000 / r.bb;
  int64_t post = 0;
  for (int st = 1; st < 4; ++st)
    for (int k = 0; k < 3; ++k) post += r.actions[size_t(st)][size_t(k)];
  std::printf("  LBR %.0f +- %.0f mbb, gain sum %.0f +- %.0f; seats:", r.lbr * m, r.lbr_se * m, r.gain_sum * m,
              r.gain_sum_se * m);
  for (int k = 0; k < 3; ++k)
    std::printf(" %.0f (self %.0f, gain %.0f +- %.0f)", r.value[size_t(k)] * m, r.self[size_t(k)] * m,
                r.gain[size_t(k)] * m, r.gain_se[size_t(k)] * m);
  std::printf("; postflop decisions %lld, %.1f s\n", (long long)post, r.seconds);
  CHECK(post > 0);
  CHECK(std::abs(r.lbr - r.gain_sum / 3) <= 1e-9 * (1 + std::abs(r.lbr)));
  CHECK(r.gain_sum > 0);
  const nlhe::MwLbrResult a = mw(e->game(), snap.policy(), 70, 23, 16, nullptr);
  gs::ThreadPool p3(gs::ThreadPoolOptions{3, 0, gs::ThreadQos::kUserInitiated});
  const nlhe::MwLbrResult b = mw(e->game(), snap.policy(), 70, 23, 16, &p3);
  CHECK(a.value == b.value && a.self == b.self && a.gain_sum == b.gain_sum && a.actions == b.actions);
}

// A heads-up blueprint: the multiway responder against MC12a's LBR on the same blueprint (calling_range, preflop
// check / call: the same rule with exact equities over every runout instead of sampled hands and boards). Sampling
// costs the multiway responder a little; postflop beliefs gone wrong (board buckets, observed actions) cost far
// more, so it must keep most of MC12a's value.
TEST(mc12b_mwlbr_hu_blueprint_vs_mc12a) {
  const HuBp hb;
  auto e = engine(hb, {8, 8, 8}, 5);
  e->run_rounds(2);
  const Snapshot snap(*e);
  nlhe::MwLbrOptions o;
  o.deals = 3000;
  o.seed = 41;
  o.preflop = nlhe::LbrPreflop::kCall;
  const nlhe::MwLbrResult m = nlhe::multiway_local_best_response(e->game(), snap.policy(), o, &pool4());
  nlhe::LbrOptions l;
  l.deals = 3000;
  l.seed = 41;
  l.preflop = nlhe::LbrPreflop::kCall;
  l.equity = nlhe::LbrEquity::kCallingRange;
  const nlhe::LbrResult x = nlhe::local_best_response(e->game(), snap.policy(), l, &pool4());
  const double mbb = 1000 / m.bb, se = std::hypot(m.lbr_se, x.lbr_se);
  int64_t post = 0, bets = 0;
  for (int st = 1; st < 4; ++st) {
    for (int k = 0; k < 3; ++k) post += m.actions[size_t(st)][size_t(k)];
    bets += m.actions[size_t(st)][2];
  }
  std::printf("  multiway LBR %.0f +- %.0f mbb (seats %.0f / %.0f), MC12a calling_range %.0f +- %.0f (seats %.0f / "
              "%.0f); ratio %.3f; postflop decisions %lld (bets %lld); %.1f s + %.1f s\n",
              m.lbr * mbb, m.lbr_se * mbb, m.value[0] * mbb, m.value[1] * mbb, x.lbr * mbb, x.lbr_se * mbb,
              x.value[0] * mbb, x.value[1] * mbb, m.lbr / x.lbr, (long long)post, (long long)bets, m.seconds, x.seconds);
  CHECK(x.lbr > 0);
  CHECK(post > 0 && bets > 0);
  CHECK(m.lbr >= kMc12aShare * x.lbr - 4 * se);
  CHECK(m.lbr <= x.lbr + 4 * se + (1 - kMc12aShare) * x.lbr);
}

// Rake (5%, cap 3 bb) on the heads-up blueprint. AIVAT stays unbiased (plain - AIVAT within error of 0), and A = B
// pays the rake: within error of the multiway LBR's self-play mean (each deal's seats sum to minus its rake). The
// multiway LBR's gains are bounds with rake too, but no longer zero-sum: lbr - gain_sum / 2 is half the self-play
// sum, exactly.
TEST(mc12b_raked) {
  const HuBp hb(20, 5);
  auto e = engine(hb, {8, 8, 8}, 5, 5);
  CHECK(e->game().settings().rake.raked());
  e->run_rounds(1);
  const Snapshot early(*e);
  e->run_rounds(2);
  const Snapshot late(*e);
  nlhe::H2hOptions o;
  o.deals = 6000;
  o.seed = 11;
  const nlhe::H2hResult r1 = nlhe::head_to_head({&e->game(), late.policy()}, {&e->game(), early.policy()}, o, &pool4());
  print_h2h("raked: 3 rounds vs 1 round", r1);
  CHECK(r1.raked);
  CHECK(std::abs(r1.diff) <= 4 * r1.diff_se);
  CHECK(r1.variance_factor > 1);
  const nlhe::H2hResult r2 = nlhe::head_to_head({&e->game(), late.policy()}, {&e->game(), late.policy()}, o, &pool4());
  print_h2h("raked: self", r2);
  CHECK(std::abs(r2.diff) <= 4 * r2.diff_se);
  const nlhe::MwLbrResult m = mw(e->game(), late.policy(), 2000, 43, 64);
  const double mbb = 1000 / m.bb, self_sum = m.self[0] + m.self[1];
  std::printf("  raked multiway LBR %.0f +- %.0f mbb, gain sum %.0f +- %.0f, self %.0f / %.0f (sum %.0f)\n", m.lbr * mbb,
              m.lbr_se * mbb, m.gain_sum * mbb, m.gain_sum_se * mbb, m.self[0] * mbb, m.self[1] * mbb, self_sum * mbb);
  CHECK(m.raked);
  CHECK(self_sum < 0);
  CHECK(std::abs((m.lbr - m.gain_sum / 2) - self_sum / 2) <= 1e-9 * (1 + std::abs(m.lbr) + std::abs(m.gain_sum)));
  CHECK(m.gain_sum > 0);
  CHECK(std::abs(r2.mean - self_sum / 2) <= 4 * std::hypot(r2.mean_se, (m.self_se[0] + m.self_se[1]) / 2));
}
