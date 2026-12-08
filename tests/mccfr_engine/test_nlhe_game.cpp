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
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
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
