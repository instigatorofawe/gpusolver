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
//
// MC14 (docs/design/mc14.md §3): a root may be three-way (a tree.postflop entry matching three live seats). Every
// template is also a spot::MultiwayTree (the N-seat builder's node layout; for heads-up the ActionTree's ids):
// a heads-up template is its ActionTree node for node (MultiwayTree::from_action_tree, or the N-seat builder
// itself with BlueprintOptions::multiway_heads_up: the same tree, tests check), a three-way template is the
// N-seat builder on spot::compile_multiway() of the root's projected three-seat spot (spot::postflop_root_spot_n).
// Roots share a template by (number of players, entry, pot, each player's chips at risk).
// Units: a template is the engines' tree, so its amounts (commitments, pots, bet sizes, the starting pot) are engine
// units, chips / chip_unit (spot::compile divides the projected spot's chips by its chip unit); a PostflopRoot's and the
// preflop tree's are chips. Every reader that mixes them scales the template's by chip_unit() first (to_chips()).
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
#include "spot/multiway_tree.hpp"

namespace gs::mccfr::nlhe {

namespace rules = gs::mccfr::rules;

inline constexpr int kMaxPostflopPlayers = 3;

struct PostflopRoot {
  int32_t pre = -1;        // the flop root's preflop node id
  int16_t entry = -1;      // tree.postflop entry it matched
  int32_t tmpl = -1;       // index into Blueprint::templates
  uint32_t first = 0;      // public id of the template's node 0
  uint8_t oop = 0, ip = 0;  // seats (OOP acts first postflop: the lower seat index); three-way: first and last
  int64_t pot = 0;         // the pot at the flop root (antes and folded seats' chips included)
  int64_t eff = 0;         // effective stack behind (the smaller of the two; three-way: the smallest at risk)
  int64_t c_pre = 0;       // each live seat's street commitment at the flop root (heads-up: the two are equal)
  rules::PotType pot_type = rules::PotType::kSrp;
  // MC14: the live seats in postflop order (template player k = seat[k]); heads-up: {oop, ip}.
  int players = 2;
  std::array<uint8_t, kMaxPostflopPlayers> seat{};
  std::array<int64_t, kMaxPostflopPlayers> behind{};  // chips at risk (behind, capped at the largest other)
  std::array<int64_t, kMaxPostflopPlayers> commit{};  // chips put in before the flop (no antes)
  // The seat's template player, -1 for a seat not in the pot.
  int player_of(int s) const {
    for (int k = 0; k < players; ++k)
      if (seat[size_t(k)] == s) return k;
    return -1;
  }
};

struct BlueprintOptions {
  // Build heads-up templates with the N-seat builder instead of copying the ActionTree (parity checks).
  bool multiway_heads_up = false;
};

class Blueprint {
 public:
  // Throws std::invalid_argument (spot::SpotError for a postflop tree the engines refuse).
  Blueprint(const rules::PreflopTree& tree, const std::string& normalized_spot_json, BlueprintOptions options = {});

  bool empty() const { return roots_.empty(); }
  uint32_t preflop_nodes() const { return preflop_nodes_; }
  uint32_t total_nodes() const { return total_nodes_; }
  const std::vector<PostflopRoot>& roots() const { return roots_; }
  const PostflopRoot& root(int r) const { return roots_[size_t(r)]; }
  int num_templates() const { return int(mw_.size()); }
  // Every template as the N-seat tree (MC14): the one the game, the store and gs.sol/2 use.
  const spot::MultiwayTree& mw_template(int t) const { return *mw_[size_t(t)]; }
  const spot::MultiwayTree& mw_tree_of(int r) const { return *mw_[size_t(roots_[size_t(r)].tmpl)]; }
  // The heads-up ActionTree of a heads-up template (throws std::logic_error for a three-way one).
  bool heads_up_template(int t) const { return templates_[size_t(t)] != nullptr; }
  const ActionTree& template_tree(int t) const;
  const ActionTree& tree_of(int r) const { return template_tree(roots_[size_t(r)].tmpl); }
  bool has_multiway() const { return counts_.multiway_roots > 0; }
  // The root index of a preflop flop-root node, -1 for a leaf (no postflop entry) or any other node.
  int root_of_pre(int32_t pre) const { return pre >= 0 && size_t(pre) < root_of_pre_.size() ? root_of_pre_[size_t(pre)] : -1; }
  // A postflop public id -> (root, template node); {-1, 0} for a preflop id.
  std::pair<int, uint32_t> locate(uint32_t pub) const;
  uint32_t public_id(int r, uint32_t node) const { return roots_[size_t(r)].first + node; }
  // The projected heads-up spot of root r (spot::postflop_root_spot) on `board`.
  std::string root_spot(int r, const std::string& board, const std::array<std::string, 2>* ranges = nullptr) const;
  // MC14: the projected spot of any root (two or three seats; spot::postflop_root_spot_n).
  std::string root_spot_n(int r, const std::string& board, const std::vector<std::string>* ranges = nullptr) const;
  const std::string& spot_json() const { return spot_json_; }
  // The spot's chip unit: chips per engine unit of the templates (above).
  int64_t chip_unit() const { return chip_unit_; }
  // A template amount (engine units) in chips.
  int64_t to_chips(int64_t engine_units) const { return engine_units * chip_unit_; }
  // The pot at template node i of root r in chips: the root's pot plus the template's postflop commitments (MC14:
  // `contested` without the template's uncalled chips, MultiwayTree::uncalled).
  int64_t pot_chips(int r, uint32_t i, bool contested = false) const;

  struct Counts {
    int64_t roots = 0, templates = 0, nodes = 0;            // postflop public nodes
    std::array<int64_t, 3> decisions{}, actions{};           // per street (flop, turn, river), summed over roots
    int64_t chance = 0, terminals = 0;
    int64_t multiway_roots = 0, multiway_nodes = 0;          // MC14: three-way roots and their public nodes
  };
  const Counts& counts() const { return counts_; }

 private:
  uint32_t preflop_nodes_ = 0, total_nodes_ = 0;
  int64_t chip_unit_ = 1;
  std::vector<PostflopRoot> roots_;
  std::vector<std::unique_ptr<ActionTree>> templates_;  // null for a three-way template
  std::vector<std::unique_ptr<spot::MultiwayTree>> mw_;
  std::vector<int32_t> root_of_pre_;
  std::string spot_json_;
  std::shared_ptr<const rules::PreflopTree> tree_copy_;  // for root_spot (projection needs the compiled tree)
  Counts counts_;
};

}  // namespace gs::mccfr::nlhe
