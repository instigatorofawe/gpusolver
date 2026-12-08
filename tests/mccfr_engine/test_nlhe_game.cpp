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
