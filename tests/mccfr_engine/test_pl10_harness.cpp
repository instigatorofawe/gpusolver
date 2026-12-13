// PL10c MCCFR harness unit tests: OmahaPostflopGame (lossless PV5 cross-check & bucketed turn ES),
// make_blueprint_strategy_provider, extract_blueprint_root_ranges, and PV7 T1/T0/T3 verification.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include "gpusolver/abs/omaha_abstraction.hpp"
#include "gpusolver/abs/omaha_build.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/omaha_streaming_br.hpp"
#include "gpusolver/omaha_tied.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_config.hpp"
#include "mccfr_engine/omaha_postflop_game.hpp"
#include "mccfr_engine/omaha_table_buckets.hpp"
#include "mccfr_engine/variant_engine.hpp"
#include "pl8_testing.hpp"
#include "test_framework.hpp"

using namespace gs;
namespace vm = gs::mccfr::variant;
namespace ca = gs::cardabs;

namespace {

std::vector<Card> cards_of(const char* s) { return *parse_cards(s); }

CardMask mask_of(std::span<const Card> b) {
  CardMask m = 0;
  for (Card c : b) m |= card_bit(c);
  return m;
}

double rel_diff(double a, double b) {
  return std::fabs(a - b) / std::max({std::fabs(a), std::fabs(b), 1e-9});
}

HandSet sample_plo4(CardMask dead, int n, uint64_t seed) {
  const HandSpace space(4);
  std::vector<HoleCards> all;
  all.reserve(size_t(space.size()));
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  std::mt19937_64 rng(seed);
  std::shuffle(all.begin(), all.end(), rng);
  if (n > 0 && size_t(n) < all.size()) all.resize(size_t(n));
  std::vector<float> w(all.size(), 1.0f);
  return make_hand_set(4, all, w);
}

TreeConfig pl_river_cfg() {
  TreeConfig cfg;
  cfg.initial_street = Street::kRiver;
  cfg.limit = BetLimit::kPotLimit;
  cfg.starting_pot = 100;
  cfg.effective_stack = 100;
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "100%"));
  cfg.max_raises = {1, 1, 1};
  return cfg;
}

TreeConfig pl_turn_cfg() {
  TreeConfig cfg;
  cfg.initial_street = Street::kTurn;
  cfg.limit = BetLimit::kPotLimit;
  cfg.starting_pot = 100;
  cfg.effective_stack = 100;
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "100%"));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "100%"));
  cfg.max_raises = {1, 1, 1};
  return cfg;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. PV5: Lossless OmahaPostflopGame ES-MCCFR vs OmahaSolver vs OmahaStreamingBr vs evaluate_exact
// ---------------------------------------------------------------------------

TEST(pl10_harness_pv5_lossless_es_crosscheck) {
  const auto board = cards_of("AsKs7d4c2h");
  const CardMask bm = mask_of(board);
  const std::array<HandSet, 2> hands = {sample_plo4(bm, 40, 1001), sample_plo4(bm, 40, 1002)};
  const ActionTree tree(pl_river_cfg());

  vm::OmahaPostflopGame game(tree, board, hands, Variant::kPlo4, /*buckets=*/nullptr);
  CHECK(game.is_lossless());

  gs::mccfr::TrainerOptions to;
  to.mode = gs::mccfr::Mode::kDeterministic;
  to.seed = 7;
  to.iterations_per_round = 16384;
  to.batch = 1024;
  to.epoch_iterations = 16384;
  auto pool = pl8test::pool_of(2);
  gs::mccfr::Trainer<vm::OmahaPostflopGame> trainer(game, to, *pool);

  OmahaStreamingBrOptions bo;
  bo.num_threads = 2;
  OmahaStreamingBr sbr(tree, board, hands, Variant::kPlo4, bo);
  const double expl_0 = sbr.exploitability_pct(game.make_strategy_provider(trainer));

  trainer.run_rounds(4);  // 65,536 ES-MCCFR iterations
  const double expl_sbr = sbr.exploitability_pct(game.make_strategy_provider(trainer));
  CHECK(expl_sbr < expl_0 * 0.5);

  // Export to OmahaSolver & verify < 1e-6 relative agreement with OmahaStreamingBr.
  OmahaSolverOptions so;
  so.num_threads = 2;
  OmahaSolver solver(tree, board, hands, Variant::kPlo4, so);
  game.export_to_solver(trainer, solver);
  const double expl_solver = solver.exploitability_pct();
  CHECK(rel_diff(expl_sbr, expl_solver) < 1e-6);

  // Verify against gs::mccfr::evaluate_exact (< 1e-6 relative!).
  const auto er = gs::mccfr::evaluate_exact(game, [&](uint32_t node, uint32_t cls, double* out) {
    trainer.average_strategy(node, cls, out);
  });
  const double expl_enum = 100.0 * (0.5 * er.nash_conv) / double(tree.config().starting_pot);
  CHECK(rel_diff(expl_enum, expl_solver) < 1e-6);
  CHECK(rel_diff(expl_enum, expl_sbr) < 1e-6);
}

