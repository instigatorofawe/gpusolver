// PL10 core tests: Streaming exact BR (PV6 cross-check, determinism, memory), Omaha T0 bucket-tied CFR
// (identity parity, convergence, averaging modes, PL4g offload parity, root-reach hooks, multi-flop trainer),
// Q4 nut-flush-blocker diagnostic, and Q5 merged-vs-lossless index comparison.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <random>
#include <unordered_map>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/merged_index.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/omaha_streaming_br.hpp"
#include "gpusolver/omaha_tied.hpp"
#include "gpusolver/plo_taxonomy.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/tree_config.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

std::vector<Card> cards_of(const char* s) { return *parse_cards(s); }

CardMask mask_of(std::span<const Card> b) {
  CardMask m = 0;
  for (Card c : b) m |= card_bit(c);
  return m;
}

HandSet sample_hands(int k, CardMask dead, int n, uint64_t seed, bool random_weights = true) {
  const HandSpace space(k);
  std::vector<HoleCards> all;
  all.reserve(size_t(space.size()));
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  std::mt19937_64 rng(seed);
  std::shuffle(all.begin(), all.end(), rng);
  if (n > 0 && size_t(n) < all.size()) all.resize(size_t(n));
  std::vector<float> w(all.size(), 1.0f);
  if (random_weights) {
    std::uniform_real_distribution<float> u(0.2f, 1.0f);
    for (float& x : w) x = u(rng);
  }
  return make_hand_set(k, all, w);
}

TreeConfig make_river_cfg(bool raked = false) {
  TreeConfig cfg;
  cfg.initial_street = Street::kRiver;
  cfg.limit = BetLimit::kPotLimit;
  cfg.starting_pot = 100;
  cfg.effective_stack = 100;
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "100%"));
  cfg.max_raises = {1, 1, 1};
  if (raked) {
    cfg.rake_rate = 0.05;
    cfg.rake_cap = 10.0;
  }
  return cfg;
}

TreeConfig make_turn_cfg(bool raked = false) {
  TreeConfig cfg;
  cfg.initial_street = Street::kTurn;
  cfg.limit = BetLimit::kPotLimit;
  cfg.starting_pot = 100;
  cfg.effective_stack = 100;
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "100%"));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "100%"));
  cfg.max_raises = {1, 1, 1};
  if (raked) {
    cfg.rake_rate = 0.05;
    cfg.rake_cap = 10.0;
  }
  return cfg;
}

TreeConfig make_flop_4bp_cfg() {
  TreeConfig cfg;
  cfg.initial_street = Street::kFlop;
  cfg.limit = BetLimit::kPotLimit;
  cfg.starting_pot = 100;
  cfg.effective_stack = 100;
  cfg.set_sizes(Street::kFlop, BetSizeOptions::parse("100%", "a"));
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("100%", "a"));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("100%", "a"));
  cfg.max_raises = {1, 1, 1};
  return cfg;
}

double rel_diff(double a, double b) {
  const double scale = std::max({std::fabs(a), std::fabs(b), 1e-9});
  return std::fabs(a - b) / scale;
}

// Simple deterministic bucket function by hand colex id mod B (for fast unit tests).
OmahaBucketFn make_mod_buckets(std::array<uint32_t, kNumStreets> nb) {
  return [nb](Street st, std::span<const Card> board, const HandSet& hs, uint32_t* out) {
    const uint32_t B = nb[size_t(street_index(st))];
    uint32_t bhash = 0;
    for (Card c : board) bhash = bhash * 53u + uint32_t(c) + 1u;
    const CardMask bm = mask_of(board);
    for (int i = 0; i < hs.size(); ++i)
      out[i] = (hs.masks[size_t(i)] & bm) ? kNoTiedBucket : ((hs.ids[size_t(i)] ^ bhash) % B);
  };
}

// Rank-based river bucket function (groups hands into B uniform rank quantiles on the board).
OmahaBucketFn make_rank_quantile_buckets(uint32_t B_river, uint32_t B_turn = 16, uint32_t B_flop = 16) {
  return [=](Street st, std::span<const Card> board, const HandSet& hs, uint32_t* out) {
    const CardMask bm = mask_of(board);
    if (st == Street::kRiver && board.size() == 5) {
      const OmahaBoardEval ev(board);
      std::vector<HandRank> ranks(size_t(hs.size()), 0);
      ev.rank_list(hs.cards, ranks);
      std::vector<std::pair<HandRank, int>> live;
      live.reserve(size_t(hs.size()));
      for (int i = 0; i < hs.size(); ++i) {
        if (hs.masks[size_t(i)] & bm) {
          out[i] = kNoTiedBucket;
        } else {
          live.push_back({ranks[size_t(i)], i});
        }
      }
      std::sort(live.begin(), live.end());
      const size_t n = live.size();
      for (size_t pos = 0; pos < n; ++pos) {
        const uint32_t bk = std::min(B_river - 1, uint32_t(pos * B_river / std::max<size_t>(1, n)));
        out[live[pos].second] = bk;
      }
      return;
    }
    const uint32_t B = st == Street::kTurn ? B_turn : B_flop;
    const OmahaBoardClassifier clf(board);
    for (int i = 0; i < hs.size(); ++i) {
      if (hs.masks[size_t(i)] & bm) {
        out[i] = kNoTiedBucket;
      } else {
        const PloHandCategory cat = clf.classify(hs.cards[size_t(i)]);
        const uint32_t key = uint32_t(cat.made) * 8u + uint32_t(plo_draw_class_of(cat.draws));
        out[i] = key % B;
      }
    }
  };
}

