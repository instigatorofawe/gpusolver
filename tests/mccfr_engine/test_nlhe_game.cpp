// The nlhe_mccfr game and engine (MC6; docs/design/mc6.md §2, §7): terminal utilities equal gs::settle_pots on
// random deals (side pots, antes, rake, odd chips), the dealer is one deck (no shared cards, rejection for
// weighted ranges), ES on heads-up push/fold converges to the exact reference (pushfold_exact's evaluator),
// deterministic mode is bitwise the same for any thread count and across a checkpoint, and the sampled value
// estimators agree with the exact evaluator.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/pushfold/sampled.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace rules = gs::mccfr::rules;
using namespace gs::mccfr::nlhe;
using gs::mccfr::Mode;
using gs::mccfr::RngPurpose;
using gs::mccfr::RngStream;
using gs::mccfr::TrainerOptions;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";

rules::PreflopTree compile_json(const std::string& j) {
  rules::CompileResult r = rules::compile_json(j);
  if (!r.ok) throw std::runtime_error("compile: " + (r.diagnostics.empty() ? std::string() : r.diagnostics[0].message));
  return std::move(r.tree);
}

// A preflop spot with opens, 3-bets, all-ins and flop roots, odd stacks, antes.
std::string mixed_spot(int seats, int ante) {
  std::string s = R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50,"ante":{"mode":")";
  s += ante ? "each\",\"amount\":" + std::to_string(ante) + "}" : std::string("none\"}");
  s += R"(},"seats":[)";
  const int stacks[] = {2333, 1517, 901, 4040, 677, 1999, 3001, 845, 1203, 2500};
  for (int i = 0; i < seats; ++i) {
    if (i) s += ",";
    s += R"({"id":"S)" + std::to_string(i) + R"(","stack":)" + std::to_string(stacks[i]) + "}";
  }
  s += R"(],"start":{"street":"preflop"},"tree":{"kind":"rules","preflop":[)"
       R"({"when":{"facing":"unopened"},"allow":["fold","call","raise","allin"],"raise":["2.5bb"]},)"
       R"({"when":{"level":1},"allow":["fold","call","raise","allin"],"raise":["3x"]},)"
       R"({"allow":["fold","call","allin"]}]}})";
  return s;
}

}  // namespace

// Every terminal and seat: the game's utility equals settle_pots' net on the same deal (true game, with rake).
TEST(nlhe_game_terminals_equal_settle_pots) {
  for (int seats : {2, 3, 6}) {
    for (int ante : {0, 7}) {
      const rules::PreflopTree tree = compile_json(mixed_spot(seats, ante));
      GameSettings gs;
      gs.rake.rate = 0.05;
      gs.rake.cap = 300;
      gs.rake.no_flop_no_drop = true;
      PreflopGame g(tree, gs);
      int checked = 0;
      for (uint64_t i = 0; i < 64; ++i) {
        RngStream rng(7, i, 0, RngPurpose::kValuePass);
        Deal d{};
        g.deal(rng, d);
        gs::CardMask used = 0;
        for (int s = 0; s < seats; ++s) {
          CHECK(!(used & d.hole[size_t(s)].mask()));
          used |= d.hole[size_t(s)].mask();
          CHECK_EQ(int(d.cls[size_t(s)]), gs::hand_class_of(d.hole[size_t(s)]));
        }
        for (int b = 0; b < 5; ++b) {
          CHECK(!((used >> d.board[size_t(b)]) & 1));
          used |= gs::card_bit(d.board[size_t(b)]);
        }
        std::array<gs::HandRank, gs::kMaxSeats> ranks{};
        for (int s = 0; s < seats; ++s) {
          std::array<gs::Card, 7> c{d.hole[size_t(s)].c1, d.hole[size_t(s)].c2, d.board[0], d.board[1], d.board[2],
                                    d.board[3], d.board[4]};
          ranks[size_t(s)] = gs::evaluate_hand(std::span<const gs::Card>(c));
        }
        for (const Terminal& t : g.terminals()) {
          const gs::Settlement st = gs::settle_pots(t.input, ranks, gs.rake);
          double sum = 0;
          for (int s = 0; s < seats; ++s) {
            const double u = g.utility(uint32_t(t.node), s, d);
            CHECK_NEAR(u, st.net[size_t(s)], 1e-9);
            sum += u;
          }
          CHECK_NEAR(sum, -st.rake, 1e-9);
          ++checked;
        }
      }
      CHECK(checked > 0);
    }
  }
}

