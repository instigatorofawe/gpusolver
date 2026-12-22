// cpu: the multithreaded CPU backend (M4). Same semantics as RefSolver (postflop-solver's DCFR, best
// response, exploitability, root values; docs/design/m3.md §2) in f32, organized for throughput:
// docs/design/m4.md.
//
// * Flop and turn nodes ("upper" streets) are processed level-synchronously (one ThreadPool team level per
//   tree depth, items = (node, board)), with their reach / cfv rows in the TreeLayout arena.
// * The river is processed by tasks (turn board, river subtree batch[, river segment]): each task walks the
//   river boards below its turn card in order and runs the batch's river subtrees level by level per board
//   (regret matching and reach top-down, all showdowns with showdown_scan<8> (<16> at 16-float SIMD) and all
//   folds with fold_scan<16>, lanes across the batch's terminals of that board, then bottom-up). River rows live in a
//   per-thread workspace (LayoutOptions::river_scratch = false), so they stay cache resident; the subtree
//   roots' values are summed into the turn chance nodes in f64, in board order.
// * Results do not depend on the thread count: every (node, board) is computed by one thread with a fixed
//   operation order, and every sum over boards runs in a fixed order.
// * iterate() and best_response_values() do not allocate.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs {

// Public chance sampling (PCS; Johanson, Bard, Lanctot, Gibson & Bowling 2012, "Efficient Nash Equilibrium
// Approximation through Monte Carlo Counterfactual Regret Minimization", AAMAS; docs/design/mc15a.md).
// Each training iteration draws the public chance outcomes once, for both players' traversals: `turn_cards`
// turn boards (flop roots) out of all of them, and below each drawn turn board `river_cards` river boards
// (flop and turn roots), uniformly without replacement, from a stream keyed by (seed, iteration). The
// traversals then run the engine's full per-hand vector update on the drawn boards only. A chance node sums
// its drawn children times n / k (n outcomes, k drawn): an unbiased estimate of its full-width value, so the
// regrets of every node above it get unbiased updates, and the drawn instances get their exact update for
// that board. Instances not drawn are not touched; when an instance is trained again, the DCFR discounts of
// the iterations it missed are applied first (one product per instance, folded into that iteration's
// factors), so its regrets carry the same per-iteration weights as in a full-width run whose regret updates
// on the missed iterations were zero; its cumulative strategy gains the current strategy on the drawn
// iterations only (stochastically weighted averaging; full width adds it every iteration). The river work
// of the drawn turns is split into segments as in the full-width plan (to as many river tasks as the drawn
// boards allow, up to the full-width plan's target). Evaluation (best responses, values) is always full
// width. When nothing is sampled (both counts 0, or k >= n at every chance node of the spot, e.g. turn_cards
// alone on a turn root) the solver is the full-width engine, bit for bit. Requires use_isomorphism = false. A
// river root has no chance node: sampling changes nothing.
struct ChanceSampling {
  int turn_cards = 0;   // turn boards per iteration (flop roots); 0 = all
  int river_cards = 0;  // river boards per drawn turn board (flop and turn roots); 0 = all
  uint64_t seed = 1;
  // Tests only: run the sampling path even when it draws every outcome (it then reproduces the full-width
  // iterates bit for bit).
  bool exhaustive_path = false;
  bool enabled() const { return turn_cards > 0 || river_cards > 0; }
};

