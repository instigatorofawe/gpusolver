// The training side of nlhe_mccfr (MC6): the NLHE preflop game, MC4's trainer and the thread pool behind one
// non-template interface, plus the sampled value estimators over any class-level profile.
//
// Kept in the library gpusolver_mccfr (cmake/GpusolverMccfr.cmake) with everything that instantiates the
// trainer: gs_mccfr turns floating-point contraction off in every target that links it, so the heads-up
// engine's targets never do.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr::nlhe {

// A class-level profile in the layout of mccfr.md §5 / pushfold.hpp: decision d (PreflopTree::decision_nodes
// order) with k actions, class c: profile[169 * action_offset(d) + c * k + a].
using Profile = std::vector<double>;

// MC10: the average strategy at the blueprint's postflop decisions, per (public node, bucket): the trainer's
// averages (Engine::postflop_policy) or a loaded file's (blueprint_solution.hpp).
class PostflopPolicy {
 public:
  virtual ~PostflopPolicy() = default;
  // out = the node's k action probabilities (sum 1) for the bucket.
  virtual void row(uint32_t node, uint32_t bucket, double* out) const = 0;
};

// A strategy over the whole public tree: the class profile preflop, the bucket rows postflop (null without
// postflop).
struct Policy {
  std::span<const double> preflop;
  const PostflopPolicy* postflop = nullptr;
};

class Engine {
 public:
  // The tree and the tables are owned by the engine (the game points into them). Throws std::invalid_argument
  // for options or settings the trainer or the game refuse.
  Engine(rules::PreflopTree tree, GameSettings settings, std::shared_ptr<const pushfold::ClassTables> tables,
         TrainerOptions options, int threads, ThreadQos qos = ThreadQos::kUserInitiated);
  ~Engine();
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  const rules::PreflopTree& tree() const;
  const PreflopGame& game() const;
  const TrainerOptions& options() const;
  ThreadPool& pool();

  void run_rounds(uint64_t n);
  void set_threads(int threads, ThreadQos qos = ThreadQos::kUserInitiated);  // between rounds
  int threads() const;
  uint64_t iteration() const;  // MCCFR iterations t
  uint64_t rounds() const;
  uint64_t epoch() const;
  double weight() const;
  std::vector<double> avg_pos_regret() const;  // per seat, chips per hand (mccfr.md §7 before mbb)
  uint64_t swa_multiparty_nodes() const;
  uint64_t store_bytes() const;
  uint64_t store_hash() const;
  uint64_t infoset_actions() const;

  // The average strategy as a profile (rows normalized; uniform where never reached).
  Profile average_profile() const;
  // Any decision node of the public tree (preflop: class; postflop: bucket).
  void average_strategy(int32_t node, int cls, double* out) const;
  // The trainer's postflop averages as a PostflopPolicy (valid while the engine lives; read between rounds).
  const PostflopPolicy& postflop_policy() const;
  TrainerStats stats() const;
  // Raw tables of one decision node and class (k regrets, k averages), for the blueprint writer.
  const float* regrets(uint32_t node, uint32_t cls) const;
  const double* averages(uint32_t node, uint32_t cls) const;

  // Node locking (MC18; trainer.hpp, gui_contracts.md §4.13): the trainer's locks, preflop decisions only (a
  // postflop bucket node is refused with std::invalid_argument, like anything Trainer::set_locks refuses; nothing
  // changes then). Between rounds. A checkpoint does not hold them: re-apply after restore().
  void set_locks(std::span<const InfosetLock> locks);
  uint64_t locked_infosets() const;
  bool locked(uint32_t node, uint32_t cls) const;
  // E10b's "lock": false at a preflop infoset (gui_contracts.md §4.13): writes `strategy` (k entries, >= 0, normalized
  // here) into its tables once, averages = strategy and regrets = reg_scale x strategy (reg_scale > 0), so the current
  // and the average strategy are that row at once and then evolve freely (with the inertia of about one visit).
  // Between rounds. Throws std::invalid_argument for a node or class out of range.
  void set_strategy(uint32_t node, uint32_t cls, std::span<const double> strategy, double reg_scale);

