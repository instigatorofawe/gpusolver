// HuPostflopGame (MC15a, docs/design/mc15a.md): the HU engine's postflop tree as an MCCFR Game. Its public
// tree is the engine's instance tree; its exact values and best responses (mccfr::evaluate_exact over the
// enumerated deals) equal the engine's for the same profile; sampled deals follow the engine's chance model;
// ES trains it, and the engine's exact best response measures the ES average (preflop_scope.md §6 V3).
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <vector>

#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/hu_postflop_game.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

namespace {

CpuSolverOptions cpu(int threads = 2) {
  CpuSolverOptions o;
  o.use_isomorphism = false;
  o.num_threads = threads;
  return o;
}

TreeConfig small_turn_config(bool rake = false) {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 250;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", ""));
  if (rake) {
    c.rake_rate = 0.05;
    c.rake_cap = 6;
  }
  return c;
}
constexpr const char* kTurnOop = "AA,KK:0.5,AK,T9s,A5s:0.75";
constexpr const char* kTurnIp = "QQ-JJ,AQ:0.6,KJs,A5s";

// The solver's average profile as an evaluate_exact policy over the game's public nodes.
struct SolverPolicy {
  const mccfr::HuPostflopGame& game;
  const Solver& solver;
  std::map<uint32_t, std::vector<float>> cache;
  void operator()(uint32_t node, uint32_t cls, double* out) {
    auto it = cache.find(node);
    if (it == cache.end()) it = cache.emplace(node, solver.average_strategy(game.node_ref(node))).first;
    const uint32_t k = game.tree().node(node).num_children, nh = game.tree().node(node).num_classes;
    for (uint32_t a = 0; a < k; ++a) out[a] = double(it->second[size_t(a) * nh + cls]);
  }
};

void check_exact_matches_engine(const char* name, const TreeConfig& cfg, const char* board_text,
                                const char* oop, const char* ip, int iters) {
  const auto board = cards(board_text);
  const ActionTree tree(cfg);
  CpuSolver s(tree, board, hands_for(oop, ip, board), cpu());
  s.iterate(iters);
  const mccfr::HuPostflopGame game(s);
  SolverPolicy pol{game, s, {}};
  const mccfr::ExactResult r = mccfr::evaluate_exact(game, pol);
  const auto cur = s.current_values();
  const auto br = s.best_response_values();
  const double pot = cfg.starting_pot;
  std::printf(
      "    %s: values %.6f / %.6f (engine %.6f / %.6f), best responses %.6f / %.6f (engine %.6f / %.6f)\n",
      name, r.value[0], r.value[1], cur[0], cur[1], r.best_response[0], r.best_response[1], br[0], br[1]);
  for (int p = 0; p < 2; ++p) {
    CHECK_NEAR(r.value[size_t(p)], cur[p], 2e-6 * pot);
    CHECK_NEAR(r.best_response[size_t(p)], br[p], 2e-6 * pot);
  }
}

}  // namespace

TEST(hu_game_public_tree_is_the_instance_tree) {
  const auto board = cards("QsJh2d");
  const ActionTree tree(brute_flop_config());
  CpuSolver s(tree, board, hands_for(kBruteFlopOop, kBruteFlopIp, board), cpu());
  const mccfr::HuPostflopGame game(s);
  const auto inst = s.decision_instances();
  CHECK_EQ(game.decision_nodes().size(), inst.size());
  std::set<std::pair<uint32_t, int>> seen;
  uint64_t ia = 0;
  int64_t terminals = 0, chance = 0;
  for (uint32_t i = 0; i < game.tree().size(); ++i) {
    const mccfr::PublicNode& n = game.tree().node(i);
    const NodeRef r = game.node_ref(i);
    const TreeNode& t = tree.node(r.node);
    CHECK(seen.insert({r.node, r.board}).second);  // every instance once
    if (n.kind == mccfr::NodeKind::kDecision) {
      CHECK(t.kind == NodeKind::kDecision);
      CHECK_EQ(int(n.actor), int(t.player));
      CHECK_EQ(int(n.num_children), int(t.num_children));
      CHECK_EQ(int(n.num_classes), s.num_hands(t.player));
      for (uint32_t a = 0; a < n.num_children; ++a) {
        const NodeRef c = game.node_ref(game.tree().child(i, a));
        CHECK_EQ(c.node, tree.children(r.node)[a]);
        CHECK_EQ(c.board, r.board);
      }
      ia += uint64_t(n.num_children) * n.num_classes;
    } else if (n.kind == mccfr::NodeKind::kChance) {
      ++chance;
      CHECK(t.kind == NodeKind::kChance);
      const auto [c0, c1] = s.layout().child_boards(t.street, r.board);
      CHECK_EQ(int(n.num_children), c1 - c0);
    } else {
      ++terminals;
      CHECK(tree.is_terminal(r.node));
    }
  }
  CHECK_EQ(ia, game.infoset_actions());
  const MemoryEstimate& m = s.layout().memory();
  CHECK_EQ(terminals, m.instances[int(NodeKind::kFold)] + m.instances[int(NodeKind::kShowdown)]);
  CHECK_EQ(chance, m.instances[int(NodeKind::kChance)]);
  std::printf("    flop spot: %zu public nodes, %zu decision instances, %llu infoset-actions\n",
              game.tree().size(), inst.size(), (unsigned long long)ia);
}