// ---------------------------------------------------------------------------
// 2. Bucketed OmahaPostflopGame on a PLO4 turn root (ES vs T0 over same PL9 buckets)
// ---------------------------------------------------------------------------

TEST(pl10_harness_bucketed_turn_es_and_t0) {
  const auto board = cards_of("AsKs7d4c");
  const CardMask bm = mask_of(board);
  const HandSet hs = sample_plo4(bm, 30, 2001);
  const std::array<HandSet, 2> hands = {hs, hs};
  const ActionTree tree(pl_turn_cfg());
  auto pool = pl8test::pool_of(2);

  const std::array<Card, 3> f3 = {board[0], board[1], board[2]};
  const uint64_t f_cls = board_indexer(3).index(f3);
  const uint64_t t_cls = board_indexer(4).index(board);
  std::vector<uint64_t> r_clss;
  for (int c = 0; c < kNumCards; ++c) {
    if (bm & card_bit(Card(c))) continue;
    const std::array<Card, 5> b5 = {board[0], board[1], board[2], board[3], Card(c)};
    r_clss.push_back(board_indexer(5).index(b5));
  }
  std::sort(r_clss.begin(), r_clss.end());
  r_clss.erase(std::unique(r_clss.begin(), r_clss.end()), r_clss.end());

  ca::OmahaBuildConfig bcfg;
  bcfg.hole_cards = 4;
  bcfg.flop_buckets = 8;
  bcfg.turn_buckets = 16;
  bcfg.river_buckets = 16;
  bcfg.max_iters = 20;
  bcfg.flop_runouts = 8;
  bcfg.check_samples = {0, 0, 0};
  bcfg.seed = 11;
  bcfg.boards[0] = {f_cls};
  bcfg.boards[1] = {t_cls};
  bcfg.boards[2] = r_clss;
  auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, pool.get()));
  auto buckets = vm::table_bucketing(abs_ptr);

  // Bucketed ES-MCCFR
  vm::OmahaPostflopGame game(tree, board, hands, Variant::kPlo4, buckets);
  CHECK(!game.is_lossless());
  gs::mccfr::TrainerOptions to;
  to.mode = gs::mccfr::Mode::kDeterministic;
  to.seed = 11;
  to.iterations_per_round = 4096;
  to.batch = 512;
  to.epoch_iterations = 4096;
  gs::mccfr::Trainer<vm::OmahaPostflopGame> es(game, to, *pool);
  OmahaStreamingBr sbr(tree, board, hands, Variant::kPlo4);
  const double es_e0 = sbr.exploitability_pct(game.make_strategy_provider(es));
  es.run_rounds(3);
  const double es_e1 = sbr.exploitability_pct(game.make_strategy_provider(es));
  CHECK(std::isfinite(es_e1));
  CHECK(es_e1 < es_e0);

  // T0 OmahaTiedSolver over the exact same buckets
  OmahaBucketFn bfn = [buckets](Street st, std::span<const Card> b, const HandSet& h, uint32_t* out) {
    const int slot = street_index(st);
    vm::CardBucketing::BoardState bs;
    buckets->prepare(slot, b.data(), bs);
    const CardMask m = mask_of(b);
    for (int i = 0; i < h.size(); ++i)
      out[i] = (h.masks[size_t(i)] & m) ? kNoTiedBucket : buckets->bucket(slot, h.cards[size_t(i)], bs);
  };
  OmahaTiedOptions tio;
  tio.num_threads = 2;
  OmahaTiedSolver t0(tree, board, hands, Variant::kPlo4,
                     {buckets->buckets(0), buckets->buckets(1), buckets->buckets(2)}, bfn, tio);
  t0.iterate(30);
  const double t0_e = t0.exploitability_pct();
  CHECK(t0_e < es_e0 * 0.6);
}