// Lifts TiedTables into OmahaSolver::set_average_strategy for PV6 cross-check.
void lift_tied_to_solver(OmahaSolver& solver, const TiedTables& tables, const std::vector<double>& vals,
                         bool is_cumulative, const OmahaBucketFn& bfn) {
  const ActionTree& tree = solver.tree();
  std::vector<uint32_t> bids;
  std::vector<float> strat;
  for (const NodeRef& ref : solver.decision_instances()) {
    const TreeNode& n = tree.node(ref.node);
    const int k = n.num_children;
    const int actor = n.player;
    const int nh = solver.num_hands(actor);
    const BoardInstance& bi = solver.board(n.street, ref.board);
    const std::span<const Card> bspan(bi.cards.data(), size_t(bi.num_cards));
    bids.resize(size_t(nh));
    bfn(n.street, bspan, solver.hands(actor), bids.data());
    const CardMask bm = mask_of(bspan);
    strat.assign(size_t(k) * size_t(nh), 0.f);
    const float uniform = 1.0f / float(k);
    const size_t base = tables.base[ref.node];
    for (int i = 0; i < nh; ++i) {
      const bool blocked = (solver.hands(actor).masks[size_t(i)] & bm) != 0;
      const uint32_t bk = blocked ? kNoTiedBucket : bids[size_t(i)];
      if (bk == kNoTiedBucket || bk >= tables.buckets[ref.node]) {
        for (int a = 0; a < k; ++a) strat[size_t(a) * size_t(nh) + size_t(i)] = uniform;
      } else if (is_cumulative) {
        double sum = 0.0;
        for (int a = 0; a < k; ++a) {
          const double v = vals[base + size_t(bk) * size_t(k) + size_t(a)];
          if (v > 0.0) sum += v;
        }
        for (int a = 0; a < k; ++a) {
          const double v = vals[base + size_t(bk) * size_t(k) + size_t(a)];
          strat[size_t(a) * size_t(nh) + size_t(i)] = sum > 0.0 ? (v > 0.0 ? float(v / sum) : 0.f) : uniform;
        }
      } else {
        for (int a = 0; a < k; ++a)
          strat[size_t(a) * size_t(nh) + size_t(i)] = float(vals[base + size_t(bk) * size_t(k) + size_t(a)]);
      }
    }
    solver.set_average_strategy(ref, strat.data());
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. PV6 Cross-check: OmahaStreamingBr vs OmahaSolver (river, turn, flop, raked/unraked, K=2/K=4, streaming ranks)
// ---------------------------------------------------------------------------

TEST(pl10_streaming_br_matches_solver_river_turn_flop) {
  auto verify = [](const ActionTree& tree, const std::vector<Card>& board, const std::array<HandSet, 2>& hands,
                   Variant var, int iters, bool force_streaming_ranks) {
    OmahaSolverOptions so;
    so.num_threads = 2;
    OmahaSolver solver(tree, board, hands, var, so);
    solver.iterate(iters);

    const auto ref_br = solver.best_response_values();
    const auto ref_ev = solver.current_values();
    const double ref_expl = solver.exploitability();
    const double ref_pct = solver.exploitability_pct();
    const OmahaRootValues ref_rv = solver.root_values();

    OmahaStreamingBrOptions bo;
    bo.num_threads = 2;
    if (force_streaming_ranks) bo.max_rank_table_bytes = 0;
    OmahaStreamingBr sbr(tree, board, hands, var, bo);
    if (force_streaming_ranks && tree.count(NodeKind::kShowdown) > 0) CHECK(sbr.streaming_ranks());

    const auto provider = make_solver_strategy_provider(solver, false);
    const OmahaBrResult res = sbr.evaluate(provider, /*compute_ev=*/true);
    const OmahaRootValues rv = sbr.root_values(provider);

    for (int p = 0; p < 2; ++p) {
      CHECK(rel_diff(res.br_values[size_t(p)], ref_br[size_t(p)]) < 1e-6);
      CHECK(rel_diff(res.ev_values[size_t(p)], ref_ev[size_t(p)]) < 1e-6);
      CHECK(rel_diff(rv.game_value[size_t(p)], ref_rv.game_value[size_t(p)]) < 1e-6);
      CHECK_EQ(rv.ev[size_t(p)].size(), ref_rv.ev[size_t(p)].size());
      for (size_t i = 0; i < rv.ev[size_t(p)].size(); ++i)
        CHECK(rel_diff(rv.ev[size_t(p)][i], ref_rv.ev[size_t(p)][i]) < 1e-5);
    }
    CHECK(rel_diff(res.exploitability, ref_expl) < 1e-6);
    CHECK(rel_diff(res.exploitability_pct, ref_pct) < 1e-6);
    CHECK(res.strategy_calls > 0);
    CHECK(res.terminal_evals > 0);
  };

  // PLO4 river (unraked & raked)
  {
    const auto board = cards_of("AsKs7d4c2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 80, 101),
                                          sample_hands(4, mask_of(board), 80, 102)};
    const ActionTree t_unraked(make_river_cfg(false));
    const ActionTree t_raked(make_river_cfg(true));
    verify(t_unraked, board, hands, Variant::kPlo4, 25, false);
    verify(t_unraked, board, hands, Variant::kPlo4, 25, true);
    verify(t_raked, board, hands, Variant::kPlo4, 25, false);
    verify(t_raked, board, hands, Variant::kPlo4, 25, true);
  }
  // PLO4 turn (unraked & raked)
  {
    const auto board = cards_of("AsKs7d4c");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 40, 201),
                                          sample_hands(4, mask_of(board), 40, 202)};
    const ActionTree t_unraked(make_turn_cfg(false));
    const ActionTree t_raked(make_turn_cfg(true));
    verify(t_unraked, board, hands, Variant::kPlo4, 15, false);
    verify(t_unraked, board, hands, Variant::kPlo4, 15, true);
    verify(t_raked, board, hands, Variant::kPlo4, 15, false);
  }
  // Narrow PLO4 4BP flop
  {
    const auto board = cards_of("QsJh2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 16, 301),
                                          sample_hands(4, mask_of(board), 16, 302)};
    const ActionTree t_flop(make_flop_4bp_cfg());
    verify(t_flop, board, hands, Variant::kPlo4, 10, false);
    verify(t_flop, board, hands, Variant::kPlo4, 10, true);
  }
  // K=2 Hold'em turn
  {
    const auto board = cards_of("Kd7h2c9s");
    const std::array<HandSet, 2> hands = {sample_hands(2, mask_of(board), 50, 401),
                                          sample_hands(2, mask_of(board), 50, 402)};
    const ActionTree t_turn(make_turn_cfg(false));
    verify(t_turn, board, hands, Variant::kNlhe, 15, false);
    verify(t_turn, board, hands, Variant::kNlhe, 15, true);
  }
}

// ---------------------------------------------------------------------------
// 2. PV6 Cross-check with lifted TiedTables strategies (uniform & non-uniform)
// ---------------------------------------------------------------------------

TEST(pl10_streaming_br_lifted_strategy_pv6_crosscheck) {
  auto check_spot = [](const ActionTree& tree, const std::vector<Card>& board, const std::array<HandSet, 2>& hands,
                       std::array<uint32_t, kNumStreets> nb) {
    const TiedTables tables(tree, nb);
    const auto bfn = make_mod_buckets(nb);

    // Build both a uniform strategy and an arbitrary non-uniform strategy.
    std::vector<double> uniform_vals(tables.size, 0.0);
    std::vector<double> nonunif_vals(tables.size, 0.0);
    std::mt19937_64 rng(777);
    std::uniform_real_distribution<double> u(0.05, 5.0);
    for (uint32_t n = 0; n < tree.size(); ++n) {
      const int k = tables.actions[n];
      if (k == 0) continue;
      for (uint32_t b = 0; b < tables.buckets[n]; ++b) {
        const size_t off = tables.entry(n, b, 0);
        for (int a = 0; a < k; ++a) {
          uniform_vals[off + size_t(a)] = 1.0 / double(k);
          nonunif_vals[off + size_t(a)] = u(rng);
        }
      }
    }

    OmahaSolverOptions so;
    so.num_threads = 2;
    OmahaSolver solver(tree, board, hands, Variant::kPlo4, so);
    OmahaStreamingBrOptions bo;
    bo.num_threads = 2;
    OmahaStreamingBr sbr(tree, board, hands, Variant::kPlo4, bo);

    for (bool nonunif : {false, true}) {
      const auto& vals = nonunif ? nonunif_vals : uniform_vals;
      lift_tied_to_solver(solver, tables, vals, /*is_cumulative=*/nonunif, bfn);
      const double exact_expl = solver.exploitability();
      const auto exact_br = solver.best_response_values();

      const auto prov = make_tied_strategy_provider(tree, hands, tables, vals, /*is_cumulative=*/nonunif, bfn);
      const OmahaBrResult res = sbr.evaluate(prov, /*compute_ev=*/true);

      CHECK(rel_diff(res.exploitability, exact_expl) < 1e-6);
      CHECK(rel_diff(res.br_values[0], exact_br[0]) < 1e-6);
      CHECK(rel_diff(res.br_values[1], exact_br[1]) < 1e-6);
    }
  };

  // Turn root
  {
    const auto board = cards_of("AsKs7d4c");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 45, 501),
                                          sample_hands(4, mask_of(board), 45, 502)};
    check_spot(ActionTree(make_turn_cfg(false)), board, hands, {1, 16, 16});
  }
  // Narrow 4BP flop root
  {
    const auto board = cards_of("QsJh2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 16, 503),
                                          sample_hands(4, mask_of(board), 16, 504)};
    check_spot(ActionTree(make_flop_4bp_cfg()), board, hands, {8, 8, 8});
  }
}

// ---------------------------------------------------------------------------
// 3. Bitwise thread-count determinism & memory bound check
// ---------------------------------------------------------------------------

