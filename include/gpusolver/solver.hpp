// Backend interface shared by every solver (PLAN §4.3a): RefSolver (`ref`, M3), CpuSolver (`cpu`, M4) and
// the hybrid backend (M6). All backends use postflop-solver's semantics (docs/design/m3.md §2) and the
// TreeLayout arena for regrets and cumulative strategy, so strategies, best responses and root values are
// comparable across backends node by node.
//
// Units: chips. A terminal pays (starting_pot / 2 + commit) / N per unit of joint reach, where
// N = sum of w_oop(i) * w_ip(j) over non-conflicting hand pairs (pfs num_combinations).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs {

class TiedAccess;  // gpusolver/solver_tied.hpp

// DCFR discounting (Brown & Sandholm 2019) as parameterized by postflop-solver. With t the 0-based
// iteration about to run and t_a = max(t - 1, 0):
//   positive regrets *= t_a^alpha / (t_a^alpha + 1),  negative regrets *= t_a^beta / (t_a^beta + 1),
//   cumulative strategy *= (t_g / (t_g + 1))^gamma, t_g = t - (largest power of 4 <= t) if
//   reset_at_powers_of_4 (pfs: the average restarts at t = 0, 1, 4, 16, 64, ...), else t_g = t.
// Defaults are postflop-solver's: alpha 1.5, beta 0 (a constant 1/2), gamma 3, reset on.
struct DcfrParams {
  double alpha = 1.5;
  double beta = 0.0;
  double gamma = 3.0;
  bool reset_at_powers_of_4 = true;
};
struct DiscountFactors {
  float alpha = 0, beta = 0, gamma = 0;
  // What the traversal does with the cumulative strategies: one update (cum = cum * gamma + sigma); nothing
  // (they are neither read nor written: before CpuSolverOptions::average_start, and the second iteration of a
  // pair); or this iteration's update and the next one's together (CpuSolverOptions::pair_average): sigma of
  // iteration t + 1 follows from the regrets this traversal writes, so cum = (cum * gamma + sigma_t) *
  // gamma_next + sigma_t+1.
  enum class Average : uint32_t { kOne, kSkip, kPair };
  Average average = Average::kOne;
  float gamma_next = 0;  // kPair: gamma of iteration t + 1
  // compact_average, in units of 1 / 65535: average = average * keep + sigma_t * add + sigma_{t+1} *
  // add_next.
  float keep = 0, add = 0, add_next = 0;
};
DiscountFactors discount_factors(const DcfrParams& p, uint32_t iteration);
// Whether average_start = t is allowed: 0 (off), or an iteration t >= 1 whose gamma factor is 0 (with
// reset_at_powers_of_4: 1, 4, 16, 64, ...), so that nothing accumulated before t can reach the average.
bool valid_average_start(const DcfrParams& p, uint32_t t);
// Total weight of the average strategy after iterations 0 .. t - 1 (1 for the last one, discounted by gamma).
double average_weight(const DcfrParams& p, uint32_t t);

// A decision (or any) node instance: template node id and board index on that node's street.
struct NodeRef {
  uint32_t node = 0;
  int board = 0;
  bool operator==(const NodeRef&) const = default;
};

// Root values with postflop-solver's normalization (PostFlopGame::expected_values / equity after
// cache_normalized_weights at the root, and compute_average(ev, normalized_weights)).
struct RootValues {
  std::array<std::vector<float>, 2> ev;      // per hand, chips (0 for hands with no compatible opponent hand)
  std::array<std::vector<float>, 2> equity;  // per hand, in [0, 1] (0 for hands with no compatible hand)
  std::array<double, 2> game_value{};        // weighted average EV per player; sums to the starting pot
                                             // (with rake: the starting pot minus the expected rake)
};

class Solver {
 public:
  virtual ~Solver() = default;
  Solver() = default;
  Solver(const Solver&) = delete;
  Solver& operator=(const Solver&) = delete;

  virtual const char* backend() const = 0;  // "ref", "cpu", "hybrid"
  virtual int num_threads() const { return 1; }

  // ---- Solving ----
  virtual void iterate(int n = 1) = 0;  // n DCFR iterations (both players, alternating)
  virtual uint32_t iterations() const = 0;

  // ---- Evaluation of the current average strategy profile ----
  // Best-response value of each player against the other's average strategy (pfs compute_mes_ev: the
  // sum over hands of initial weight x best-response cfv; chips, relative to half the starting pot).
  virtual std::array<double, 2> best_response_values() = 0;
  // Value of each player when both play their average strategies (pfs compute_current_ev: the sum over hands
  // of initial weight x cfv; chips, relative to half the starting pot). Sums to 0 without rake and to minus
  // the expected rake with rake. One average-strategy traversal per player; does not allocate.
  virtual std::array<double, 2> current_values() = 0;
  // pfs compute_exploitability, in chips: (br[0] + br[1]) / 2 without rake; with rake (TreeConfig::raked())
  // ((br[0] - cur[0]) + (br[1] - cur[1])) / 2 with cur = current_values(), the mean best-response gain (the
  // raked game is not zero-sum, so the unraked form would subtract the expected rake).
  double exploitability();
  // 100 x exploitability / starting pot (profile_flop's "% pot").
  double exploitability_pct();
  // Per-hand EVs and equities at the root and the game value (allocates; not for hot loops).
  virtual RootValues root_values() = 0;

  // ---- Spot ----
  virtual const ActionTree& tree() const = 0;
  virtual const TreeLayout& layout() const = 0;
  virtual const std::vector<Hole>& hands(int p) const = 0;  // the solver's hand order everywhere
  virtual const std::vector<float>& initial_weights(int p) const = 0;
  virtual double num_combinations() const = 0;
  int num_hands(int p) const { return int(hands(p).size()); }

