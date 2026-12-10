// Values at any node instance under the average strategy profile (E2; the numbers of contract C5,
// docs/design/nodeview.md §5): per-hand EV, per-action EV, equity, reach and matchups for both players.
//
// Conventions (pinned here, verified against a brute-force evaluator in tests/api/test_node_values.cpp):
//  * reach[i]: initial weight x the player's own average-strategy probabilities along the path (no chance
//    probabilities, no opponent strategy); exactly 0 for hands that conflict with the node's board.
//  * matchups[i]: sum of the opponent's reach over opponent hands compatible with hand i and the board.
//  * cfv (internal): for hand i, the sum over those opponent hands j of reach_j x E[payoff | i, j, this node],
//    payoff in chips relative to having put in half the starting pot (ActionTree::payoff), runouts uniform
//    over the cards not on the board and not in either hand; = Solver cfv x num_combinations x (cards per
//    chance node on the path from the root): the engine's per-node values with the normalization taken out.
//  * ev[i] = cfv[i] / matchups[i] + base, base = starting_pot / 2 + commit[player] at the node: the chips
//    the hand expects to win from the pot as it stands at this node, future bets and calls included, a fold
//    = 0 (Pio's EV). Bets already in the pot are part of the pot: facing a bet, the bettor's EV includes
//    getting the bet back when the opponent folds (the uncalled-bet case). Hands with matchups 0 get 0.
//  * action_ev[a][i] (the actor only): EV if hand i takes action a here and follows the average strategy
//    afterwards, same base as ev; sum_a strategy[a][i] x action_ev[a][i] = ev[i].
//  * equity[i]: showdown share against the opponent's reach at the node (card removal applied), board as
//    dealt so far, all runouts equally likely, ties half; 0 where matchups is 0.
//  * At the root ev and equity equal Solver::root_values() (up to float summation order), and range
//    averages weighted by reach x matchups (RangeValues) give RootValues::game_value.
//  * Range level: weights w[i] = reach[i] x matchups[i] (pfs normalization); both players' weights sum to the
//    same joint mass, so sum_p ev_avg[p] = the pot at the node (no rake).
//
// One profile per value field (stale reads): ev, action_ev, weight and action_weight always come from ONE
// average profile. At flop / turn instances that is the profile of the last value_pass(): the pass stores
// per instance and player the EV row and the weight row reach x matchups of that profile, so a read after
// more iterations returns exactly the pass's numbers (seat EVs still sum to the pot). reach, matchups and
// equity are always the current profile's (the UI's "strategy and reach are always current"). River
// instances are evaluated now, so all their fields are current. Use `weight` / `action_weight` (not reach x
// matchups) to average ev / action_ev.
//
// Cost model (gui.md §3.6, §4 E2): value_pass() captures the cfv of every flop / turn node instance with one
// average-profile traversal per player (Solver::average_cfv; about one iteration of work on cpu / hybrid,
// generic single-threaded evaluation otherwise), then one top-down sweep that turns the captured cfv into EV
// rows and weight rows with the pass's reach (one average_strategy per flop / turn decision instance). Flop /
// turn nodes then answer from those rows; river
// nodes are evaluated on demand for their board (a river subtree, microseconds to milliseconds) under the
// current average profile. Equity enumerates the runouts below the node with cached rank tables over every
// river board of the spot (no isomorphism), built at the first equity or river query.
//
// Not thread-safe: one caller at a time (JobCore's worker). The solver must outlive the evaluator and must not
// iterate concurrently with it.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "gpusolver/isomorphism.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/terminal_eval.hpp"

namespace gs {

struct NodeValues {
  int player = 0;
  NodeRef at;
  std::vector<float> reach;        // num_hands(player)
  std::vector<double> matchups;    // num_hands(player)
  double base = 0;                 // starting_pot / 2 + commit[player]
  std::vector<float> ev;           // num_hands(player); empty if values were not requested
  std::vector<float> weight;       // reach x matchups of the values' profile; with ev
  std::vector<float> action_ev;    // num_actions x num_hands(player), action-major; actor only, on request
  std::vector<float> action_weight;  // as action_ev: weight x strategy[a] of the values' profile
  std::vector<float> equity;       // num_hands(player); on request
};

// Range-level aggregates of one player's NodeValues: equity weighted by the current reach x matchups, ev by
// NodeValues::weight (the values' own profile).
struct RangeValues {
  double weight = 0;        // sum of reach x matchups (current)
  double value_weight = 0;  // sum of NodeValues::weight
  double combos = 0;        // sum of reach (weighted combos)
  double ev = 0, equity = 0;
};
RangeValues range_values(const NodeValues& v);

class ValueEvaluator {
 public:
  enum What : unsigned { kValues = 1, kActionValues = 2, kEquity = 4 };

  // `capture`: value_pass() uses Solver::average_cfv when the backend has it (false forces the generic
  // evaluator; tests use it as a second implementation).
  explicit ValueEvaluator(Solver& solver, bool capture = true);
  ~ValueEvaluator();
  ValueEvaluator(const ValueEvaluator&) = delete;
  ValueEvaluator& operator=(const ValueEvaluator&) = delete;

  // Captures both players' EV and weight rows at every flop / turn node instance under the current average
  // profile.
  void value_pass();
  // Allocates the flop / turn rows now (HuBackend calls it at Build, so the reported memory includes them).
  void reserve();
  bool has_values() const { return has_values_; }
  uint32_t values_iteration() const { return values_iteration_; }  // solver iteration of the last pass
  // Bytes of the rows and river indexes allocated so far. Callable from any thread, also while another one runs
  // a pass or a query (Solution::memory_bytes of a loaded file reads it on the caller's thread while the query
  // thread builds an index lazily): the count is published after each allocation (docs/design/health1.md).
  size_t memory_bytes() const { return bytes_.load(std::memory_order_relaxed); }

  // Values of `player` at `at`. kValues / kActionValues at a flop / turn instance need a value pass (throws
  // std::logic_error otherwise); river instances are evaluated now. reach and matchups are always filled.
  NodeValues node_values(NodeRef at, int player, unsigned what);

  // Own reach of `player` at `at` (as NodeValues::reach).
  std::vector<float> reach(NodeRef at, int player) const;
  // The 5-card board of a river instance / the cards of any instance.
  std::vector<Card> board_cards(NodeRef at) const;

 private:
  struct Chain;
  Chain chain(NodeRef at) const;
  void generic_pass(int p);
  // Generic cfv of p below (node, board) for opponent reach `opp` (cfv units above); stores flop / turn rows
  // when `store` is set; fills `children` (num_actions x nh rows) for a decision node when non-null.
  void eval(uint32_t node, int board, int p, const float* opp, double* out, bool store,
            std::vector<double>* children);
  const RiverTerminalIndex& index(int p);
  int river_board(NodeRef at) const;  // index into the equity tables
  std::vector<double> matchups(const std::vector<float>& opp_reach, int p, CardMask board) const;
  float* upper_row(int p, NodeRef at);
  float* weight_row(int p, NodeRef at);
  // Top-down sweep after the capture: cfv rows -> EV rows (kNoValue where matchups is 0) and weight rows.
  void finish_pass(uint32_t node, int board, const std::array<std::vector<float>, 2>& reach);

  Solver& solver_;
  bool capture_;
  const ActionTree& tree_;
  const TreeLayout& layout_;
  std::array<int, 2> nh_{};
  double starting_pot_ = 0;
  std::vector<double> kprod_;        // [node] product of cards per chance node above it
  std::vector<int64_t> inst_base_;   // [node] first upper instance (-1 on the river)
  int64_t n_upper_ = 0;
  std::array<std::vector<float>, 2> upper_;  // [p][instance x nh]: cfv during a pass, then EV
  std::array<std::vector<float>, 2> wt_;     // [p][instance x nh]: reach x matchups of the pass
  bool has_values_ = false;
  uint32_t values_iteration_ = 0;
  HandPermutations perms_;
  std::unique_ptr<RiverBoardSet> rbs_;
  std::array<std::unique_ptr<RiverTerminalIndex>, 2> rix_;
  std::atomic<size_t> bytes_{0};  // memory_bytes(), refreshed by publish_bytes() on the evaluating thread
  void publish_bytes();
};

}  // namespace gs