TEST(pl10_streaming_br_thread_determinism_and_memory) {
  auto check_det = [](const ActionTree& tree, const std::vector<Card>& board, const std::array<HandSet, 2>& hands,
                      std::array<uint32_t, kNumStreets> nb) {
    const TiedTables tables(tree, nb);
    std::vector<double> vals(tables.size, 0.0);
    std::mt19937_64 rng(999);
    std::uniform_real_distribution<double> u(0.1, 3.0);
    for (double& x : vals) x = u(rng);
    const auto bfn = make_mod_buckets(nb);

    OmahaBrResult ref;
    for (int t : {1, 2, 4}) {
      OmahaStreamingBrOptions bo;
      bo.num_threads = t;
      OmahaStreamingBr sbr(tree, board, hands, Variant::kPlo4, bo);
      const auto prov = make_tied_strategy_provider(tree, hands, tables, vals, /*is_cumulative=*/true, bfn);
      const OmahaBrResult cur = sbr.evaluate(prov, /*compute_ev=*/true);
      if (t == 1) {
        ref = cur;
      } else {
        CHECK_EQ(std::bit_cast<uint64_t>(cur.br_values[0]), std::bit_cast<uint64_t>(ref.br_values[0]));
        CHECK_EQ(std::bit_cast<uint64_t>(cur.br_values[1]), std::bit_cast<uint64_t>(ref.br_values[1]));
        CHECK_EQ(std::bit_cast<uint64_t>(cur.ev_values[0]), std::bit_cast<uint64_t>(ref.ev_values[0]));
        CHECK_EQ(std::bit_cast<uint64_t>(cur.ev_values[1]), std::bit_cast<uint64_t>(ref.ev_values[1]));
        CHECK_EQ(std::bit_cast<uint64_t>(cur.exploitability), std::bit_cast<uint64_t>(ref.exploitability));
        for (int p = 0; p < 2; ++p) {
          CHECK_EQ(cur.br_root_cfv[size_t(p)].size(), ref.br_root_cfv[size_t(p)].size());
          for (size_t i = 0; i < cur.br_root_cfv[size_t(p)].size(); ++i)
            CHECK_EQ(std::bit_cast<uint32_t>(cur.br_root_cfv[size_t(p)][i]),
                     std::bit_cast<uint32_t>(ref.br_root_cfv[size_t(p)][i]));
        }
      }
    }
  };

  // River root
  {
    const auto board = cards_of("AsKs7d4c2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 60, 601),
                                          sample_hands(4, mask_of(board), 60, 602)};
    check_det(ActionTree(make_river_cfg(false)), board, hands, {1, 1, 16});
  }
  // Turn root
  {
    const auto board = cards_of("AsKs7d4c");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 30, 603),
                                          sample_hands(4, mask_of(board), 30, 604)};
    check_det(ActionTree(make_turn_cfg(false)), board, hands, {1, 12, 12});
  }
  // Flop root thread determinism (1 vs 2 vs 4 threads) + memory bound check
  {
    const auto board = cards_of("QsJh2h");
    const std::array<HandSet, 2> small_hands = {sample_hands(4, mask_of(board), 16, 607),
                                                sample_hands(4, mask_of(board), 16, 608)};
    check_det(ActionTree(make_flop_4bp_cfg()), board, small_hands, {8, 8, 8});

    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 120, 605),
                                          sample_hands(4, mask_of(board), 120, 606)};
    const ActionTree tree(make_flop_4bp_cfg());
    OmahaStreamingBrOptions bo;
    bo.num_threads = 2;
    bo.max_rank_table_bytes = 0;  // force strict streaming ranks
    OmahaStreamingBr sbr(tree, board, hands, Variant::kPlo4, bo);
    CHECK(sbr.streaming_ranks());
    const size_t arena_est = OmahaSolver::estimate_strategy_bytes(tree, {120, 120});
    // Streaming BR has zero strategy arena; even with subset index + scratch it is much smaller than the arena.
    CHECK(sbr.memory_bytes() < arena_est);
  }
}

// ---------------------------------------------------------------------------
// 4. Omaha T0 lossless identity buckets match exact OmahaSolver
// ---------------------------------------------------------------------------

TEST(pl10_omaha_tied_identity_matches_exact_solver) {
  auto verify_identity = [](const ActionTree& tree, const std::vector<Card>& board,
                            const std::array<HandSet, 2>& hands, int iters) {
    OmahaSolverOptions so;
    so.num_threads = 2;
    so.dcfr = DcfrParams{1.5, 0.0, 3.0, true};
    OmahaSolver exact(tree, board, hands, Variant::kPlo4, so);

    std::array<uint32_t, kNumStreets> nb{};
    const auto id_fn = make_identity_omaha_buckets(tree, board, hands, nb);
    OmahaTiedOptions to;
    to.num_threads = 2;
    to.dcfr = DcfrParams{1.5, 0.0, 3.0, true};
    to.average_mode = TiedAverageMode::kLegacyUnweighted;
    OmahaTiedSolver tied(tree, board, hands, Variant::kPlo4, nb, id_fn, to);

    // Iteration 1: regrets and cumulative strategies must match OmahaSolver bit-for-bit in f32!
    exact.iterate(1);
    tied.iterate(1);
    const int w = std::max(hands[0].size(), hands[1].size());
    int64_t checked = 0, differ = 0;
    for (const NodeRef& ref : exact.decision_instances()) {
      const TreeNode& n = tree.node(ref.node);
      const int k = n.num_children;
      const int actor = n.player;
      const int nh = hands[size_t(actor)].size();
      const CardMask bm = mask_of({exact.board(n.street, ref.board).cards.data(),
                                   size_t(exact.board(n.street, ref.board).num_cards)});
      const float* reg = exact.regret_row(ref);
      const float* cum = exact.cum_row(ref);
      const int st = exact.row_stride(actor);
      for (int i = 0; i < nh; ++i) {
        if (hands[size_t(actor)].masks[size_t(i)] & bm) continue;
        const uint32_t bk = uint32_t(ref.board) * uint32_t(w) + uint32_t(i);
        for (int a = 0; a < k; ++a) {
          ++checked;
          const size_t e = tied.tables().entry(ref.node, bk, a);
          const float r_ex = reg[size_t(a) * size_t(st) + size_t(i)];
          const float c_ex = cum[size_t(a) * size_t(st) + size_t(i)];
          if (float(tied.regrets()[e]) != r_ex || float(tied.cumulative()[e]) != c_ex) ++differ;
        }
      }
    }
    CHECK(checked > 500);
    CHECK_EQ(differ, int64_t(0));

    // Iteration 2: matches within f32 ULP rounding (OmahaSolver forms (r*coef + q) - out in f32,
    // OmahaTiedSolver forms r*coef + double(q - out) in f64).
    exact.iterate(1);
    tied.iterate(1);
    double worst_abs2 = 0.0;
    for (const NodeRef& ref : exact.decision_instances()) {
      const TreeNode& n = tree.node(ref.node);
      const int k = n.num_children;
      const int actor = n.player;
      const int nh = hands[size_t(actor)].size();
      const CardMask bm = mask_of({exact.board(n.street, ref.board).cards.data(),
                                   size_t(exact.board(n.street, ref.board).num_cards)});
      const float* reg = exact.regret_row(ref);
      const int st = exact.row_stride(actor);
      for (int i = 0; i < nh; ++i) {
        if (hands[size_t(actor)].masks[size_t(i)] & bm) continue;
        const uint32_t bk = uint32_t(ref.board) * uint32_t(w) + uint32_t(i);
        for (int a = 0; a < k; ++a) {
          const double r_ex = double(reg[size_t(a) * size_t(st) + size_t(i)]);
          const double r_td = tied.regrets()[tied.tables().entry(ref.node, bk, a)];
          worst_abs2 = std::max(worst_abs2, std::fabs(r_td - r_ex));
        }
      }
    }
    CHECK(worst_abs2 < 1e-5);

    // After `iters` more iterations, both converge to low exploitability alike (DCFR amplifies ulps).
    exact.iterate(iters);
    tied.iterate(iters);
    const double expl_ex = exact.exploitability_pct();
    const double expl_td = tied.exploitability_pct();
    CHECK(expl_td < 1.5);
    CHECK(expl_td < 2.0 * expl_ex + 0.2);
    CHECK(expl_ex < 2.0 * expl_td + 0.2);
  };

  // River root
  {
    const auto board = cards_of("AsKs7d4c2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 60, 701),
                                          sample_hands(4, mask_of(board), 60, 702)};
    verify_identity(ActionTree(make_river_cfg(false)), board, hands, 30);
  }
  // Turn root
  {
    const auto board = cards_of("AsKs7d4c");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 20, 703),
                                          sample_hands(4, mask_of(board), 20, 704)};
    verify_identity(ActionTree(make_turn_cfg(false)), board, hands, 20);
  }
}

// ---------------------------------------------------------------------------
// 5. Omaha T0 convergence & averaging modes (river & turn)
// ---------------------------------------------------------------------------