// ---------------------------------------------------------------------------
// 3. PV7: Blueprint strategy lifter + T1 / T0 / T3 pipeline on a HU PLO4 blueprint
// ---------------------------------------------------------------------------

TEST(pl10_harness_pv7_blueprint_t1_t0_t3) {
  const auto flop = cards_of("Kd7h2c");
  const std::array<Card, 3> f3 = {flop[0], flop[1], flop[2]};
  auto pool = pl8test::pool_of(2);

  ca::OmahaBuildConfig bcfg;
  bcfg.hole_cards = 4;
  bcfg.flop_buckets = 8;
  bcfg.turn_buckets = 16;
  bcfg.river_buckets = 16;
  bcfg.max_iters = 20;
  bcfg.flop_runouts = 8;
  bcfg.check_samples = {0, 0, 0};
  bcfg.seed = 23;
  bcfg.flops = {f3};
  auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, pool.get()));
  auto buckets = vm::table_bucketing(abs_ptr);

  const auto spot = pl8test::spot("plo4", "pl", {1000, 1000}, pl8test::pot_rules(), 0, false,
                                  nlohmann::json::array({pl8test::small_entry("a")}));
  const auto built = pl8test::build(spot);
  CHECK(built.bp != nullptr);
  CHECK(!built.bp->roots().empty());

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.blueprint = built.bp;
  gs_set.buckets = buckets;
  gs_set.flops = {{f3, 1.0}};

  gs::mccfr::TrainerOptions to;
  to.mode = gs::mccfr::Mode::kDeterministic;
  to.seed = 23;
  to.iterations_per_round = 2048;
  to.batch = 512;
  to.epoch_iterations = 2048;

  vm::Engine engine(*built.tree, gs_set, to, 2);
  engine.run_rounds(2);
  const auto prof = engine.average_profile();

  const int root_idx = 0;
  const ActionTree& root_tree = built.bp->tree_of(root_idx);
  const auto root_hands = vm::extract_blueprint_root_ranges(engine.game(), prof, root_idx, flop, {}, 16, 23);
  CHECK_EQ(root_hands[0].size(), 16);
  CHECK_EQ(root_hands[1].size(), 16);

  // T1 via OmahaStreamingBr + make_blueprint_strategy_provider
  OmahaStreamingBrOptions bo;
  bo.num_threads = 2;
  OmahaStreamingBr sbr(root_tree, flop, root_hands, Variant::kPlo4, bo);
  const auto bp_prov =
      vm::make_blueprint_strategy_provider(*built.bp, root_idx, engine.postflop_policy(), buckets, root_hands);
  const OmahaBrResult t1 = sbr.evaluate(bp_prov, /*compute_ev=*/true);
  CHECK(std::isfinite(t1.exploitability_pct) && t1.exploitability_pct >= 0.0);

  // Cross-check make_blueprint_strategy_provider against lifting directly into OmahaSolver (< 1e-6 rel!)
  OmahaSolverOptions so;
  so.num_threads = 2;
  OmahaSolver exact_check(root_tree, flop, root_hands, Variant::kPlo4, so);
  for (const NodeRef& ref : exact_check.decision_instances()) {
    const TreeNode& n = root_tree.node(ref.node);
    const BoardInstance& bi = exact_check.board(n.street, ref.board);
    std::vector<float> buf(size_t(n.num_children) * size_t(exact_check.num_hands(n.player)));
    bp_prov(ref.node, {bi.cards.data(), size_t(bi.num_cards)}, n.player, buf.data());
    exact_check.set_average_strategy(ref, buf.data());
  }
  CHECK(rel_diff(t1.exploitability_pct, exact_check.exploitability_pct()) < 1e-6);

  // T3 root values comparison (finite & matching size)
  const OmahaRootValues bp_rv = sbr.root_values(bp_prov);
  const OmahaRootValues ex_rv = exact_check.root_values();
  CHECK_EQ(bp_rv.ev[0].size(), ex_rv.ev[0].size());
  for (size_t i = 0; i < bp_rv.ev[0].size(); ++i) CHECK(rel_diff(bp_rv.ev[0][i], ex_rv.ev[0][i]) < 1e-5);
}

