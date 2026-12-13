// PL10c Evaluation & Validation Harness (PV5, PV6 + Q1/Q2/Q4/Q5, PV7 T1/T0/T3, and T0 vs ES A/B).
//
// Subcommands:
//   pl10_eval pv5   -- Lossless ES-MCCFR vs exact OmahaSolver & OmahaStreamingBr on a narrowed PLO4 river
//   pl10_eval pv6   -- Streaming BR cross-check + Q1 (river ladder/ablation), Q2 (turn ladder),
//                      Q4 (nut-flush-blocker diagnostic), Q5 (merged vs lossless index)
//   pl10_eval pv7   -- HU PLO4 blueprint T1 (streaming BR), T0 vs T1 ratio, and T3 (root EV bias)
//   pl10_eval ab    -- T0 (OmahaTiedSolver) vs ES-MCCFR equal-wall-clock A/B on a PLO4 turn root

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "gpusolver/abs/omaha_abstraction.hpp"
#include "gpusolver/abs/omaha_build.hpp"
#include "gpusolver/abs/omaha_features.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/merged_index.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/omaha_streaming_br.hpp"
#include "gpusolver/omaha_tied.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_taxonomy.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_config.hpp"
#include "gpusolver/variant.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/kcard_buckets.hpp"
#include "mccfr_engine/omaha_postflop_game.hpp"
#include "mccfr_engine/omaha_table_buckets.hpp"
#include "mccfr_engine/plo_fw_trainer.hpp"
#include "mccfr_engine/variant_engine.hpp"
#include "mccfr_engine/variant_game.hpp"
#include "spot/spot.hpp"

using namespace gs;
using nlohmann::json;
namespace vm = gs::mccfr::variant;
namespace nlhe = gs::mccfr::nlhe;
namespace rules = gs::mccfr::rules;
namespace ca = gs::cardabs;
namespace om = gs::cardabs::omaha;

namespace {

using Clock = std::chrono::steady_clock;

double elapsed_s(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

std::vector<Card> parse_board_or_throw(const std::string& s) {
  auto r = parse_cards(s);
  if (!r) throw std::invalid_argument("invalid board string: " + s);
  return *r;
}

CardMask mask_of(std::span<const Card> b) {
  CardMask m = 0;
  for (Card c : b) m |= card_bit(c);
  return m;
}

double rel_diff(double a, double b) {
  return std::fabs(a - b) / std::max({std::fabs(a), std::fabs(b), 1e-9});
}

std::vector<uint32_t> parse_u32_list(const std::string& s) {
  std::vector<uint32_t> out;
  std::stringstream ss(s);
  std::string tok;
  while (std::getline(ss, tok, ',')) {
    if (!tok.empty()) out.push_back(uint32_t(std::stoul(tok)));
  }
  return out;
}

// Builds a HandSet for PLO4: full live range (n == 0), PPT range expr (if non-empty), or deterministic sample of n.
HandSet make_plo4_hands(CardMask dead, int n, uint64_t seed, const std::string& range_expr = "") {
  const HandSpace space(4);
  if (!range_expr.empty()) {
    const PloRangeExpr expr = PloRangeExpr::parse(range_expr, 4);
    std::vector<float> dense(space.size(), 0.f);
    expr.evaluate(dense);
    HandSet hs = hand_set_from_dense(space, dense, dead);
    if (n > 0 && hs.size() > n) {
      std::vector<size_t> idx(size_t(hs.size()));
      std::iota(idx.begin(), idx.end(), 0);
      std::mt19937_64 rng(seed);
      std::shuffle(idx.begin(), idx.end(), rng);
      idx.resize(size_t(n));
      std::vector<HoleCards> h;
      std::vector<float> w;
      h.reserve(size_t(n));
      w.reserve(size_t(n));
      for (size_t i : idx) {
        h.push_back(hs.cards[i]);
        w.push_back(hs.weights[i]);
      }
      return make_hand_set(4, h, w);
    }
    return hs;
  }
  if (n <= 0) {
    std::vector<float> dense(space.size(), 1.0f);
    return hand_set_from_dense(space, dense, dead);
  }
  std::vector<HoleCards> all;
  all.reserve(size_t(space.size()));
  space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  std::mt19937_64 rng(seed);
  std::shuffle(all.begin(), all.end(), rng);
  if (size_t(n) < all.size()) all.resize(size_t(n));
  std::vector<float> ones(all.size(), 1.0f);
  return make_hand_set(4, all, ones);
}

TreeConfig pl_river_cfg(int pot = 100, int stack = 100) {
  TreeConfig cfg;
  cfg.initial_street = Street::kRiver;
  cfg.limit = BetLimit::kPotLimit;
  cfg.starting_pot = pot;
  cfg.effective_stack = stack;
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "100%"));
  cfg.max_raises = {1, 1, 1};
  return cfg;
}

TreeConfig pl_turn_cfg(int pot = 100, int stack = 100) {
  TreeConfig cfg;
  cfg.initial_street = Street::kTurn;
  cfg.limit = BetLimit::kPotLimit;
  cfg.starting_pot = pot;
  cfg.effective_stack = stack;
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "100%"));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "100%"));
  cfg.max_raises = {1, 1, 1};
  return cfg;
}