TEST(pl10_omaha_tied_convergence_and_averaging_modes) {
  // River root with rank-quantile buckets: verify all modes converge strongly and non-restarted modes avoid
  // power-of-4 restart spikes at t = 64 -> 65.
  {
    const auto board = cards_of("AsKs7d4c2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 120, 801),
                                          sample_hands(4, mask_of(board), 120, 802)};
    const ActionTree tree(make_river_cfg(false));
    const std::array<uint32_t, kNumStreets> nb = {1, 1, 24};
    const auto bfn = make_rank_quantile_buckets(24);

    // Baseline uniform exploitability
    OmahaStreamingBr sbr(tree, board, hands, Variant::kPlo4);
    const TiedTables tbl(tree, nb);
    std::vector<double> zeros(tbl.size, 0.0);
    const double uniform_pct =
        sbr.exploitability_pct(make_tied_strategy_provider(tree, hands, tbl, zeros, true, bfn));

    double expl_at_64_reach = 0.0, expl_at_65_reach = 0.0;
    for (TiedAverageMode mode : {TiedAverageMode::kLegacyUnweighted, TiedAverageMode::kLinear,
                                 TiedAverageMode::kDcfrWeighted, TiedAverageMode::kReachWeighted}) {
      OmahaTiedOptions to;
      to.num_threads = 2;
      to.average_mode = mode;
      to.dcfr = (mode == TiedAverageMode::kLegacyUnweighted) ? DcfrParams{1.5, 0.0, 3.0, true}
                                                             : DcfrParams{1.5, 0.0, 2.0, false};
      OmahaTiedSolver solver(tree, board, hands, Variant::kPlo4, nb, bfn, to);
      solver.iterate(64);
      const double e64 = solver.exploitability_pct();
      solver.iterate(1);
      const double e65 = solver.exploitability_pct();
      solver.iterate(15);
      const double e80 = solver.exploitability_pct();

      CHECK(e80 < uniform_pct * 0.5);
      if (mode != TiedAverageMode::kLegacyUnweighted) {
        // Non-restarted modes must not jump dramatically from t=64 to t=65.
        CHECK(e65 <= e64 + 0.5);
      }
      if (mode == TiedAverageMode::kReachWeighted) {
        expl_at_64_reach = e64;
        expl_at_65_reach = e65;
      }
    }
    CHECK(expl_at_65_reach <= expl_at_64_reach + 0.5);
  }

  // Turn root with buckets: verify exploitability falls substantially.
  {
    const auto board = cards_of("AsKs7d4c");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 35, 803),
                                          sample_hands(4, mask_of(board), 35, 804)};
    const ActionTree tree(make_turn_cfg(false));
    const std::array<uint32_t, kNumStreets> nb = {1, 16, 16};
    const auto bfn = make_rank_quantile_buckets(16, 16, 16);

    OmahaTiedOptions to;
    to.num_threads = 2;
    to.average_mode = TiedAverageMode::kReachWeighted;
    OmahaTiedSolver solver(tree, board, hands, Variant::kPlo4, nb, bfn, to);
    const double e0 = solver.exploitability_pct();
    solver.iterate(40);
    const double e40 = solver.exploitability_pct();
    CHECK(e40 < e0 * 0.6);
  }
}

// ---------------------------------------------------------------------------
// 6. PL4g offload parity, root-reach hooks, thread determinism, and OmahaTiedTrainer
// ---------------------------------------------------------------------------

TEST(pl10_omaha_tied_offload_hooks_and_trainer) {
  // (a) PL4g make_cpu_omaha_terminals parity (bitwise!) on river & turn roots + thread determinism
  auto check_offload_and_threads = [](const ActionTree& tree, const std::vector<Card>& board,
                                      const std::array<HandSet, 2>& hands, std::array<uint32_t, kNumStreets> nb) {
    const auto bfn = make_mod_buckets(nb);
    OmahaTiedOptions to_cpu1;
    to_cpu1.num_threads = 1;
    to_cpu1.average_mode = TiedAverageMode::kReachWeighted;
    OmahaTiedSolver s_cpu1(tree, board, hands, Variant::kPlo4, nb, bfn, to_cpu1);
    s_cpu1.iterate(6);

    OmahaTiedOptions to_cpu4 = to_cpu1;
    to_cpu4.num_threads = 4;
    OmahaTiedSolver s_cpu4(tree, board, hands, Variant::kPlo4, nb, bfn, to_cpu4);
    s_cpu4.iterate(6);

    OmahaTiedOptions to_off = to_cpu1;
    to_off.num_threads = 2;
    to_off.terminals = make_cpu_omaha_terminals;
    to_off.offload_boards = 8;
    OmahaTiedSolver s_off(tree, board, hands, Variant::kPlo4, nb, bfn, to_off);
    s_off.iterate(6);

    CHECK_EQ(s_cpu1.regrets().size(), s_cpu4.regrets().size());
    CHECK_EQ(s_cpu1.regrets().size(), s_off.regrets().size());
    for (size_t i = 0; i < s_cpu1.regrets().size(); ++i) {
      CHECK_EQ(std::bit_cast<uint64_t>(s_cpu4.regrets()[i]), std::bit_cast<uint64_t>(s_cpu1.regrets()[i]));
      CHECK_EQ(std::bit_cast<uint64_t>(s_cpu4.cumulative()[i]), std::bit_cast<uint64_t>(s_cpu1.cumulative()[i]));
      CHECK_EQ(std::bit_cast<uint64_t>(s_off.regrets()[i]), std::bit_cast<uint64_t>(s_cpu1.regrets()[i]));
      CHECK_EQ(std::bit_cast<uint64_t>(s_off.cumulative()[i]), std::bit_cast<uint64_t>(s_cpu1.cumulative()[i]));
    }
    for (int p = 0; p < 2; ++p) {
      const auto c1 = s_cpu1.root_cfv(p);
      const auto c4 = s_cpu4.root_cfv(p);
      const auto co = s_off.root_cfv(p);
      for (size_t i = 0; i < c1.size(); ++i) {
        CHECK_EQ(std::bit_cast<uint32_t>(c4[i]), std::bit_cast<uint32_t>(c1[i]));
        CHECK_EQ(std::bit_cast<uint32_t>(co[i]), std::bit_cast<uint32_t>(c1[i]));
      }
    }
  };

  {
    const auto board = cards_of("AsKs7d4c2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 50, 901),
                                          sample_hands(4, mask_of(board), 50, 902)};
    check_offload_and_threads(ActionTree(make_river_cfg(false)), board, hands, {1, 1, 12});
  }
  {
    const auto board = cards_of("AsKs7d4c");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 25, 903),
                                          sample_hands(4, mask_of(board), 25, 904)};
    check_offload_and_threads(ActionTree(make_turn_cfg(false)), board, hands, {1, 8, 8});
  }

  // (b) set_root_reach + evaluate_player leaves R/C unchanged
  {
    const auto board = cards_of("AsKs7d4c2h");
    const auto h0 = sample_hands(4, mask_of(board), 40, 910);
    const auto h1 = sample_hands(4, mask_of(board), 40, 911);
    const ActionTree tree(make_river_cfg(false));
    const std::array<uint32_t, kNumStreets> nb = {1, 1, 10};
    const auto bfn = make_mod_buckets(nb);

    OmahaTiedSolver s_base(tree, board, {h0, h1}, Variant::kPlo4, nb, bfn);
    s_base.iterate(5);
    const auto R_before = s_base.regrets();
    const auto C_before = s_base.cumulative();

    std::vector<float> scaled_w1(h1.weights.size());
    for (size_t i = 0; i < scaled_w1.size(); ++i) scaled_w1[i] = 0.5f * h1.weights[i];
    s_base.set_root_reach(1, scaled_w1);
    s_base.evaluate_player(0);
    // evaluate_player must not mutate R or C.
    CHECK(s_base.regrets() == R_before);
    CHECK(s_base.cumulative() == C_before);

    // Scaling opponent root reach by 0.5 scales root_cfv(0) by 0.5.
    const std::vector<float> cfv_half(s_base.root_cfv(0).begin(), s_base.root_cfv(0).end());
    s_base.set_root_reach(1, h1.weights);
    s_base.evaluate_player(0);
    const auto cfv_full = s_base.root_cfv(0);
    for (size_t i = 0; i < cfv_full.size(); ++i) CHECK_NEAR(double(cfv_half[i]), 0.5 * double(cfv_full[i]), 1e-6);
  }

  // (c) OmahaTiedTrainer multi-member + LRU resident=1 bitwise match + sampling determinism
  {
    const ActionTree tree(make_river_cfg(false));
    const std::vector<std::vector<Card>> boards = {cards_of("AsKs7d4c2h"), cards_of("QsJh9d5c3s"),
                                                   cards_of("Ts8s6d3c2d")};
    const std::array<uint32_t, kNumStreets> nb = {1, 1, 12};
    const auto bfn = make_mod_buckets(nb);
    auto factory = [&](int m) {
      OmahaTiedTrainer::MemberSpec sp;
      sp.board = boards[size_t(m)];
      sp.hands = {sample_hands(4, mask_of(sp.board), 30, 920 + uint64_t(m) * 2),
                  sample_hands(4, mask_of(sp.board), 30, 921 + uint64_t(m) * 2)};
      sp.weight = 1.0;
      return sp;
    };

    OmahaTiedOptions o_all;
    o_all.num_threads = 2;
    o_all.resident = 0;
    OmahaTiedTrainer t_all(tree, Variant::kPlo4, {1.0, 2.0, 1.0}, factory, nb, bfn, o_all);
    t_all.iterate(6);

    OmahaTiedOptions o_lru = o_all;
    o_lru.resident = 1;
    OmahaTiedTrainer t_lru(tree, Variant::kPlo4, {1.0, 2.0, 1.0}, factory, nb, bfn, o_lru);
    t_lru.iterate(6);
    CHECK(t_lru.stats().builds > 3);  // LRU evicted & rebuilt
    for (size_t i = 0; i < t_all.regrets().size(); ++i) {
      CHECK_EQ(std::bit_cast<uint64_t>(t_lru.regrets()[i]), std::bit_cast<uint64_t>(t_all.regrets()[i]));
      CHECK_EQ(std::bit_cast<uint64_t>(t_lru.cumulative()[i]), std::bit_cast<uint64_t>(t_all.cumulative()[i]));
    }

    // Full-width mode keeps last_draw() empty (matches TiedTrainer).
    CHECK(t_all.last_draw().empty());

    // Sampling mode determinism & per-iteration last_draw() (bounded size == flops_per_iteration, matches TiedTrainer)
    OmahaTiedOptions o_samp = o_all;
    o_samp.flops_per_iteration = 2;
    o_samp.seed = 42;
    OmahaTiedTrainer ts1(tree, Variant::kPlo4, {1.0, 2.0, 1.0}, factory, nb, bfn, o_samp);
    OmahaTiedTrainer ts2(tree, Variant::kPlo4, {1.0, 2.0, 1.0}, factory, nb, bfn, o_samp);
    for (int it = 0; it < 5; ++it) {
      ts1.iterate(1);
      ts2.iterate(1);
      CHECK(ts1.last_draw() == ts2.last_draw());
      CHECK_EQ(ts1.last_draw().size(), size_t(2));
    }
    CHECK(ts1.cumulative() == ts2.cumulative());
  }
}