  // ---- Strategies ----
  // Average strategy at a decision node instance: num_actions x num_hands(actor) floats, action-major
  // (all hands for action 0, then action 1, ...). Hands blocked by the instance's board get arbitrary
  // values (pfs strategy() semantics).
  virtual void average_strategy(NodeRef at, float* out) const = 0;
  std::vector<float> average_strategy(NodeRef at) const;
  // Current (regret-matching) strategy, same layout.
  virtual void current_strategy(NodeRef at, float* out) const = 0;
  // Replaces the average strategy at `at` by an externally supplied one (same layout; rows are
  // renormalized when read, like a cumulative strategy). Use it to load another solver's strategy profile,
  // then call exploitability() / best_response_values() / root_values() to evaluate that profile. Values for
  // hands blocked by the instance's board are ignored (replaced by uniform), so they may be arbitrary.
  // Continuing to iterate() afterwards treats the supplied profile as the cumulative strategy.
  virtual void set_average_strategy(NodeRef at, const float* strategy) = 0;

  // ---- Memory ----
  virtual size_t arena_bytes() const = 0;   // the TreeLayout arena (regrets, cumulative strategy, scratch)
  virtual size_t memory_bytes() const = 0;  // arena plus every other per-solve buffer of note

  // ---- Navigation (shared by all backends; depends only on tree() and layout()) ----
  // Path syntax (shared with the .pfsref format): action tokens from the root joined by '/', root "-";
  // tokens F, X, C, B<amt>, R<amt>, A<amt> (street "bet-to" amounts) and D<card> for a dealt card.
  // Returns nullopt for an unknown path or a card that is not instantiated (isomorphic or blocked).
  std::optional<NodeRef> find(std::string_view path) const;
  std::string path(NodeRef at) const;
  std::vector<std::string> action_tokens(uint32_t node) const;  // decision node: one token per action
  // Every decision node instance, in node-id then board order.
  std::vector<NodeRef> decision_instances() const;

  // ---- Runtime configuration (GUI performance profiles, docs/design/gui.md §3.6). Call between iterate()
  // calls; results never depend on either setting. Defaults: no-op (single-threaded backends).
  // Pool participants including the caller (<= 0: default_thread_count()), capped like the constructor option.
  virtual void set_num_threads(int n) {}
  // QoS class of the pool's own threads (the caller's QoS is not changed; ThreadPool::set_qos).
  virtual void set_qos(ThreadQos qos) {}

  // ---- Values under the average profile (E2; node_values.hpp builds on this) ----
  // Counterfactual values of `player` at every flop / turn node instance under the current average strategy
  // profile: one evaluation traversal (about half an iteration of work). Calls sink(instance, cfv) once per
  // flop / turn node instance (decision, chance and terminal nodes), on the calling thread, in no particular
  // order; `cfv` holds num_hands(player) floats in the engine's units (opponent reach including the chance
  // factors from the root, payoffs divided by num_combinations()) and is valid only during the call.
  // Returns false (and calls nothing) if the backend has no such traversal; callers then use a generic
  // evaluator. Overwrites the backend's scratch rows, like root_values().
  using CfvSink = std::function<void(NodeRef at, const float* cfv)>;
  virtual bool average_cfv(int player, const CfvSink& sink) { return false; }

  // ---- Node locking (E10; docs/design/v02_e10.md) ----
  // A locked row (decision node instance, hand of its actor) plays a fixed strategy. set_locks() writes the
  // lock into the row's regrets and cumulative strategy, and every training traversal of the actor rewrites
  // them afterwards (regret fix-up, research_engine_api.md §2.8), so the current and the average strategy of
  // the row stay exactly the lock through any number of iterations while every other row trains against it:
  // CFR in the constrained game. Best responses respect the locks: a best-responding player plays its own
  // locked rows as locked (and maximizes elsewhere), so best_response_values() and exploitability() measure the
  // constrained game and reach 0 at its equilibrium; without locks nothing changes.
  struct NodeLock {
    NodeRef at;                    // a decision node instance
    std::vector<float> strategy;   // num_actions x num_hands(actor), action-major (as average_strategy)
    std::vector<uint8_t> hands;    // num_hands(actor) flags, nonzero = affected; empty = every hand
    // E10b: true (default) locks the row across iterations (regret fix-up + constrained best response);
    // false writes the strategy into the node once (normalized cumulative strategy + CFV-scaled regrets so
    // current_strategy() matches immediately and training evolves freely from it) without locking.
    bool locked = true;
  };
  // Replaces the whole lock set (an empty list clears it). Locked rows are renormalized (x_a / sum_a x_a, summed
  // in action order); hands blocked by the instance's board are ignored; when two locks name the same instance,
  // the later one wins for the hands both lock. Rows that are no longer locked keep the last locked values as
  // the start of their training. Throws std::invalid_argument (not a decision instance, wrong sizes, a locked
  // row with a negative or non-finite entry or a zero sum), std::logic_error on a backend that cannot lock
  // (the default; browse-only solvers) and std::bad_alloc when the memory for the lock set is not available
  // (host, or a device's copies: HybridSolver). A refused set, whatever the exception, changes nothing: the
  // previous locks stay in effect. Between iterate() calls.
  virtual void set_locks(const std::vector<NodeLock>& locks);
  void clear_locks() { set_locks({}); }
  // Locked (instance, hand) rows of the current lock set.
  virtual size_t locked_rows() const { return 0; }

  // ---- Bucket-tied training (T0, MC11b; gpusolver/solver_tied.hpp) ----
  // The solver's side of TiedTrainer, or null if the backend has none (RefSolver).
  virtual TiedAccess* tied_access() { return nullptr; }
};

}  // namespace gs
