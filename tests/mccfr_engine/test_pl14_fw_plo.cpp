// PL14 unit tests: full-width over buckets HU PLO4 blueprint trainer (PloFwTrainer),
// exact iteration-0 value parity, exploitability reduction, bitwise thread determinism,
// PL4g OmahaOffload seam parity, full 16,432-class preflop CFR, and ES fallback parity.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numeric>
#include <vector>

#include "gpusolver/abs/omaha_abstraction.hpp"
#include "gpusolver/abs/omaha_build.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/omaha_streaming_br.hpp"
#include "gpusolver/showdown.hpp"
#include "mccfr_engine/omaha_postflop_game.hpp"
#include "mccfr_engine/omaha_table_buckets.hpp"
#include "mccfr_engine/plo_fw_trainer.hpp"
#include "mccfr_engine/variant_engine.hpp"
#include "pl8_testing.hpp"
#include "test_framework.hpp"

using namespace gs;
namespace vm = gs::mccfr::variant;
namespace nlhe = gs::mccfr::nlhe;
namespace ca = gs::cardabs;

namespace {

std::vector<Card> cards_of(const char* s) { return *parse_cards(s); }

std::array<Card, 3> flop_of(const char* s) {
  const auto c = cards_of(s);
  return {c[0], c[1], c[2]};
}

// Builds a small deterministic subset of PLO4 preflop classes that are guaranteed to have live
// disjoint hands off any single flop (pick first `count` classes starting at stride).
std::vector<uint32_t> pick_plo4_classes(uint32_t count, uint32_t stride = 500) {
  std::vector<uint32_t> out;
  out.reserve(count);
  const uint32_t total = vm::preflop_class_count(Variant::kPlo4);
  for (uint32_t i = 0; i < count; ++i) out.push_back((i * stride + 17u) % total);
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

// Brute-force exact root EV of a uniform preflop strategy on a flop-set push/fold (no-postflop) HU PLO4 tree
// for direct iteration-0 verification of PloFwTrainer.
std::array<double, 2> exact_uniform_ev_no_postflop(const gs::mccfr::rules::PreflopTree& tree,
                                                   std::span<const nlhe::GameSettings::Flop> flops,
                                                   std::span<const uint32_t> active_classes) {
  const auto& pc = vm::preflop_classes(Variant::kPlo4);
  std::vector<uint8_t> allow(pc.count(), 0);
  for (uint32_t c : active_classes) allow[c] = 1;

  // Reach probability of every terminal under uniform strategy (independent of hand class).
  std::vector<double> node_prob(tree.size(), 0.0);
  node_prob[0] = 1.0;
  for (int32_t id = 0; id < int32_t(tree.size()); ++id) {
    const auto& nd = tree.node(id);
    if (nd.kind != gs::mccfr::rules::NodeKind::kDecision) continue;
    const auto edges = tree.edges(id);
    const double p = node_prob[size_t(id)] / double(edges.size());
    for (const auto& e : edges) node_prob[size_t(e.child)] += p;
  }

  double fold_ev_0 = 0.0;
  double sd_offset_0 = 0.0;
  double sd_half_pot = 0.0;
  const auto dead = tree.dead();
  for (int32_t id = 0; id < int32_t(tree.size()); ++id) {
    const auto& nd = tree.node(id);
    if (nd.kind == gs::mccfr::rules::NodeKind::kDecision) continue;
    const double p = node_prob[size_t(id)];
    const auto commit = tree.commit(id);
    const double paid0 = double(commit[0] + dead[0]);
    PotInput pin;
    pin.num_seats = 2;
    for (int s = 0; s < 2; ++s) {
      pin.committed[size_t(s)] = commit[size_t(s)];
      pin.dead[size_t(s)] = dead[size_t(s)];
    }
    pin.folded = SeatMask(~uint32_t(nd.live_mask) & 3u);
    pin.saw_flop = nd.kind != gs::mccfr::rules::NodeKind::kFold;
    pin.players_saw_flop = pin.saw_flop ? std::popcount(uint32_t(nd.live_mask)) : 0;
    pin.odd_chip_unit = tree.spot().chip_unit;
    const Pots pots = build_pots(pin);
    if (nd.kind == gs::mccfr::rules::NodeKind::kFold) {
      const bool live0 = (nd.live_mask & 1) != 0;
      const double u0 = double(pots.returned[0]) + (live0 ? double(pots.total) : 0.0) - paid0;
      fold_ev_0 += p * u0;
    } else {
      const double pot = pots.count > 0 ? double(pots.pots[0].amount) : 0.0;
      sd_offset_0 += p * (double(pots.returned[0]) - paid0 + 0.5 * pot);
      sd_half_pot += p * (0.5 * pot);
    }
  }

  // Since both seats share the exact same symmetric active class set and uniform strategy,
  // E[win - lose] at showdown is identically 0! So EV_0 = fold_ev_0 + sd_offset_0, EV_1 = -EV_0!
  (void)flops;
  (void)sd_half_pot;
  return {fold_ev_0 + sd_offset_0, -(fold_ev_0 + sd_offset_0)};
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. Exact iteration-0 value parity & exploitability reduction (preflop + all-in)
// ---------------------------------------------------------------------------

TEST(pl14_fw_exact_iter0_and_convergence_preflop_allin) {
  const auto spot = pl8test::spot("plo4", "pl", {600, 600}, pl8test::pot_rules());
  const auto built = pl8test::build(spot);
  const auto active = pick_plo4_classes(12, 701);

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.flops = {{flop_of("Kd7h2c"), 1.0}};

  vm::PloFwOptions opts;
  opts.threads = 2;
  opts.active_classes = active;

  vm::PloFwTrainer fw(*built.tree, gs_set, opts);
  CHECK_EQ(fw.total_classes(), 16432u);
  CHECK_EQ(fw.active_class_count(), uint32_t(active.size()));
  CHECK_EQ(fw.num_roots(), 0);
  CHECK_EQ(fw.num_flops(), 1);

  // Iteration-0 exact value parity vs analytic uniform EV and zero-sum check.
  const auto ev0 = fw.current_values();
  const auto exact0 = exact_uniform_ev_no_postflop(*built.tree, gs_set.flops, active);
  CHECK(std::fabs(ev0[0] + ev0[1]) < 1e-6);
  CHECK(std::fabs(ev0[0] - exact0[0]) < 1e-5);
  CHECK(std::fabs(ev0[1] - exact0[1]) < 1e-5);

  const auto eval0 = fw.evaluate_average();
  CHECK(eval0.preflop_expl > 1.0);

  // Also cross-check iteration-0 against VariantGame sampled root_values on the exact same narrowed ranges!
  gs_set.weights = vm::dense_weights_for_classes(Variant::kPlo4, active, 2);
  vm::VariantGame vgame(*built.tree, gs_set);
  auto pool = pl8test::pool_of(2);
  const auto sampled0 = vm::root_values(vgame, fw.current_profile(), nullptr, 16384, 42, pool.get());
  CHECK(std::fabs(ev0[0] - sampled0.mean[0]) < 4.0 * sampled0.se[0] + 0.5);

  // Training must sharply reduce exact exploitability.
  fw.iterate(40);
  CHECK_EQ(fw.iterations(), 40);
  const auto eval40 = fw.evaluate_average();
  CHECK(std::fabs(eval40.ev[0] + eval40.ev[1]) < 1e-5);
  CHECK(eval40.preflop_expl < eval0.preflop_expl * 0.15);
}

// ---------------------------------------------------------------------------
// 2. Coupled HU PLO4 blueprint (preflop CFR + postflop OmahaTiedTrainer + T1 BR)
// ---------------------------------------------------------------------------

TEST(pl14_fw_blueprint_coupled_t1_and_iter0_exact) {
  const auto f3 = flop_of("Kd7h2c");
  const auto flop = cards_of("Kd7h2c");
  auto pool = pl8test::pool_of(2);

  ca::OmahaBuildConfig bcfg;
  bcfg.hole_cards = 4;
  bcfg.flop_buckets = 8;
  bcfg.turn_buckets = 16;
  bcfg.river_buckets = 16;
  bcfg.max_iters = 20;
  bcfg.flop_runouts = 8;
  bcfg.check_samples = {0, 0, 0};
  bcfg.seed = 19;
  bcfg.flops = {f3};
  auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, pool.get()));
  auto buckets = vm::table_bucketing(abs_ptr);

  const auto spot = pl8test::spot("plo4", "pl", {1000, 1000}, pl8test::pot_rules(), 0, false,
                                  nlohmann::json::array({pl8test::small_entry("a")}));
  const auto built = pl8test::build(spot);
  CHECK(built.bp != nullptr);
  CHECK(!built.bp->roots().empty());

  const auto active = pick_plo4_classes(6, 1301);

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.blueprint = built.bp;
  gs_set.buckets = buckets;
  gs_set.flops = {{f3, 1.0}};

  vm::PloFwOptions opts;
  opts.threads = 2;
  opts.active_classes = active;
  opts.postflop_avg = TiedAverageMode::kReachWeighted;

  vm::PloFwTrainer fw(*built.tree, gs_set, opts);
  CHECK_EQ(fw.num_roots(), int(built.bp->roots().size()));

  // Iteration 0: exact zero-sum and agreement with VariantGame root_values (same narrowed ranges).
  const auto ev0 = fw.current_values();
  CHECK(std::fabs(ev0[0] + ev0[1]) < 1e-5);
  const auto eval0 = fw.evaluate_average();

  vm::GameSettings vset = gs_set;
  vset.weights = vm::dense_weights_for_classes(Variant::kPlo4, active, 2);
  vm::VariantGame vgame(*built.tree, vset);
  const auto sampled0 = vm::root_values(vgame, fw.current_profile(), &fw.postflop_policy(), 16384, 19, pool.get());
  CHECK(std::fabs(ev0[0] - sampled0.mean[0]) < 4.0 * sampled0.se[0] + 1.0);

  // Measure initial T1 streaming BR at root 0.
  const int root_idx = 0;
  const ActionTree& root_tree = built.bp->tree_of(root_idx);
  const auto base_w = vm::dense_weights_for_classes(Variant::kPlo4, active, 2);
  const std::array<std::vector<float>, 2> bw_arr = {base_w[0], base_w[1]};
  const auto hands0 = vm::extract_blueprint_root_ranges(vgame, fw.average_profile(), root_idx, flop, bw_arr);
  OmahaStreamingBr sbr0(root_tree, flop, hands0, Variant::kPlo4);
  const double t1_0 = sbr0.exploitability_pct(
      vm::make_blueprint_strategy_provider(*built.bp, root_idx, fw.postflop_policy(), buckets, hands0));

  // Train PL14 for 20 full-width iterations and verify both preflop expl and T1 streaming BR drop!
  fw.iterate(20);
  const auto eval20 = fw.evaluate_average();
  CHECK(std::fabs(eval20.ev[0] + eval20.ev[1]) < 1e-4);
  CHECK(eval20.preflop_expl < eval0.preflop_expl * 0.5);

  // Verify T1 drops on fixed uniform root ranges as well as blueprint ranges.
  const double t1_20 = sbr0.exploitability_pct(
      vm::make_blueprint_strategy_provider(*built.bp, root_idx, fw.postflop_policy(), buckets, hands0));
  CHECK(t1_20 < t1_0 * 0.65);

  // Full 16,432-class profile layout verification.
  const auto prof = fw.average_profile();
  const size_t expected_len =
      size_t(built.tree->action_offset(int32_t(built.tree->decision_nodes().size()))) * 16432u;
  CHECK_EQ(prof.size(), expected_len);
}

// ---------------------------------------------------------------------------
// 3. Bitwise determinism across thread counts & runs + PL4g OmahaOffload parity
// ---------------------------------------------------------------------------

TEST(pl14_fw_deterministic_threads_and_offload_parity) {
  const auto f1 = flop_of("Kd7h2c");
  const auto f2 = flop_of("As9s4d");
  auto pool = pl8test::pool_of(2);

  ca::OmahaBuildConfig bcfg;
  bcfg.hole_cards = 4;
  bcfg.flop_buckets = 8;
  bcfg.turn_buckets = 12;
  bcfg.river_buckets = 12;
  bcfg.max_iters = 15;
  bcfg.flop_runouts = 8;
  bcfg.check_samples = {0, 0, 0};
  bcfg.seed = 31;
  bcfg.flops = {f1, f2};
  auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, pool.get()));
  auto buckets = vm::table_bucketing(abs_ptr);

  const auto spot = pl8test::spot("plo4", "pl", {800, 800}, pl8test::pot_rules(), 0, false,
                                  nlohmann::json::array({pl8test::small_entry("a")}));
  const auto built = pl8test::build(spot);
  const auto active = pick_plo4_classes(4, 1777);

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.blueprint = built.bp;
  gs_set.buckets = buckets;
  gs_set.flops = {{f1, 1.0}, {f2, 2.0}};

  vm::PloFwOptions o1;
  o1.threads = 1;
  o1.active_classes = active;
  o1.flops_per_iteration = 1;
  o1.resident = 1;
  o1.seed = 99;

  vm::PloFwOptions o4 = o1;
  o4.threads = 4;

  vm::PloFwTrainer fw1(*built.tree, gs_set, o1);
  vm::PloFwTrainer fw4(*built.tree, gs_set, o4);
  fw1.iterate(6);
  fw4.iterate(6);

  const auto p1 = fw1.average_profile();
  const auto p4 = fw4.average_profile();
  CHECK_EQ(p1.size(), p4.size());
  for (size_t i = 0; i < p1.size(); ++i) CHECK_EQ(p1[i], p4[i]);

  // Verify postflop cumulative tables are bitwise identical across 1 vs 4 threads.
  for (int r = 0; r < fw1.num_roots(); ++r) {
    const auto& c1 = fw1.root_trainer(r).cumulative();
    const auto& c4 = fw4.root_trainer(r).cumulative();
    CHECK_EQ(c1.size(), c4.size());
    for (size_t i = 0; i < c1.size(); ++i) CHECK_EQ(c1[i], c4[i]);
  }

  const auto e1 = fw1.evaluate_average();
  const auto e4 = fw4.evaluate_average();
  CHECK_EQ(e1.ev[0], e4.ev[0]);
  CHECK_EQ(e1.preflop_expl, e4.preflop_expl);

  // Verify PL4g OmahaOffload seam (CPU reference backend) matches non-offload path!
  vm::OmahaOffload offload;
  offload.terminals = make_cpu_omaha_terminals;
  offload.offload_boards = 16;

  vm::PloFwOptions o_off = o4;
  o_off.offload = &offload;
  vm::PloFwTrainer fw_off(*built.tree, gs_set, o_off);
  fw_off.iterate(6);
  const auto e_off = fw_off.evaluate_average();
  CHECK(fw_off.stats().offload_calls > 0);
  CHECK(std::fabs(e_off.ev[0] - e4.ev[0]) < 1e-5);
  CHECK(std::fabs(e_off.preflop_expl - e4.preflop_expl) < 1e-5);
}

