// Bucket-tied vector CFR (T0 of docs/design/preflop_scope.md §5.6; MC11b, docs/design/mc11b.md).
//
// The exact engine's full-width vector CFR, with the regrets and the cumulative strategy tied per (template
// node, card bucket, action) for both players instead of stored per (node, board, hand): every hand on every
// board of a street that falls in bucket k plays the bucket's strategy, and the bucket's regret is the sum of
// the per-hand counterfactual regrets over all of those boards and hands (imperfect recall: one infoset per
// node x bucket). This is what the blueprint's heads-up postflop converges to on a flop root with unlimited
// samples; the abstract strategy is then evaluated in the real game with the engine's exact best response.
//
// How it runs on the engine. The state (regrets R and cumulative strategy C, f64) lives in tables per
// (node, bucket, action), shared by every engine instance (one per flop of the game). The engine's arena rows
// are scratch:
//   expand    before a traversal, the regret rows of every decision instance get the bucket's regrets
//             (row[a][h] = float(R[n, bucket(h, board), a])), so the engine's regret matching computes the
//             bucket's strategy for every hand;
//   traverse  one training traversal of player p with the DCFR factors set to 0 (the engine's update
//             regret * 0 + cfv_a - cfv), which leaves the instantaneous counterfactual regrets in p's rows
//             (cfv including the opponent's reach and the chance factors from the root);
//   contract  those rows are summed per bucket (f64, a fixed order: deterministic for any thread count) and
//             added, times the flop's weight, to an accumulator;
//   apply     R = R * (R < 0 ? beta_t : alpha_t) + accumulator (the engine's DCFR, once per iteration and
//             bucket), and C = C * gamma_t + sigma_t, sigma_t the bucket's strategy of the traversal (the
//             engine's unweighted average, restarts at powers of 4 included).
// Players alternate as in the engine (p = 0's traversals of every flop, apply, then p = 1's). With every
// (board, hand) its own bucket (identity_tied_buckets) this is the engine's DCFR up to rounding (bitwise on the
// first iteration; DCFR amplifies last-bit differences after that, as it does between two runs of the engine
// one ulp apart, so the trajectories part while converging alike); with buckets tied across suit-isomorphic
// boards only (perfect recall of the card order), it is lossless.
//
// Flop sampling (for games whose flops do not all fit in memory): each iteration draws
// TiedOptions::flops_per_iteration flops in proportion to their weights (with replacement) and trains them
// at full width below the flop; the drawn flops' sum, divided by the draw count, is an unbiased estimate of
// the full-width update, and every bucket is discounted every iteration (the state is per bucket, so no
// catch-up is owed as in per-instance PCS). Engines are scratch, so a flop's engine can be rebuilt whenever
// it is needed (TiedOptions::resident caps how many are kept built).
//
// Backends: CpuSolver; HybridSolver (the device trains its river boards in the traversals; Metal and the
// zero-copy test device work on the arena in place; a resident device (CUDA) expands and contracts its boards
// with its own kernels when it has them, otherwise through shard syncs). Requirements: use_isomorphism off,
// no chance sampling, no node locks, not browse-only.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/solver.hpp"