// ---------------------------------------------------------------------------
// 4. Multi-seat blueprint extract_blueprint_root_ranges (seat >= 2 & base_weights validation)
// ---------------------------------------------------------------------------

TEST(pl10_harness_extract_blueprint_root_ranges_multiseat) {
  const auto flop = cards_of("Kd7h2c");
  const std::array<Card, 3> f3 = {flop[0], flop[1], flop[2]};
  auto pool = pl8test::pool_of(2);

  ca::OmahaBuildConfig bcfg;
  bcfg.hole_cards = 4;
  bcfg.flop_buckets = 8;
  bcfg.turn_buckets = 8;
  bcfg.river_buckets = 8;
  bcfg.max_iters = 10;
  bcfg.flop_runouts = 4;
  bcfg.check_samples = {0, 0, 0};
  bcfg.seed = 29;
  bcfg.flops = {f3};
  auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, pool.get()));
  auto buckets = vm::table_bucketing(abs_ptr);

  const auto spot = pl8test::spot("plo4", "pl", {1000, 1000, 1000}, pl8test::pot_rules(), 0, false,
                                  nlohmann::json::array({pl8test::small_entry("a")}));
  const auto built = pl8test::build(spot);
  CHECK(built.bp != nullptr);

  // Find a HU postflop root that includes seat >= 2 (e.g. BB vs seat 2 or SB vs seat 2).
  int seat2_root = -1;
  for (int r = 0; r < int(built.bp->roots().size()); ++r) {
    const auto& pr = built.bp->root(r);
    if (pr.players == 2 && (pr.seat[0] >= 2 || pr.seat[1] >= 2)) {
      seat2_root = r;
      break;
    }
  }
  CHECK(seat2_root >= 0);

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.blueprint = built.bp;
  gs_set.buckets = buckets;
  gs_set.flops = {{f3, 1.0}};

  gs::mccfr::TrainerOptions to;
  to.mode = gs::mccfr::Mode::kDeterministic;
  to.seed = 29;
  to.iterations_per_round = 1024;
  to.batch = 256;
  to.epoch_iterations = 1024;

  vm::Engine engine(*built.tree, gs_set, to, 2);
  engine.run_rounds(1);
  const auto prof = engine.average_profile();

  // Default empty base_weights must work without out-of-bounds access when root.seat[p] >= 2.
  const auto h_default = vm::extract_blueprint_root_ranges(engine.game(), prof, seat2_root, flop, {}, 16, 29);
  CHECK_EQ(h_default[0].size(), 16);
  CHECK_EQ(h_default[1].size(), 16);

  // Per-postflop-player base_weights (p=0 OOP, p=1 IP) must filter properly and validate size.
  const HandSpace sp4(4);
  std::array<std::vector<float>, 2> bw;
  bw[0].assign(size_t(sp4.size()), 0.f);
  bw[1].assign(size_t(sp4.size()), 0.f);
  const CardMask bm = mask_of(flop);
  int c0 = 0, c1 = 0;
  sp4.for_each_live(bm, [&](HandIndex id, const HoleCards&) {
    if (c0 < 20) {
      bw[0][size_t(id)] = 1.0f;
      ++c0;
    } else if (c1 < 25) {
      bw[1][size_t(id)] = 1.0f;
      ++c1;
    }
  });
  const auto h_filtered = vm::extract_blueprint_root_ranges(engine.game(), prof, seat2_root, flop, bw);
  CHECK(h_filtered[0].size() > 0 && h_filtered[0].size() <= 20);
  CHECK(h_filtered[1].size() > 0 && h_filtered[1].size() <= 25);

  // Mismatched base_weights size must throw std::invalid_argument.
  std::array<std::vector<float>, 2> bad_bw;
  bad_bw[0].assign(10, 1.0f);
  bool threw = false;
  try {
    (void)vm::extract_blueprint_root_ranges(engine.game(), prof, seat2_root, flop, bad_bw);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}