  // Checkpoint state (gs.sol/2 Full: `state` header and state/regrets, state/averages in store order).
  TrainerState state() const;
  void export_tables(std::vector<float>& regrets, std::vector<double>& averages) const;
  void restore(const TrainerState& s, std::span<const float> regrets, std::span<const double> averages);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// The default trainer options of a tree (mccfr.md §6, with MC4's pass interval): deterministic and E = T for a
// tree without flop roots, Hogwild and E = 64 T otherwise; P = 16.
TrainerOptions default_options(bool has_flop_roots);

// ---- Sampled values over a profile (true game or the game's terminal model; any seat count)

struct SampledValues {
  std::vector<double> mean, se;  // per seat, chips per hand
  int64_t deals = 0;
};
// The seats' expected utility at the root under `profile`, over `deals` deals from (seed, purpose 2: value
// passes, mccfr.md §4). Bitwise reproducible for any thread count. `pool` may be null.
SampledValues root_values(const PreflopGame& game, std::span<const double> profile, int64_t deals, uint64_t seed,
                          ThreadPool* pool);
// MC10: the same over a policy with postflop: preflop enumerated, the postflop played out by sampling each
// postflop action from the policy (unbiased).
SampledValues root_values(const PreflopGame& game, const Policy& policy, int64_t deals, uint64_t seed,
                          ThreadPool* pool);

// Counterfactual values at one node, per seat and class, in the Pio convention (chips won from the pot as it
// stands; folding 0): ev[s * 169 + c] = E[u_s + paid_s(node) | class c, the node reached], the deal weighted by
// the other seats' reach to the node; weight[s * 169 + c] > 0 where the value is known (0: unknown, ev NaN).
// At a decision, action_ev[a * 169 + c] = the actor's value of taking action a with class c (folding 0).
//
// MC19 (docs/design/mc19.md): the estimator. Below the node the value is the expectation over the policy (every
// preflop action enumerated with its probability; a heads-up showdown or equity leaf paid at the exact combo-vs-combo
// equity when ValueOptions::combo is given; EQR and class-model leaves are deterministic; multiway showdowns and
// the postflop of a blueprint on a sampled board, postflop actions sampled from the policy below a preflop node
// and enumerated below a postflop node). Above it, the deal: per target (seat, class) the other seats' hands are
// drawn in proportion to their reach to the node with true card removal (sequential importance sampling, weight
// = the product of the normalizers), from a joint pass that serves every seat at once and stratified top-ups
// per target, until every target's standard error is under ValueOptions::se_target, the deals run out or the
// time cap passes. ev_se / action_se are the estimates' standard errors (self-normalized importance sampling,
// delta method), same layout, 0 where the value is exact (a folded seat), +inf where it rests on fewer than
// ValueOptions::min_samples samples.
struct NodeValues {
  std::vector<double> ev, weight, action_ev;
  std::vector<double> ev_se, action_se;
  int64_t deals = 0;  // deals sampled (all passes)
  int classes = 169;  // 169 hand classes, or 1,326 combos at a postflop node (MC10)
  int rounds = 0;     // sampling rounds run
  bool timed_out = false;  // stopped by ValueOptions::max_seconds before every target met se_target
};
struct ValueOptions {
  int64_t max_deals = int64_t(1) << 16;  // all passes together (>= 1)
  double se_target = 0;     // chips; 0 = spend max_deals (more deals where the errors are largest)
  double max_seconds = 0;   // 0 = no time cap (then the result is the same bits for any thread count)
  // Exact heads-up showdown equity, used where it is the game's own expectation over the boards: two-seat games
  // (with more seats the folded seats' cards are dead, which the table does not model) and splits without an odd
  // chip. Ignored elsewhere; null: every showdown on the sampled board.
  const equity::HuComboTable* combo = nullptr;
  // Only the targets the backend shows: seats that have not folded, classes (combos) with reach > 0. Others
  // get NaN / weight 0 (folded seats: 0, their exact value).
  bool reached_only = false;
  // Per target before its standard error is trusted: rounds deal at least this many per target, and an error
  // from fewer (or fewer than 8) samples is reported as +inf (a value without a usable error).
  int64_t min_samples = 32;
  // Below the node, a branch played with probability under this (its whole path below the node) is walked by
  // Russian roulette (unbiased; nlhe_values.cpp eval()). 0 = every branch, always. Measured on a 6-max
  // root (mc19.md §3): 0.01 walks 15x more deals per second than 0 for the same per-deal variance.
  double roulette = 0.01;
  int max_rounds = 12;
};
// `line` = node ids from the root to the node (inclusive).
NodeValues node_values(const PreflopGame& game, std::span<const double> profile, std::span<const int32_t> line,
                       int64_t deals, uint64_t seed, ThreadPool* pool);
// MC10: any node of the public tree, `line` = public node ids from the root. At a postflop node the deals hold
// `board` (the cards dealt on the path: 3 to 5) and the values are per combo, not per class: ev[s * 1326 +
// combo], weight likewise, action_ev[a * 1326 + combo] (NodeValues::classes = 1326).
NodeValues node_values(const PreflopGame& game, const Policy& policy, std::span<const int32_t> line,
                       std::span<const Card> board, int64_t deals, uint64_t seed, ThreadPool* pool);
// MC19: with every option.
NodeValues node_values(const PreflopGame& game, const Policy& policy, std::span<const int32_t> line,
                       std::span<const Card> board, const ValueOptions& options, uint64_t seed, ThreadPool* pool);

}  // namespace gs::mccfr::nlhe