// ---------------------------------------------------------------------------
// 7. Q4 Nut-flush-blocker diagnostic on 3-flush river board Ks9s4s7d2c
// ---------------------------------------------------------------------------

TEST(pl10_q4_nut_flush_blocker_diagnostic) {
  const auto board = cards_of("Ks9s4s7d2c");  // 3 spades -> As is the nut flush blocker
  const CardMask bm = mask_of(board);
  const HandSpace space(4);
  const OmahaBoardClassifier clf(board);

  // Build a balanced sample containing flushes, nut-flush-blocker air (holding As, <= low pair), and other air.
  std::vector<HoleCards> flushes, nfb, other;
  space.for_each_live(bm, [&](HandIndex, const HoleCards& h) {
    const PloHandCategory cat = clf.classify(h);
    if (cat.made == uint8_t(PloMade::kFlush) || cat.made == uint8_t(PloMade::kNutFlush)) {
      if (flushes.size() < 80) flushes.push_back(h);
    } else if ((cat.draws & kPloNutFlushBlocker) && cat.made <= uint8_t(PloMade::kLowPair)) {
      if (nfb.size() < 80) nfb.push_back(h);
    } else if (!(cat.draws & kPloNutFlushBlocker) && cat.made <= uint8_t(PloMade::kLowPair)) {
      if (other.size() < 80) other.push_back(h);
    }
  });
  CHECK(flushes.size() >= 40);
  CHECK(nfb.size() >= 40);
  CHECK(other.size() >= 40);

  std::vector<HoleCards> pool;
  pool.insert(pool.end(), flushes.begin(), flushes.end());
  pool.insert(pool.end(), nfb.begin(), nfb.end());
  pool.insert(pool.end(), other.begin(), other.end());
  std::vector<float> ones(pool.size(), 1.0f);
  const HandSet hs = make_hand_set(4, pool, ones);
  const std::array<HandSet, 2> hands = {hs, hs};
  const ActionTree tree(make_river_cfg(false));

  // Exact solver reference.
  OmahaSolverOptions so;
  so.num_threads = 2;
  OmahaSolver exact(tree, board, hands, Variant::kPlo4, so);
  exact.iterate(120);
  const double exact_expl = exact.exploitability_pct();
  CHECK(exact_expl < 1.0);

  // Bucketing A: equity/rank-only (blind to nut flush blocker).
  const uint32_t B_eq = 16;
  const auto eq_only_fn = make_rank_quantile_buckets(B_eq);

  // Bucketing B: split by (has_nut_flush_blocker, rank_quantile) — preserves As blocker!
  const uint32_t B_blk = 32;
  OmahaBucketFn blk_fn = [](Street, std::span<const Card> b, const HandSet& h, uint32_t* out) {
    const OmahaBoardClassifier c(b);
    const CardMask m = mask_of(b);
    std::vector<std::pair<HandRank, int>> live;
    for (int i = 0; i < h.size(); ++i) {
      if (h.masks[size_t(i)] & m) {
        out[i] = kNoTiedBucket;
      } else {
        live.push_back({c.eval().rank(h.cards[size_t(i)]), i});
      }
    }
    std::sort(live.begin(), live.end());
    const size_t n = live.size();
    for (size_t pos = 0; pos < n; ++pos) {
      const int idx = live[pos].second;
      const PloHandCategory cat = c.classify(h.cards[size_t(idx)]);
      const uint32_t q = std::min(15u, uint32_t(pos * 16u / std::max<size_t>(1, n)));
      const uint32_t has_blk = (cat.draws & kPloNutFlushBlocker) ? 1u : 0u;
      out[idx] = has_blk * 16u + q;
    }
  };

  OmahaTiedOptions to;
  to.num_threads = 2;
  to.average_mode = TiedAverageMode::kReachWeighted;
  OmahaTiedSolver t_eq(tree, board, hands, Variant::kPlo4, {1, 1, B_eq}, eq_only_fn, to);
  OmahaTiedSolver t_blk(tree, board, hands, Variant::kPlo4, {1, 1, B_blk}, blk_fn, to);
  t_eq.iterate(120);
  t_blk.iterate(120);

  const double eq_expl = t_eq.exploitability_pct();
  const double blk_expl = t_blk.exploitability_pct();
  // Blocker-aware bucketing must achieve strictly lower exact real-game exploitability on a 3-flush board!
  CHECK(blk_expl < eq_expl);

  // Measure IP bet frequency after OOP checks (node = child 0 of root) for nfb air vs other air.
  const uint32_t ip_after_check = tree.children(0)[0];
  auto bet_freq = [&](uint32_t node, int actor, const OmahaStrategyProvider& prov) -> std::pair<double, double> {
    const int k = tree.node(node).num_children;
    std::vector<float> s(size_t(k) * size_t(hs.size()), 0.f);
    prov(node, board, actor, s.data());
    double sum_nfb = 0.0, sum_oth = 0.0;
    int cnt_nfb = 0, cnt_oth = 0;
    for (int i = 0; i < hs.size(); ++i) {
      const PloHandCategory cat = clf.classify(hs.cards[size_t(i)]);
      if (cat.made > uint8_t(PloMade::kLowPair)) continue;
      // Action 0 is check; actions 1..k-1 are bets.
      const double p_bet = 1.0 - double(s[size_t(i)]);
      if (cat.draws & kPloNutFlushBlocker) {
        sum_nfb += p_bet;
        ++cnt_nfb;
      } else {
        sum_oth += p_bet;
        ++cnt_oth;
      }
    }
    return {cnt_nfb ? sum_nfb / cnt_nfb : 0.0, cnt_oth ? sum_oth / cnt_oth : 0.0};
  };

  const auto [ex_nfb, ex_oth] = bet_freq(ip_after_check, 1, make_solver_strategy_provider(exact));
  const auto [bk_nfb, bk_oth] = bet_freq(ip_after_check, 1, t_blk.average_strategy_provider());
  const auto [eq_nfb, eq_oth] = bet_freq(ip_after_check, 1, t_eq.average_strategy_provider());
  CHECK(ex_nfb >= 0.0 && ex_nfb <= 1.0 && ex_oth >= 0.0 && ex_oth <= 1.0);
  CHECK(bk_nfb >= 0.0 && bk_nfb <= 1.0 && bk_oth >= 0.0 && bk_oth <= 1.0);
  CHECK(eq_nfb >= 0.0 && eq_nfb <= 1.0 && eq_oth >= 0.0 && eq_oth <= 1.0);
  // Exact & blocker-aware strategies cleanly distinguish nfb vs other non-flush hands, and blocker-aware
  // tracks exact's nfb frequency at least as well as eq-only while strictly lowering exact exploitability.
  CHECK(std::fabs(ex_nfb - ex_oth) > 0.1);
  CHECK(std::fabs(bk_nfb - bk_oth) > 0.1);
  CHECK(std::fabs(bk_nfb - ex_nfb) <= std::fabs(eq_nfb - ex_nfb) + 0.05);
}

