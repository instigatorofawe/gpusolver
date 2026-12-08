// The game interface of the MCCFR core (docs/design/mc4.md §2; mccfr.md §3).
//
// A game is described by its *public tree* plus a few functions of the deal:
//
// * `PublicTree`: every public history (the actions are public; private information enters only through the
//   deal) as a flat node array. A decision node has an actor, its actions as children, and `num_classes`
//   private classes: the actor's infosets at that node are (node, class), class = what the actor knows
//   privately at that node (preflop: one of the 169 hand classes; postflop: a card bucket; Kuhn: the card).
//   With classes chosen per node, imperfect recall (buckets per street) is just a class function. A chance
//   node is a public chance event whose outcome is read from the deal (a Leduc board card, a dealt flop with a
//   child per outcome, or a single child when the outcome is only visible through the classes below it).
//   A terminal ends the game for everyone.
// * Players are 0 .. num_players - 1, any count up to kMaxPlayers. Nothing assumes two players, a fixed seat
//   order, preflop-only trees or perfect recall.
// * `exited` marks the players that have left the game at a node (folded): they have no decision below it and
//   their utility no longer depends on what happens there. A traversal for such a player stops at once
//   (mccfr.md §3: "early exit when the traverser folds"); the average pass does too.
//
// The `Game` concept (a game is a template parameter of the trainer, so calls inline):
//   using Deal = ...;                       // all chance outcomes of one hand (copyable, may cache)
//   int num_players() const;
//   const PublicTree& tree() const;
//   void deal(RngStream&, Deal&) const;     // a fresh full deal: every chance outcome of the hand
//   uint32_t infoset_class(uint32_t node, Deal&) const;  // decision node: the actor's class, < num_classes
//   uint32_t chance_child(uint32_t node, Deal&) const;   // chance node: index of the outcome's child
//   double utility(uint32_t node, int player, Deal&) const;  // terminal, or node where `player` exited
// Chance must not depend on the players' actions (true of card games: one deck, dealt whatever anyone does),
// so the whole deal can be drawn before the traversal. `Deal&` is non-const so a game may cache lazily
// computed per-deal data (hand ranks, bucket lookups) inside it; the results must not depend on the order of
// calls.
//
// `EnumerableGame` adds the exact chance distribution, for exact best responses on small games (exact.hpp):
//   template <class F> void for_each_deal(F&& f) const;  // f(Deal&, double probability), all deals
#pragma once

#include <concepts>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/mccfr/philox.hpp"

namespace gs::mccfr {

inline constexpr int kMaxPlayers = 32;   // bit width of PublicNode::exited
inline constexpr int kMaxActions = 32;   // children of a decision node

enum class NodeKind : uint8_t { kDecision, kChance, kTerminal };

// How the average strategy is accumulated at a decision node (mccfr.md §3, preflop_scope.md §3.5).
// kSwa is cheap but weights an infoset by more than its actor's own reach wherever a third player chose on the
// way to the node (Trainer::swa_multiparty_nodes): exact in two-player games, an approximation in multiway
// trees (6-max postflop after folds included). kPass weights by own reach for any player count. A kSwa node
// where the actor is the only player still in would never be averaged; the trainer refuses it.
enum class AverageKind : uint8_t {
  kSwa,   // stochastically weighted averaging at the node when a traversal for another player passes it
  kPass,  // the Pluribus-style average pass (own action sampled, every other player's action enumerated)
};

struct PublicNode {
  NodeKind kind = NodeKind::kTerminal;
  AverageKind average = AverageKind::kSwa;  // decision nodes
  uint8_t actor = 0;                        // decision nodes
  uint8_t reserved = 0;
  uint32_t num_children = 0;  // decision: actions; chance: outcomes; terminal: 0
  uint32_t first_child = 0;   // index into PublicTree::children
  uint32_t num_classes = 0;   // decision: private classes of the actor (infosets at this node)
  uint32_t exited = 0;        // bit p: player p has left the game (folded) at this node
  uint32_t aux = 0;           // game-defined (terminal record, street, ...)
};

class PublicTree {
 public:
  std::vector<PublicNode> nodes;   // node 0 is the root
  std::vector<uint32_t> children;  // node ids, a contiguous run per node

  size_t size() const { return nodes.size(); }
  const PublicNode& node(uint32_t i) const { return nodes[i]; }
  uint32_t child(uint32_t i, uint32_t a) const { return children[nodes[i].first_child + a]; }
  std::span<const uint32_t> child_ids(uint32_t i) const {
    return {children.data() + nodes[i].first_child, nodes[i].num_children};
  }

  // Appends a node with `num_children` child slots (filled later with set_child); returns its id.
  uint32_t add(PublicNode n) {
    n.first_child = uint32_t(children.size());
    children.resize(children.size() + n.num_children, UINT32_MAX);
    nodes.push_back(n);
    return uint32_t(nodes.size() - 1);
  }
  void set_child(uint32_t node, uint32_t a, uint32_t child) { children[nodes[node].first_child + a] = child; }

  // Checks the structure: children set and in range, decision nodes with 1..kMaxActions actions, an actor
  // below `num_players`, num_classes > 0, chance nodes with children, terminals without, exited bits only for
  // existing players and never cleared below a node (an exited player stays out). Throws std::invalid_argument
  // naming the node. The game's functions are not checked here; debug builds assert infoset_class <
  // num_classes and chance_child < num_children during training.
  void validate(int num_players) const;
};

template <class G>
concept Game = requires(const G& g, typename G::Deal& d, RngStream& rng, uint32_t node, int player) {
  typename G::Deal;
  { g.num_players() } -> std::convertible_to<int>;
  { g.tree() } -> std::same_as<const PublicTree&>;
  g.deal(rng, d);
  { g.infoset_class(node, d) } -> std::convertible_to<uint32_t>;
  { g.chance_child(node, d) } -> std::convertible_to<uint32_t>;
  { g.utility(node, player, d) } -> std::convertible_to<double>;
};

namespace detail {
struct DealSink {
  template <class D>
  void operator()(D&, double) const {}
};
}  // namespace detail

template <class G>
concept EnumerableGame = Game<G> && requires(const G& g) { g.for_each_deal(detail::DealSink{}); };

}  // namespace gs::mccfr