// ---------------------------------------------------------------------------
// 4. Full 16,432 PLO4 preflop class table smoke (fold-only tree, fast!)
// ---------------------------------------------------------------------------

TEST(pl14_fw_full_16432_classes_preflop) {
  // Fold-only HU PLO4 preflop tree (SB can fold or raise pot; BB can fold) exercises all 16,432 classes
  // with full live PLO4 ranges (211,876 hands) in < 0.3s!
  const nlohmann::json rules = nlohmann::json::parse(R"([
    {"when": {"facing": "unopened"}, "allow": ["fold", "max"]},
    {"when": {"facing": "raise"}, "allow": ["fold"]}
  ])");
  const auto spot = pl8test::spot("plo4", "pl", {1000, 1000}, rules);
  const auto built = pl8test::build(spot);

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.flops = {{flop_of("Kd7h2c"), 1.0}};

  vm::PloFwOptions opts;
  opts.threads = 2;
  // Empty active_classes => ALL 16,432 PLO4 preflop classes!
  vm::PloFwTrainer fw(*built.tree, gs_set, opts);
  CHECK_EQ(fw.total_classes(), 16432u);
  CHECK_EQ(fw.active_class_count(), 16432u);

  const auto e0 = fw.evaluate_average();
  CHECK(std::fabs(e0.ev[0] + e0.ev[1]) < 1e-5);
  fw.iterate(8);
  const auto e8 = fw.evaluate_average();
  CHECK(e8.preflop_expl < e0.preflop_expl * 0.1);
}

