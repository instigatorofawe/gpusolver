// cpu_ref: the reference CPU solver (M3). Discounted CFR with alternating updates, best response,
// exploitability, root EVs / equities, all with postflop-solver's semantics (docs/design/m3.md has the
// formulas and the source of each rule).
//
// Storage is TreeLayout's arena: regrets and cumulative strategy in kRegret / kCumStrategy, and every
// reach / counterfactual-value vector in the node's kScratch rows (the same rows M4/M6 use). The traversal
// is a recursive depth-first walk over (template node, board instance); one first-chance chunk is in flight
// at a time, so the scratch ring can be 1 (default: chunk_size 1, scratch_ring 1). Everything is allocated
// in the constructor; iterate(), exploitability() and best_response_values() do not allocate.
//
// Units: chips. Values follow postflop-solver: a terminal pays (starting_pot / 2 + commit) / N per unit of
// joint reach, where N = sum of w_oop(i) * w_ip(j) over non-conflicting hand pairs (pfs num_combinations),
// and chance nodes scale the opponent reach by 1 / (52 - board cards - 4).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs {

namespace detail {
struct SpotData;
class LockTable;
}

struct RefSolverOptions {
  bool use_isomorphism = false;  // suit isomorphism at chance nodes (M1 / isomorphic_outcomes)
  DcfrParams dcfr;
  // Layout of the scratch rows. The depth-first walk finishes one first-chance board (turn card of a flop
  // solve) before starting the next, so chunks of 1 with a ring of 1 are safe and keep scratch small.
  // 0 / 0 gives every (node, board) its own rows (useful for inspecting values after a traversal).
  int chunk_size = 1;
  int scratch_ring = 1;
  // River terminals: false = the f32 prefix-scan kernels (showdown_scan / fold_scan, the M4/M6 path);
  // true = f64 sweeps written to round exactly like postflop-solver's evaluator (same hand orders, sums and
  // association). A validation mode: it shows that remaining differences to pfs are floating-point noise.
  bool f64_terminals = false;
};

// The reference backend (`ref`): implements gs::Solver (solver.hpp has the API documentation).
class RefSolver final : public Solver {
 public:
  // `tree` must outlive the solver. `board`: the initial street's cards (3, 4 or 5). `hands[p]`: player
  // p's private hands and initial weights, e.g. private_hands(range, mask_of(board)) (hand order is the
  // solver's hand order everywhere below). Throws std::invalid_argument on inconsistent inputs.
  RefSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
            RefSolverOptions opts = {});
  RefSolver(ActionTree&&, std::vector<Card>, std::array<PrivateHands, 2>, RefSolverOptions = {}) = delete;
  ~RefSolver() override;

  const char* backend() const override { return "ref"; }

  // ---- Solving ----
  void iterate(int n = 1) override;  // n DCFR iterations (both players, alternating)
  uint32_t iterations() const override { return iteration_; }

  // ---- Evaluation of the current average strategy profile ----
  std::array<double, 2> best_response_values() override;
  std::array<double, 2> current_values() override;
  RootValues root_values() override;

  // ---- Spot ----
  const ActionTree& tree() const override { return *tree_; }
  const TreeLayout& layout() const override { return layout_; }
  const std::vector<Hole>& hands(int p) const override;
  const std::vector<float>& initial_weights(int p) const override;
  double num_combinations() const override;

  // ---- Strategies ----
  using Solver::average_strategy;
  void average_strategy(NodeRef at, float* out) const override;
  void current_strategy(NodeRef at, float* out) const override;
  void set_average_strategy(NodeRef at, const float* strategy) override;
  void set_locks(const std::vector<NodeLock>& locks) override;  // Solver::set_locks (E10)
  size_t locked_rows() const override;

  size_t arena_bytes() const override { return arena_.size(); }
  const Arena& arena() const { return arena_; }  // regrets and cumulative strategy (tests)
  size_t memory_bytes() const override;

 private:
  enum class Mode { kTrain, kAverage, kBestResponse };
  template <Mode M>
  void walk(uint32_t node, int board, int trav);
  template <Mode M>
  void decision(uint32_t node, int board, int trav);
  template <Mode M>
  void chance(uint32_t node, int board, int trav);
  void terminal(uint32_t node, int board, int trav);
  void showdown_f64(int trav, int unique_board, const float* reach, double amount_win, float* out);
  void run(Mode m, int trav);  // root traversal; leaves the root cfv in root_cfv_[trav]

  // Strategy of `actor` at (node, board) into sigma_ (num_actions rows of strategy_stride floats).
  void regret_matching(uint32_t node, int board, float* sigma) const;
  void normalized_average(uint32_t node, int board, float* sigma) const;

  float* scratch(size_t byte_offset) { return arena_.at<float>(byte_offset); }

  const ActionTree* tree_;
  RefSolverOptions opts_;
  std::vector<Card> root_board_;
  std::unique_ptr<detail::SpotData> spot_;  // hands, weights, card masks, N, payoffs
  TreeLayout layout_;
  Arena arena_;
  std::vector<RiverTerminalIndex> river_index_;  // [traverser], over layout_.unique_river_boards()
  HandPermutations perms_;

  // Preallocated scratch (iterate / exploitability never allocate).
  std::vector<float> sigma_;                    // kMaxActions x stride
  std::vector<double> chance_acc_;              // (max depth + 1) x stride
  std::vector<float> stage_;                    // stride
  std::array<std::vector<float>, 2> root_cfv_;  // [p][hand]
  DiscountFactors df_;
  uint32_t iteration_ = 0;

  std::array<std::vector<float>, 2> equity_;  // lazily computed (weights only)
  std::unique_ptr<detail::LockTable> locks_;  // node locking (E10); never null
};

}  // namespace gs