// Weighted ranges: rejection sampling deals only combos with weight and never shares a card; a seat whose range is
// one class always gets that class.
TEST(nlhe_game_weighted_ranges) {
  const rules::PreflopTree tree = compile_json(mixed_spot(3, 0));
  GameSettings gs;
  gs.weights.resize(3);
  gs.weights[0] = gs::Range::parse("AA").weights();
  gs.weights[1] = gs::Range::parse("AA,KK").weights();
  gs.weights[2] = gs::Range::full().weights();
  PreflopGame g(tree, gs);
  CHECK(!g.full_ranges());
  int kk = 0;
  for (uint64_t i = 0; i < 2000; ++i) {
    RngStream rng(3, i, 0, RngPurpose::kValuePass);
    Deal d{};
    g.deal(rng, d);
    CHECK(gs::hand_class_name(d.cls[0]) == "AA");
    const std::string c1 = gs::hand_class_name(d.cls[1]);
    CHECK(c1 == "AA" || c1 == "KK");
    kk += c1 == "KK";
    CHECK(!(d.hole[0].mask() & d.hole[1].mask()));
    CHECK(!(d.hole[2].mask() & (d.hole[0].mask() | d.hole[1].mask())));
  }
  // Seat 1 has AA with 1 combo left after seat 0's AA (of 6 + 6 weighted combos: 1 AA, 6 KK): P(KK) = 6/7.
  CHECK(kk > 1600 && kk < 1830);
}