TreeConfig pl_flop_4bp_cfg() {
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

// Lifts TiedTables into OmahaSolver::set_average_strategy for exact PV6 cross-checking.
void lift_tied_to_solver(OmahaSolver& solver, const TiedTables& tables, const std::vector<double>& vals,
                         bool is_cumulative, const OmahaBucketFn& bfn) {
  const ActionTree& tree = solver.tree();
  std::vector<uint32_t> bids;
  std::vector<float> strat;
  for (const NodeRef& ref : solver.decision_instances()) {
    const TreeNode& n = tree.node(ref.node);
    const int k = n.num_children, actor = n.player, nh = solver.num_hands(actor);
    const BoardInstance& bi = solver.board(n.street, ref.board);
    const std::span<const Card> bspan(bi.cards.data(), size_t(bi.num_cards));
    bids.resize(size_t(nh));
    bfn(n.street, bspan, solver.hands(actor), bids.data());
    const CardMask bm = mask_of(bspan);
    strat.assign(size_t(k) * size_t(nh), 0.f);
    const float uniform = 1.0f / float(k);
    const size_t base = tables.base[ref.node];
    for (int i = 0; i < nh; ++i) {
      const uint32_t bk = (solver.hands(actor).masks[size_t(i)] & bm) ? kNoTiedBucket : bids[size_t(i)];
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

// ---------------------------------------------------------------------------
// In-process PL9 river feature extraction & clustering for Q1, Q4, Q5
// ---------------------------------------------------------------------------

struct RiverFeatureData {
  std::array<Card, 5> board{};
  std::vector<HandIndex> colex;
  std::vector<uint32_t> merged_local;
  std::vector<uint64_t> lossless_id;
  std::vector<uint16_t> full_8d;  // N x 8 (PL9 river features)
  std::vector<uint8_t> cell;      // N cells 0..7 (4 nut tiers x 2 blocker tiers)
};

RiverFeatureData extract_river_features(std::span<const Card> board5, const HandSet& hs) {
  RiverFeatureData out;
  std::copy_n(board5.data(), 5, out.board.begin());
  om::RiverKernel kern(4);
  kern.run(board5, /*full=*/true);

  // Map colex id -> RiverKernel position.
  std::unordered_map<HandIndex, size_t> pos_of;
  pos_of.reserve(kern.size() * 2 + 1);
  for (size_t i = 0; i < kern.size(); ++i) pos_of.emplace(kern.colex(i), i);

  const MergedBoard mb = merged_indexer(4, 5).prepare(board5);
  const RoundIndexer lossless_ix({4, 5});
  std::array<Card, 9> cbuf{};
  for (int i = 0; i < 5; ++i) cbuf[size_t(4 + i)] = board5[size_t(i)];

  const size_t n = size_t(hs.size());
  out.colex = hs.ids;
  out.merged_local.resize(n);
  out.lossless_id.resize(n);
  out.full_8d.assign(n * 8, 0);
  out.cell.assign(n, 0);

  const uint64_t two_opp = 2ull * uint64_t(kern.opponents());
  const uint32_t max_groups = std::max<uint32_t>(1, kern.groups() - 1);
  for (size_t i = 0; i < n; ++i) {
    const size_t kp = pos_of.at(hs.ids[i]);
    const uint32_t hs2 = kern.hs2(kp);
    const uint32_t nut = kern.nut(kp);
    uint16_t* f = out.full_8d.data() + i * 8;
    // Feature 0: uniform equity
    f[0] = om::fixed_ratio(hs2, two_opp);
    // Features 1..4: OCHS equities vs top 50/20/5/1%
    for (int x = 0; x < 4; ++x) {
      const uint32_t denom = 2u * kern.top(kp, x);
      f[1 + x] = denom > 0 ? om::fixed_ratio(kern.num(kp, x), denom) : f[0];
    }
    // Feature 5: nut strength (inverted nut rank, 65535 = nuts)
    const uint32_t nut_inv = max_groups >= nut ? (max_groups - nut) : 0;
    f[5] = om::fixed_ratio(nut_inv, max_groups);
    // Feature 6: blocked share of top 5%
    f[6] = kern.top_size(2) > 0 ? om::fixed_ratio(kern.blk(kp, 2), kern.top_size(2)) : 0;
    // Feature 7: blocked share of top 1%
    f[7] = kern.top_size(3) > 0 ? om::fixed_ratio(kern.blk(kp, 3), kern.top_size(3)) : 0;

    // 8-cell hierarchical partition: 4 nut tiers (0, 1..2, 3..8, 9+) x 2 blocker tiers (top 1% blk > 0).
    const uint8_t nut_tier = nut == 0 ? 0 : (nut <= 2 ? 1 : (nut <= 8 ? 2 : 3));
    const uint8_t blk_tier = (kern.blk(kp, 3) > 0) ? 1 : 0;
    out.cell[i] = uint8_t(nut_tier * 2 + blk_tier);

    out.merged_local[i] = mb.local(hs.cards[i]);
    for (int c = 0; c < 4; ++c) cbuf[size_t(c)] = hs.cards[i].c[size_t(c)];
    out.lossless_id[i] = lossless_ix.index(cbuf);
  }
  return out;
}

// Clusters RiverFeatureData into B buckets under feature mode ("eq", "eq+ochs", "eq+ochs+nut", "full") and
// optional index grouping ("hand", "merged", "lossless").
OmahaBucketFn cluster_river_features(const RiverFeatureData& fd, uint32_t B, const std::string& mode,
                                     const std::string& grouping, uint64_t seed, ThreadPool* pool,
                                     uint32_t& out_actual_buckets) {
  const size_t n = fd.colex.size();
  // Group hands by grouping key (merged class, lossless class, or per-hand).
  std::unordered_map<uint64_t, uint32_t> gid_of;
  gid_of.reserve(n * 2 + 1);
  std::vector<uint32_t> hand_group(n);
  std::vector<std::vector<size_t>> group_hands;
  for (size_t i = 0; i < n; ++i) {
    const uint64_t key = grouping == "merged" ? uint64_t(fd.merged_local[i])
                                              : (grouping == "lossless" ? fd.lossless_id[i] : uint64_t(i));
    auto [it, fresh] = gid_of.try_emplace(key, uint32_t(group_hands.size()));
    if (fresh) group_hands.emplace_back();
    hand_group[i] = it->second;
    group_hands[it->second].push_back(i);
  }

  const size_t ng = group_hands.size();
  std::vector<uint16_t> gpts(ng * 8, 0);
  std::vector<uint32_t> gw(ng, 1);
  std::vector<uint8_t> gcell(ng, 0);
  const int active_dims = mode == "eq" ? 1 : (mode == "eq+ochs" ? 5 : (mode == "eq+ochs+nut" ? 6 : 8));
  for (size_t g = 0; g < ng; ++g) {
    const auto& idxs = group_hands[g];
    gw[g] = uint32_t(idxs.size());
    std::array<uint64_t, 8> sum{};
    for (size_t idx : idxs) {
      for (int d = 0; d < active_dims; ++d) sum[size_t(d)] += fd.full_8d[idx * 8 + size_t(d)];
    }
    for (int d = 0; d < active_dims; ++d)
      gpts[g * 8 + size_t(d)] = uint16_t((sum[size_t(d)] + idxs.size() / 2) / idxs.size());
    gcell[g] = fd.cell[idxs[0]];
  }

  std::vector<uint32_t> gassign(ng, 0);
  if (mode == "full" && B >= 8) {
    std::array<uint64_t, 8> cell_mass{}, cell_pts{};
    std::array<std::vector<size_t>, 8> cell_members;
    for (size_t g = 0; g < ng; ++g) {
      const uint8_t c = gcell[g];
      cell_mass[c] += gw[g];
      ++cell_pts[c];
      cell_members[c].push_back(g);
    }
    const auto budgets = ca::omaha_split_budget(B, cell_mass, cell_pts);
    uint32_t base_b = 0;
    for (int c = 0; c < 8; ++c) {
      const uint32_t k = budgets[size_t(c)];
      const auto& mem = cell_members[size_t(c)];
      if (k == 0 || mem.empty()) continue;
      if (k == 1 || mem.size() <= 1) {
        for (size_t g : mem) gassign[g] = base_b;
        base_b += 1;
        continue;
      }
      const uint32_t actual_k = std::min<uint32_t>(k, uint32_t(mem.size()));
      std::vector<uint16_t> cpts(mem.size() * 8);
      std::vector<uint32_t> cw(mem.size());
      for (size_t i = 0; i < mem.size(); ++i) {
        std::copy_n(gpts.data() + mem[i] * 8, 8, cpts.data() + i * 8);
        cw[i] = gw[mem[i]];
      }
      ca::OmahaKMeansConfig kc;
      kc.k = actual_k;
      kc.metric = ca::Metric::kL2;
      kc.seed = seed + uint64_t(c) * 97ull;
      kc.max_iters = 50;
      const auto km = ca::omaha_kmeans(cpts, 8, cw, kc, pool);
      for (size_t i = 0; i < mem.size(); ++i) gassign[mem[i]] = base_b + km.assignment[i];
      base_b += actual_k;
    }
    out_actual_buckets = std::max(1u, base_b);
  } else {
    const uint32_t actual_k = std::min<uint32_t>(B, uint32_t(ng));
    if (actual_k <= 1) {
      out_actual_buckets = 1;
    } else {
      ca::OmahaKMeansConfig kc;
      kc.k = actual_k;
      kc.metric = ca::Metric::kL2;
      kc.seed = seed;
      kc.max_iters = 50;
      const auto km = ca::omaha_kmeans(gpts, 8, gw, kc, pool);
      for (size_t g = 0; g < ng; ++g) gassign[g] = km.assignment[g];
      out_actual_buckets = actual_k;
    }
  }

  auto hand_bucket = std::make_shared<std::vector<uint32_t>>(n, 0);
  for (size_t i = 0; i < n; ++i) (*hand_bucket)[i] = gassign[hand_group[i]];
  return [hand_bucket](Street, std::span<const Card>, const HandSet& h, uint32_t* out) {
    std::copy_n(hand_bucket->data(), size_t(h.size()), out);
  };
}

// ---------------------------------------------------------------------------
// Subcommand 1: pv5
// ---------------------------------------------------------------------------

int cmd_pv5(const std::vector<std::string>& args) {
  std::string board_str = "AsKs7d4c2h";
  std::string range_oop, range_ip, json_path;
  int hands_n = 500;
  int pot = 100, stack = 100;
  uint64_t es_iters = 2000000;
  int exact_iters = 200;
  int threads = default_thread_count();
  uint64_t seed = 1;
  double max_rel_br = 1e-6;
  double max_expl_pct = 0.8;
  bool smoke = false;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    auto need = [&] {
      if (i + 1 >= args.size()) throw std::invalid_argument("missing value for " + a);
      return args[++i];
    };
    if (a == "--board") board_str = need();
    else if (a == "--hands") hands_n = std::stoi(need());
    else if (a == "--range-oop") range_oop = need();
    else if (a == "--range-ip") range_ip = need();
    else if (a == "--pot") pot = std::stoi(need());
    else if (a == "--stack") stack = std::stoi(need());
    else if (a == "--es-iters") es_iters = uint64_t(std::stoull(need()));
    else if (a == "--exact-iters") exact_iters = std::stoi(need());
    else if (a == "--threads") threads = std::stoi(need());
    else if (a == "--seed") seed = uint64_t(std::stoull(need()));
    else if (a == "--max-rel-br") max_rel_br = std::stod(need());
    else if (a == "--max-expl-pct") max_expl_pct = std::stod(need());
    else if (a == "--json") json_path = need();
    else if (a == "--smoke") smoke = true;
    else throw std::invalid_argument("unknown pv5 flag: " + a);
  }
  if (smoke) {
    if (hands_n == 500) hands_n = 80;
    if (es_iters == 2000000) es_iters = 100000;
    if (exact_iters == 200) exact_iters = 100;
  }

  const auto board = parse_board_or_throw(board_str);
  const CardMask bm = mask_of(board);
  const std::array<HandSet, 2> hands = {make_plo4_hands(bm, hands_n, seed * 17 + 1, range_oop),
                                        make_plo4_hands(bm, hands_n, seed * 17 + 2, range_ip)};
  const ActionTree tree(pl_river_cfg(pot, stack));

  // Exact OmahaSolver baseline.
  const auto t_ex = Clock::now();
  OmahaSolverOptions so;
  so.num_threads = threads;
  OmahaSolver exact(tree, board, hands, Variant::kPlo4, so);
  exact.iterate(exact_iters);
  const double exact_expl_pct = exact.exploitability_pct();
  const double exact_s = elapsed_s(t_ex);

  ThreadPoolOptions po;
  po.num_threads = std::max(1, threads);
  ThreadPool pool(po);

  // Lossless OmahaPostflopGame + ES-MCCFR.
  vm::OmahaPostflopGame game(tree, board, hands, Variant::kPlo4, /*buckets=*/nullptr);
  gs::mccfr::TrainerOptions to;
  to.mode = gs::mccfr::Mode::kDeterministic;
  to.seed = seed;
  to.iterations_per_round = std::min<uint64_t>(es_iters, 16384);
  to.batch = uint32_t(std::min<uint64_t>(1024, to.iterations_per_round));
  to.epoch_iterations = to.iterations_per_round;
  gs::mccfr::Trainer<vm::OmahaPostflopGame> trainer(game, to, pool);

  OmahaStreamingBrOptions bo;
  bo.num_threads = threads;
  OmahaStreamingBr sbr(tree, board, hands, Variant::kPlo4, bo);

  const uint64_t total_rounds = std::max<uint64_t>(1, (es_iters + to.iterations_per_round - 1) / to.iterations_per_round);
  std::vector<uint64_t> checkpoints;
  for (uint64_t r = 1; r < total_rounds; r *= 2) checkpoints.push_back(r);
  checkpoints.push_back(total_rounds);

  std::printf("=== PV5: Lossless ES-MCCFR vs Exact OmahaSolver ===\n");
  std::printf("board=%s hands=%d/%d pot=%d stack=%d threads=%d exact_iters=%d exact_expl=%.4f%% (%.2fs)\n",
              board_str.c_str(), hands[0].size(), hands[1].size(), pot, stack, threads, exact_iters, exact_expl_pct,
              exact_s);

  const auto t_es = Clock::now();
  uint64_t done = 0;
  json ckpts = json::array();
  double final_sbr_pct = 0.0;
  for (uint64_t target : checkpoints) {
    if (target > done) {
      trainer.run_rounds(target - done);
      done = target;
    }
    const auto prov = game.make_strategy_provider(trainer);
    const OmahaBrResult r = sbr.evaluate(prov, /*compute_ev=*/false);
    final_sbr_pct = r.exploitability_pct;
    std::printf("  iters=%9llu  sbr_expl=%7.4f%% pot  elapsed=%.2fs\n",
                (unsigned long long)trainer.iteration(), r.exploitability_pct, elapsed_s(t_es));
    ckpts.push_back({{"iters", trainer.iteration()}, {"expl_pct", r.exploitability_pct}, {"seconds", elapsed_s(t_es)}});
  }

  // Gate 1: pairwise BR cross-check (OmahaSolver export vs OmahaStreamingBr vs mccfr::evaluate_exact).
  OmahaSolver es_copy(tree, board, hands, Variant::kPlo4, so);
  game.export_to_solver(trainer, es_copy);
  const double solver_expl_pct = es_copy.exploitability_pct();
  const double rel_sbr_vs_solver = rel_diff(final_sbr_pct, solver_expl_pct);

  double exact_enum_pct = -1.0;
  double rel_enum_vs_solver = 0.0;
  if (hands[0].size() <= 150 && hands[1].size() <= 150) {
    const auto er = gs::mccfr::evaluate_exact(game, [&](uint32_t node, uint32_t cls, double* out) {
      trainer.average_strategy(node, cls, out);
    });
    exact_enum_pct = 100.0 * (0.5 * er.nash_conv) / double(pot);
    rel_enum_vs_solver = rel_diff(exact_enum_pct, solver_expl_pct);
  }

  const bool gate1_ok = rel_sbr_vs_solver <= max_rel_br && rel_enum_vs_solver <= max_rel_br;
  const bool gate2_ok = smoke || (final_sbr_pct <= max_expl_pct);

  std::printf("PV5 Gate 1 (BR cross-check): solver=%.6f%% sbr=%.6f%% rel=%.3e", solver_expl_pct, final_sbr_pct,
              rel_sbr_vs_solver);
  if (exact_enum_pct >= 0.0) std::printf(" enum=%.6f%% rel_enum=%.3e", exact_enum_pct, rel_enum_vs_solver);
  std::printf(" -> %s\n", gate1_ok ? "PASS" : "FAIL");
  std::printf("PV5 Gate 2 (convergence): final=%.4f%% <= %.4f%% (smoke=%d) -> %s\n", final_sbr_pct, max_expl_pct,
              int(smoke), gate2_ok ? "PASS" : "FAIL");

  if (!json_path.empty()) {
    json j = {{"subcommand", "pv5"},
              {"board", board_str},
              {"hands", {hands[0].size(), hands[1].size()}},
              {"exact_expl_pct", exact_expl_pct},
              {"final_sbr_expl_pct", final_sbr_pct},
              {"solver_export_expl_pct", solver_expl_pct},
              {"rel_sbr_vs_solver", rel_sbr_vs_solver},
              {"rel_enum_vs_solver", rel_enum_vs_solver},
              {"gate1_ok", gate1_ok},
              {"gate2_ok", gate2_ok},
              {"checkpoints", ckpts}};
    std::ofstream(json_path) << j.dump(2) << "\n";
  }
  return (gate1_ok && gate2_ok) ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Subcommand 2: pv6 (crosscheck, q1, q2, q4, q5)
// ---------------------------------------------------------------------------

int cmd_pv6(const std::vector<std::string>& args) {
  std::string only = "all";
  std::string ladder_str = "64,256,500,1000";
  std::string json_path;
  int hands_n = 2000;
  int t0_iters = 100;
  int threads = default_thread_count();
  uint64_t seed = 1;
  bool smoke = false;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    auto need = [&] {
      if (i + 1 >= args.size()) throw std::invalid_argument("missing value for " + a);
      return args[++i];
    };
    if (a == "--only") only = need();
    else if (a == "--hands") hands_n = std::stoi(need());
    else if (a == "--t0-iters") t0_iters = std::stoi(need());
    else if (a == "--ladder") ladder_str = need();
    else if (a == "--threads") threads = std::stoi(need());
    else if (a == "--seed") seed = uint64_t(std::stoull(need()));
    else if (a == "--json") json_path = need();
    else if (a == "--smoke") smoke = true;
    else throw std::invalid_argument("unknown pv6 flag: " + a);
  }
  if (smoke) {
    if (hands_n == 2000) hands_n = 150;
    if (t0_iters == 100) t0_iters = 40;
    if (ladder_str == "64,256,500,1000") ladder_str = "16,32";
  }

  ThreadPoolOptions po;
  po.num_threads = std::max(1, threads);
  ThreadPool pool(po);

  const auto want = [&](const std::string& name) { return only == "all" || only == name; };
  json report = {{"subcommand", "pv6"}, {"smoke", smoke}};
  bool all_ok = true;

  // 1. PV6 streaming BR cross-check on turn + narrow 4BP flop
  if (want("crosscheck")) {
    std::printf("=== PV6 Crosscheck: OmahaStreamingBr vs OmahaSolver (lifted T0 strategy) ===\n");
    auto run_xcheck = [&](const char* label, const ActionTree& tree, const char* bstr, int nh,
                          std::array<uint32_t, kNumStreets> nb) {
      const auto board = parse_board_or_throw(bstr);
      const CardMask bm = mask_of(board);
      const std::array<HandSet, 2> hands = {make_plo4_hands(bm, nh, seed * 31 + 1),
                                            make_plo4_hands(bm, nh, seed * 31 + 2)};
      OmahaBucketFn bfn = [nb](Street st, std::span<const Card> b, const HandSet& hs, uint32_t* out) {
        const uint32_t B = nb[size_t(street_index(st))];
        uint32_t h = 0;
        for (Card c : b) h = h * 53u + uint32_t(c) + 1u;
        const CardMask m = mask_of(b);
        for (int i = 0; i < hs.size(); ++i)
          out[i] = (hs.masks[size_t(i)] & m) ? kNoTiedBucket : ((hs.ids[size_t(i)] ^ h) % B);
      };
      OmahaTiedOptions to;
      to.num_threads = threads;
      OmahaTiedSolver tied(tree, board, hands, Variant::kPlo4, nb, bfn, to);
      tied.iterate(20);
      const double sbr_pct = tied.exploitability_pct();

      OmahaSolverOptions so;
      so.num_threads = threads;
      OmahaSolver exact(tree, board, hands, Variant::kPlo4, so);
      lift_tied_to_solver(exact, tied.tables(), tied.cumulative(), /*is_cumulative=*/true, bfn);
      const double ex_pct = exact.exploitability_pct();
      const double rd = rel_diff(sbr_pct, ex_pct);
      const bool ok = rd <= 1e-6;
      all_ok = all_ok && ok;
      std::printf("  %-14s board=%-10s hands=%d  sbr=%.6f%%  exact=%.6f%%  rel=%.3e  %s\n", label, bstr, nh, sbr_pct,
                  ex_pct, rd, ok ? "PASS" : "FAIL");
      report["crosscheck"][label] = {{"sbr_pct", sbr_pct}, {"exact_pct", ex_pct}, {"rel_diff", rd}, {"ok", ok}};
    };
    run_xcheck("turn", ActionTree(pl_turn_cfg()), "AsKs7d4c", smoke ? 40 : 120, {1, 16, 16});
    run_xcheck("flop_4bp", ActionTree(pl_flop_4bp_cfg()), "QsJh2h", smoke ? 16 : 32, {8, 8, 8});
  }

  // 2. Q1: River bucket ladder + feature ablation
  if (want("q1")) {
    std::printf("=== Q1: River Bucket Ladder + Feature Ablation (AsKs7d4c2h) ===\n");
    const auto board = parse_board_or_throw("AsKs7d4c2h");
    const CardMask bm = mask_of(board);
    const HandSet hs = make_plo4_hands(bm, hands_n, seed * 41 + 1);
    const std::array<HandSet, 2> hands = {hs, hs};
    const ActionTree tree(pl_river_cfg());
    const RiverFeatureData fd = extract_river_features(board, hs);
    const auto ladder = parse_u32_list(ladder_str);
    const std::vector<std::string> modes = {"eq", "eq+ochs", "eq+ochs+nut", "full"};
    json q1_rows = json::array();
    std::printf("  %-6s  %-12s  %10s  %8s\n", "B_r", "features", "expl_%pot", "wall_s");
    for (uint32_t B : ladder) {
      for (const std::string& mode : modes) {
        const auto t0 = Clock::now();
        uint32_t actual_b = B;
        const auto bfn = cluster_river_features(fd, B, mode, "merged", seed, &pool, actual_b);
        OmahaTiedOptions to;
        to.num_threads = threads;
        OmahaTiedSolver solver(tree, board, hands, Variant::kPlo4, {1, 1, actual_b}, bfn, to);
        solver.iterate(t0_iters);
        const double expl = solver.exploitability_pct();
        const double dt = elapsed_s(t0);
        std::printf("  %-6u  %-12s  %9.4f%%  %7.2fs\n", actual_b, mode.c_str(), expl, dt);
        q1_rows.push_back({{"B_r", actual_b}, {"features", mode}, {"expl_pct", expl}, {"seconds", dt}});
      }
    }
    report["q1"] = q1_rows;
  }

  // 3. Q2: Turn bucket ladder with reduced PL9 OmahaAbstraction on AsKs7d4c closure
  if (want("q2")) {
    std::printf("=== Q2: Turn Bucket Ladder (AsKs7d4c, PL9 turn+river closure) ===\n");
    const auto board = parse_board_or_throw("AsKs7d4c");
    const CardMask bm = mask_of(board);
    const int q2_hands = smoke ? std::min(hands_n, 40) : std::min(hands_n, 1500);
    const HandSet hs = make_plo4_hands(bm, q2_hands, seed * 51 + 1);
    const std::array<HandSet, 2> hands = {hs, hs};
    const ActionTree tree(pl_turn_cfg());

    // Build exact turn+river board class closure for AsKs7d4c.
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

    const std::vector<uint32_t> q2_ladder = smoke ? std::vector<uint32_t>{16, 32} : std::vector<uint32_t>{32, 128, 256};
    json q2_rows = json::array();
    std::printf("  %-8s  %10s  %8s\n", "B_t=B_r", "expl_%pot", "wall_s");
    for (uint32_t B : q2_ladder) {
      const auto t0 = Clock::now();
      ca::OmahaBuildConfig bcfg;
      bcfg.hole_cards = 4;
      bcfg.flop_buckets = 8;
      bcfg.turn_buckets = B;
      bcfg.river_buckets = B;
      bcfg.max_iters = 30;
      bcfg.flop_runouts = 8;
      bcfg.check_samples = {0, 0, 0};
      bcfg.seed = seed;
      bcfg.boards[0] = {f_cls};
      bcfg.boards[1] = {t_cls};
      bcfg.boards[2] = r_clss;
      auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, &pool));
      OmahaBucketFn bfn = [abs_ptr](Street, std::span<const Card> b, const HandSet& h, uint32_t* out) {
        const ca::OmahaBoard ob = abs_ptr->prepare(b);
        const CardMask m = mask_of(b);
        for (int i = 0; i < h.size(); ++i)
          out[i] = (h.masks[size_t(i)] & m) ? kNoTiedBucket : abs_ptr->dense_bucket(ob, h.cards[size_t(i)]);
      };
      OmahaTiedOptions to;
      to.num_threads = threads;
      OmahaTiedSolver solver(tree, board, hands, Variant::kPlo4,
                             {abs_ptr->num_dense_buckets(ca::Street::kFlop),
                              abs_ptr->num_dense_buckets(ca::Street::kTurn),
                              abs_ptr->num_dense_buckets(ca::Street::kRiver)},
                             bfn, to);
      solver.iterate(smoke ? 25 : std::min(t0_iters, 80));
      const double expl = solver.exploitability_pct();
      const double dt = elapsed_s(t0);
      std::printf("  %-8u  %9.4f%%  %7.2fs\n", B, expl, dt);
      q2_rows.push_back({{"B", B}, {"expl_pct", expl}, {"seconds", dt}});
    }
    report["q2"] = q2_rows;
  }

  // 4. Q4: Nut-flush-blocker diagnostic on 3-flush board Ks9s4s7d2c
  if (want("q4")) {
    std::printf("=== Q4: Nut-Flush-Blocker Diagnostic (Ks9s4s7d2c) ===\n");
    const auto board = parse_board_or_throw("Ks9s4s7d2c");
    const CardMask bm = mask_of(board);
    const HandSet hs = make_plo4_hands(bm, std::min(hands_n, smoke ? 250 : 2000), seed * 61 + 1);
    const std::array<HandSet, 2> hands = {hs, hs};
    const ActionTree tree(pl_river_cfg());
    const OmahaBoardClassifier clf(board);
    const RiverFeatureData fd = extract_river_features(board, hs);

    OmahaSolverOptions so;
    so.num_threads = threads;
    OmahaSolver exact(tree, board, hands, Variant::kPlo4, so);
    exact.iterate(smoke ? 60 : 150);
    const double ex_expl = exact.exploitability_pct();

    const uint32_t B_q4 = smoke ? 16 : 256;
    uint32_t b_eq = B_q4, b_full = B_q4;
    const auto fn_eq = cluster_river_features(fd, B_q4, "eq", "merged", seed, &pool, b_eq);
    const auto fn_full = cluster_river_features(fd, B_q4, "full", "merged", seed, &pool, b_full);
    OmahaTiedOptions to;
    to.num_threads = threads;
    OmahaTiedSolver t_eq(tree, board, hands, Variant::kPlo4, {1, 1, b_eq}, fn_eq, to);
    OmahaTiedSolver t_full(tree, board, hands, Variant::kPlo4, {1, 1, b_full}, fn_full, to);
    t_eq.iterate(smoke ? 60 : 150);
    t_full.iterate(smoke ? 60 : 150);
    const double eq_expl = t_eq.exploitability_pct();
    const double full_expl = t_full.exploitability_pct();

    auto measure_bluff = [&](const OmahaStrategyProvider& prov) -> std::pair<double, double> {
      const uint32_t node = tree.children(0)[0];  // IP after OOP check
      const int k = tree.node(node).num_children;
      std::vector<float> s(size_t(k) * size_t(hs.size()), 0.f);
      prov(node, board, 1, s.data());
      double s_nfb = 0.0, s_oth = 0.0;
      int c_nfb = 0, c_oth = 0;
      for (int i = 0; i < hs.size(); ++i) {
        const PloHandCategory cat = clf.classify(hs.cards[size_t(i)]);
        if (cat.made >= uint8_t(PloMade::kFlush)) continue;
        const double p_bet = 1.0 - double(s[size_t(i)]);
        if (cat.draws & kPloNutFlushBlocker) {
          s_nfb += p_bet;
          ++c_nfb;
        } else {
          s_oth += p_bet;
          ++c_oth;
        }
      }
      return {c_nfb ? s_nfb / c_nfb : 0.0, c_oth ? s_oth / c_oth : 0.0};
    };
    const auto [ex_nfb, ex_oth] = measure_bluff(make_solver_strategy_provider(exact));
    const auto [eq_nfb, eq_oth] = measure_bluff(t_eq.average_strategy_provider());
    const auto [fl_nfb, fl_oth] = measure_bluff(t_full.average_strategy_provider());

    std::printf("  exact: expl=%6.3f%%  nfb_bet=%.3f  other_bet=%.3f\n", ex_expl, ex_nfb, ex_oth);
    std::printf("  eq:    expl=%6.3f%%  nfb_bet=%.3f  other_bet=%.3f\n", eq_expl, eq_nfb, eq_oth);
    std::printf("  full:  expl=%6.3f%%  nfb_bet=%.3f  other_bet=%.3f\n", full_expl, fl_nfb, fl_oth);
    report["q4"] = {{"B_r", B_q4},
                    {"exact", {{"expl_pct", ex_expl}, {"nfb_bet", ex_nfb}, {"other_bet", ex_oth}}},
                    {"eq", {{"expl_pct", eq_expl}, {"nfb_bet", eq_nfb}, {"other_bet", eq_oth}}},
                    {"full", {{"expl_pct", full_expl}, {"nfb_bet", fl_nfb}, {"other_bet", fl_oth}}}};
  }

  // 5. Q5: Merged vs lossless index comparison on 2-flush & 3-flush river boards
  if (want("q5")) {
    std::printf("=== Q5: Merged vs Lossless Index Comparison ===\n");
    json q5_rows = json::array();
    const uint32_t B_q5 = smoke ? 16 : 256;
    for (const char* bstr : {"AsKs7d4c2h", "Ks9s4s7d2c"}) {
      const auto board = parse_board_or_throw(bstr);
      const CardMask bm = mask_of(board);
      const HandSet hs = make_plo4_hands(bm, std::min(hands_n, smoke ? 200 : 2000), seed * 71 + 1);
      const std::array<HandSet, 2> hands = {hs, hs};
      const ActionTree tree(pl_river_cfg());
      const RiverFeatureData fd = extract_river_features(board, hs);
      uint32_t bm_act = B_q5, bl_act = B_q5;
      const auto fn_m = cluster_river_features(fd, B_q5, "full", "merged", seed, &pool, bm_act);
      const auto fn_l = cluster_river_features(fd, B_q5, "full", "lossless", seed, &pool, bl_act);
      OmahaTiedOptions to;
      to.num_threads = threads;
      OmahaTiedSolver sm(tree, board, hands, Variant::kPlo4, {1, 1, bm_act}, fn_m, to);
      OmahaTiedSolver sl(tree, board, hands, Variant::kPlo4, {1, 1, bl_act}, fn_l, to);
      sm.iterate(smoke ? 50 : t0_iters);
      sl.iterate(smoke ? 50 : t0_iters);
      const double em = sm.exploitability_pct();
      const double el = sl.exploitability_pct();
      std::printf("  board=%-10s B_r=%u  merged=%6.3f%%  lossless=%6.3f%%  delta=%+.3f%%\n", bstr, B_q5, em, el,
                  em - el);
      q5_rows.push_back(
          {{"board", bstr}, {"B_r", B_q5}, {"expl_merged_pct", em}, {"expl_lossless_pct", el}, {"delta_pct", em - el}});
    }
    report["q5"] = q5_rows;
  }

  if (!json_path.empty()) std::ofstream(json_path) << report.dump(2) << "\n";
  return all_ok ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Subcommand 3: pv7 (HU PLO4 Blueprint T1 / T0 / T3)
// ---------------------------------------------------------------------------

int cmd_pv7(const std::vector<std::string>& args) {
  std::string board_str = "Kd7h2c";
  std::string json_path;
  int stack_bb = 20;
  int hands_n = 200;
  int train_rounds = 4;
  int t0_iters = 50;
  int threads = default_thread_count();
  uint64_t seed = 1;
  bool smoke = false;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    auto need = [&] {
      if (i + 1 >= args.size()) throw std::invalid_argument("missing value for " + a);
      return args[++i];
    };
    if (a == "--boards" || a == "--board") board_str = need();
    else if (a == "--stack") stack_bb = std::stoi(need());
    else if (a == "--hands") hands_n = std::stoi(need());
    else if (a == "--train-rounds") train_rounds = std::stoi(need());
    else if (a == "--t0-iters") t0_iters = std::stoi(need());
    else if (a == "--threads") threads = std::stoi(need());
    else if (a == "--seed") seed = uint64_t(std::stoull(need()));
    else if (a == "--json") json_path = need();
    else if (a == "--smoke") smoke = true;
    else throw std::invalid_argument("unknown pv7 flag: " + a);
  }
  if (smoke) {
    if (hands_n == 200) hands_n = 24;
    if (train_rounds == 4) train_rounds = 2;
    if (t0_iters == 50) t0_iters = 20;
  }

  const auto flop = parse_board_or_throw(board_str);
  if (flop.size() != 3) throw std::invalid_argument("pv7 --boards requires a 3-card flop");
  const std::array<Card, 3> f3 = {flop[0], flop[1], flop[2]};

  ThreadPoolOptions po;
  po.num_threads = std::max(1, threads);
  ThreadPool pool(po);

  // Build reduced PL9 OmahaAbstraction covering this flop and its turn/river closure.
  ca::OmahaBuildConfig bcfg;
  bcfg.hole_cards = 4;
  bcfg.flop_buckets = smoke ? 8 : 16;
  bcfg.turn_buckets = smoke ? 16 : 64;
  bcfg.river_buckets = smoke ? 16 : 64;
  bcfg.max_iters = 25;
  bcfg.flop_runouts = smoke ? 8 : 32;
  bcfg.check_samples = {0, 0, 0};
  bcfg.seed = seed;
  bcfg.flops = {f3};
  auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, &pool));
  auto buckets = vm::table_bucketing(abs_ptr);

  // Build a lean HU PLO4 blueprint spot.
  json post_tree = {{"kind", "sizes"}, {"syntax", "engine"}, {"raise_cap", {1, 1, 1}}};
  for (const char* st : {"flop", "turn", "river"})
    post_tree["sizes"][st] = {{{"role", "OOP"}, {"bet", "100%"}, {"raise", "a"}},
                              {{"role", "IP"}, {"bet", "100%"}, {"raise", "a"}}};
  json spot_j = {
      {"schema", "gs.spot/2"},
      {"game", {{"variant", "plo4"}, {"limit", "pl"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}}},
      {"seats", {{{"id", "BB"}, {"stack", stack_bb * 100}}, {{"id", "SB"}, {"stack", stack_bb * 100}}}},
      {"start", {{"street", "preflop"}}},
      {"tree",
       {{"kind", "rules"},
        {"max_postflop_players", 2},
        {"preflop", json::parse(R"([{"allow": ["fold", "check", "call", "max"]}])")},
        {"postflop", json::array({{{"when", {{"players", 2}}}, {"tree", post_tree}}})}}}};

  const auto chk = gs::spot::check_preflop_variant(spot_j.dump());
  if (const auto* e = chk.first_error()) throw std::runtime_error("spot check failed: " + e->message);
  auto cr = rules::compile_json(chk.normalized_json);
  if (!cr.ok) throw std::runtime_error("preflop compile failed");
  auto bp = std::make_shared<const nlhe::Blueprint>(cr.tree, chk.normalized_json);

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.blueprint = bp;
  gs_set.buckets = buckets;
  gs_set.flops = {{f3, 1.0}};

  gs::mccfr::TrainerOptions to;
  to.mode = gs::mccfr::Mode::kDeterministic;
  to.seed = seed;
  to.iterations_per_round = smoke ? 2048 : 8192;
  to.batch = 512;
  to.epoch_iterations = to.iterations_per_round;

  const auto t_tr = Clock::now();
  vm::Engine engine(std::move(cr.tree), gs_set, to, threads);
  engine.run_rounds(uint64_t(train_rounds));
  const double train_s = elapsed_s(t_tr);
  const auto prof = engine.average_profile();

  // Evaluate root 0 (limped/SRP pot): extract ranges, lift blueprint postflop policy, measure T1, T0, and T3!
  const int root_idx = 0;
  const ActionTree& root_tree = bp->tree_of(root_idx);
  const auto root_hands =
      vm::extract_blueprint_root_ranges(engine.game(), prof, root_idx, flop, {}, hands_n, seed);

  // T1: exact streaming BR of the blueprint's lifted postflop strategy.
  OmahaStreamingBrOptions bo;
  bo.num_threads = threads;
  OmahaStreamingBr sbr(root_tree, flop, root_hands, Variant::kPlo4, bo);
  const auto bp_prov =
      vm::make_blueprint_strategy_provider(*bp, root_idx, engine.postflop_policy(), buckets, root_hands);
  const OmahaBrResult t1_res = sbr.evaluate(bp_prov, /*compute_ev=*/true);
  const OmahaRootValues bp_rv = sbr.root_values(bp_prov);

  // T0: OmahaTiedSolver with the exact same buckets and ranges on the same root.
  OmahaBucketFn bfn = [buckets](Street st, std::span<const Card> b, const HandSet& hs, uint32_t* out) {
    const int slot = street_index(st);
    vm::CardBucketing::BoardState bs;
    buckets->prepare(slot, b.data(), bs);
    const CardMask m = mask_of(b);
    for (int i = 0; i < hs.size(); ++i)
      out[i] = (hs.masks[size_t(i)] & m) ? kNoTiedBucket : buckets->bucket(slot, hs.cards[size_t(i)], bs);
  };
  OmahaTiedOptions tio;
  tio.num_threads = threads;
  OmahaTiedSolver t0_solver(root_tree, flop, root_hands, Variant::kPlo4,
                            {buckets->buckets(0), buckets->buckets(1), buckets->buckets(2)}, bfn, tio);
  t0_solver.iterate(t0_iters);
  const double t0_pct = t0_solver.exploitability_pct();
  const double t1_t0_ratio = t0_pct > 1e-9 ? (t1_res.exploitability_pct / t0_pct) : 0.0;

  // T3: root EV bias vs exact OmahaSolver reference on the same ranges.
  OmahaSolverOptions so;
  so.num_threads = threads;
  OmahaSolver exact_ref(root_tree, flop, root_hands, Variant::kPlo4, so);
  exact_ref.iterate(smoke ? 30 : 80);
  const OmahaRootValues ex_rv = exact_ref.root_values();

  const double pot = double(root_tree.config().starting_pot);
  double abs_sum = 0.0, max_abs = 0.0, signed_sum = 0.0;
  size_t count = 0;
  for (int p = 0; p < 2; ++p) {
    for (size_t i = 0; i < bp_rv.ev[size_t(p)].size(); ++i) {
      const double diff = double(bp_rv.ev[size_t(p)][i]) - double(ex_rv.ev[size_t(p)][i]);
      abs_sum += std::fabs(diff);
      max_abs = std::max(max_abs, std::fabs(diff));
      signed_sum += diff;
      ++count;
    }
  }
  const double mean_abs_bias_pct = count ? (100.0 * (abs_sum / double(count)) / pot) : 0.0;
  const double max_abs_bias_pct = 100.0 * max_abs / pot;
  const double signed_bias_pct = count ? (100.0 * (signed_sum / double(count)) / pot) : 0.0;

  std::printf("=== PV7: HU PLO4 Blueprint T1 / T0 / T3 ===\n");
  std::printf("flop=%s stack=%dbb hands=%d/%d es_iters=%llu (%.2fs)\n", board_str.c_str(), stack_bb,
              root_hands[0].size(), root_hands[1].size(), (unsigned long long)engine.iteration(), train_s);
  std::printf("  T1 (blueprint streaming BR): %7.3f%% pot\n", t1_res.exploitability_pct);
  std::printf("  T0 (OmahaTiedSolver %dit):   %7.3f%% pot  (T1/T0 = %.2fx)\n", t0_iters, t0_pct, t1_t0_ratio);
  std::printf("  T3 (root EV bias vs exact):  mean_abs=%.3f%%  max_abs=%.3f%%  signed=%+.3f%% pot\n",
              mean_abs_bias_pct, max_abs_bias_pct, signed_bias_pct);

  if (!json_path.empty()) {
    json j = {{"subcommand", "pv7"},
              {"flop", board_str},
              {"stack_bb", stack_bb},
              {"hands", {root_hands[0].size(), root_hands[1].size()}},
              {"es_iters", engine.iteration()},
              {"t1_expl_pct", t1_res.exploitability_pct},
              {"t0_expl_pct", t0_pct},
              {"t1_over_t0", t1_t0_ratio},
              {"t3_mean_abs_bias_pct", mean_abs_bias_pct},
              {"t3_max_abs_bias_pct", max_abs_bias_pct},
              {"t3_signed_bias_pct", signed_bias_pct}};
    std::ofstream(json_path) << j.dump(2) << "\n";
  }
  return (std::isfinite(t1_res.exploitability_pct) && std::isfinite(t0_pct)) ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Subcommand 4: ab (T0 vs ES-MCCFR on a PLO4 turn root at matched wall-clock)
// ---------------------------------------------------------------------------

int cmd_ab(const std::vector<std::string>& args) {
  std::string board_str = "AsKs7d4c";
  std::string json_path;
  int hands_n = 400;
  int t0_iters = 60;
  double budget_s = 5.0;
  int threads = default_thread_count();
  uint64_t seed = 1;
  bool smoke = false;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    auto need = [&] {
      if (i + 1 >= args.size()) throw std::invalid_argument("missing value for " + a);
      return args[++i];
    };
    if (a == "--board") board_str = need();
    else if (a == "--hands") hands_n = std::stoi(need());
    else if (a == "--t0-iters") t0_iters = std::stoi(need());
    else if (a == "--train-seconds") budget_s = std::stod(need());
    else if (a == "--threads") threads = std::stoi(need());
    else if (a == "--seed") seed = uint64_t(std::stoull(need()));
    else if (a == "--json") json_path = need();
    else if (a == "--smoke") smoke = true;
    else throw std::invalid_argument("unknown ab flag: " + a);
  }
  if (smoke) {
    if (hands_n == 400) hands_n = 40;
    if (t0_iters == 60) t0_iters = 20;
    if (budget_s == 5.0) budget_s = 0.5;
  }

  const auto board = parse_board_or_throw(board_str);
  const CardMask bm = mask_of(board);
  const HandSet hs = make_plo4_hands(bm, hands_n, seed * 83 + 1);
  const std::array<HandSet, 2> hands = {hs, hs};
  const ActionTree tree(pl_turn_cfg());

  ThreadPoolOptions po;
  po.num_threads = std::max(1, threads);
  ThreadPool pool(po);

  // Build PL9 turn+river buckets for this turn board.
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
  bcfg.turn_buckets = smoke ? 16 : 64;
  bcfg.river_buckets = smoke ? 16 : 64;
  bcfg.max_iters = 25;
  bcfg.flop_runouts = 8;
  bcfg.check_samples = {0, 0, 0};
  bcfg.seed = seed;
  bcfg.boards[0] = {f_cls};
  bcfg.boards[1] = {t_cls};
  bcfg.boards[2] = r_clss;
  auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, &pool));
  auto buckets = vm::table_bucketing(abs_ptr);

  OmahaBucketFn bfn = [buckets](Street st, std::span<const Card> b, const HandSet& h, uint32_t* out) {
    const int slot = street_index(st);
    vm::CardBucketing::BoardState bs;
    buckets->prepare(slot, b.data(), bs);
    const CardMask m = mask_of(b);
    for (int i = 0; i < h.size(); ++i)
      out[i] = (h.masks[size_t(i)] & m) ? kNoTiedBucket : buckets->bucket(slot, h.cards[size_t(i)], bs);
  };

  // A: OmahaTiedSolver (full-width T0 over buckets)
  const auto t_t0 = Clock::now();
  OmahaTiedOptions tio;
  tio.num_threads = threads;
  OmahaTiedSolver t0(tree, board, hands, Variant::kPlo4,
                     {buckets->buckets(0), buckets->buckets(1), buckets->buckets(2)}, bfn, tio);
  t0.iterate(t0_iters);
  const double t0_wall = elapsed_s(t_t0);
  const double t0_expl = t0.exploitability_pct();

  // B: ES-MCCFR over the exact same bucketed OmahaPostflopGame for max(t0_wall, budget_s)
  const double es_budget = std::max(t0_wall, budget_s);
  vm::OmahaPostflopGame game(tree, board, hands, Variant::kPlo4, buckets);
  gs::mccfr::TrainerOptions to;
  to.mode = gs::mccfr::Mode::kDeterministic;
  to.seed = seed;
  to.iterations_per_round = smoke ? 2048 : 8192;
  to.batch = 512;
  to.epoch_iterations = to.iterations_per_round;
  gs::mccfr::Trainer<vm::OmahaPostflopGame> es(game, to, pool);
  const auto t_es = Clock::now();
  do {
    es.run_rounds(1);
  } while (elapsed_s(t_es) < es_budget);
  const double es_wall = elapsed_s(t_es);

  OmahaStreamingBrOptions bo;
  bo.num_threads = threads;
  OmahaStreamingBr sbr(tree, board, hands, Variant::kPlo4, bo);
  const double es_expl = sbr.exploitability_pct(game.make_strategy_provider(es));

  std::printf("=== AB: Turn-Root T0 vs ES-MCCFR (%s, hands=%d, B=%u) ===\n", board_str.c_str(), hands_n,
              bcfg.turn_buckets);
  std::printf("  T0 (OmahaTiedSolver %d iters): expl=%7.4f%% pot  wall=%.2fs\n", t0_iters, t0_expl, t0_wall);
  std::printf("  ES-MCCFR (%llu iters):         expl=%7.4f%% pot  wall=%.2fs\n",
              (unsigned long long)es.iteration(), es_expl, es_wall);

  if (!json_path.empty()) {
    json j = {{"subcommand", "ab"},
              {"board", board_str},
              {"hands", hands_n},
              {"t0_iters", t0_iters},
              {"t0_wall_s", t0_wall},
              {"t0_expl_pct", t0_expl},
              {"es_iters", es.iteration()},
              {"es_wall_s", es_wall},
              {"es_expl_pct", es_expl}};
    std::ofstream(json_path) << j.dump(2) << "\n";
  }
  return (std::isfinite(t0_expl) && std::isfinite(es_expl)) ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Subcommand 5: pl14-ab (PL14 Full-Width vs ES-MCCFR on Turn-Root T1 & Reduced HU PLO4 Blueprint)
