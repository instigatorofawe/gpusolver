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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs {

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
};
DiscountFactors discount_factors(const DcfrParams& p, uint32_t iteration);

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
};

class RefSolver {
 public:
  // `tree` must outlive the solver. `board`: the initial street's cards (3, 4 or 5). `hands[p]`: player
  // p's private hands and initial weights, e.g. private_hands(range, mask_of(board)) (hand order is the
  // solver's hand order everywhere below). Throws std::invalid_argument on inconsistent inputs.
  RefSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
            RefSolverOptions opts = {});
  RefSolver(ActionTree&&, std::vector<Card>, std::array<PrivateHands, 2>, RefSolverOptions = {}) = delete;
  RefSolver(const RefSolver&) = delete;
  RefSolver& operator=(const RefSolver&) = delete;

  // ---- Solving ----
  void iterate(int n = 1);                       // n DCFR iterations (both players, alternating)
  uint32_t iterations() const { return iteration_; }

  // ---- Evaluation of the current average strategy profile ----
  // Best-response value of each player against the other's average strategy (pfs compute_mes_ev: the
  // sum over hands of initial weight x best-response cfv; chips, relative to half the starting pot).
  std::array<double, 2> best_response_values();
  // (br[0] + br[1]) / 2 in chips (pfs compute_exploitability, no rake).
  double exploitability();
  // 100 x exploitability / starting pot (profile_flop's "% pot").
  double exploitability_pct();
  // Per-hand EVs and equities at the root and the game value (allocates; not for hot loops).
  RootValues root_values();

  // ---- Strategies ----
  const ActionTree& tree() const { return *tree_; }
  const TreeLayout& layout() const { return layout_; }
  int num_hands(int p) const { return int(hands_[p].size()); }
  const std::vector<Hole>& hands(int p) const { return hands_[p]; }
  const std::vector<float>& initial_weights(int p) const { return weights_[p]; }
  double num_combinations() const { return num_combinations_; }

  // Average strategy at a decision node instance: num_actions x num_hands(actor) floats, action-major
  // (all hands for action 0, then action 1, ...). Hands blocked by the instance's board get arbitrary
  // values (pfs strategy() semantics).
  void average_strategy(NodeRef at, float* out) const;
  std::vector<float> average_strategy(NodeRef at) const;
  // Current (regret-matching) strategy, same layout.
  void current_strategy(NodeRef at, float* out) const;
  // Replaces the average strategy at `at` by an externally supplied one (same layout; rows are
  // renormalized when read, like a cumulative strategy). Use it to load another solver's strategy profile,
  // then call exploitability() / best_response_values() / root_values() to evaluate that profile. Values for
  // hands blocked by the instance's board are ignored (replaced by uniform), so they may be arbitrary.
  // Continuing to iterate() afterwards treats the supplied profile as the cumulative strategy.
  void set_average_strategy(NodeRef at, const float* strategy);

  // ---- Navigation ----
  // Path syntax (shared with the .pfsref format): action tokens from the root joined by '/', root "-";
  // tokens F, X, C, B<amt>, R<amt>, A<amt> (street "bet-to" amounts) and D<card> for a dealt card.
  // Returns nullopt for an unknown path or a card that is not instantiated (isomorphic or blocked).
  std::optional<NodeRef> find(std::string_view path) const;
  std::string path(NodeRef at) const;
  std::vector<std::string> action_tokens(uint32_t node) const;  // decision node: one token per action
  // Every decision node instance, in node-id then board order.
  std::vector<NodeRef> decision_instances() const;

 private:
  enum class Mode { kTrain, kAverage, kBestResponse };
  template <Mode M>
  void walk(uint32_t node, int board, int trav);
  template <Mode M>
  void decision(uint32_t node, int board, int trav);
  template <Mode M>
  void chance(uint32_t node, int board, int trav);
  void terminal(uint32_t node, int board, int trav);
  void fold_f64(int trav, CardMask board, const float* reach, double payoff, float* out);
  void showdown_f64(int trav, int unique_board, const float* reach, double amount_win, float* out);
  void run(Mode m, int trav);  // root traversal; leaves the root cfv in root_cfv_[trav]

  // Strategy of `actor` at (node, board) into sigma_ (num_actions rows of strategy_stride floats).
  void regret_matching(uint32_t node, int board, float* sigma) const;
  void normalized_average(uint32_t node, int board, float* sigma) const;

  float* scratch(size_t byte_offset) { return arena_.at<float>(byte_offset); }
  CardMask board_mask(Street s, int b) const;

  const ActionTree* tree_;
  RefSolverOptions opts_;
  std::vector<Card> root_board_;
  std::array<std::vector<Hole>, 2> hands_;
  std::array<std::vector<float>, 2> weights_;
  TreeLayout layout_;
  Arena arena_;
  std::vector<RiverTerminalIndex> river_index_;  // [traverser], over layout_.unique_river_boards()
  HandPermutations perms_;

  double num_combinations_ = 0;
  std::array<std::vector<double>, 2> compat_weight_;  // [p][i]: sum of compatible opponent initial weights
  std::array<std::vector<CardMask>, 2> hand_mask_;
  std::array<std::vector<int16_t>, 2> same_hand_;     // [trav][i]: opponent index of the same combo or -1
  std::array<std::vector<float>, 2> payoff_;          // [trav][node]: terminal payoff / N
  std::array<std::vector<double>, 2> payoff_d_;

  // Preallocated scratch (iterate / exploitability never allocate).
  std::vector<float> sigma_;                    // kMaxActions x stride
  std::vector<double> chance_acc_;              // (max depth + 1) x stride
  std::vector<float> stage_;                    // stride
  std::array<std::vector<float>, 2> root_cfv_;  // [p][hand]
  DiscountFactors df_;
  uint32_t iteration_ = 0;

  std::array<std::vector<float>, 2> equity_;  // lazily computed (weights only)
};

}  // namespace gs