// One hand per seat from one deck: gs::ranges_dealable decides it exactly (with the budget) and the game
// refuses ranges that cannot be dealt, or almost never, instead of spinning in the rejection sampler.
TEST(nlhe_game_undealable_ranges) {
  using gs::Dealable;
  using W = std::array<float, gs::kNumCombos>;
  auto ranges = [](std::initializer_list<const char*> r) {
    std::vector<W> v;
    for (const char* x : r) v.push_back(gs::Range::parse(x).weights());
    return v;
  };
  CHECK(gs::ranges_dealable(std::vector<W>(10, gs::Range::full().weights())) == Dealable::kYes);
  CHECK(gs::ranges_dealable(ranges({"AA", "AA", "AA"})) == Dealable::kNo);
  CHECK(gs::ranges_dealable(ranges({"AA", "AA", "KK"})) == Dealable::kYes);
  CHECK(gs::ranges_dealable(ranges({"AsAh", "AsKs"})) == Dealable::kNo);
  // Ten seats with the same five pairs: exactly two hands per rank fit (yes); with four pairs, eight (no).
  // The equal-range ordering decides both far inside the budget.
  CHECK(gs::ranges_dealable(std::vector<W>(10, gs::Range::parse("AA,KK,QQ,JJ,TT").weights())) ==
        Dealable::kYes);
  CHECK(gs::ranges_dealable(std::vector<W>(10, gs::Range::parse("AA,KK,QQ,JJ").weights())) == Dealable::kNo);
  CHECK(gs::ranges_dealable(std::vector<W>(10, gs::Range::parse("AA,KK,QQ,JJ").weights()), 100) ==
        Dealable::kUnknown);

  const rules::PreflopTree tree = compile_json(mixed_spot(3, 0));
  GameSettings gs;
  gs.weights = ranges({"AA", "AA", "AA"});
  bool threw = false;
  try {
    PreflopGame g(tree, gs);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  // A deal exists (KsKh for the third seat), but at weight 1e-7 against six AA combos about 3e-8 of the
  // tries succeed: refused as too rare to sample.
  gs.weights = ranges({"AA", "AA", "AA,KsKh:0.0000001"});
  threw = false;
  try {
    PreflopGame g(tree, gs);
  } catch (const std::invalid_argument& e) {
    threw = std::string(e.what()).find("almost never") != std::string::npos;
  }
  CHECK(threw);
  gs.weights = ranges({"AA", "AA", "AA,KsKh"});  // 1 in 42 tries: fine
  PreflopGame ok(tree, gs);
  RngStream rng(5, 0, 0, RngPurpose::kTraversal);
  Deal d{};
  ok.deal(rng, d);
  CHECK(gs::hand_class_name(d.cls[2]) == "KK");
}

// Heads-up push/fold 10 bb, deterministic ES: NashConv (exact class evaluator) falls with training, the values
// approach the exact reference, and the tables are the same bits at 1 and 3 threads and across a checkpoint.
TEST(nlhe_engine_hu_pushfold_converges_and_is_deterministic) {
  const std::array<double, 2> st{10, 10};
  const rules::RulesSpot spot = gs::pushfold::pushfold_spot(2, st, 0.0);
  const gs::pushfold::ClassTables tables =
      gs::pushfold::load_equity_tables_from_dir(2, gs::pushfold::TerminalModel::kTrueGame, kTables);
  const rules::PreflopTree ref_tree = gs::pushfold::compile_or_throw(spot);
  const gs::pushfold::ClassGame cg(ref_tree, tables, gs::pushfold::TerminalModel::kTrueGame);

  TrainerOptions o = default_options(false);
  o.iterations_per_round = 16384;
  o.epoch_iterations = 16384;
  o.batch = 1024;
  Engine e1(gs::pushfold::compile_or_throw(spot), {}, nullptr, o, 1);
  Engine e3(gs::pushfold::compile_or_throw(spot), {}, nullptr, o, 3);
  e1.run_rounds(4);
  e3.run_rounds(2);
  // checkpoint e3 into a fresh engine and continue
  std::vector<float> r;
  std::vector<double> a;
  e3.export_tables(r, a);
  Engine e3b(gs::pushfold::compile_or_throw(spot), {}, nullptr, o, 2);
  e3b.restore(e3.state(), r, a);
  e3b.run_rounds(2);
  CHECK_EQ(e1.store_hash(), e3b.store_hash());
  CHECK_EQ(e1.iteration(), uint64_t(4 * 16384));

  e1.set_threads(4);
  e1.run_rounds(60);  // about 1e6 iterations
  const auto prof = e1.average_profile();
  const auto ev = gs::pushfold::evaluate_exact(cg, prof);
  std::printf("  HU 10bb ES %llu iterations: NashConv %.3g bb, SB value %.5f bb (exact -0.045371)\n",
              (unsigned long long)e1.iteration(), ev.nash_conv_bb, ev.value_bb[1]);
  CHECK(ev.nash_conv_bb < 0.01);
  CHECK_NEAR(ev.value_bb[1], -0.045371, 0.01);

  // Sampled root values equal the exact values within their errors.
  const auto rv = root_values(e1.game(), prof, 1 << 18, 5, &e1.pool());
  for (int s = 0; s < 2; ++s) CHECK(std::fabs(rv.mean[size_t(s)] / 100.0 - ev.value_bb[size_t(s)]) < 5 * rv.se[size_t(s)] / 100.0 + 1e-9);
  // Node values at the root: the SB's action values per class equal the exact evaluator's (bb per dealt hand of
  // the class; the Pio convention adds the chips the SB has put in at the root: 0.5 bb, folding = 0).
  const int32_t root_line[1] = {0};
  const NodeValues nv = node_values(e1.game(), prof, root_line, 1 << 18, 9, &e1.pool());
  // The root's actor is the SB (seat 1); its decision index is 0.
  const rules::Node& root = ref_tree.node(0);
  CHECK_EQ(int(root.actor), 1);
  int compared = 0;
  double worst = 0;
  for (int c = 0; c < 169; ++c) {
    for (size_t a = 0; a < root.num_edges; ++a) {
      const double exact = ev.action_value_bb[size_t(c) * root.num_edges + a] + 0.5;
      const double est = nv.action_ev[a * 169 + size_t(c)] / 100.0;
      if (!std::isfinite(est)) continue;
      worst = std::max(worst, std::fabs(exact - est));
      ++compared;
    }
  }
  std::printf("  root action values: %d cells, max |sampled - exact| %.3g bb\n", compared, worst);
  CHECK(compared > 300);
  CHECK(worst < 1.5);  // per-class sampling noise at 2^18 deals (800-2,400 deals per class, payoffs up to 10 bb)
}

// Heads-up showdowns in expectation (GameSettings::hu_combo): for one deal, every all-in terminal pays the
// average of settle_pots over all C(48,5) boards (a combo table holding the exact equity of that pair), with
// rake; a terminal whose split pot has an odd chip keeps the dealt board.
TEST(nlhe_game_hu_expected_showdown) {
  const gs::Hole a = gs::canonical_hole(gs::Hole{*gs::parse_card("Ah"), *gs::parse_card("Kh")});
  const gs::Hole b = gs::canonical_hole(gs::Hole{*gs::parse_card("Qs"), *gs::parse_card("Qd")});
  const int ca = gs::combo_index(a), cb = gs::combo_index(b);
  // All boards: wins, ties, and the settle_pots averages per terminal.
  for (int odd : {0, 1}) {
    // odd: a big-blind ante of 25 chips makes every pot odd, so a split leaves an odd chip.
    std::string s = R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50,"ante":)";
    s += odd ? R"({"mode":"bb","amount":25})" : R"({"mode":"none"})";
    s += R"(},"seats":[{"id":"BB","stack":1000},{"id":"SB","stack":1000}],"start":{"street":"preflop"},)";
    s += R"("tree":{"kind":"rules","preflop":[{"when":{"facing":"unopened"},"allow":["fold","call","raise","allin"],"raise":["2.5bb"]},)";
    s += R"({"allow":["fold","call","allin"]}]}})";
    const rules::PreflopTree tree = compile_json(s);
    GameSettings gs;
    gs.rake.rate = 0.05;
    gs.rake.cap = 30;
    gs.rake.no_flop_no_drop = true;
    gs::equity::HuComboTable combo;
    combo.half_points.assign(size_t(gs::kNumCombos) * (gs::kNumCombos - 1) / 2, 0);
    std::vector<gs::Card> rest;
    for (int c = 0; c < gs::kNumCards; ++c)
      if (!((a.mask() | b.mask()) >> c & 1)) rest.push_back(gs::Card(c));
    const PreflopGame plain(tree, gs);
    std::vector<std::array<double, 2>> sum(plain.terminals().size(), {0, 0});
    uint64_t boards = 0, half = 0;
    Deal d{};
    d.hole[0] = a;
    d.hole[1] = b;
    for (size_t i0 = 0; i0 < rest.size(); ++i0)
      for (size_t i1 = i0 + 1; i1 < rest.size(); ++i1)
        for (size_t i2 = i1 + 1; i2 < rest.size(); ++i2)
          for (size_t i3 = i2 + 1; i3 < rest.size(); ++i3)
            for (size_t i4 = i3 + 1; i4 < rest.size(); ++i4) {
              d.board = {rest[i0], rest[i1], rest[i2], rest[i3], rest[i4]};
              d.ranked = 0;
              d.board_ready = false;
              for (size_t t = 0; t < plain.terminals().size(); ++t) {
                const uint32_t node = uint32_t(plain.terminals()[t].node);
                for (int p = 0; p < 2; ++p) sum[t][size_t(p)] += plain.utility(node, p, d);
              }
              const gs::HandRank ra = d.rank[0], rb = d.rank[1];
              if ((d.ranked & 3) == 3) half += ra > rb ? 2 : ra == rb ? 1 : 0;
              ++boards;
            }
    CHECK_EQ(boards, uint64_t(1712304));
    if (ca < cb) combo.half_points[gs::equity::combo_pair_index(ca, cb)] = uint32_t(half);
    else combo.half_points[gs::equity::combo_pair_index(cb, ca)] = uint32_t(2 * boards - half);
    gs.hu_combo = &combo;
    const PreflopGame g(tree, gs);
    int expected = 0;
    for (size_t t = 0; t < g.terminals().size(); ++t) {
      const Terminal& term = g.terminals()[t];
      if (term.kind == rules::NodeKind::kFold) continue;
      expected += term.expect;
      if (!term.expect) continue;
      for (int p = 0; p < 2; ++p) CHECK_NEAR(g.utility(uint32_t(term.node), p, d), sum[t][size_t(p)] / double(boards), 1e-9);
    }
    // Without the odd ante every showdown is in expectation; with it none is (each keeps the dealt board).
    if (odd == 0) CHECK(expected > 0);
    if (odd == 1) CHECK_EQ(expected, 0);
    std::printf("  %s: %d showdowns in expectation\n", odd ? "bb ante 25" : "no ante", expected);
  }
}