struct CpuSolverOptions {
  bool use_isomorphism = false;  // suit isomorphism at chance nodes (M1 / isomorphic_outcomes)
  DcfrParams dcfr;
  // Pool participants including the caller; <= 0: default_thread_count() (all cores). Capped by the widest
  // parallel level of the spot (e.g. 1 for a river root with one river batch); num_threads() reports the
  // effective count.
  int num_threads = 0;
  ThreadQos qos = ThreadQos::kUserInteractive;  // pool workers (the caller's QoS is not changed)
  // River subtree batches: river subtrees (one per turn chance node) are grouped into batches of about this
  // many nodes (rows of the per-thread workspace); 0 = default (256). Bigger batches fill the terminal
  // kernels' lanes better, smaller ones keep the workspace in L2 and make more tasks.
  int batch_rows = 0;
  // River boards below one turn board are split into this many segments, each its own task, with per-segment
  // f64 partial sums reduced in a fixed order (more parallelism for turn-root spots). 0 = automatic (enough
  // tasks for 12+ threads); the choice never depends on the thread count, so results do not either.
  int river_segments = 0;
  // SIMD width of the node and terminal kernels in floats: 4, 8 or 16; 0 = the build's default
  // (default_simd_width(), terminal_eval.hpp: chosen from the compile target, docs/design/multiplatform.md
  // §11.2). Any width compiles and runs on every target (wider vectors are split into the target's
  // registers). Every lane does the same operations at every width, so the results are bitwise identical
  // across widths; only the speed differs.
  int simd_width = 0;
  // Browse-only (gs.sol/2 loads, gui.md §3.7): no regret region (LayoutOptions::alias_regrets), so the arena
  // holds the cumulative strategies and scratch only. Average strategies, set_average_strategy, best responses,
  // current / root values and average_cfv work as usual; iterate() and current_strategy() throw
  // std::logic_error (they need regrets).
  bool browse_only = false;
  // Iterations t < average_start do not store the average strategy (0 = off, the default). It must be an
  // iteration at which DCFR restarts the average (valid_average_start: 1, 4, 16, 64, ...), so the state after
  // iteration average_start is bitwise the same as without it, while the earlier iterations move 40% fewer
  // bytes of strategy state. Until iteration average_start has run there is no average strategy: everything
  // that reads it (exploitability, values, average_strategy) throws std::logic_error. Not with public chance
  // sampling or bucket-tied training.
  uint32_t average_start = 0;
  // Average updates in pairs: an even iteration t also adds iteration t + 1's strategy (already fixed by the
  // regrets it writes), and iteration t + 1 leaves the cumulative strategies alone, which halves their
  // traffic. After an even number of iterations the state is bitwise the same as without it. After an odd
  // number the regrets are, and the average strategy is one iterate ahead (average_ahead()): a valid average,
  // whose exploitability is computed as usual. Not with public chance sampling or bucket-tied training.
  bool pair_average = false;
  // Stores the average strategy normalized in 16 bits without the last action's row
  // (LayoutOptions::compact_average): a third of the f32 bytes, so less memory and less traffic. Regrets and
  // the iterates are bitwise the same as without it; the average differs by rounding (about 1e-5 per
  // frequency and update). set_average_strategy and unlocked rows of set_locks take the weight of the
  // iterations run so far. No gs.sol state saves; not browse-only, not with public chance sampling or
  // bucket-tied training.
  bool compact_average = false;
  // River boards keep rows only for the hands that fit the board, and one row entry for hands that a suit
  // swap of the board makes equivalent (only with use_isomorphism): fewer bytes per traversal, and shorter
  // loops. Without the merging, every remaining hand's values are bitwise the same; merged hands agree up to
  // rounding. No locks, no set_average_strategy on the river, no gs.sol state saves; not browse-only, not
  // with public chance sampling or bucket-tied training.
  bool compact_river = false;
  // Stores the regrets as 16-bit floats, scaled by a power of two per node: half the regret bytes, so less
  // memory and less traffic. The iterates differ from f32 by rounding (relative 2^-11 per update). No locks,
  // no gs.sol state saves; not browse-only, not with public chance sampling or bucket-tied training.
  bool half_regrets = false;
  // Public chance sampling of training iterations (MC15a); default off (full width).
  ChanceSampling sampling;
};

class CpuSolver final : public Solver {
 public:
  // Same arguments as RefSolver. Throws std::invalid_argument on inconsistent inputs.
  CpuSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
            CpuSolverOptions opts = {});
  CpuSolver(ActionTree&&, std::vector<Card>, std::array<PrivateHands, 2>, CpuSolverOptions = {}) = delete;
  ~CpuSolver() override;

  const char* backend() const override { return "cpu"; }
  int num_threads() const override;

  void iterate(int n = 1) override;
  uint32_t iterations() const override;

  std::array<double, 2> best_response_values() override;
  std::array<double, 2> current_values() override;
  RootValues root_values() override;
  void set_num_threads(int n) override;
  void set_qos(ThreadQos qos) override;
  bool average_cfv(int player, const CfvSink& sink) override;

  const ActionTree& tree() const override;
  const TreeLayout& layout() const override;
  const std::vector<Hole>& hands(int p) const override;
  const std::vector<float>& initial_weights(int p) const override;
  double num_combinations() const override;

  using Solver::average_strategy;
  void average_strategy(NodeRef at, float* out) const override;
  void current_strategy(NodeRef at, float* out) const override;
  void set_average_strategy(NodeRef at, const float* strategy) override;
  void set_locks(const std::vector<NodeLock>& locks) override;  // Solver::set_locks (E10)
  size_t locked_rows() const override;
  TiedAccess* tied_access() override;  // bucket-tied training (gpusolver/solver_tied.hpp)

  size_t arena_bytes() const override;
  size_t memory_bytes() const override;

  // ---- Solver state (gs.sol/2 Full saves and continuing them, E7b) ----
  // The whole training state is the arena's kRegret and kCumStrategy regions (layout() offsets, f32 rows) plus
  // the iteration counter: write both regions through state_arena(), then set_iterations(t), and the next
  // iterate() continues bitwise as if the solve had never stopped (scratch rows are rewritten by every
  // traversal before they are read). Not for a browse-only solver (throws std::logic_error).
  Arena& state_arena();
  void set_iterations(uint32_t t);
  // With pair_average, after an odd number of iterations: the average already includes the next iteration's
  // strategy. A caller that stores such a state must restore this too: set_iterations(t), then
  // set_average_ahead(true).
  bool average_ahead() const;
  void set_average_ahead(bool ahead);
  // Public chance sampling over several solvers that share one iteration counter (bench/pcs_multiflop's global
  // flop time, MC15b): moves the counter forward to t (no-op if t <= iterations so far) as if the iterations
  // in between had run without drawing any of this solver's boards, so the catch-up discounts of the next
  // draw include them (unlike set_iterations, which counts the state as trained through t - 1). Full width:
  // the counter only.
  void advance_iterations(uint32_t t);
  bool browse_only() const;

  // ---- Introspection (tests, benchmarks) ----
  const Arena& arena() const;  // regrets and cumulative strategy as laid out by layout()
  int num_river_batches() const;
  int river_segments() const;
  int num_river_tasks() const;
  // Average length of a river row (hands plus padding) over the unique river boards and both players.
  double river_row_length() const;
  int simd_width() const;  // effective (resolved) CpuSolverOptions::simd_width

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs
