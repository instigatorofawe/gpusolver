#include "gpusolver/mccfr/game.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace gs::mccfr {

void PublicTree::validate(int num_players) const {
  if (num_players < 1 || num_players > kMaxPlayers)
    throw std::invalid_argument("mccfr: num_players " + std::to_string(num_players) + " outside 1.." +
                                std::to_string(kMaxPlayers));
  if (nodes.empty()) throw std::invalid_argument("mccfr: empty public tree");
  const uint32_t player_mask = num_players == 32 ? ~0u : (1u << num_players) - 1;
  std::vector<uint32_t> parents(nodes.size(), 0);
  for (size_t i = 0; i < nodes.size(); ++i) {
    const PublicNode& n = nodes[i];
    const std::string at = "mccfr: public tree node " + std::to_string(i) + ": ";
    if (uint64_t(n.first_child) + n.num_children > children.size())
      throw std::invalid_argument(at + "children out of range");
    for (uint32_t a = 0; a < n.num_children; ++a) {
      const uint32_t c = children[n.first_child + a];
      if (c >= nodes.size() || c == 0)
        throw std::invalid_argument(at + "child " + std::to_string(a) + " unset or invalid");
      if (++parents[c] > 1) throw std::invalid_argument(at + "child " + std::to_string(c) + " has two parents");
      if ((nodes[c].exited & n.exited) != n.exited)
        throw std::invalid_argument(at + "child " + std::to_string(c) + " brings back a player who exited");
    }
    if (n.exited & ~player_mask) throw std::invalid_argument(at + "exited names a player that does not exist");
    switch (n.kind) {
      case NodeKind::kDecision:
        if (n.num_children < 1 || n.num_children > uint32_t(kMaxActions))
          throw std::invalid_argument(at + "decision node with " + std::to_string(n.num_children) + " actions");
        if (n.actor >= num_players) throw std::invalid_argument(at + "actor out of range");
        if (n.num_classes == 0) throw std::invalid_argument(at + "decision node without classes");
        if (n.exited >> n.actor & 1) throw std::invalid_argument(at + "the actor has exited");
        break;
      case NodeKind::kChance:
        if (n.num_children < 1) throw std::invalid_argument(at + "chance node without outcomes");
        break;
      case NodeKind::kTerminal:
        if (n.num_children != 0) throw std::invalid_argument(at + "terminal with children");
        break;
    }
  }
  // Every node reachable from the root (with one parent each, this also rules out cycles).
  std::vector<uint32_t> stack{0};
  size_t reached = 0;
  while (!stack.empty()) {
    const uint32_t i = stack.back();
    stack.pop_back();
    ++reached;
    for (uint32_t a = 0; a < nodes[i].num_children; ++a) stack.push_back(children[nodes[i].first_child + a]);
  }
  if (reached != nodes.size())
    throw std::invalid_argument("mccfr: public tree has " + std::to_string(nodes.size() - reached) +
                                " nodes unreachable from the root");
}

}  // namespace gs::mccfr
