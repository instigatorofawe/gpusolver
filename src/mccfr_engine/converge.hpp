// Convergence measures for heads-up preflop strategies (MC11c step 1; docs/design/mc11c.md §3): the distances that
// can rank two trainers sharing one abstraction, where the real-game exploitability cannot (it is floored by the
// abstraction).
//
//  * Strategy distance to a reference, per preflop decision: the L1 distance between the two action distributions
//    of each hand class (0 = equal, 2 = disjoint supports), weighted by the joint probability that the actor holds
//    the class and the node is reached (both seats' reach in the reference, card removal by the game's joint
//    class-pair deal distribution: the full deck's, or the flop set's on game (c), make_basis), summed over the
//    decisions and divided by their total reach: "the reach-weighted share of the range
//    that plays differently", in [0, 2]. Also the worst (decision, class) among those the reference reaches with
//    probability >= min_reach, and the same distance over the reference's edge infosets only: near-indifferent
//    classes (the gap between the two best conditional action values below edge_gap_bb) when the reference's values
//    are known, else classes the reference mixes (no action above 1 - mix_tol). Symmetric in the two profiles; 0
//    against itself. With two seeds of one trainer it is the seed spread.
//  * EV distance: the seats' values per hand class (the game value given the class, chips), mean absolute difference
//    weighted by the class probability and the worst class, with the combined standard error where the values are
//    sampled (MC19); and, where both sides' action values are exact, the reach-weighted difference of the classes'
//    conditional values at every decision.
//
// Units: L1 in [0, 2] (a share of the range x 2); EVs in mbb per hand of the class (1000 / bb x chips).
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "mccfr_engine/nlhe_engine.hpp"

namespace gs::mccfr::nlhe {
struct FlopsEval;
}  // namespace gs::mccfr::nlhe