// ---------------------------------------------------------------------------
// 8. Q5 Merged vs lossless index comparison on 2-flush & 3-flush river boards
// ---------------------------------------------------------------------------

TEST(pl10_q5_merged_vs_lossless_index_comparison) {
  const MergedIndexer& merged_ix = merged_indexer(4, 5);
  const RoundIndexer lossless_ix({4, 5});

  for (const char* bstr : {"AsKs7d4c2h", "Ks9s4s7d2c"}) {
    const auto board = cards_of(bstr);
    const CardMask bm = mask_of(board);
    const HandSet hs = sample_hands(4, bm, 150, 555, false);
    const std::array<HandSet, 2> hands = {hs, hs};
    const ActionTree tree(make_river_cfg(false));

    // Verify MergedIndexer coarsens lossless RoundIndexer({4, 5}) on this river board.
    const MergedBoard mb = merged_ix.prepare(board);
    std::unordered_map<uint32_t, std::vector<int>> merged_groups;
    std::unordered_map<uint64_t, std::vector<int>> lossless_groups;
    std::array<Card, 9> buf{};
    for (int i = 0; i < 5; ++i) buf[size_t(4 + i)] = board[size_t(i)];
    for (int i = 0; i < hs.size(); ++i) {
      merged_groups[mb.local(hs.cards[size_t(i)])].push_back(i);
      for (int c = 0; c < 4; ++c) buf[size_t(c)] = hs.cards[size_t(i)].c[size_t(c)];
      lossless_groups[lossless_ix.index(buf)].push_back(i);
    }
    CHECK(merged_groups.size() <= lossless_groups.size());

    // Build identical rank-quantile bucketings over merged classes vs lossless classes at B_r = 24.
    const uint32_t B_r = 24;
    const OmahaBoardEval ev(board);
    auto make_group_bucket_fn = [&](const auto& groups) -> OmahaBucketFn {
      std::vector<std::pair<double, std::vector<int>>> ranked;
      ranked.reserve(groups.size());
      for (const auto& [gid, idxs] : groups) {
        double avg_rank = 0.0;
        for (int idx : idxs) avg_rank += double(ev.rank(hs.cards[size_t(idx)]));
        avg_rank /= double(idxs.size());
        ranked.push_back({avg_rank, idxs});
      }
      std::sort(ranked.begin(), ranked.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
      std::vector<uint32_t> assign(size_t(hs.size()), kNoTiedBucket);
      for (size_t g = 0; g < ranked.size(); ++g) {
        const uint32_t bk = std::min(B_r - 1, uint32_t(g * B_r / std::max<size_t>(1, ranked.size())));
        for (int idx : ranked[g].second) assign[size_t(idx)] = bk;
      }
      return [assign](Street, std::span<const Card>, const HandSet& h, uint32_t* out) {
        std::copy(assign.begin(), assign.begin() + h.size(), out);
      };
    };

    OmahaTiedOptions to;
    to.num_threads = 2;
    to.average_mode = TiedAverageMode::kReachWeighted;
    OmahaTiedSolver s_merged(tree, board, hands, Variant::kPlo4, {1, 1, B_r}, make_group_bucket_fn(merged_groups), to);
    OmahaTiedSolver s_lossless(tree, board, hands, Variant::kPlo4, {1, 1, B_r}, make_group_bucket_fn(lossless_groups),
                               to);
    s_merged.iterate(80);
    s_lossless.iterate(80);

    const double e_merged = s_merged.exploitability_pct();
    const double e_lossless = s_lossless.exploitability_pct();
    CHECK(std::isfinite(e_merged) && e_merged >= 0.0);
    CHECK(std::isfinite(e_lossless) && e_lossless >= 0.0);
    // On river boards, merged suit-coarsening loses zero rank information, so delta_merge is tiny!
    CHECK(std::fabs(e_merged - e_lossless) < 1.5);
  }
}

// ---------------------------------------------------------------------------
// 9. Streaming bucket/rank modes, raked T0 + offload, flop thread determinism,
//    offload nullptr fallback, turn-only offload (no river decisions), and
//    OmahaTiedTrainer multi-member memory budget division
// ---------------------------------------------------------------------------

TEST(pl10_omaha_tied_streaming_rake_fallbacks_and_budgets) {
  auto check_bitwise = [](const OmahaTiedSolver& a, const OmahaTiedSolver& b) {
    CHECK_EQ(a.regrets().size(), b.regrets().size());
    for (size_t i = 0; i < a.regrets().size(); ++i) {
      CHECK_EQ(std::bit_cast<uint64_t>(a.regrets()[i]), std::bit_cast<uint64_t>(b.regrets()[i]));
      CHECK_EQ(std::bit_cast<uint64_t>(a.cumulative()[i]), std::bit_cast<uint64_t>(b.cumulative()[i]));
    }
    for (int p = 0; p < 2; ++p) {
      const auto ca = a.root_cfv(p);
      const auto cb = b.root_cfv(p);
      CHECK_EQ(ca.size(), cb.size());
      for (size_t i = 0; i < ca.size(); ++i) CHECK_EQ(std::bit_cast<uint32_t>(ca[i]), std::bit_cast<uint32_t>(cb[i]));
    }
  };

  // (a) Streaming bucket mode (max_bucket_cache_bytes = 0) and streaming rank mode (max_rank_table_bytes = 0)
  //     on a turn root must match precomputed mode bitwise with strictly lower memory!
  {
    const auto board = cards_of("AsKs7d4c");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 30, 1101),
                                          sample_hands(4, mask_of(board), 30, 1102)};
    const ActionTree tree(make_turn_cfg(false));
    const std::array<uint32_t, kNumStreets> nb = {1, 8, 8};
    const auto bfn = make_mod_buckets(nb);

    OmahaTiedOptions o_ref;
    o_ref.num_threads = 2;
    OmahaTiedSolver s_ref(tree, board, hands, Variant::kPlo4, nb, bfn, o_ref);
    s_ref.iterate(5);

    OmahaTiedOptions o_sb = o_ref;
    o_sb.max_bucket_cache_bytes = 0;
    OmahaTiedSolver s_sb(tree, board, hands, Variant::kPlo4, nb, bfn, o_sb);
    s_sb.iterate(5);
    check_bitwise(s_ref, s_sb);
    CHECK(s_sb.memory_bytes() < s_ref.memory_bytes());

    OmahaTiedOptions o_sr = o_ref;
    o_sr.max_rank_table_bytes = 0;
    OmahaTiedSolver s_sr(tree, board, hands, Variant::kPlo4, nb, bfn, o_sr);
    s_sr.iterate(5);
    check_bitwise(s_ref, s_sr);
    CHECK(s_sr.memory_bytes() < s_ref.memory_bytes());

    OmahaTiedOptions o_both = o_ref;
    o_both.max_bucket_cache_bytes = 0;
    o_both.max_rank_table_bytes = 0;
    OmahaTiedSolver s_both(tree, board, hands, Variant::kPlo4, nb, bfn, o_both);
    s_both.iterate(5);
    check_bitwise(s_ref, s_both);
    CHECK(s_both.memory_bytes() < s_sb.memory_bytes());
  }

  // (b) Flop-root thread-count determinism (1 vs 2 vs 4 threads) for OmahaTiedSolver (cached & streaming)
  {
    const auto board = cards_of("QsJh2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 12, 1103),
                                          sample_hands(4, mask_of(board), 12, 1104)};
    const ActionTree tree(make_flop_4bp_cfg());
    const std::array<uint32_t, kNumStreets> nb = {8, 8, 8};
    const auto bfn = make_mod_buckets(nb);

    OmahaTiedOptions o1;
    o1.num_threads = 1;
    OmahaTiedSolver s1(tree, board, hands, Variant::kPlo4, nb, bfn, o1);
    s1.iterate(4);

    for (int t : {2, 4}) {
      OmahaTiedOptions ot = o1;
      ot.num_threads = t;
      OmahaTiedSolver st(tree, board, hands, Variant::kPlo4, nb, bfn, ot);
      st.iterate(4);
      check_bitwise(s1, st);
    }

    OmahaTiedOptions os = o1;
    os.num_threads = 4;
    os.max_bucket_cache_bytes = 0;
    os.max_rank_table_bytes = 0;
    OmahaTiedSolver ss(tree, board, hands, Variant::kPlo4, nb, bfn, os);
    ss.iterate(4);
    check_bitwise(s1, ss);
  }

  // (c) Raked OmahaTiedSolver: CPU vs PL4g offload bitwise parity + identity parity vs exact raked OmahaSolver
  for (bool is_turn : {false, true}) {
    const auto board = is_turn ? cards_of("AsKs7d4c") : cards_of("AsKs7d4c2h");
    const int n = is_turn ? 20 : 45;
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), n, is_turn ? 1105 : 1107),
                                          sample_hands(4, mask_of(board), n, is_turn ? 1106 : 1108)};
    const ActionTree tree(is_turn ? make_turn_cfg(true) : make_river_cfg(true));
    const std::array<uint32_t, kNumStreets> nb = {1, 8, 8};
    const auto bfn = make_mod_buckets(nb);

    OmahaTiedOptions o_cpu;
    o_cpu.num_threads = 2;
    OmahaTiedSolver s_cpu(tree, board, hands, Variant::kPlo4, nb, bfn, o_cpu);
    s_cpu.iterate(6);

    OmahaTiedOptions o_off = o_cpu;
    o_off.terminals = make_cpu_omaha_terminals;
    o_off.offload_boards = 8;
    OmahaTiedSolver s_off(tree, board, hands, Variant::kPlo4, nb, bfn, o_off);
    s_off.iterate(6);
    check_bitwise(s_cpu, s_off);

    // Identity-bucket raked parity vs exact raked OmahaSolver
    OmahaSolverOptions so;
    so.num_threads = 2;
    so.dcfr = DcfrParams{1.5, 0.0, 3.0, true};
    OmahaSolver exact(tree, board, hands, Variant::kPlo4, so);
    std::array<uint32_t, kNumStreets> id_nb{};
    const auto id_fn = make_identity_omaha_buckets(tree, board, hands, id_nb);
    OmahaTiedOptions o_id;
    o_id.num_threads = 2;
    o_id.dcfr = so.dcfr;
    o_id.average_mode = TiedAverageMode::kLegacyUnweighted;
    OmahaTiedSolver s_id(tree, board, hands, Variant::kPlo4, id_nb, id_fn, o_id);
    exact.iterate(1);
    s_id.iterate(1);
    const int w = std::max(hands[0].size(), hands[1].size());
    for (const NodeRef& ref : exact.decision_instances()) {
      const TreeNode& tn = tree.node(ref.node);
      const CardMask bm =
          mask_of({exact.board(tn.street, ref.board).cards.data(), size_t(exact.board(tn.street, ref.board).num_cards)});
      const float* reg = exact.regret_row(ref);
      const int st = exact.row_stride(tn.player);
      for (int i = 0; i < hands[size_t(tn.player)].size(); ++i) {
        if (hands[size_t(tn.player)].masks[size_t(i)] & bm) continue;
        const uint32_t bk = uint32_t(ref.board) * uint32_t(w) + uint32_t(i);
        for (int a = 0; a < tn.num_children; ++a) {
          const size_t e = s_id.tables().entry(ref.node, bk, a);
          CHECK_EQ(float(s_id.regrets()[e]), reg[size_t(a) * size_t(st) + size_t(i)]);
        }
      }
    }
  }

  // (d) OmahaTerminalFactory returning nullptr fallback (river & turn roots, threads > 1, batch_terminals = true)
  for (bool is_turn : {false, true}) {
    const auto board = is_turn ? cards_of("AsKs7d4c") : cards_of("AsKs7d4c2h");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 25, is_turn ? 1111 : 1109),
                                          sample_hands(4, mask_of(board), 25, is_turn ? 1112 : 1110)};
    const ActionTree tree(is_turn ? make_turn_cfg(false) : make_river_cfg(false));
    const std::array<uint32_t, kNumStreets> nb = {1, 8, 8};
    const auto bfn = make_mod_buckets(nb);

    OmahaTiedOptions o_cpu;
    o_cpu.num_threads = 2;
    o_cpu.batch_terminals = true;
    OmahaTiedSolver s_cpu(tree, board, hands, Variant::kPlo4, nb, bfn, o_cpu);
    s_cpu.iterate(5);

    OmahaTiedOptions o_null = o_cpu;
    o_null.terminals = [](const OmahaTerminalSetup&) -> std::unique_ptr<OmahaTerminalBackend> { return nullptr; };
    OmahaTiedSolver s_null(tree, board, hands, Variant::kPlo4, nb, bfn, o_null);
    s_null.iterate(5);
    check_bitwise(s_cpu, s_null);
  }

  // (e) Turn-root tree with NO river decision nodes (turn all-in -> chance -> immediate showdown) + PL4g offload
  //     (must not trigger nullptr arithmetic UB in offload_batch)
  {
    TreeConfig cfg;
    cfg.initial_street = Street::kTurn;
    cfg.limit = BetLimit::kPotLimit;
    cfg.starting_pot = 100;
    cfg.effective_stack = 100;
    std::vector<StoredTreeNode> recs(5);
    recs[0] = {-1, NodeKind::kDecision, Street::kTurn, 0, {ActionKind::kNone, 0}, 1, false, 0xFF, {0, 0}, 100};
    recs[1] = {0, NodeKind::kDecision, Street::kTurn, 1, {ActionKind::kAllIn, 100}, 2, false, 0, {100, 0}, 200};
    recs[2] = {1, NodeKind::kChance, Street::kTurn, 0, {ActionKind::kCall, 0}, 1, true, 1, {100, 100}, 300};
    recs[3] = {1, NodeKind::kFold, Street::kTurn, 1, {ActionKind::kFold, 0}, 0, false, 0, {100, 0}, 200};
    recs[4] = {2, NodeKind::kShowdown, Street::kRiver, 0, {ActionKind::kDeal, 0}, 0, false, 0, {100, 100}, 300};
    const ActionTree tree = ActionTree::from_stored(cfg, recs);

    const auto board = cards_of("AsKs7d4c");
    const std::array<HandSet, 2> hands = {sample_hands(4, mask_of(board), 30, 1113),
                                          sample_hands(4, mask_of(board), 30, 1114)};
    const std::array<uint32_t, kNumStreets> nb = {1, 8, 8};
    const auto bfn = make_mod_buckets(nb);

    OmahaTiedOptions o_cpu;
    o_cpu.num_threads = 2;
    OmahaTiedSolver s_cpu(tree, board, hands, Variant::kPlo4, nb, bfn, o_cpu);
    s_cpu.iterate(5);

    OmahaTiedOptions o_off = o_cpu;
    o_off.terminals = make_cpu_omaha_terminals;
    o_off.offload_boards = 8;
    OmahaTiedSolver s_off(tree, board, hands, Variant::kPlo4, nb, bfn, o_off);
    s_off.iterate(5);
    check_bitwise(s_cpu, s_off);
  }

  // (f) OmahaTiedTrainer divides max_rank_table_bytes and max_bucket_cache_bytes across resident_cap engines
  {
    const ActionTree tree(make_turn_cfg(false));
    const std::vector<std::vector<Card>> boards = {cards_of("AsKs7d4c"), cards_of("QsJh9d5c"), cards_of("Ts8s6d3c"),
                                                   cards_of("Kd7h2c9s")};
    const std::array<uint32_t, kNumStreets> nb = {1, 8, 8};
    const auto bfn = make_mod_buckets(nb);
    auto factory = [&](int m) {
      OmahaTiedTrainer::MemberSpec sp;
      sp.board = boards[size_t(m)];
      sp.hands = {sample_hands(4, mask_of(sp.board), 20, 1120 + uint64_t(m) * 2),
                  sample_hands(4, mask_of(sp.board), 20, 1121 + uint64_t(m) * 2)};
      sp.weight = 1.0;
      return sp;
    };

    // Measure memory of uncapped 4-board trainer vs 0-budget streaming trainer.
    OmahaTiedOptions o_uncapped;
    o_uncapped.num_threads = 2;
    o_uncapped.resident = 0;
    OmahaTiedTrainer t_uncapped(tree, Variant::kPlo4, {1.0, 1.0, 1.0, 1.0}, factory, nb, bfn, o_uncapped);
    t_uncapped.iterate(3);

    // Per-engine rank bytes on a 20-hand turn root: 48 * (20 + 20 + 527) ~ 27 KB; bucket bytes: (1+48)*20*2*4 ~ 7.8 KB.
    // Set total budget = 2x single-engine (~54 KB rank, ~16 KB bucket): fits 1 engine if unshared, MUST stream for 4!
    OmahaTiedOptions o_capped = o_uncapped;
    o_capped.max_rank_table_bytes = 55000;
    o_capped.max_bucket_cache_bytes = 16000;
    OmahaTiedTrainer t_capped(tree, Variant::kPlo4, {1.0, 1.0, 1.0, 1.0}, factory, nb, bfn, o_capped);
    t_capped.iterate(3);

    CHECK(t_capped.memory_bytes() < t_uncapped.memory_bytes());
    for (size_t i = 0; i < t_uncapped.regrets().size(); ++i) {
      CHECK_EQ(std::bit_cast<uint64_t>(t_capped.regrets()[i]), std::bit_cast<uint64_t>(t_uncapped.regrets()[i]));
      CHECK_EQ(std::bit_cast<uint64_t>(t_capped.cumulative()[i]), std::bit_cast<uint64_t>(t_uncapped.cumulative()[i]));
    }
  }
}

