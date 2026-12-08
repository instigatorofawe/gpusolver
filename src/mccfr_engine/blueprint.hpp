// The postflop part of a blueprint (MC10; docs/design/mc10.md §2, preflop_scope.md §2.4, §5.3, §5.6; gsol_format.md
// §8.2): per flop root of the preflop tree that matches a tree.postflop entry, a heads-up postflop subtree built
// by the exact engine's own TreeConfig / ActionTree, and the node numbering the game, the store and gs.sol/2
// share.
//
// * Templates: the root's TreeConfig is gs::spot::compile() of its projected heads-up spot
//   (spot::postflop_root_spot: the two live seats, the effective stack, the line's pot, the entry's sizes
//   tree), so the subtree is exactly what the heads-up engine builds for that spot. Roots with the same entry,
//   pot and effective stack share one ActionTree (6-max v1: 49 roots, 13 templates); regrets stay per root.
// * Node ids (public tree = store order = tree/v2 order): the preflop tree's nodes 0 .. P-1 (the rule compiler's
//   ids), then per root, in the order of the flop roots' ids, the template's nodes in ActionTree id order
//   (street, group, depth, DFS: gsol_format.md §4.1). public = root.first + template node. A flop root with
//   postflop is a chance node whose only child is its template's node 0.
// * Infosets: (postflop decision node, bucket of the actor's cards on that street): node x bucket, dense
//   (mccfr::Store), B per street from the Bucketing (buckets.hpp). MC11b's vector trainer can use the same
//   numbering and lookups (locate(), template(), Bucketing::board_buckets).
// The object owns copies of everything it needs (no pointer into the preflop tree).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"

namespace gs::mccfr::nlhe {

namespace rules = gs::mccfr::rules;

struct PostflopRoot {
  int32_t pre = -1;        // the flop root's preflop node id
  int16_t entry = -1;      // tree.postflop entry it matched
  int32_t tmpl = -1;       // index into Blueprint::templates
  uint32_t first = 0;      // public id of the template's node 0
  uint8_t oop = 0, ip = 0;  // seats (OOP acts first postflop: the lower seat index)
  int64_t pot = 0;         // the pot at the flop root (antes and folded seats' chips included)
  int64_t eff = 0;         // effective stack behind (the smaller of the two)
  int64_t c_pre = 0;       // each live seat's street commitment at the flop root (the two are equal)
  rules::PotType pot_type = rules::PotType::kSrp;
};

class Blueprint {
 public:
  // Throws std::invalid_argument (spot::SpotError for a postflop tree the heads-up engine refuses).
  Blueprint(const rules::PreflopTree& tree, const std::string& normalized_spot_json);

  bool empty() const { return roots_.empty(); }
  uint32_t preflop_nodes() const { return preflop_nodes_; }
  uint32_t total_nodes() const { return total_nodes_; }
  const std::vector<PostflopRoot>& roots() const { return roots_; }
  const PostflopRoot& root(int r) const { return roots_[size_t(r)]; }
  int num_templates() const { return int(templates_.size()); }
  const ActionTree& template_tree(int t) const { return *templates_[size_t(t)]; }
  const ActionTree& tree_of(int r) const { return *templates_[size_t(roots_[size_t(r)].tmpl)]; }
  // The root index of a preflop flop-root node, -1 for a leaf (no postflop entry) or any other node.
  int root_of_pre(int32_t pre) const { return pre >= 0 && size_t(pre) < root_of_pre_.size() ? root_of_pre_[size_t(pre)] : -1; }
  // A postflop public id -> (root, template node); {-1, 0} for a preflop id.
  std::pair<int, uint32_t> locate(uint32_t pub) const;
  uint32_t public_id(int r, uint32_t node) const { return roots_[size_t(r)].first + node; }
  // The projected heads-up spot of root r (spot::postflop_root_spot) on `board`.
  std::string root_spot(int r, const std::string& board, const std::array<std::string, 2>* ranges = nullptr) const;
  const std::string& spot_json() const { return spot_json_; }

  struct Counts {
    int64_t roots = 0, templates = 0, nodes = 0;            // postflop public nodes
    std::array<int64_t, 3> decisions{}, actions{};           // per street (flop, turn, river), summed over roots
    int64_t chance = 0, terminals = 0;
  };
  const Counts& counts() const { return counts_; }

 private:
  uint32_t preflop_nodes_ = 0, total_nodes_ = 0;
  std::vector<PostflopRoot> roots_;
  std::vector<std::unique_ptr<ActionTree>> templates_;
  std::vector<int32_t> root_of_pre_;
  std::string spot_json_;
  std::shared_ptr<const rules::PreflopTree> tree_copy_;  // for root_spot (projection needs the compiled tree)
  Counts counts_;
};

}  // namespace gs::mccfr::nlhe