namespace gs::mccfr::nlhe::converge {

inline constexpr int kClasses = 169;

// Heads-up class-pair deal weights: [a * 169 + b] = the number of (combo of a, combo of b) pairs without a shared
// card (sums to 1326 x 1225).
const std::vector<double>& hu_pair_weights();

// Each seat's own reach per decision node and class under a profile (two seats): [node * 2 * 169 + seat * 169 + c],
// every node of the tree (1 at the root).
std::vector<double> own_reach(const rules::PreflopTree& tree, std::span<const double> profile);

// Preflop values of one profile, in chips.
struct PreflopValues {
  // Conditional action values: the actor's value of action a with class c given the decision is reached (profile
  // layout); NaN where unknown (a class that never reaches the node, or values not computed there).
  std::vector<double> action_ev;
  std::vector<double> action_se;  // same layout; empty = exact
  // Per seat and class: the seat's game value given the class; class_se empty = exact.
  std::array<std::vector<double>, 2> class_value, class_se, class_prob;
};
// From pushfold_exact's evaluation of `profile` in the class game (exact).
PreflopValues values_of(const pushfold::ClassGame& game, std::span<const double> profile,
                        const pushfold::Evaluation& ev);
// From the flop-set evaluator (exact in its game).
PreflopValues values_of(const rules::PreflopTree& tree, const FlopsEval& ev);
// From MC19's sampled values at the root (class values with standard errors; the root actor's action values).
// MC19 counts from the node (u + chips paid so far); these are game values (u), so the blinds are subtracted.
PreflopValues values_of_root(const PreflopGame& game, const NodeValues& root);

struct DistanceOptions {
  double bb = 100;           // chips per big blind
  double edge_gap_bb = 0.05; // edge: conditional action values of the two best actions within this
  double mix_tol = 0.1;      // edge without values: the reference's largest action probability below 1 - mix_tol
  double min_reach = 1e-3;   // worst class: only (decision, class) the reference reaches with at least this probability
};

// What the distances weight by, from the reference profile (and its values, for the edge set). The probabilities
// are those of the game's deal given by `pair_prob`: [c0 * 169 + c1] = P(seat 0 holds c0 and seat 1 holds c1)
// (169 x 169, summing to 1). Empty = the full deck with full ranges (hu_pair_weights / (1326 x 1225)): right for
// the class games and the whole blueprint, games (a), (b), (d). A game that deals around fixed flops (c) must pass
// its own (HuFlopsEvaluator::class_pair_prob), else classes the flop blocks count up to 2x too much.
struct DistanceBasis {
  std::vector<double> weight;     // [d * 169 + c]: P(actor holds c and d is reached) in the game's deal
  std::vector<double> class_reach;  // [d * 169 + c]: P(d reached | actor holds c)
  std::vector<uint8_t> edge;      // [d * 169 + c]
  std::vector<uint8_t> counted;   // [d * 169 + c]: class_reach >= min_reach (candidates for the worst class)
  std::vector<double> reach;      // [d]: P(d reached)
  bool edge_by_values = false;
};
DistanceBasis make_basis(const rules::PreflopTree& tree, std::span<const double> reference,
                         const PreflopValues* reference_values, const DistanceOptions& opt,
                         std::span<const double> pair_prob = {});

struct NodeDistance {
  int32_t node = -1;
  std::string path;
  int actor = 0;
  double reach = 0;     // P(reached) in the reference
  double l1 = 0;        // class-weighted L1 at the node
  double edge_share = 0;
};
struct StrategyDistance {
  double l1 = 0;          // reach-weighted over all decisions
  double l1_edge = 0;     // over the edge infosets
  double edge_share = 0;  // share of the reach-weighted range in edge infosets
  double worst_l1 = 0;
  std::string worst;      // "<path> <class>"
  std::vector<NodeDistance> nodes;
};
StrategyDistance strategy_distance(const rules::PreflopTree& tree, std::span<const double> a,
                                   std::span<const double> b, const DistanceBasis& basis);

struct EvDistance {
  double mean_abs_mbb = 0;  // class values, P(class)-weighted mean |a - b| over both seats (each seat weighted 1/2)
  double max_abs_mbb = 0;
  std::string worst;        // "<seat> <class>"
  double mean_se_mbb = 0;   // P(class)-weighted mean of the combined standard errors (0 when both are exact)
  // Where both sides' action values are exact: the classes' conditional values at every decision (sum over
  // actions of probability x action value), |a - b| weighted by the basis; NaN otherwise.
  double node_mean_abs_mbb = 0;
};
EvDistance ev_distance(const rules::PreflopTree& tree, std::span<const double> a_profile, const PreflopValues& a,
                       std::span<const double> b_profile, const PreflopValues& b, const DistanceBasis& basis,
                       double bb);

// ---- The snapshot schedule (mc11c.md §2.4, §4.1)
//
// n points log-spaced from `first` to `budget` (n = 1: the budget alone), in training seconds or iterations.
std::vector<double> snapshot_schedule(double first, double budget, int n);
// Drives one trainer through the schedule: step() until progress() reaches the next point, then snapshot(point)
// once, where point is the LAST schedule point progress() has reached. So a snapshot at point i was taken with
// progress in [sched[i], sched[i + 1]); points one step crosses together get no snapshot of their own. Returns the
// points snapshotted, ascending.
std::vector<int> run_schedule(std::span<const double> sched, const std::function<double()>& progress,
                              const std::function<void()>& step, const std::function<void(int point)>& snapshot);
// Seed pairs at equal budget: (index in a, index in b) of the snapshots of two runs taken at the same schedule
// point (a and b: each run's points, as run_schedule returns them), ascending. Points only one run has are left out.
std::vector<std::array<size_t, 2>> pair_by_point(std::span<const int> a, std::span<const int> b);

// ---- Trainers the harness drives (mc11c.md §4)
//
// One unit of work per step() (an ES round of T MCCFR iterations; a batch of full-width iterations), the average
// strategy on demand. The harness times step() only, so a trainer's wall time is its training time. MC11c step 3's
// full-width blueprint trainer implements the same interface (its postflop() over the same public node x bucket
// rows as the ES engine's, so every measure applies unchanged).
class ConvergeTrainer {
 public:
  virtual ~ConvergeTrainer() = default;
  virtual std::string name() const = 0;
  virtual void step() = 0;
  virtual uint64_t iterations() const = 0;  // the trainer's own iterations (MCCFR iterations; CFR iterations)
  virtual std::vector<double> preflop_profile() const = 0;  // the average, normalized rows
  // The average's postflop rows (null without postflop). Valid until the next step(); may copy.
  virtual const PostflopPolicy* postflop() = 0;
  // The trainer's own convergence proxy in mbb/hand (ES: the average positive regret of mccfr.md §7), NaN if none.
  virtual double proxy_mbb() const = 0;
};

// nlhe_mccfr's ES trainer (the engine of the product): one step = one round.
std::unique_ptr<ConvergeTrainer> make_es_trainer(rules::PreflopTree tree, GameSettings settings,
                                                 TrainerOptions options, int threads);
// pushfold_exact's full-width class CFR (DCFR by default) on games (a) and (b): one step = `per_step` iterations.
std::unique_ptr<ConvergeTrainer> make_class_cfr_trainer(const pushfold::ClassGame& game,
                                                        const pushfold::SolveOptions& options, int64_t per_step);

}  // namespace gs::mccfr::nlhe::converge