// ---------------------------------------------------------------------------------------------------------
// MC8: EQR leaves (docs/design/mc8.md)

namespace {

// The 6-max example's rules (schemas/examples/v2/6max_100bb.ispot) on `seats` seats of 100bb (HU: BB, SB), with
// the given cap, leaf model and rake.
std::string v1_spot(int seats, int cap, const nlohmann::json& leaf, double rake_pct = 0, int rake_cap = 0) {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "6max_100bb.ispot");
  nlohmann::json doc = nlohmann::json::parse(f);
  nlohmann::json s = doc["spot"];
  const auto names = rules::position_names(seats);
  s["seats"] = nlohmann::json::array();
  for (const std::string& n : names) s["seats"].push_back({{"id", n}, {"stack", 10000}});
  s["tree"]["max_postflop_players"] = cap;
  s["tree"]["leaf_model"] = leaf;
  if (rake_pct > 0) s["game"]["rake"] = {{"pct", rake_pct}, {"cap", rake_cap}, {"no_flop_no_drop", true}};
  return s.dump();
}

std::shared_ptr<const LeafEquity> test_leaf_equity(std::shared_ptr<const gs::equity::ThreewayTable> three = nullptr) {
  return make_leaf_equity(gs::equity::read_hu_class(kTables / "hu_class.gseq"), std::move(three));
}