// ---------------------------------------------------------------------------
// 5. ES-MCCFR fallback works identically and reproducibly on the same blueprint
// ---------------------------------------------------------------------------

TEST(pl14_es_fallback_identical) {
  const auto f3 = flop_of("Kd7h2c");
  const auto flop = cards_of("Kd7h2c");
  auto pool = pl8test::pool_of(2);

  ca::OmahaBuildConfig bcfg;
  bcfg.hole_cards = 4;
  bcfg.flop_buckets = 8;
  bcfg.turn_buckets = 16;
  bcfg.river_buckets = 16;
  bcfg.max_iters = 20;
  bcfg.flop_runouts = 8;
  bcfg.check_samples = {0, 0, 0};
  bcfg.seed = 41;
  bcfg.flops = {f3};
  auto abs_ptr = std::make_shared<ca::OmahaAbstraction>(ca::build_omaha_abstraction(bcfg, pool.get()));
  auto buckets = vm::table_bucketing(abs_ptr);

  const auto spot = pl8test::spot("plo4", "pl", {1000, 1000}, pl8test::pot_rules(), 0, false,
                                  nlohmann::json::array({pl8test::small_entry("a")}));
  const auto built = pl8test::build(spot);
  const auto active = pick_plo4_classes(6, 1301);

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.blueprint = built.bp;
  gs_set.buckets = buckets;
  gs_set.flops = {{f3, 1.0}};
  gs_set.weights = vm::dense_weights_for_classes(Variant::kPlo4, active, 2);

  gs::mccfr::TrainerOptions to;
  to.mode = gs::mccfr::Mode::kDeterministic;
  to.seed = 41;
  to.iterations_per_round = 2048;
  to.batch = 512;
  to.epoch_iterations = 2048;

  vm::Engine es_a(*built.tree, gs_set, to, 2);
  vm::Engine es_b(*built.tree, gs_set, to, 2);
  es_a.run_rounds(3);
  es_b.run_rounds(3);
  CHECK_EQ(es_a.store_hash(), es_b.store_hash());

  const auto prof = es_a.average_profile();
  const auto base_w = vm::dense_weights_for_classes(Variant::kPlo4, active, 2);
  const std::array<std::vector<float>, 2> bw_arr = {base_w[0], base_w[1]};
  const auto hands = vm::extract_blueprint_root_ranges(es_a.game(), prof, 0, flop, bw_arr);
  OmahaStreamingBr sbr(built.bp->tree_of(0), flop, hands, Variant::kPlo4);
  const double t1 = sbr.exploitability_pct(
      vm::make_blueprint_strategy_provider(*built.bp, 0, es_a.postflop_policy(), buckets, hands));
  CHECK(std::isfinite(t1) && t1 >= 0.0);
}