// ---------------------------------------------------------------------------
// 10. PLO5 (K=5) and PLO6 (K=6) in OmahaStreamingBr and OmahaTiedSolver
// ---------------------------------------------------------------------------

TEST(pl10_plo5_plo6_streaming_br_and_tied) {
  for (Variant var : {Variant::kPlo5, Variant::kPlo6}) {
    const int K = hole_cards(var);
    // River root
    {
      const auto board = cards_of("AsKs7d4c2h");
      const std::array<HandSet, 2> hands = {sample_hands(K, mask_of(board), 30, 1200 + uint64_t(K) * 10),
                                            sample_hands(K, mask_of(board), 30, 1201 + uint64_t(K) * 10)};
      const ActionTree tree(make_river_cfg(false));

      OmahaSolverOptions so;
      so.num_threads = 2;
      OmahaSolver exact(tree, board, hands, var, so);
      exact.iterate(15);
      const double ref_pct = exact.exploitability_pct();

      for (bool stream_ranks : {false, true}) {
        OmahaStreamingBrOptions bo;
        bo.num_threads = 2;
        if (stream_ranks) bo.max_rank_table_bytes = 0;
        OmahaStreamingBr sbr(tree, board, hands, var, bo);
        const OmahaBrResult res = sbr.evaluate(make_solver_strategy_provider(exact, false), /*compute_ev=*/true);
        CHECK(rel_diff(res.exploitability_pct, ref_pct) < 1e-6);
      }

      const std::array<uint32_t, kNumStreets> nb = {1, 1, 10};
      const auto bfn = make_mod_buckets(nb);
      OmahaTiedOptions o1;
      o1.num_threads = 1;
      OmahaTiedSolver s1(tree, board, hands, var, nb, bfn, o1);
      s1.iterate(5);

      OmahaTiedOptions o2 = o1;
      o2.num_threads = 2;
      OmahaTiedSolver s2(tree, board, hands, var, nb, bfn, o2);
      s2.iterate(5);

      OmahaTiedOptions o_off = o2;
      o_off.terminals = make_cpu_omaha_terminals;
      OmahaTiedSolver s_off(tree, board, hands, var, nb, bfn, o_off);
      s_off.iterate(5);

      for (size_t i = 0; i < s1.regrets().size(); ++i) {
        CHECK_EQ(std::bit_cast<uint64_t>(s2.regrets()[i]), std::bit_cast<uint64_t>(s1.regrets()[i]));
        CHECK_EQ(std::bit_cast<uint64_t>(s_off.regrets()[i]), std::bit_cast<uint64_t>(s1.regrets()[i]));
      }
      CHECK(std::isfinite(s1.exploitability_pct()) && s1.exploitability_pct() >= 0.0);
    }

    // Turn root
    {
      const auto board = cards_of("AsKs7d4c");
      const std::array<HandSet, 2> hands = {sample_hands(K, mask_of(board), 16, 1202 + uint64_t(K) * 10),
                                            sample_hands(K, mask_of(board), 16, 1203 + uint64_t(K) * 10)};
      const ActionTree tree(make_turn_cfg(false));

      OmahaSolverOptions so;
      so.num_threads = 2;
      OmahaSolver exact(tree, board, hands, var, so);
      exact.iterate(10);
      const double ref_pct = exact.exploitability_pct();

      OmahaStreamingBrOptions bo;
      bo.num_threads = 2;
      bo.max_rank_table_bytes = 0;
      OmahaStreamingBr sbr(tree, board, hands, var, bo);
      CHECK(sbr.streaming_ranks());
      const OmahaBrResult res = sbr.evaluate(make_solver_strategy_provider(exact, false), /*compute_ev=*/true);
      CHECK(rel_diff(res.exploitability_pct, ref_pct) < 1e-6);

      const std::array<uint32_t, kNumStreets> nb = {1, 8, 8};
      const auto bfn = make_mod_buckets(nb);
      OmahaTiedOptions o1;
      o1.num_threads = 1;
      o1.max_rank_table_bytes = 0;
      o1.max_bucket_cache_bytes = 0;
      OmahaTiedSolver s1(tree, board, hands, var, nb, bfn, o1);
      s1.iterate(4);

      OmahaTiedOptions o2 = o1;
      o2.num_threads = 2;
      OmahaTiedSolver s2(tree, board, hands, var, nb, bfn, o2);
      s2.iterate(4);

      for (size_t i = 0; i < s1.regrets().size(); ++i) {
        CHECK_EQ(std::bit_cast<uint64_t>(s2.regrets()[i]), std::bit_cast<uint64_t>(s1.regrets()[i]));
        CHECK_EQ(std::bit_cast<uint64_t>(s2.cumulative()[i]), std::bit_cast<uint64_t>(s1.cumulative()[i]));
      }
      CHECK(std::isfinite(s1.exploitability_pct()) && s1.exploitability_pct() >= 0.0);
    }
  }
}
