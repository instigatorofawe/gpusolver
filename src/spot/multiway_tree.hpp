// The N-seat postflop betting tree (MC14; docs/design/mc14.md §2, preflop_scope.md §2.5): the template tree of a
// postflop pot of 2 or more players (the spot layer allows 2-3), built from per-street, per-player bet menus with
// the heads-up engine's sizing rules (tree_config.hpp, docs/design/m2.md), so that
//
//  * a heads-up configuration builds exactly the ActionTree the exact engine builds for it, node for node and in
//    the same node-id order (MultiwayConfig::from_tree_config; tested against MultiwayTree::from_action_tree), and
//  * a 3-way pot plays with the same size grammar: bets and raises from the actor's list, min-raise, the all-in
//    add / force thresholds, merging, the raise cap and its NL mode, donk sizes, side pots from unequal stacks.
//
// Rules beyond heads-up (pinned here, the same as the preflop rule layer's, spot_v2.md §5.1):
//  * Seats act in postflop order (player 0 first) on every street; folded and all-in players are skipped.
//  * A player's effective all-in (a street bet-to) is min(own chips behind at the street's start, the largest
//    chips behind among the other live players): chips no one can match are never bet. If it is not more than the
//    bet to call, the all-in is the call.
//  * A raise of at least the last full raise increment reopens the betting; an incomplete all-in raise does not:
//    the players who already acted since the last full raise may then only call or fold.
//  * A player may raise only while another live player can still respond (has chips behind), the street's raise
//    cap allows it and the betting is open to the player.
//  * A fold ends the hand only when one player is left; otherwise the next player acts. The street closes when
//    every live player with chips behind has acted since the last bet or raise and matched it. If at most one live
//    player then has chips behind, the remaining cards are dealt (a runout chain of chance nodes) to a showdown;
//    every showdown is on the river.
//  * Sizes per player and street; for pot-relative sizes the pot "after the bettor calls" is the pot as it stands
//    plus the bettor's call (heads-up: pot + 2 x the bet faced), and the SPR rules (force_allin_threshold) count
//    one caller, as heads-up. Donk sizes apply to the first player of a street who leads into the previous
//    street's last aggressor (heads-up: OOP after calling).
//  * Pot-limit (PL3): the largest bet-to is the largest street bet plus the pot after the bettor calls it (every
//    chip on the table, folded players' bets included), capped at the effective all-in; sizes are clamped to it
//    and the all-in rules fire only where the all-in is legal, as heads-up (tree_config.hpp max_bet_to).
//
// Node ids are ordered as ActionTree's: (street, group, depth, DFS order), group 0 decision / chance, 1 fold
// terminals, 2 showdowns. Commitments are per player since the root.
#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/tree_config.hpp"

namespace gs::spot {

inline constexpr int kMwMaxPlayers = 10;

struct MultiwayConfig {
  Street initial_street = Street::kFlop;
  int players = 3;
  int32_t starting_pot = 0;                       // chips in the pot at the root (> 0)
  std::array<int32_t, kMwMaxPlayers> stack{};     // chips behind per player at the root (>= 0, two or more > 0)
  // sizes[street][player], player 0 acts first.
  std::array<std::array<BetSizeOptions, kMwMaxPlayers>, kNumStreets> sizes{};
  // Opening sizes of a player who leads into the previous street's last aggressor (index 0 ignored); nullopt =
  // the player's regular bet sizes.
  std::array<std::optional<std::vector<BetSize>>, kNumStreets> donk_sizes{};
  double add_allin_threshold = 1.5;   // TreeConfig::add_allin_threshold
  double force_allin_threshold = 0.15;  // TreeConfig::force_allin_threshold
  double merging_threshold = 0.1;     // TreeConfig::merging_threshold
  std::array<int, kNumStreets> max_raises{-1, -1, -1};
  // Pio options that act on one list of amounts, as PioTreeOptions: the all-in threshold (a fraction of the
  // player's starting effective stack), add all-in per [street][player] and its pot limit, the minimum bet, and the
  // NL cap mode of max_raises.
  std::optional<double> allin_threshold;
  std::array<std::array<bool, kMwMaxPlayers>, kNumStreets> add_allin{};
  double add_allin_max_pot = std::numeric_limits<double>::infinity();
  int32_t min_bet = 0;
  bool cap_allin = false;  // NL / max cap mode: the last allowed bet is the maximum legal amount
  // Betting limit (PL3, TreeConfig::limit): pot-limit clamps every size to the bet faced plus the pot after
  // calling it (heads-up: the same amounts as ActionTree; tested node for node).
  BetLimit limit = BetLimit::kNoLimit;

