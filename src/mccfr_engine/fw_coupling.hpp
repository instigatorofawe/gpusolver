// MC11c step 2 (docs/design/mc11c.md §10.2, §10.4, §10.5; work unit U2): the flop-root side of the full-width
// blueprint trainer, and the class tables of a flop-set game.
//
// TiedRootValues: at every heads-up flop root of the blueprint, MC11b's T0 (TiedTrainer over the root's template
// ActionTree, one exact engine per flop of the game, regrets and average per (template node, card bucket), one table
// per root, shared across flops and boards). Per seat pass: the opponent's preflop class reach becomes each engine's
// root reach (TiedAccess::set_root_reach: w(h) = reach(class(h))), T0's half-iteration of the seat's engine player
// runs (expand, traverse, contract, apply), and the engine's root cfvs come back summed per class over the flops
// (TiedAccess::root_cfv), as the root terminal's row:
//
//   row[c] = S x chip_unit x sum_f P(f) sum_{h in c, h off f} root_cfv_f(h) + offset_s x sum_c' W[c, c'] reach(c')
//
// (S = ClassGame::total_weight, W = the class tables' w2, offset_s = the terminal's fixed chips + half its contested
// pot: the engine counts from half the starting pot, the class game from the stack). Flops: the game's set
// (GameSettings::flops), else FwPostflopOptions::all_flops; full width, or m drawn per iteration (the same draw for
// every root) with weight c / m. Heads-up roots only, rake-free, full ranges.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/solver.hpp"
#include "mccfr_engine/fw_engines.hpp"
#include "mccfr_engine/fw_preflop.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs {
class ThreadPool;
class TiedTrainer;
}  // namespace gs

namespace gs::mccfr::nlhe {

// The class tables of a game that deals its flop from `flops` (by weight) and the two hands around it (game (c),
// mc11c.md §1, §10.4): w2[c0 * 169 + c1] = total x P(seat 0 holds c0, seat 1 holds c1) (= total x
// HuFlopsEvaluator::class_pair_prob()), eq2[c0 * 169 + c1] = c0's all-in equity against c1 over the flops' turns and
// rivers (wins + ties / 2). Exact enumeration with integer counters: independent of the pool. `total`: the tables'
// deal-weight scale (ClassGame::total_weight); the default is the full deck's combo-pair count.
pushfold::ClassTables flop_set_class_tables(std::span<const GameSettings::Flop> flops, ThreadPool* pool,
                                            double total = 1326.0 * 1225.0);

struct FwPostflopOptions {
  DcfrParams dcfr;               // T0's DCFR (the engine's defaults)
  FwEngineOptions engines;       // fw_engines.hpp
  int flops_per_iteration = 0;   // 0: full width over the flop set; m > 0: m flops drawn per iteration
  int resident = 0;              // engines kept built per root (0 = all)
  uint64_t seed = 1;             // the flop draw
  int threads = 0;               // T0's apply pools (<= 0: the hardware threads)
  // The flop set when the game has none (GameSettings::flops empty: the whole deal): the canonical flops with
  // their class sizes as weights (bench/canonical_flops.hpp).
  std::vector<GameSettings::Flop> all_flops;
};

struct FwPostflopStats {
  double build_s = 0, expand_s = 0, traverse_s = 0, contract_s = 0, apply_s = 0, seconds = 0;
  uint64_t engine_builds = 0, flop_traversals = 0, skipped = 0;  // skipped: member traversals with zero reach
};

class TiedRootValues final : public FwRootValues {
 public:
  // `game` is the ClassGame of the trainer (its tree compiled from the blueprint's spot, its tables the game's:
  // the full deck's, or flop_set_class_tables of GameSettings::flops); `settings` the game ES trains (blueprint,
  // buckets, flops). Both must outlive this object. Builds every root's engines (up to `resident` per root).
  // Throws std::invalid_argument: no blueprint or buckets, three-way roots, rake, weighted ranges, no flop set.
  TiedRootValues(const pushfold::ClassGame& game, const GameSettings& settings, FwPostflopOptions opt = {});
  ~TiedRootValues() override;

  const std::vector<int32_t>& root_nodes() const override;
  void begin_iteration() override;
  void end_iteration() override;
  void seat_rows(int s, std::span<const double> opp_reach, bool train, std::span<double> rows) override;

  int roots() const;  // == root_nodes().size(); root i is Blueprint root i
  int flops() const;  // members per root
  // Postflop rows in the game's store order (TablePolicy's: every postflop decision of PreflopGame in public-node
  // order, buckets x actions): the average (C normalized) or the current strategy (regret matching on float(R)).
  std::vector<float> average_postflop() const;
  std::vector<float> current_postflop() const;
  const TiedTrainer& tied(int root) const;
  FwPostflopStats stats() const;
  uint64_t table_bytes() const;   // R, C and the accumulator of every root
  uint64_t memory_bytes() const;  // tables + resident engines + bucket maps

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs::mccfr::nlhe
