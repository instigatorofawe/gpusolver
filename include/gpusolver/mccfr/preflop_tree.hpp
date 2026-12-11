// The N-seat public preflop tree compiled from a gs.spot/2 rules tree (MC3; docs/design/mc3.md).
//
// compile() expands the rule layer of docs/design/spot_v2.md §5 into a flat tree: node ids in depth-first
// pre-order with children in action order (the order of tools/mccfr/rules_tree.py and of gs.sol/2 tree/v2),
// per node the kind (decision, fold terminal, k-way all-in showdown, flop root), actor, level, facing, live
// seats and every seat's street commitment; per edge the action kind and street bet-to, from which the C4
// path tokens (node_paths.md §8: F, X, C, R<to>, A<to>) follow. Problems of the spot are diagnostics, never
// exceptions: a decision without a legal action (/tree/preflop), a multiway flop root (/tree, an internal
// error the rules exclude) or a tree past CompileOptions::max_nodes or max_depth.
//
// Seat-count agnostic: 2-10 seats, any max_postflop_players, open limps on or off; the restrictions of the
// rule layer are settings of the spot, not structure of the compiler.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/mccfr/rules.hpp"

namespace gs::mccfr::rules {

enum class NodeKind : uint8_t { kDecision, kFold, kShowdown, kFlopRoot };
enum class ActKind : uint8_t { kFold, kCheck, kCall, kRaise, kAllIn };

// One action of a decision. `to` is the actor's street bet-to after it (blinds counted, antes not); for a
// fold or check, the actor's unchanged commitment.
struct Edge {
  ActKind kind = ActKind::kFold;
  int64_t to = 0;
  int32_t child = -1;
};

inline constexpr int16_t kRuleCap = -2;      // Node::rule: the menu came from the cap (rule 1)
inline constexpr int16_t kRuleDefault = -1;  // Node::rule: no rule matched (rule 3: fold, check, call)

struct Node {
  int32_t parent = -1;
  int32_t first_edge = 0;  // decisions: edges [first_edge, first_edge + num_edges)
  uint8_t num_edges = 0;
  uint8_t index_in_parent = 0xFF;
  NodeKind kind = NodeKind::kDecision;
  int8_t actor = -1;  // decisions
  uint8_t level = 0;  // raises so far (spot_v2.md §5.1)
  Facing facing = Facing::kUnopened;
  PotType pot_type = PotType::kLimped;  // flop roots
  uint8_t live = 0;                     // seats not folded
  uint16_t live_mask = 0;               // bit s: seat s not folded
  int16_t rule = kRuleDefault;  // decisions: index of the tree.preflop rule that gave the menu, or kRule*
  int16_t postflop = -1;        // flop roots: first matching tree.postflop entry; -1 = a leaf (leaf_model)
  int32_t decision = -1;        // decisions: dense index 0 .. decisions-1 in node-id order
};

struct TreeCounts {
  int64_t decisions = 0, actions = 0, fold_terminals = 0, allin_terminals = 0, flop_roots = 0;
  int max_actions = 0;
  std::array<int64_t, kMaxSeats + 1> allin_by_players{};  // index = live seats at the showdown
  std::array<int64_t, kPotTypes> flop_by_pot_type{};
};

// Where a path walk stopped (node_paths.md §8; the stub's and MC6's navigation errors map onto these).
struct PathWalk {
  enum Error : uint8_t {
    kOk,
    kMalformed,     // an empty or ill-formed step (kInvalidArgument)
    kSeatMismatch,  // a "seat:" prefix that is not the actor (kInvalidArgument)
    kNoSuchAction,  // a well-formed step the node does not offer (kNotFound)
    kPastTerminal,  // a step after a terminal (kNotFound)
    kPastFlop,      // a D step at a flop root: postflop is not part of the preflop tree (kNotFound)
    kNotChance,     // a D step at a decision (kNotFound)
  };
  Error error = kOk;
  std::vector<int32_t> line;  // node ids from the root to the last node reached
  std::string location;       // the offending step
};

class PreflopTree {
 public:
  int seats() const { return n_; }
  const RulesSpot& spot() const { return spot_; }
  const std::vector<std::string>& positions() const { return positions_; }

  size_t size() const { return nodes_.size(); }
  const std::vector<Node>& nodes() const { return nodes_; }
  const Node& node(int32_t id) const { return nodes_[size_t(id)]; }
  std::span<const Edge> edges(int32_t id) const {
    const Node& nd = node(id);
    return {edges_.data() + nd.first_edge, nd.num_edges};
  }
  const Edge& edge_into(int32_t id) const;  // not for the root