TEST(hu_game_exact_values_match_engine) {
  // The same profile (the engine's average after a few iterations) evaluated by the MCCFR core's exact
  // evaluator over the game's enumerated deals and by the engine: values and best responses agree (f32
  // engine arithmetic: 2e-6 of the pot). River, turn, raked turn and flop roots.
  check_exact_matches_engine("river", river_config(100, 300, "50%,100%", "3x"), "Ks7s2s5h9d", kTurnOop,
                             kTurnIp, 25);
  check_exact_matches_engine("turn", small_turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, 15);
  check_exact_matches_engine("turn, raked", small_turn_config(true), "Ks7s2s5h", kTurnOop, kTurnIp, 15);
  // A flop root: the turn-then-river deal path and the nested chance children.
  check_exact_matches_engine("flop", brute_flop_config(), "QsJh2d", "AA,KQs", "KK", 6);
}

TEST(hu_game_sampled_deals_follow_the_chance_model) {
  // Deals never collide; the hand pair frequencies follow w0 w1 / N and each river card is equally likely.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(small_turn_config());
  CpuSolver s(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu());
  const mccfr::HuPostflopGame game(s);
  const int n = 400000;
  std::vector<double> h0(size_t(game.num_hands(0)), 0.0);
  std::vector<double> rivers(kNumCards, 0.0);
  int bad = 0;
  for (int i = 0; i < n; ++i) {
    mccfr::RngStream rng(5, uint64_t(i), 0, mccfr::RngPurpose::kTraversal);
    mccfr::HuPostflopGame::Deal d;
    game.deal(rng, d);
    const CardMask m0 = game.hands(0)[d.hand[0]].mask(), m1 = game.hands(1)[d.hand[1]].mask();
    bad += (m0 & m1) != 0 || d.turn != kNoCard || d.river == kNoCard ||
           ((m0 | m1 | mask_of(board)) >> d.river & 1);
    h0[d.hand[0]] += 1;
    rivers[d.river] += 1;
  }
  CHECK_EQ(bad, 0);
  // Expected marginal of hand i of player 0: w0(i) * compatible weight / N.
  int far = 0;
  for (int i = 0; i < game.num_hands(0); ++i) {
    double compat = 0;
    for (int j = 0; j < game.num_hands(1); ++j)
      if (!(game.hands(0)[i].mask() & game.hands(1)[j].mask())) compat += s.initial_weights(1)[size_t(j)];
    const double p = s.initial_weights(0)[size_t(i)] * compat / s.num_combinations();
    const double z = std::fabs(h0[size_t(i)] / n - p) / std::sqrt(p * (1 - p) / n);
    far += z > 5;
  }
  CHECK_EQ(far, 0);
  double lo = 1e9, hi = 0;
  for (int c = 0; c < kNumCards; ++c)
    if (rivers[size_t(c)] > 0) lo = std::min(lo, rivers[size_t(c)]), hi = std::max(hi, rivers[size_t(c)]);
  CHECK(hi / lo < 1.6);  // marginal river frequency depends on the hands' card removal, but never by much
}

TEST(hu_game_es_trains_and_engine_measures_it) {
  // ES (MC4 core, deterministic mode, linear epoch weighting) on a small river spot: the engine's exact
  // exploitability of the exported average equals the core's own exact NashConv / 2, and falls with training.
  const auto board = cards("Ks7s2s5h9d");
  const TreeConfig cfg = river_config(100, 300, "50%,100%", "3x");
  const ActionTree tree(cfg);
  CpuSolver s(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu());
  const mccfr::HuPostflopGame game(s);
  ThreadPoolOptions po;
  po.num_threads = 2;
  ThreadPool pool(po);
  mccfr::TrainerOptions o;
  o.mode = mccfr::Mode::kDeterministic;
  o.seed = 3;
  o.batch = 256;
  o.iterations_per_round = 4096;
  o.epoch_iterations = 4096;
  o.pass_every = 0;
  mccfr::Trainer<mccfr::HuPostflopGame> tr(game, o, pool);
  double first = 0, last = 0;
  for (int r = 0; r < 4; ++r) {
    tr.run_rounds(r == 0 ? 1 : 15);
    mccfr::export_average_strategy(game, tr, s);
    const double e = s.exploitability_pct();
    const mccfr::ExactResult x = mccfr::evaluate_exact(
        game, [&](uint32_t n, uint32_t c, double* out) { tr.average_strategy(n, c, out); });
    std::printf("    %llu iterations: engine exploitability %.4f%% pot, core NashConv / 2 = %.4f%% pot\n",
                (unsigned long long)tr.iteration(), e, 100 * x.nash_conv / 2 / cfg.starting_pot);
    // The exported profile is the f32 rounding of the core's f64 average.
    CHECK_NEAR(e, 100 * x.nash_conv / 2 / cfg.starting_pot, 1e-3);
    if (r == 0) first = e;
    last = e;
  }
  CHECK(last < 0.5 * first);
  CHECK(last < 5.0);
}
