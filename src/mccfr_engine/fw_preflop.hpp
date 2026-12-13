// MC11c step 2 (docs/design/mc11c.md §10, work unit U1): the preflop half of the full-width blueprint trainer.
//
// Vector-form CFR over the 169 hand classes per seat on pushfold_exact's ClassGame (card removal between the two
// hands in the class-pair deal weights; folds, all-ins and leaf flop roots as class-level expectations), with the
// rows of the flop roots that have a postflop supplied by an FwRootValues (fw_coupling.hpp: MC11b's T0 at every
// heads-up flop root). Alternating updates (seat 0, then seat 1 against seat 0's updated strategy), pushfold_exact's
// DCFR arithmetic step for step: without roots (games (a), (b)) iterate(n) is pushfold::Solver::step(n) bit for bit.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/pushfold/pushfold.hpp"

namespace gs::mccfr::nlhe {

inline constexpr int kFwClasses = 169;

// The flop roots' side of the full-width trainer: the terminal rows of the preflop flop roots it owns, computed from
// the opponent's preflop reach (TiedRootValues, fw_coupling.hpp; tests: fixed leaf values).
class FwRootValues {
 public:
  virtual ~FwRootValues() = default;
  // The preflop node ids (rules::NodeKind::kFlopRoot) whose rows this object supplies; root i = root_nodes()[i].
  virtual const std::vector<int32_t>& root_nodes() const = 0;
  // Training iteration bracket: begin_iteration(), seat_rows(0, ..., true), seat_rows(1, ..., true), end_iteration().
  virtual void begin_iteration() = 0;
  virtual void end_iteration() = 0;
  // Optional: provides seat s's own preflop reach to each root (roots x 169 classes) before seat_rows(s, ...).
  // Used by TiedRootValues for reach-weighted postflop averaging (TiedAverageMode::kReachWeighted).
  virtual void set_own_reach(int /*s*/, std::span<const double> /*own_reach*/) {}
  // Seat s's terminal rows at every root under the current profile. opp_reach[i * 169 + c]: the other seat's
  // preflop reach of class c to root i (the product of its own action probabilities on the path,
  // ClassGame::edge_reach at its last edge into the root; 1 if it has not acted). Writes rows[i * 169 + c] in the
  // units of ClassGame::terminal_cfv: the sum over deals giving seat s class c of deal weight (the class tables'
  // scale, ClassGame::total_weight) x opponent reach x seat s's utility (chips, from its stack: what the class game's
  // fold and all-in rows count). train: also seat s's postflop update from this pass (inside an iteration bracket);
  // else values only, outside a bracket, no state change.
  virtual void seat_rows(int s, std::span<const double> opp_reach, bool train, std::span<double> rows) = 0;
};

struct FwPreflopOptions {
  pushfold::Algorithm algorithm = pushfold::Algorithm::kDcfr;
  double alpha = 1.5, beta = 0.0, gamma = 2.0;  // pushfold_exact's DCFR defaults (SolveOptions)
};

class FwPreflopCfr {
 public:
  // `game` (heads-up) and `roots` (may be null: no flop root has a postflop) must outlive the trainer. Every node of
  // roots->root_nodes() must be a flop-root terminal of the game. Throws std::invalid_argument otherwise.
  FwPreflopCfr(const pushfold::ClassGame& game, FwPreflopOptions opt = {}, FwRootValues* roots = nullptr);
  ~FwPreflopCfr();
  FwPreflopCfr(const FwPreflopCfr&) = delete;
  FwPreflopCfr& operator=(const FwPreflopCfr&) = delete;

  void iterate(int64_t n = 1);
  int64_t iterations() const;
  // pushfold_exact's profile layout: the reach-weighted average (normalized, uniform where never reached) and the
  // current strategy.
  std::vector<double> average() const;
  const std::vector<double>& current() const;
  // The raw state in the same layout (pushfold::Solver's regrets() and average_sums()), for tests and checkpoints.
  const std::vector<double>& regrets() const;
  const std::vector<double>& average_sums() const;
  // Each seat's value of the current profile, chips per hand (roots by seat_rows(train = false)).
  std::array<double, 2> current_values();
  double preflop_seconds() const;  // time in the class game (not in roots->seat_rows)

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs::mccfr::nlhe