// ---------------------------------------------------------------------------

int cmd_pl14_ab(const std::vector<std::string>& args) {
  std::string turn_board_str = "AsKs7d4c";
  std::string flop_str = "Kd7h2c";
  std::string json_path;
  int turn_hands = 800;
  int turn_iters = 60;
  uint32_t turn_buckets = 64;
  int bp_classes = 10;
  int bp_iters = 20;
  int bp_stack = 10;
  double min_budget_s = 0.0;
  int threads = default_thread_count();
  uint64_t seed = 1;
  bool offload_cpu = false;
  bool smoke = false;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    auto need = [&] {
      if (i + 1 >= args.size()) throw std::invalid_argument("missing value for " + a);
      return args[++i];
    };
    if (a == "--board") turn_board_str = need();
    else if (a == "--flop") flop_str = need();
    else if (a == "--turn-hands") turn_hands = std::stoi(need());
    else if (a == "--turn-iters") turn_iters = std::stoi(need());
    else if (a == "--turn-buckets") turn_buckets = uint32_t(std::stoul(need()));
    else if (a == "--bp-classes") bp_classes = std::stoi(need());
    else if (a == "--bp-iters") bp_iters = std::stoi(need());
    else if (a == "--bp-stack") bp_stack = std::stoi(need());
    else if (a == "--train-seconds") min_budget_s = std::stod(need());
    else if (a == "--threads") threads = std::stoi(need());
    else if (a == "--seed") seed = uint64_t(std::stoull(need()));
    else if (a == "--offload-cpu") offload_cpu = true;
    else if (a == "--json") json_path = need();
    else if (a == "--smoke") smoke = true;
    else throw std::invalid_argument("unknown pl14-ab flag: " + a);
  }
  if (smoke) {
    if (turn_hands == 800) turn_hands = 40;
    if (turn_iters == 60) turn_iters = 16;
    if (turn_buckets == 64) turn_buckets = 16;
    if (bp_classes == 10) bp_classes = 4;
    if (bp_iters == 20) bp_iters = 6;
  }

  ThreadPoolOptions po;
  po.num_threads = std::max(1, threads);
  ThreadPool pool(po);

  vm::OmahaOffload cpu_offload;
  cpu_offload.terminals = make_cpu_omaha_terminals;
  cpu_offload.offload_boards = 16;

  // =========================================================================
  // Part A: PLO4 Turn-Root T1 A/B (PL14 OmahaTiedSolver vs ES-MCCFR)
  // =========================================================================
  const auto tboard = parse_board_or_throw(turn_board_str);
  const CardMask tbm = mask_of(tboard);
  const HandSet ths = make_plo4_hands(tbm, turn_hands, seed * 97 + 1);
  const std::array<HandSet, 2> thands = {ths, ths};
  const ActionTree ttree(pl_turn_cfg());

  const std::array<Card, 3> tf3 = {tboard[0], tboard[1], tboard[2]};
  const uint64_t tf_cls = board_indexer(3).index(tf3);
  const uint64_t tt_cls = board_indexer(4).index(tboard);
  std::vector<uint64_t> tr_clss;
  for (int c = 0; c < kNumCards; ++c) {
    if (tbm & card_bit(Card(c))) continue;
    const std::array<Card, 5> b5 = {tboard[0], tboard[1], tboard[2], tboard[3], Card(c)};
    tr_clss.push_back(board_indexer(5).index(b5));
  }
  std::sort(tr_clss.begin(), tr_clss.end());
  tr_clss.erase(std::unique(tr_clss.begin(), tr_clss.end()), tr_clss.end());

  ca::OmahaBuildConfig tbcfg;
  tbcfg.hole_cards = 4;
  tbcfg.flop_buckets = 8;
  tbcfg.turn_buckets = turn_buckets;
  tbcfg.river_buckets = turn_buckets;
  tbcfg.max_iters = 25;
  tbcfg.flop_runouts = 8;
  tbcfg.check_samples = {0, 0, 0};
  tbcfg.seed = seed;
  tbcfg.boards[0] = {tf_cls};
  tbcfg.boards[1] = {tt_cls};
  tbcfg.boards[2] = tr_clss;
  auto tabs = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(tbcfg, &pool));
  auto tbuckets = vm::table_bucketing(tabs);

  OmahaBucketFn tbfn = [tbuckets](Street st, std::span<const Card> b, const HandSet& h, uint32_t* out) {
    const int slot = street_index(st);
    vm::CardBucketing::BoardState bs;
    tbuckets->prepare(slot, b.data(), bs);
    const CardMask m = mask_of(b);
    for (int i = 0; i < h.size(); ++i)
      out[i] = (h.masks[size_t(i)] & m) ? kNoTiedBucket : tbuckets->bucket(slot, h.cards[size_t(i)], bs);
  };

  OmahaStreamingBrOptions tbo;
  tbo.num_threads = threads;
  OmahaStreamingBr tsbr(ttree, tboard, thands, Variant::kPlo4, tbo);

  // PL14 Full-Width T0 (kReachWeighted non-restarted DCFR)
  OmahaTiedOptions tio;
  tio.num_threads = threads;
  tio.average_mode = TiedAverageMode::kReachWeighted;
  if (offload_cpu) tio.terminals = cpu_offload.terminals;
  const auto t_fw0 = Clock::now();
  OmahaTiedSolver tfw(ttree, tboard, thands, Variant::kPlo4,
                      {tbuckets->buckets(0), tbuckets->buckets(1), tbuckets->buckets(2)}, tbfn, tio);
  const std::vector<int> fw_ckpts = {std::max(1, turn_iters / 4), std::max(2, turn_iters / 2), turn_iters};
  json turn_fw_rows = json::array();
  int fw_done = 0;
  double fw_wall = 0.0, fw_expl = 0.0;
  for (int target : fw_ckpts) {
    if (target > fw_done) {
      tfw.iterate(target - fw_done);
      fw_done = target;
    }
    fw_wall = elapsed_s(t_fw0);
    fw_expl = tsbr.exploitability_pct(tfw.average_strategy_provider());
    turn_fw_rows.push_back({{"iters", fw_done}, {"wall_s", fw_wall}, {"t1_expl_pct", fw_expl}});
  }

  // ES-MCCFR on exact same bucketed turn game at matched wall-clock (and up to min_budget_s)
  const double es_turn_budget = std::max(fw_wall, min_budget_s);
  vm::OmahaPostflopGame tgame(ttree, tboard, thands, Variant::kPlo4, tbuckets);
  gs::mccfr::TrainerOptions es_to;
  es_to.mode = gs::mccfr::Mode::kDeterministic;
  es_to.seed = seed;
  es_to.iterations_per_round = smoke ? 2048 : 8192;
  es_to.batch = 512;
  es_to.epoch_iterations = es_to.iterations_per_round;
  gs::mccfr::Trainer<vm::OmahaPostflopGame> tes(tgame, es_to, pool);

  const std::vector<double> es_fracs = {0.25, 0.5, 1.0};
  json turn_es_rows = json::array();
  const auto t_es0 = Clock::now();
  double es_turn_wall = 0.0, es_turn_expl = 0.0;
  for (double frac : es_fracs) {
    const double tgt_s = es_turn_budget * frac;
    do {
      tes.run_rounds(1);
      es_turn_wall = elapsed_s(t_es0);
    } while (es_turn_wall < tgt_s);
    es_turn_expl = tsbr.exploitability_pct(tgame.make_strategy_provider(tes));
    turn_es_rows.push_back({{"iters", tes.iteration()}, {"wall_s", es_turn_wall}, {"t1_expl_pct", es_turn_expl}});
  }

  std::printf("=== PL14-AB Part A: Turn-Root T1 (%s, hands=%d, B=%u, offload=%d) ===\n", turn_board_str.c_str(),
              ths.size(), turn_buckets, int(offload_cpu));
  for (const auto& r : turn_fw_rows) {
    std::printf("  PL14-FW  iters=%4d  wall=%6.2fs  T1=%7.4f%% pot\n", int(r["iters"]), double(r["wall_s"]),
                double(r["t1_expl_pct"]));
  }
  for (const auto& r : turn_es_rows) {
    std::printf("  ES-MCCFR iters=%8llu  wall=%6.2fs  T1=%7.4f%% pot\n", (unsigned long long)r["iters"],
                double(r["wall_s"]), double(r["t1_expl_pct"]));
  }

  // =========================================================================
  // Part B: Reduced HU PLO4 Blueprint A/B (PloFwTrainer vs variant::Engine ES)
  // =========================================================================
  const auto flop = parse_board_or_throw(flop_str);
  if (flop.size() != 3) throw std::invalid_argument("pl14-ab --flop requires a 3-card flop");
  const std::array<Card, 3> bf3 = {flop[0], flop[1], flop[2]};

  ca::OmahaBuildConfig bbcfg;
  bbcfg.hole_cards = 4;
  bbcfg.flop_buckets = smoke ? 8 : 16;
  bbcfg.turn_buckets = smoke ? 16 : 32;
  bbcfg.river_buckets = smoke ? 16 : 32;
  bbcfg.max_iters = 20;
  bbcfg.flop_runouts = smoke ? 8 : 16;
  bbcfg.check_samples = {0, 0, 0};
  bbcfg.seed = seed;
  bbcfg.flops = {bf3};
  auto babs = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bbcfg, &pool));
  auto bbuckets = vm::table_bucketing(babs);

  json post_tree = {{"kind", "sizes"}, {"syntax", "engine"}, {"raise_cap", {1, 1, 1}}};
  for (const char* st : {"flop", "turn", "river"}) {
    post_tree["sizes"][st] = {{{"role", "OOP"}, {"bet", "100%"}, {"raise", "a"}},
                              {{"role", "IP"}, {"bet", "100%"}, {"raise", "a"}}};
  }
  json spot_j = {
      {"schema", "gs.spot/2"},
      {"game", {{"variant", "plo4"}, {"limit", "pl"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}}},
      {"seats", {{{"id", "BB"}, {"stack", bp_stack * 100}}, {{"id", "SB"}, {"stack", bp_stack * 100}}}},
      {"start", {{"street", "preflop"}}},
      {"tree",
       {{"kind", "rules"},
        {"max_postflop_players", 2},
        {"preflop", json::parse(R"([{"allow": ["fold", "check", "call", "max"]}])")},
        {"postflop", json::array({{{"when", {{"players", 2}}}, {"tree", post_tree}}})}}}};

  const auto chk = gs::spot::check_preflop_variant(spot_j.dump());
  if (const auto* e = chk.first_error()) throw std::runtime_error("pl14-ab spot check failed: " + e->message);
  auto cr = rules::compile_json(chk.normalized_json);
  if (!cr.ok) throw std::runtime_error("pl14-ab preflop compile failed");
  auto bp = std::make_shared<const nlhe::Blueprint>(cr.tree, chk.normalized_json);

  // Deterministic active PLO4 preflop class subset shared identically by PL14 and ES!
  std::vector<uint32_t> active_cls;
  active_cls.reserve(size_t(bp_classes));
  const uint32_t total_plo4_cls = vm::preflop_class_count(Variant::kPlo4);
  for (int i = 0; i < bp_classes; ++i) active_cls.push_back((uint32_t(i) * 1301u + 29u) % total_plo4_cls);
  std::sort(active_cls.begin(), active_cls.end());
  active_cls.erase(std::unique(active_cls.begin(), active_cls.end()), active_cls.end());
  const auto base_w = vm::dense_weights_for_classes(Variant::kPlo4, active_cls, 2);
  const std::array<std::vector<float>, 2> bw_arr = {base_w[0], base_w[1]};

  vm::GameSettings fw_set;
  fw_set.variant = vm::GameVariant::of(Variant::kPlo4);
  fw_set.blueprint = bp;
  fw_set.buckets = bbuckets;
  fw_set.flops = {{bf3, 1.0}};

  vm::PloFwOptions fw_opts;
  fw_opts.threads = threads;
  fw_opts.active_classes = active_cls;
  fw_opts.postflop_avg = TiedAverageMode::kReachWeighted;
  if (offload_cpu) fw_opts.offload = &cpu_offload;

  // Train PL14 full-width blueprint.
  vm::PloFwTrainer bp_fw(cr.tree, fw_set, fw_opts);
  const auto fw_eval0 = bp_fw.evaluate_average();
  const auto t_bp_fw = Clock::now();
  bp_fw.iterate(bp_iters);
  const double bp_fw_wall = elapsed_s(t_bp_fw);
  const auto fw_eval1 = bp_fw.evaluate_average();

  // Train ES-MCCFR on the exact same blueprint & narrowed class weights for matched training wall-clock.
  vm::GameSettings es_set = fw_set;
  es_set.weights = base_w;
  gs::mccfr::TrainerOptions bpes_to;
  bpes_to.mode = gs::mccfr::Mode::kDeterministic;
  bpes_to.seed = seed;
  bpes_to.iterations_per_round = smoke ? 2048 : 8192;
  bpes_to.batch = 512;
  bpes_to.epoch_iterations = bpes_to.iterations_per_round;

  vm::Engine bp_es(cr.tree, es_set, bpes_to, threads);
  const auto t_bp_es = Clock::now();
  const double bp_es_budget = std::max(bp_fw_wall, min_budget_s);
  do {
    bp_es.run_rounds(1);
  } while (elapsed_s(t_bp_es) < bp_es_budget);
  const double bp_es_wall = elapsed_s(t_bp_es);

  // Evaluate both blueprints on root 0 using OmahaStreamingBr (both on uniform active ranges and own blueprint ranges).
  const int root_idx = 0;
  const ActionTree& root_tree = bp->tree_of(root_idx);
  const auto fw_prof = bp_fw.average_profile();
  const auto es_prof = bp_es.average_profile();

  const auto fw_hands = vm::extract_blueprint_root_ranges(bp_es.game(), fw_prof, root_idx, flop, bw_arr);
  const auto es_hands = vm::extract_blueprint_root_ranges(bp_es.game(), es_prof, root_idx, flop, bw_arr);

  OmahaStreamingBr sbr_fw(root_tree, flop, fw_hands, Variant::kPlo4, tbo);
  OmahaStreamingBr sbr_es(root_tree, flop, es_hands, Variant::kPlo4, tbo);
  const double fw_bp_t1 = sbr_fw.exploitability_pct(
      vm::make_blueprint_strategy_provider(*bp, root_idx, bp_fw.postflop_policy(), bbuckets, fw_hands));
  const double es_bp_t1 = sbr_es.exploitability_pct(
      vm::make_blueprint_strategy_provider(*bp, root_idx, bp_es.postflop_policy(), bbuckets, es_hands));

  // Common uniform active-class root ranges for apples-to-apples postflop T1 comparison.
  const HandSpace sp4(4);
  const std::array<HandSet, 2> common_hands = {hand_set_from_dense(sp4, base_w[0], mask_of(flop)),
                                               hand_set_from_dense(sp4, base_w[1], mask_of(flop))};
  OmahaStreamingBr sbr_common(root_tree, flop, common_hands, Variant::kPlo4, tbo);
  const double fw_common_t1 = sbr_common.exploitability_pct(
      vm::make_blueprint_strategy_provider(*bp, root_idx, bp_fw.postflop_policy(), bbuckets, common_hands));
  const double es_common_t1 = sbr_common.exploitability_pct(
      vm::make_blueprint_strategy_provider(*bp, root_idx, bp_es.postflop_policy(), bbuckets, common_hands));

  std::printf("=== PL14-AB Part B: Reduced HU PLO4 Blueprint (%s, %dbb, %zu classes = %d hands/side) ===\n",
              flop_str.c_str(), bp_stack, active_cls.size(), common_hands[0].size());
  std::printf("  PL14-FW  (%d iters, %.2fs): preflop_expl %.1f -> %.1f mbb  root0_T1=%.3f%% (common=%.3f%%) pot\n",
              bp_iters, bp_fw_wall, fw_eval0.preflop_expl * 10.0, fw_eval1.preflop_expl * 10.0, fw_bp_t1, fw_common_t1);
  std::printf("  ES-MCCFR (%llu iters, %.2fs): root0_T1=%.3f%% (common=%.3f%%) pot\n",
              (unsigned long long)bp_es.iteration(), bp_es_wall, es_bp_t1, es_common_t1);

  if (!json_path.empty()) {
    json j = {{"subcommand", "pl14-ab"},
              {"turn_ab",
               {{"board", turn_board_str},
                {"hands", ths.size()},
                {"buckets", turn_buckets},
                {"offload_cpu", offload_cpu},
                {"pl14_fw", turn_fw_rows},
                {"es_mccfr", turn_es_rows}}},
              {"blueprint_ab",
               {{"flop", flop_str},
                {"stack_bb", bp_stack},
                {"active_classes", active_cls.size()},
                {"hands_per_side", common_hands[0].size()},
                {"pl14_fw",
                 {{"iters", bp_iters},
                  {"wall_s", bp_fw_wall},
                  {"preflop_expl_init_mbb", fw_eval0.preflop_expl * 10.0},
                  {"preflop_expl_final_mbb", fw_eval1.preflop_expl * 10.0},
                  {"root0_t1_pct", fw_bp_t1},
                  {"common_t1_pct", fw_common_t1},
                  {"ev", {fw_eval1.ev[0], fw_eval1.ev[1]}}}},
                {"es_mccfr",
                 {{"iters", bp_es.iteration()},
                  {"wall_s", bp_es_wall},
                  {"root0_t1_pct", es_bp_t1},
                  {"common_t1_pct", es_common_t1}}}}}};
    std::ofstream(json_path) << j.dump(2) << "\n";
  }
  return (std::isfinite(fw_expl) && std::isfinite(es_turn_expl) && std::isfinite(fw_bp_t1) && std::isfinite(es_bp_t1))
             ? 0
             : 1;
}

void print_usage() {
  std::fprintf(stderr,
               "Usage: pl10_eval <pv5|pv6|pv7|ab|pl14-ab> [options]\n"
               "Common flags: --threads T --seed S --json FILE --smoke\n");
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc < 2) {
      print_usage();
      return 2;
    }
    const std::string cmd = argv[1];
    std::vector<std::string> args(argv + 2, argv + argc);
    if (cmd == "pv5") return cmd_pv5(args);
    if (cmd == "pv6") return cmd_pv6(args);
    if (cmd == "pv7") return cmd_pv7(args);
    if (cmd == "ab") return cmd_ab(args);
    if (cmd == "pl14-ab") return cmd_pl14_ab(args);
    if (cmd == "-h" || cmd == "--help") {
      print_usage();
      return 0;
    }
    std::fprintf(stderr, "pl10_eval: unknown subcommand '%s'\n", cmd.c_str());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "pl10_eval error: %s\n", e.what());
    return 1;
  }
}