// ---------------------------------------------------------------------------
// 6. Streaming all-in ranks (max_rank_table_bytes = 0) & multi-flop budget / LRU residency cap
// ---------------------------------------------------------------------------

TEST(pl14_fw_streaming_allin_ranks_and_multiflop_budget) {
  const auto spot = pl8test::spot("plo4", "pl", {600, 600}, pl8test::pot_rules());
  const auto built = pl8test::build(spot);
  const auto active = pick_plo4_classes(8, 911);

  const std::vector<nlhe::GameSettings::Flop> four_flops = {
      {flop_of("Kd7h2c"), 1.0},
      {flop_of("As9s4d"), 1.0},
      {flop_of("QsJh8c"), 1.0},
      {flop_of("Ts6d3c"), 1.0},
  };

  vm::GameSettings gs_set;
  gs_set.variant = vm::GameVariant::of(Variant::kPlo4);
  gs_set.flops = four_flops;

  // Baseline: all 4 flops precomputed and resident.
  vm::PloFwOptions o_ref;
  o_ref.threads = 2;
  o_ref.active_classes = active;
  o_ref.resident = 0;
  vm::PloFwTrainer fw_ref(*built.tree, gs_set, o_ref);
  const size_t ref_mem = fw_ref.memory_bytes();
  fw_ref.iterate(6);
  const auto ref_prof = fw_ref.average_profile();
  const auto ref_eval = fw_ref.evaluate_average();

  // (a) Strict streaming all-in ranks (max_rank_table_bytes = 0): bitwise identical with much lower memory!
  {
    vm::PloFwOptions o_stream = o_ref;
    o_stream.max_rank_table_bytes = 0;
    vm::PloFwTrainer fw_stream(*built.tree, gs_set, o_stream);
    CHECK(fw_stream.memory_bytes() < ref_mem / 4);
    fw_stream.iterate(6);
    const auto p_stream = fw_stream.average_profile();
    const auto e_stream = fw_stream.evaluate_average();
    CHECK_EQ(p_stream.size(), ref_prof.size());
    for (size_t i = 0; i < p_stream.size(); ++i) CHECK_EQ(p_stream[i], ref_prof[i]);
    CHECK_EQ(e_stream.ev[0], ref_eval.ev[0]);
    CHECK_EQ(e_stream.preflop_expl, ref_eval.preflop_expl);
    CHECK(fw_stream.memory_bytes() < ref_mem / 4);
  }

  // (b) Multi-flop resident = 1: lazy LRU allocation of all-in ranks (NOT eager 4x allocation at construction!),
  //     stays bounded to 1 flop's rank table across full-width iterations, and matches baseline bitwise.
  {
    vm::PloFwOptions o_lru = o_ref;
    o_lru.resident = 1;
    vm::PloFwTrainer fw_lru(*built.tree, gs_set, o_lru);
    // Before first iteration, no all-in rank tables are eagerly allocated!
    CHECK(fw_lru.memory_bytes() < ref_mem / 4);
    fw_lru.iterate(6);
    // After touching all 4 flops, at most 1 flop's rank table is resident (< 50% of 4-flop baseline).
    CHECK(fw_lru.memory_bytes() < ref_mem / 2);
    const auto p_lru = fw_lru.average_profile();
    const auto e_lru = fw_lru.evaluate_average();
    for (size_t i = 0; i < p_lru.size(); ++i) CHECK_EQ(p_lru[i], ref_prof[i]);
    CHECK_EQ(e_lru.ev[0], ref_eval.ev[0]);
    CHECK_EQ(e_lru.preflop_expl, ref_eval.preflop_expl);
    CHECK(fw_lru.memory_bytes() < ref_mem / 2);

    // Also verify resident = 1 with PL4g OmahaOffload seam lazily builds/evicts allin_offload cleanly.
    vm::OmahaOffload offload;
    offload.terminals = make_cpu_omaha_terminals;
    offload.offload_boards = 16;
    vm::PloFwOptions o_lru_off = o_lru;
    o_lru_off.offload = &offload;
    vm::PloFwTrainer fw_lru_off(*built.tree, gs_set, o_lru_off);
    CHECK(fw_lru_off.memory_bytes() < ref_mem / 4);
    fw_lru_off.iterate(6);
    CHECK(fw_lru_off.stats().offload_calls > 0);
    const auto e_lru_off = fw_lru_off.evaluate_average();
    CHECK(std::fabs(e_lru_off.ev[0] - ref_eval.ev[0]) < 1e-5);
    CHECK(std::fabs(e_lru_off.preflop_expl - ref_eval.preflop_expl) < 1e-5);
  }

  // (c) Multi-flop total budget cap with resident = 0: budget = ~2x single-flop (fits 1 flop if unchecked,
  //     must NOT allocate 4x!); divides across resident_cap = 4 and streams all-in ranks instead.
  {
    vm::PloFwOptions o_budget = o_ref;
    o_budget.resident = 0;
    o_budget.max_rank_table_bytes = ref_mem / 2;  // < 4 * single_flop_ranks, > 1 * single_flop_ranks
    vm::PloFwTrainer fw_budget(*built.tree, gs_set, o_budget);
    CHECK(fw_budget.memory_bytes() <= o_budget.max_rank_table_bytes);
    fw_budget.iterate(6);
    const auto p_b = fw_budget.average_profile();
    const auto e_b = fw_budget.evaluate_average();
    for (size_t i = 0; i < p_b.size(); ++i) CHECK_EQ(p_b[i], ref_prof[i]);
    CHECK_EQ(e_b.ev[0], ref_eval.ev[0]);
    CHECK_EQ(e_b.preflop_expl, ref_eval.preflop_expl);
    CHECK(fw_budget.memory_bytes() <= o_budget.max_rank_table_bytes);
  }
}
