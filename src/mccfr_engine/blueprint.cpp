// The postflop part of a blueprint (MC10): see blueprint.hpp.
#include "mccfr_engine/blueprint.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <tuple>

#include "spot/spot.hpp"

namespace gs::mccfr::nlhe {

Blueprint::Blueprint(const rules::PreflopTree& tree, const std::string& normalized_spot_json)
    : preflop_nodes_(uint32_t(tree.size())),
      spot_json_(normalized_spot_json),
      tree_copy_(std::make_shared<rules::PreflopTree>(tree)) {
  root_of_pre_.assign(tree.size(), -1);
  std::map<std::tuple<int, int64_t, int64_t>, int> shared;  // (entry, pot, eff) -> template
  uint32_t next = preflop_nodes_;
  for (int32_t id = 0; id < int32_t(tree.size()); ++id) {
    const rules::Node& nd = tree.node(id);
    if (nd.kind != rules::NodeKind::kFlopRoot || nd.postflop < 0) continue;
    PostflopRoot r;
    r.pre = id;
    r.entry = nd.postflop;
    r.pot_type = nd.pot_type;
    int live[2], nl = 0;
    for (int q = 0; q < tree.seats() && nl < 2; ++q)
      if (tree.is_live(id, q)) live[nl++] = q;
    if (nl != 2) throw std::invalid_argument("blueprint: flop root " + tree.path(id) + " has no two live seats");
    r.oop = uint8_t(live[0]);
    r.ip = uint8_t(live[1]);
    const auto commit = tree.commit(id);
    if (commit[r.oop] != commit[r.ip])
      throw std::invalid_argument("blueprint: the live seats' commitments differ at flop root " + tree.path(id));
    r.c_pre = commit[r.oop];
    r.pot = tree.pot(id);
    r.eff = std::min(tree.behind(id, r.oop), tree.behind(id, r.ip));
    const auto key = std::make_tuple(int(r.entry), r.pot, r.eff);
    auto it = shared.find(key);
    if (it == shared.end()) {
      const spot::HuSpot hs = spot::compile(spot::postflop_root_spot(spot_json_, tree, id, spot::kTemplateBoard));
      templates_.push_back(std::make_unique<ActionTree>(hs.tree));
      it = shared.emplace(key, int(templates_.size() - 1)).first;
    }
    r.tmpl = it->second;
    r.first = next;
    const ActionTree& at = *templates_[size_t(r.tmpl)];
    next += uint32_t(at.size());
    root_of_pre_[size_t(id)] = int(roots_.size());
    roots_.push_back(r);
    for (uint32_t i = 0; i < at.size(); ++i) {
      const TreeNode& tn = at.node(i);
      switch (tn.kind) {
        case gs::NodeKind::kDecision:
          ++counts_.decisions[size_t(street_index(tn.street))];
          counts_.actions[size_t(street_index(tn.street))] += tn.num_children;
          break;
        case gs::NodeKind::kChance: ++counts_.chance; break;
        default: ++counts_.terminals; break;
      }
    }
  }
  total_nodes_ = next;
  counts_.roots = int64_t(roots_.size());
  counts_.templates = int64_t(templates_.size());
  counts_.nodes = int64_t(total_nodes_ - preflop_nodes_);
}

std::pair<int, uint32_t> Blueprint::locate(uint32_t pub) const {
  if (pub < preflop_nodes_ || roots_.empty()) return {-1, 0};
  const auto it = std::upper_bound(roots_.begin(), roots_.end(), pub,
                                   [](uint32_t v, const PostflopRoot& r) { return v < r.first; });
  const int r = int(it - roots_.begin()) - 1;
  return {r, pub - roots_[size_t(r)].first};
}

std::string Blueprint::root_spot(int r, const std::string& board, const std::array<std::string, 2>* ranges) const {
  return spot::postflop_root_spot(spot_json_, *tree_copy_, roots_[size_t(r)].pre, board, ranges);
}

}  // namespace gs::mccfr::nlhe