// A synthetic three-way table: class c has strength w(c) = 170 - c, its share against b and d is
// w(c) / (w(b) + w(c) + w(d)). Not poker, but every slot distinct and the shares of a slot sum to 1.
double synth_w(int c) { return 170.0 - c; }
std::shared_ptr<const gs::equity::ThreewayTable> synthetic_threeway() {
  auto t = std::make_shared<gs::equity::ThreewayTable>();
  t->shares.resize(gs::equity::kClassTriples);
  t->deals.assign(gs::equity::kClassTriples, 1);
  for (uint32_t i = 0; i < gs::equity::kClassTriples; ++i) {
    const std::array<int, 3> c = gs::equity::colex_triple(i);
    const double sum = synth_w(c[0]) + synth_w(c[1]) + synth_w(c[2]);
    for (int j = 0; j < 3; ++j) t->shares[i][size_t(j)] = synth_w(c[size_t(j)]) / sum;
  }
  return t;
}

// The EQR leaf by hand: every contested pot split by factor x equity of its eligible seats (equity: the
// heads-up class table for two, `e3` for three), rake in proportion to the pot chips won.
std::vector<double> eqr_by_hand(const PreflopGame& g, const Terminal& t, const Deal& d, const LeafEquity& le,
                                double (*e3)(int, int, int)) {
  const int n = g.num_players();
  std::vector<double> won(size_t(n), 0.0);
  for (int i = 0; i < t.pots.count; ++i) {
    const gs::Pot& pot = t.pots.pots[size_t(i)];
    std::vector<int> el;
    for (int s = 0; s < n; ++s)
      if ((pot.eligible >> s) & 1) el.push_back(s);
    std::vector<double> x(el.size());
    for (size_t j = 0; j < el.size(); ++j) {
      const int c = d.cls[size_t(el[j])];
      double e = 1;
      if (el.size() == 2) e = le.eq2[size_t(c) * 169 + d.cls[size_t(el[1 - j])]];
      if (el.size() == 3) e = e3(c, d.cls[size_t(el[(j + 1) % 3])], d.cls[size_t(el[(j + 2) % 3])]);
      x[j] = t.factor[size_t(el[j])] * e;
    }
    double sum = 0;
    for (double v : x) sum += v;
    for (size_t j = 0; j < el.size(); ++j) won[size_t(el[j])] += double(pot.amount) * (el.size() == 1 ? 1.0 : x[j] / sum);
  }
  const auto& r = g.settings().rake;
  const double rake = t.raked ? std::min(r.rate * double(t.pots.total), t.cap) : 0.0;
  std::vector<double> u(static_cast<size_t>(n));
  for (int s = 0; s < n; ++s)
    u[size_t(s)] = double(t.pots.returned[size_t(s)]) + won[size_t(s)] * (1 - rake / double(t.pots.total)) -
                   t.paid[size_t(s)];
  return u;
}

double e3_synth(int a, int b, int c) { return synth_w(a) / (synth_w(a) + synth_w(b) + synth_w(c)); }

}  // namespace