namespace gs {

inline constexpr uint32_t kNoTiedBucket = 0xFFFFFFFFu;

// The bucket of every hand on every board instance of one solver (its layout's boards, its hand order).
struct TiedBuckets {
  // [player][street]: num_boards(street) x num_hands(player) ids, board-major; kNoTiedBucket for a hand the
  // board blocks. Empty for a street the tree does not reach.
  std::array<std::array<std::vector<uint32_t>, kNumStreets>, 2> ids;
  const uint32_t* row(int p, Street s, int board, int num_hands) const {
    return ids[size_t(p)][size_t(street_index(s))].data() + size_t(board) * size_t(num_hands);
  }
};

// Buckets of `hands` on one board (3, 4 or 5 cards): out[i] in [0, num_buckets(street)) or kNoTiedBucket.
using TiedBucketFn = std::function<void(Street street, std::span<const Card> board, std::span<const Hole> hands,
                                        uint32_t* out)>;

// Bucket ids of every instance of `s` (board by board through fn). A hand the board blocks gets kNoTiedBucket
// whatever fn returned for it (it is never reached, never trained). Throws std::invalid_argument if fn returns
// an id >= num_buckets of the street (kNoTiedBucket included) for a hand the board does not block.
TiedBuckets make_tied_buckets(const Solver& s, const std::array<uint32_t, kNumStreets>& num_buckets,
                              const TiedBucketFn& fn);

// Identity bucketing of `s` (tests, references): every (board, hand) of a street its own bucket, id
// board x max(num_hands) + hand. num_buckets receives the bucket counts this needs.
TiedBuckets identity_tied_buckets(const Solver& s, std::array<uint32_t, kNumStreets>& num_buckets);

// Layout of the tables: per decision node n of the tree, num_buckets(street) x num_actions(n) entries,
// bucket-major (entry(n, k, a) = base[n] + k * num_actions + a; the blueprint's node x bucket order).
struct TiedTables {
  TiedTables() = default;
  TiedTables(const ActionTree& tree, const std::array<uint32_t, kNumStreets>& num_buckets);
  std::array<uint32_t, kNumStreets> num_buckets{};
  std::vector<size_t> base;      // [node]: first entry (decision nodes; SIZE_MAX otherwise)
  std::vector<uint8_t> actions;  // [node]: num_actions (0: not a decision node)
  std::vector<uint8_t> actor;    // [node]
  std::vector<uint32_t> buckets;  // [node]: num_buckets of its street (0: not a decision node)
  size_t size = 0;
  size_t entry(uint32_t n, uint32_t k, int a) const { return base[n] + size_t(k) * actions[n] + size_t(a); }
};

// A solver's side of bucket-tied training (Solver::tied_access()). Called by TiedTrainer, between iterate
// calls, on one thread; the solver's own iteration counter does not move.
class TiedAccess {
 public:
  virtual ~TiedAccess() = default;
  // Throws std::logic_error if the solver cannot train bucket-tied (isomorphism, chance sampling, node locks,
  // browse-only).
  virtual void check() const = 0;
  // Regret rows of player q at every decision instance (n, b): row[a][h] = float(R[t.entry(n, k, a)]), k the
  // bucket of hand h on b; hands without a bucket get 0.
  virtual void expand(int q, const TiedTables& t, const double* R, const TiedBuckets& ids) = 0;
  // One training traversal of p with every DCFR factor 0: p's regret rows then hold cfv_a - cfv.
  virtual void traverse(int p) = 0;
  // acc[t.entry(n, k, a)] += weight x the sum over boards b and hands h in bucket k of p's regret row (n, b),
  // for every decision node n of p (f64; the order is fixed, so the result does not depend on threads).
  virtual void contract(int p, const TiedTables& t, const TiedBuckets& ids, double weight, double* acc) = 0;
  // The cumulative-strategy rows of every decision instance of both players from C (rows are renormalized
  // when read; hands without a bucket: uniform), so best_response_values() / exploitability() evaluate the
  // abstract average profile in the real game.
  virtual void write_average(const TiedTables& t, const double* C, const TiedBuckets& ids) = 0;
  // MC11c coupling (docs/design/mc11c.md §10.2): the reach player q starts every traversal with at the root (the
  // solver's initial weights as the root reach; num_hands(q) floats, >= 0). The solver's normalization
  // (num_combinations) and payoffs stay those of its construction, so the root values of the other player are
  // the cfvs against this reach in the constructed units. Default: throws std::logic_error.
  virtual void set_root_reach(int q, std::span<const float> w);
  // p's root counterfactual values of the last traversal of p (num_hands(p) floats, the engine's units: opponent
  // reach and chance from the root, payoffs / num_combinations, relative to half the starting pot). Valid until
  // the next traversal. Default: throws std::logic_error.
  virtual std::span<const float> root_cfv(int p) const;
};

enum class TiedAverageMode : uint8_t {
  kLegacyUnweighted,  // MC11b default: C = keep ? C * gamma_t + sigma : sigma (honors dcfr.reset_at_powers_of_4)
  kLinear,            // Non-restarted linear: C += (t + 1) * sigma
  kDcfrWeighted,      // Non-restarted DCFR gamma-weighted: C += (t + 1)^dcfr.gamma * sigma
  kReachWeighted,     // Non-restarted own-reach x (t + 1)^dcfr.gamma: C += (t + 1)^gamma * own_reach(n,k) * sigma
};

struct TiedOptions {
  DcfrParams dcfr;
  TiedAverageMode average_mode = TiedAverageMode::kLegacyUnweighted;  // preserves 100% bitwise MC11b compat
  // Flops trained per iteration: 0 (default) = every flop (full width over the flops); m > 0 = m flops drawn
  // in proportion to their weights, with replacement (a flop drawn twice counts twice), each at full width.
  int flops_per_iteration = 0;
  uint64_t seed = 1;  // the flop draw (counter-based: (seed, iteration))
  // Flop engines kept built at once (0 = all, built at construction). Fewer: built when needed and the least
  // recently used one released (its rows are scratch, so nothing is lost; the time counts as build_s).
  // Evaluation (exploitability) of a member that is not built borrows the least recently used engine's slot
  // and rebuilds that engine afterwards: training's residency and stats are left as they were (the evaluation's
  // builds count as eval_builds / eval_build_s), and no more than `resident` engines exist at once.
  int resident = 0;
  // Threads of the trainer's own pool (the apply step); <= 0: the hardware threads. The engines' threads are
  // their own options' (the factory's). Results do not depend on either.
  int num_threads = 0;
};

// Timings of the training (seconds, wall clock of the calling thread).
//   flop_traversals  flop-iterations: one per flop trained in an iteration (both players' traversals of it count
//                    one, as an exact engine's iteration of one flop; a flop drawn twice in one iteration is
//                    trained once, with weight 2/m, and counts one; counted on player 0's pass, so a member the
//                    hooks skip for player 0 does not count);
//   builds, build_s  engine builds of the construction and the training (resident cap);
//   eval_builds, eval_build_s  engine builds of exploitability() / member_exploitability() under a resident
//                    cap (not part of the training).
struct TiedStats {
  double build_s = 0, expand_s = 0, traverse_s = 0, contract_s = 0, apply_s = 0, eval_build_s = 0;
  uint64_t flop_traversals = 0, builds = 0, eval_builds = 0;
};

// Bucket-tied DCFR over one or several flop-root (or turn- / river-root) spots that share one ActionTree:
// a chance root over `members` spots with probabilities `weights` (normalized here). Each member's engine
// comes from `make(member)` (a CpuSolver or HybridSolver of that spot, built over `tree`), its buckets from
// `fn`. The game's exploitability is the weighted sum of the members' exact exploitabilities.
class TiedTrainer {
 public:
  using Factory = std::function<std::unique_ptr<Solver>(int member)>;
  // MC11c coupling: called around each member's traversal in train_player(). `skip(member)`, if set, is asked
  // first: true skips the member this half-iteration without acquiring its engine (no build under a resident
  // cap); `before(member, access)` may set the root reach (TiedAccess::set_root_reach) and returns false to skip
  // the member (its regrets would be 0: an opponent root reach of 0); `after(member, weight, access)` reads the
  // root values (TiedAccess::root_cfv), weight = the member's weight in this iteration's update (w_f, or c / m
  // when sampling). Skipped members do not count in TiedStats::flop_traversals.
  struct Hooks {
    std::function<bool(int member)> skip;
    std::function<bool(int member, TiedAccess& access)> before;
    std::function<void(int member, double weight, TiedAccess& access)> after;
    // Optional (for kReachWeighted): returns player p's own root reach (num_hands(p) floats) for member `member`.
    // If unset or returning an empty span, falls back to member.solver->initial_weights(p).
    std::function<std::span<const float>(int member, int player)> own_root_reach;
  };
  // Throws std::invalid_argument on bad arguments and std::logic_error if a solver cannot train tied.
  TiedTrainer(const ActionTree& tree, std::vector<double> weights, Factory make,
              std::array<uint32_t, kNumStreets> num_buckets, TiedBucketFn fn, TiedOptions opts = {});
  // With precomputed bucket ids per member (identity_tied_buckets for the tests).
  TiedTrainer(const ActionTree& tree, std::vector<double> weights, Factory make,
              std::array<uint32_t, kNumStreets> num_buckets, std::vector<TiedBuckets> ids, TiedOptions opts = {});
  ~TiedTrainer();
  TiedTrainer(const TiedTrainer&) = delete;
  TiedTrainer& operator=(const TiedTrainer&) = delete;