  // Throws std::invalid_argument naming the first problem.
  void validate() const;
  // The heads-up configuration of an ActionTree (player 0 = OOP, both at the effective stack). Throws
  // std::invalid_argument for options this builder does not take: tree edits, "don't 3-bet", forced flop
  // actions, one size after a raise (none is used by tree.postflop entries in the examples; mc14.md §6).
  static MultiwayConfig from_tree_config(const TreeConfig& tc);
  // A player's starting effective stack: min(own stack, the largest other stack) at the root.
  int32_t effective_stack(int player) const;
};

struct MwNode {
  NodeKind kind = NodeKind::kDecision;
  Street street = Street::kFlop;  // chance nodes: the street the card is dealt after
  uint8_t player = 0;             // decision: actor; fold terminal: the player who folded last; otherwise 0
  uint8_t num_children = 0;
  uint16_t depth = 0;
  bool runout = false;
  uint16_t folded = 0;  // bit p: player p has folded at this node
  int32_t parent = -1;
  uint32_t first_child = 0;
  Action action;  // the edge from the parent (kDeal below a chance node; kFold also into a non-terminal node)
  std::array<int32_t, kMwMaxPlayers> commit{};  // chips put in by each player since the root
};

class MultiwayTree {
 public:
  // Validates and builds. Throws std::invalid_argument (no legal action, more than kMaxActions actions).
  explicit MultiwayTree(MultiwayConfig config);
  // A heads-up ActionTree as a MultiwayTree (the same nodes, ids and children; fold terminals mark the folder).
  static MultiwayTree from_action_tree(const ActionTree& at);

  const MultiwayConfig& config() const { return config_; }
  int players() const { return config_.players; }
  size_t size() const { return nodes_.size(); }
  const MwNode& node(uint32_t i) const { return nodes_[i]; }
  const std::vector<MwNode>& nodes() const { return nodes_; }
  std::span<const uint32_t> children(uint32_t i) const {
    return {child_ids_.data() + nodes_[i].first_child, nodes_[i].num_children};
  }
  const std::vector<uint32_t>& child_ids() const { return child_ids_; }
  bool is_terminal(uint32_t i) const {
    return nodes_[i].kind == NodeKind::kFold || nodes_[i].kind == NodeKind::kShowdown;
  }
  int64_t pot(uint32_t i) const;  // starting pot + every player's commitment since the root
  // Chips of node i's largest commitment that no other player can match any more: a bet capped at a stack that
  // then folded, called all-in for less by a shorter stack (settle_pots returns them). 0 at fold terminals (the
  // heads-up convention: the uncontested pot shows the bet) and wherever a live player could still match it, so
  // always 0 heads-up. pot(i) - uncalled(i) is the pot as contested (display, tree/v2).
  int64_t uncalled(uint32_t i) const;
  // Live players (not folded) at node i, as a bit mask.
  uint32_t live(uint32_t i) const { return ((1u << config_.players) - 1) & ~uint32_t(nodes_[i].folded); }
  // Street commitment of each player at node i (commit minus the commitment at the street's first node).
  std::array<int32_t, kMwMaxPlayers> street_commit(uint32_t i) const;

  int count(NodeKind k) const;
  std::array<int64_t, kNumStreets> decisions() const;  // decision nodes per street
  std::array<int64_t, kNumStreets> actions() const;    // actions (children of decisions) per street
  std::string line(uint32_t i) const;  // "X B50 C / X A200 C" like ActionTree::line

 private:
  MultiwayTree() = default;
  MultiwayConfig config_;
  std::vector<MwNode> nodes_;
  std::vector<uint32_t> child_ids_;
};

// Counts the nodes MultiwayTree(config) would build, stopping past `max_nodes` (exceeded). Validates and runs the
// builder's checks like the constructor (throws std::invalid_argument).
struct MwTreeCount {
  int64_t nodes = 0;
  std::array<int64_t, kNumStreets> decisions{};
  bool exceeded = false;
};
MwTreeCount count_multiway_nodes(const MultiwayConfig& config, int64_t max_nodes);

// The amounts (street bet-to, ascending) a player may bet or raise to: gs::bet_amounts' rules (rounding,
// min-raise, the all-in add / force / threshold rules, merging) on N-seat quantities. `base_pot` is the pot with
// the bettor's and the largest street bet taken out (heads-up: the pot at the street's start), so the pot after
// the bettor calls is base_pot + 2 prev and after one opponent calls a bet to x is base_pot + 2 x; `allin` the
// bettor's effective all-in (street bet-to); `committed` its chips put in since the root before this street;
// `ref_stack` its starting effective stack (the all-in threshold's reference). With the heads-up values
// (base_pot = pot at the street start, allin = stack, committed = effective stack - stack, ref_stack = effective
// stack) this equals gs::bet_amounts (tested).
std::vector<int32_t> multiway_bet_amounts(const MultiwayConfig& cfg, Street street, int32_t base_pot, int32_t allin,
                                          int32_t committed, int32_t ref_stack, int32_t prev, int32_t last_raise,
                                          int num_raises, const std::vector<BetSize>& sizes, int player);

}  // namespace gs::spot