// Heads-up EQR leaves: each flop root pays pot x f_s e_s / sum f e (class equity, the root's factors: BB out of
// position, SB in position), with rake in proportion; payoffs sum to minus the rake. All-in terminals stay
// dealt-board showdowns. With every factor 1 the leaf is the class equity.
TEST(mc8_eqr_leaf_heads_up) {
  const rules::PreflopTree tree = compile_json(v1_spot(2, 2, {{"kind", "eqr"}}, 5, 300));
  GameSettings gs;
  gs.rake.rate = 0.05;
  gs.rake.cap = 300;
  gs.rake.no_flop_no_drop = true;
  bool threw = false;
  try {
    PreflopGame no_tables(tree, gs);  // EQR leaves need their equities
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  gs.leaf = test_leaf_equity();
  const PreflopGame g(tree, gs);
  const rules::EqrFactors d0 = rules::default_eqr_factors();
  int leaves = 0, checked = 0;
  for (const Terminal& t : g.terminals()) {
    if (t.kind != rules::NodeKind::kFlopRoot) {
      CHECK(!t.eqr);
      continue;
    }
    CHECK(t.eqr);
    ++leaves;
    const rules::PotType pt = tree.node(t.node).pot_type;
    CHECK_EQ(t.factor[0], d0.heads_up[size_t(pt)][0]);  // BB: out of position postflop
    CHECK_EQ(t.factor[1], d0.heads_up[size_t(pt)][1]);
    for (uint64_t i = 0; i < 32; ++i) {
      RngStream rng(11, i, 0, RngPurpose::kValuePass);
      Deal d{};
      g.deal(rng, d);
      const auto want = eqr_by_hand(g, t, d, *gs.leaf, e3_synth);
      double sum = 0;
      for (int p = 0; p < 2; ++p) {
        const double u = g.utility(uint32_t(t.node), p, d);
        CHECK_NEAR(u, want[size_t(p)], 1e-9);
        sum += u;
      }
      const double rake = std::min(0.05 * double(t.pots.total), 300.0);
      CHECK_NEAR(sum, -rake, 1e-9);
      ++checked;
    }
  }
  CHECK_EQ(leaves, 7);
  CHECK(checked > 0);
  // Factors of 1: the class equity split.
  nlohmann::json ones = {{"kind", "eqr"}, {"params", {{"heads_up", nlohmann::json::object()}}}};
  for (const char* pt : {"limped", "srp", "3bp", "4bp", "5bp+"}) ones["params"]["heads_up"][pt] = {1, 1};
  const rules::PreflopTree t1 = compile_json(v1_spot(2, 2, ones));
  GameSettings g1;
  g1.leaf = gs.leaf;
  const PreflopGame game1(t1, g1);
  for (const Terminal& t : game1.terminals()) {
    if (!t.eqr) continue;
    RngStream rng(3, 0, 0, RngPurpose::kValuePass);
    Deal d{};
    game1.deal(rng, d);
    const double e = g1.leaf->eq2[size_t(d.cls[0]) * 169 + d.cls[1]];
    CHECK_NEAR(game1.utility(uint32_t(t.node), 0, d), e * double(t.pots.total) - t.paid[0], 1e-9);
  }
}

// Three-way EQR leaves (max_postflop_players 3): the pot of three is split by factor x three-way share (a synthetic
// table here), the factors in postflop order; a live seat all-in at the root has factor 1 and the two with chips
// behind take the heads-up factors. Zero-sum minus rake throughout; a missing three-way table is refused.
TEST(mc8_eqr_leaf_three_way) {
  const auto three = synthetic_threeway();
  CHECK_NEAR(three->share(5, 5, 9), synth_w(5) / (2 * synth_w(5) + synth_w(9)), 1e-15);
  const rules::PreflopTree tree = compile_json(v1_spot(6, 3, {{"kind", "eqr"}}, 5, 300));
  GameSettings gs;
  gs.rake.rate = 0.05;
  gs.rake.cap = 300;
  gs.rake.no_flop_no_drop = true;
  gs.leaf = test_leaf_equity();
  bool threw = false;
  try {
    PreflopGame no_three(tree, gs);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  gs.leaf = test_leaf_equity(three);
  const PreflopGame g(tree, gs);
  int roots2 = 0, roots3 = 0;
  for (const Terminal& t : g.terminals()) {
    if (!t.eqr) continue;
    const int live = std::popcount(uint32_t(t.live));
    (live == 3 ? roots3 : roots2) += 1;
    for (uint64_t i = 0; i < 8; ++i) {
      RngStream rng(17, i, uint64_t(t.node), RngPurpose::kValuePass);
      Deal d{};
      g.deal(rng, d);
      const auto want = eqr_by_hand(g, t, d, *gs.leaf, e3_synth);
      double sum = 0;
      for (int p = 0; p < 6; ++p) {
        const double u = g.utility(uint32_t(t.node), p, d);
        CHECK_NEAR(u, want[size_t(p)], 1e-9);
        sum += u;
      }
      CHECK_NEAR(sum, -std::min(0.05 * double(t.pots.total), 300.0), 1e-9);
    }
  }
  CHECK(roots2 > 0 && roots3 > 0);
  std::printf("  6-max cap 3: %d heads-up and %d three-way EQR leaves\n", roots2, roots3);

  // A short all-in that two deep stacks call (3-handed, cap 3): the root has three live seats, one all-in.
  const std::string s3 =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50},"start":{"street":"preflop"},)"
      R"("seats":[{"id":"SB","stack":10000},{"id":"BB","stack":10000},{"id":"BTN","stack":300}],)"
      R"("tree":{"kind":"rules","max_postflop_players":3,"leaf_model":{"kind":"eqr"},"preflop":[)"
      R"({"when":{"facing":"unopened"},"allow":["fold","allin"]},{"allow":["fold","call"]}]}})";
  const rules::PreflopTree t3 = compile_json(s3);
  const rules::PathWalk w = t3.walk("A300/C/C");
  CHECK(w.error == rules::PathWalk::kOk);
  const int32_t root = w.line.back();
  CHECK(t3.node(root).kind == rules::NodeKind::kFlopRoot);
  const auto f = rules::eqr_factors_at(t3, root);
  const rules::EqrFactors d0 = rules::default_eqr_factors();
  CHECK_EQ(f[0], d0.heads_up[1][0]);  // SB and BB play the flop heads-up: SB out of position
  CHECK_EQ(f[1], d0.heads_up[1][1]);
  CHECK_EQ(f[2], 1.0);  // the all-in BTN
  GameSettings g3;
  g3.leaf = gs.leaf;
  const PreflopGame game3(t3, g3);
  const Terminal& term = game3.terminals()[size_t(game3.terminal_of(uint32_t(root)))];
  CHECK(term.eqr);
  for (uint64_t i = 0; i < 16; ++i) {
    RngStream rng(23, i, 0, RngPurpose::kValuePass);
    Deal d{};
    game3.deal(rng, d);
    const auto want = eqr_by_hand(game3, term, d, *g3.leaf, e3_synth);
    double sum = 0;
    for (int p = 0; p < 3; ++p) {
      const double u = game3.utility(uint32_t(root), p, d);
      CHECK_NEAR(u, want[size_t(p)], 1e-9);
      sum += u;
    }
    CHECK_NEAR(sum, 0.0, 1e-9);
  }
}