  void iterate(int n = 1);
  // One iteration in three calls, for a caller that couples the members to an outer game (MC11c's full-width
  // blueprint trainer): begin_iteration() (discount factors, the flop draw), train_player(p, hooks) for p = 0 and
  // 1 in any order (expand, hooks.before, traverse p, hooks.after, contract, for every drawn member; then p's
  // tied DCFR update), end_iteration(). iterate() is begin, train_player(0), train_player(1), end with no hooks.
  void begin_iteration();
  void train_player(int p, const Hooks& hooks);
  void end_iteration();
  // The traversals of p without an update (values of the current profile, for the coupled game's evaluation):
  // every member with a positive weight, in member order: expand, hooks.before, traverse p, hooks.after (weight
  // = the member's normalized weight). The tables do not change; outside an iteration only.
  void evaluate_player(int p, const Hooks& hooks);
  uint32_t iterations() const;
  int num_members() const;
  double weight(int member) const;  // normalized

  // Exploitability of the abstract average profile in the real game, in chips (weighted over the members;
  // each member's Solver::exploitability, the engine's exact best response).
  double exploitability();
  double exploitability_pct();  // 100 x exploitability / starting pot
  std::vector<double> member_exploitability();  // chips, per member (unweighted)

  // Tables (TiedTables layout): regrets, cumulative strategy.
  const TiedTables& tables() const;
  const std::vector<double>& regrets() const;
  const std::vector<double>& cumulative() const;
  // The average strategy of bucket k at decision node n (num_actions floats, normalized; uniform if empty).
  std::vector<double> average_strategy(uint32_t node, uint32_t bucket) const;
  // Members drawn in each iteration so far (flop sampling; empty at full width), for tests.
  const std::vector<int>& last_draw() const;

  const TiedStats& stats() const;
  // Host bytes: the tables, the bucket ids and the resident engines' memory_bytes().
  size_t memory_bytes() const;
  // The member's engine, built if needed (tests; a build counts as a training build and may release another).
  Solver& solver(int member);
  // Threads of the trainer's apply pool (TiedOptions::num_threads resolved).
  int num_threads() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs
