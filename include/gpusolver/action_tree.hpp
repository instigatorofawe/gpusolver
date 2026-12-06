// The public betting tree as a *template*: one node per betting history, with chance events (turn and
// river cards) collapsed into single-child chance nodes. The subtree below a chance node is identical
// for every dealt card, so the solver stores each template node once per board (see tree_layout.hpp).
//
// Conventions
//  * Player 0 = OOP (acts first on every street), player 1 = IP.
//  * Bet/raise/all-in amounts are the acting player's total commitment *on the current street*
//    ("raise to"), matching postflop-solver's Action amounts. TreeNode::commit is cumulative since the
//    root (matching postflop-solver's total_bet_amount()).
//  * Every showdown happens on the river: when both players are all-in before the river, the street ends
//    in a chain of `runout` chance nodes (one per remaining card) leading to a river showdown terminal.
//  * Node ids are ordered by (street, group, depth, DFS order), group 0 = decision/chance nodes,
//    1 = fold terminals, 2 = showdown terminals. So every (street, group, depth) level is a contiguous id
//    range, and the root is node 0.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/tree_config.hpp"

namespace gs {

// Compile-time bound on actions per decision node (fold/check, call, and up to 14 bet/raise sizes).
inline constexpr int kMaxActions = 16;

enum class ActionKind : uint8_t { kNone, kDeal, kFold, kCheck, kCall, kBet, kRaise, kAllIn };

struct Action {
  ActionKind kind = ActionKind::kNone;
  int32_t amount = 0;  // street total for kBet / kRaise / kAllIn; 0 otherwise
  bool operator==(const Action&) const = default;
};
// "F", "X", "C", "B50", "R150", "A975", "/" (deal), "" (none).
std::string to_string(const Action& a);

enum class NodeKind : uint8_t { kDecision, kChance, kFold, kShowdown };

// Ordering group of a node kind (see file comment).
constexpr int node_group(NodeKind k) { return k == NodeKind::kFold ? 1 : k == NodeKind::kShowdown ? 2 : 0; }

struct TreeNode {
  NodeKind kind = NodeKind::kDecision;
  Street street = Street::kFlop;  // chance nodes: the street the card is dealt *after*
  uint8_t player = 0;             // decision: actor; fold: the player who folded; otherwise 0
  uint8_t num_children = 0;       // decision: #actions; chance: 1; terminal: 0
  uint16_t depth = 0;             // edges from the root (chance edges count)
  bool runout = false;            // chance node of an all-in runout (no betting below it)
  int32_t parent = -1;
  uint32_t first_child = 0;         // index into ActionTree::child_ids()
  Action action;                    // the edge from the parent (kDeal below a chance node)
  std::array<int32_t, 2> commit{};  // chips put in by each player since the root
};

class ActionTree {
 public:
  // Validates `config` (throws std::invalid_argument) and builds the tree.
  explicit ActionTree(TreeConfig config);

  const TreeConfig& config() const { return config_; }
  size_t size() const { return nodes_.size(); }
  const TreeNode& node(uint32_t i) const { return nodes_[i]; }
  const std::vector<TreeNode>& nodes() const { return nodes_; }
  std::span<const uint32_t> children(uint32_t i) const {
    return {child_ids_.data() + nodes_[i].first_child, nodes_[i].num_children};
  }
  const std::vector<uint32_t>& child_ids() const { return child_ids_; }
  Action action(uint32_t i, int a) const { return nodes_[children(i)[a]].action; }

  bool is_terminal(uint32_t i) const {
    return nodes_[i].kind == NodeKind::kFold || nodes_[i].kind == NodeKind::kShowdown;
  }
  int32_t pot(uint32_t i) const { return config_.starting_pot + nodes_[i].commit[0] + nodes_[i].commit[1]; }
  // Terminal payoff for `player`, in chips relative to having put in half the starting pot:
  //   fold by f:  +-(starting_pot / 2 + commit[f])  (negative for the folder)
  //   showdown:   starting_pot / 2 + commit[0]  (the winner's gain; multiply by sign(rank difference))
  // Zero-sum: payoff(i, 0) == -payoff(i, 1) for folds.
  double payoff(uint32_t i, int player) const;

  int count(Street s, NodeKind k) const { return counts_[street_index(s)][int(k)]; }
  int count(NodeKind k) const;
  int max_depth() const { return max_depth_; }

  // Betting line from the root, e.g. "X B50 C / X A200 C" ('/' = card dealt).
  std::string line(uint32_t i) const;

 private:
  TreeConfig config_;
  std::vector<TreeNode> nodes_;
  std::vector<uint32_t> child_ids_;
  std::array<std::array<int, 4>, kNumStreets> counts_{};
  int max_depth_ = 0;
};

// Counts the template nodes ActionTree(config) would build, without storing any, and stops early once the
// count passes `max_nodes` (exceeded = true; nodes = max_nodes + 1). Validates `config` and runs the
// builder's checks (kMaxActions, no legal action) on every node it visits: throws std::invalid_argument
// like the constructor. Used to reject trees too large to build before building them (spot check, E4).
struct TreeCount {
  int64_t nodes = 0;
  std::array<int64_t, kNumStreets> decisions{};  // decision nodes per street (complete unless exceeded)
  bool exceeded = false;
};
TreeCount count_tree_nodes(const TreeConfig& config, int64_t max_nodes);

// Bet/raise amounts (street totals, ascending, all-in last if present) available to `player` at a
// decision point, after rounding, min-raise, all-in add/force and merging. Exposed for testing.
//   pot_start: pot at the start of the street; stack: chips behind at the start of the street;
//   prev: the opponent's street commitment (0 if not facing a bet); last_raise: size of the last
//   bet/raise increment on this street (0 if none); num_raises: raises so far on this street
//   (excluding the opening bet); sizes: the bet list (prev == 0) or raise list (prev > 0); player: the
//   bettor (selects TreeConfig::pio.add_allin). The Pio options of cfg.pio that act on one list of amounts
//   (all-in threshold, add all-in, minimum bet) are applied here; the line-dependent ones (cap mode,
//   don't 3-bet, force flop, one size after a raise) by the tree builder.
std::vector<int32_t> bet_amounts(const TreeConfig& cfg, Street street, int32_t pot_start, int32_t stack,
                                 int32_t prev, int32_t last_raise, int num_raises,
                                 const std::vector<BetSize>& sizes, int player = 0);

}  // namespace gs