// pushfold_exact's class game values heads-up flop-root leaves as nlhe_mccfr's game does: the exact value of a
// fixed profile equals the sampled root values within their errors, for the EQR leaf and the equity leaf (whose
// class value is the expectation of the dealt-board showdown).
TEST(mc8_class_game_leaves_match_es_game) {
  const gs::pushfold::ClassTables tables =
      gs::pushfold::load_equity_tables_from_dir(2, gs::pushfold::TerminalModel::kTrueGame, kTables);
  for (const char* kind : {"eqr", "equity"}) {
    const rules::PreflopTree tree = compile_json(v1_spot(2, 2, {{"kind", kind}}));
    const gs::pushfold::ClassGame cg(tree, tables, gs::pushfold::TerminalModel::kTrueGame);
    // A profile that reaches every leaf: uniform, tilted by class so the classes matter.
    std::vector<double> prof = gs::pushfold::uniform_profile(tree);
    const auto& dec = tree.decision_nodes();
    for (size_t di = 0; di < dec.size(); ++di) {
      const size_t k = tree.node(dec[di]).num_edges;
      double* row = prof.data() + size_t(tree.action_offset(int32_t(di))) * 169;
      for (size_t c = 0; c < 169; ++c) {
        double sum = 0;
        for (size_t a = 0; a < k; ++a) sum += row[c * k + a] = 1.0 + double((c * 7 + a * 13 + di) % 5);
        for (size_t a = 0; a < k; ++a) row[c * k + a] /= sum;
      }
    }
    const auto ev = gs::pushfold::evaluate_exact(cg, prof);
    GameSettings gs;
    gs.leaf = test_leaf_equity();
    const PreflopGame g(tree, gs);
    const SampledValues sv = root_values(g, prof, 1 << 20, 41, nullptr);
    for (int s = 0; s < 2; ++s) {
      const double diff = std::fabs(sv.mean[size_t(s)] / 100.0 - ev.value_bb[size_t(s)]);
      std::printf("  %s leaves, seat %d: exact %.5f bb, sampled %.5f +- %.5f bb\n", kind, s, ev.value_bb[size_t(s)],
                  sv.mean[size_t(s)] / 100.0, sv.se[size_t(s)] / 100.0);
      CHECK(diff < 5 * sv.se[size_t(s)] / 100.0 + 1e-9);
    }
    CHECK_NEAR(ev.value_bb[0] + ev.value_bb[1], 0.0, 1e-9);
    // The sampled N-seat evaluator (MC5) on the same leaves: values within their errors, and its phase-B gain (a
    // lower estimate) under the exact gain.
    gs::pushfold::SampledOptions so;
    so.select_deals = so.evaluate_deals = 1 << 18;
    so.leaf.eq2 = gs.leaf->eq2.data();
    const gs::pushfold::SampledResult sr = gs::pushfold::evaluate_sampled(tree, prof, so);
    for (int s = 0; s < 2; ++s) {
      const auto& x = sr.seats[size_t(s)];
      std::printf("  %s leaves, seat %d: sampled evaluator %.5f +- %.5f bb, gain %.4f +- %.4f (exact %.4f) bb\n", kind,
                  s, x.value_bb, x.value_se_bb, x.gain_bb, x.gain_se_bb, ev.gain_bb[size_t(s)]);
      CHECK(std::fabs(x.value_bb - ev.value_bb[size_t(s)]) < 5 * x.value_se_bb + 1e-9);
      CHECK(x.gain_bb < ev.gain_bb[size_t(s)] + 5 * x.gain_se_bb + 1e-9);
    }
  }
  // EQR leaves without their equities are refused by the sampled evaluator.
  const rules::PreflopTree eqr = compile_json(v1_spot(2, 2, {{"kind", "eqr"}}));
  bool threw = false;
  try {
    (void)gs::pushfold::evaluate_sampled(eqr, gs::pushfold::uniform_profile(eqr), {});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// UA5: a tiered rake (gs.spot/2 game.rake.cap_tiers through spot::rake_rule) settles as gs::settle_pots does: each
// terminal's cap is the tier for the seats dealt in (6) or the players who saw the flop, utilities equal settle_pots'
// net, and the seats pay exactly the tiered rake. By players dealt in, every terminal of a 6-seat game gets the 5+
// tier; by players who saw the flop, heads-up and three-way pots get their own caps. A pot that ends before the flop
// is not raked with no flop no drop; with it off, nobody saw the flop: by saw_flop no tier applies and `cap` does
// (none: uncapped), by dealt the 5+ tier (spot_v2.md §4).
TEST(nlhe_game_ua5_rake_cap_tiers_settle) {
  const rules::PreflopTree tree = compile_json(mixed_spot(6, 0));
  const char* kTiers =
      R"({"pct":5,CAP"no_flop_no_drop":NFND,"cap_tiers":{"by":"BY","tiers":[)"
      R"({"players_gte":2,"cap":50},{"players_gte":3,"cap":100},{"players_gte":5,"cap":150}]}})";
  struct Case {
    const char* by;
    bool nfnd, base_cap;
  };
  for (const Case cs : {Case{"dealt", true, true}, Case{"saw_flop", true, true}, Case{"dealt", false, true},
                        Case{"saw_flop", false, true}, Case{"saw_flop", false, false}}) {
    std::string text = kTiers;
    text.replace(text.find("BY"), 2, cs.by);
    text.replace(text.find("NFND"), 4, cs.nfnd ? "true" : "false");
    text.replace(text.find("CAP"), 3, cs.base_cap ? "\"cap\":400," : "");
    GameSettings gs;
    gs.rake = gs::spot::rake_rule(text);
    const bool saw = std::string(cs.by) == "saw_flop";
    CHECK(gs.rake.tier_by == (saw ? gs::RakeTierBy::kSawFlop : gs::RakeTierBy::kDealt) && gs.rake.num_tiers == 3);
    PreflopGame g(tree, gs);
    std::array<int, 7> caps_seen{};  // terminals by the cap they settle with: 0 none, 1 = 50, 2 = 100, 3 = 150
    int raked = 0, raked_preflop = 0;
    const double inf = std::numeric_limits<double>::infinity();
    for (const Terminal& t : g.terminals()) {
      const int live = std::popcount(uint32_t(t.live));
      if (t.input.saw_flop) {
        const double want = !saw ? 150 : live >= 5 ? 150 : live >= 3 ? 100 : 50;
        CHECK_EQ(t.cap, want);
        ++caps_seen[want == 50 ? 1 : want == 100 ? 2 : 3];
        raked += t.raked;
      } else if (cs.nfnd) {
        CHECK(!t.raked);  // no flop, no drop
      } else {
        const double want = !saw ? 150 : cs.base_cap ? 400 : inf;  // nobody saw the flop: `cap` (by saw_flop)
        CHECK(t.raked && t.cap == want);
        raked_preflop += t.raked;
      }
    }
    CHECK(raked > 0);
    CHECK(cs.nfnd ? raked_preflop == 0 : raked_preflop > 0);
    if (saw) CHECK(caps_seen[1] > 0 && caps_seen[2] > 0);  // heads-up and multiway all-ins
    for (uint64_t i = 0; i < 48; ++i) {
      RngStream rng(11, i, 0, RngPurpose::kValuePass);
      Deal d{};
      g.deal(rng, d);
      std::array<gs::HandRank, gs::kMaxSeats> ranks{};
      for (int s = 0; s < 6; ++s) {
        std::array<gs::Card, 7> c{d.hole[size_t(s)].c1, d.hole[size_t(s)].c2, d.board[0], d.board[1], d.board[2],
                                  d.board[3], d.board[4]};
        ranks[size_t(s)] = gs::evaluate_hand(std::span<const gs::Card>(c));
      }
      for (const Terminal& t : g.terminals()) {
        const gs::Settlement st = gs::settle_pots(t.input, ranks, gs.rake);
        double sum = 0;
        for (int s = 0; s < 6; ++s) {
          const double u = g.utility(uint32_t(t.node), s, d);
          CHECK_NEAR(u, st.net[size_t(s)], 1e-9);
          sum += u;
        }
        CHECK_NEAR(sum, -st.rake, 1e-9);
        if (t.raked) CHECK_NEAR(st.rake, std::min(0.05 * double(t.pots.total), t.cap), 1e-9);
      }
    }
  }
}