  // Per seat: street commitment at the node (blinds and bets), dead money (antes, constant), chips behind.
  std::span<const int64_t> commit(int32_t id) const {
    return {commit_.data() + size_t(id) * size_t(n_), size_t(n_)};
  }
  std::span<const int64_t> dead() const { return dead_; }
  int64_t behind(int32_t id, int seat) const {
    return spot_.stacks[size_t(seat)] - dead_[size_t(seat)] - commit(id)[size_t(seat)];
  }
  int64_t pot(int32_t id) const;  // antes included
  bool is_live(int32_t id, int seat) const { return (node(id).live_mask >> seat) & 1; }

  // Decisions in node-id order and the prefix sums of their action counts: a decision's infoset-actions are
  // 169 * action_offset(d) + class * k ... in a dense per-class table (mccfr.md §5).
  const std::vector<int32_t>& decision_nodes() const { return decisions_; }
  int64_t action_offset(int32_t decision) const { return action_offset_[size_t(decision)]; }

  const TreeCounts& counts() const { return counts_; }

  // C4 tokens and paths (node_paths.md §8): "F", "X", "C", "R<to>", "A<to>"; the root's path is "-".
  static void append_token(std::string& out, const Edge& e);
  static std::string token(const Edge& e);
  std::string path(int32_t id) const;
  // Walks a canonical path; optional "seat:" prefixes are checked against the actor.
  PathWalk walk(std::string_view path) const;

 private:
  friend class RuleCompiler;
  int n_ = 0;
  RulesSpot spot_;
  std::vector<std::string> positions_;
  std::vector<Node> nodes_;
  std::vector<Edge> edges_;
  std::vector<int64_t> commit_;  // nodes x seats
  std::vector<int64_t> dead_;
  std::vector<int32_t> decisions_;
  std::vector<int64_t> action_offset_;  // decisions + 1
  TreeCounts counts_;
};

struct CompileOptions {
  // Guard against rule lists that explode (10 seats with 8 raise sizes per level): past this many nodes the
  // compile stops with a /tree/preflop diagnostic. 10-max with two sizes per level has about 58k nodes.
  size_t max_nodes = size_t(1) << 22;
  // Guard against lines that never end (a rule that re-raises by the minimum with neither fold nor call: as
  // many actions as stack / min-raise): past this many actions on one line the compile stops with a
  // /tree/preflop diagnostic. The expansion is iterative, so a deep line costs heap (about 250 bytes per
  // action), never call stack. 10-max at 300bb re-raising by the minimum needs about 3,000.
  size_t max_depth = 10000;
};

struct CompileResult {
  bool ok = false;
  bool too_large = false;  // stopped at CompileOptions::max_nodes or max_depth (the /tree/preflop diagnostic)
  PreflopTree tree;        // valid when ok
  Diagnostics
      diagnostics;  // validate()'s errors if any, else the tree's (errors, and info for rules no node uses)
};

// Compiles a RulesSpot. Runs validate() first and stops on its errors (its warnings are not repeated here:
// parse_rules_spot / validate report them). Bit-for-bit deterministic.
CompileResult compile(const RulesSpot& spot, const CompileOptions& opts = {});
// parse_rules_spot + compile; the diagnostics of both (parse first).
CompileResult compile_json(std::string_view spot_json, const CompileOptions& opts = {});

// MC8: every seat's EQR factor at a flop root under the spot's leaf model (rules.hpp LeafModel): the live seats
// with chips behind by their position among themselves (seat order is postflop order), 1 for a live seat that
// is all-in, 0 for a folded seat. Throws std::invalid_argument if the node is not a flop root or more than
// kEqrMaxPlayers seats have chips behind.
std::array<double, kMaxSeats> eqr_factors_at(const PreflopTree& tree, int32_t flop_root);

// gs.sol/2 `tree/v2` (gsol_format.md §8.2) of the preflop tree alone, as a preflop_only file stores it: every
// flop root is a kind-4 leaf, decisions carry the first-value index of `strategy/preflop` (169 x (k - 1) per
// decision). Little-endian. Amounts must fit i32 (validate() guarantees it).
std::vector<uint8_t> tree_v2_bytes(const PreflopTree& tree);
// PL8 (docs/design/pl8.md §10.2): the same with the variant's preflop class count (16,432 for PLO4): the first-value
// index advances by classes x (k - 1). tree_v2_bytes(t) == tree_v2_bytes(t, 169).
std::vector<uint8_t> tree_v2_bytes(const PreflopTree& tree, uint32_t classes);
// FNV-1a 64 over bytes (gs.sol's tree fingerprint, "fnv1a64:<hex>").
uint64_t fnv1a64(std::span<const uint8_t> bytes);

}  // namespace gs::mccfr::rules
