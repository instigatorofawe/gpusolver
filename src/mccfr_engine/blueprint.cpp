// The postflop part of a blueprint (MC10, MC14): see blueprint.hpp.
#include "mccfr_engine/blueprint.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <tuple>

#include "spot/spot.hpp"

namespace gs::mccfr::nlhe {

Blueprint::Blueprint(const rules::PreflopTree& tree, const std::string& normalized_spot_json, BlueprintOptions options)
    : preflop_nodes_(uint32_t(tree.size())),
      chip_unit_(tree.spot().chip_unit),
      spot_json_(normalized_spot_json),
      tree_copy_(std::make_shared<rules::PreflopTree>(tree)) {
  root_of_pre_.assign(tree.size(), -1);
  // (players, entry, pot, chips at risk per player) -> template; heads-up: both entries the effective stack. The
  // number of players is part of the key: a heads-up root's risks {eff, eff, 0} equal a three-way root's whose
  // last player is all-in (review fix). Nothing else shapes a template: rules.postflop entries name roles, never
  // seats, and payoffs come from each root's own chips (PreflopGame), not from the template.
  std::map<std::tuple<int, int, int64_t, std::array<int64_t, kMaxPostflopPlayers>>, int> shared;
  uint32_t next = preflop_nodes_;
  for (int32_t id = 0; id < int32_t(tree.size()); ++id) {
    const rules::Node& nd = tree.node(id);
    if (nd.kind != rules::NodeKind::kFlopRoot || nd.postflop < 0) continue;
    PostflopRoot r;
    r.pre = id;
    r.entry = nd.postflop;
    r.pot_type = nd.pot_type;
    int nl = 0;
    for (int q = 0; q < tree.seats(); ++q)
      if (tree.is_live(id, q)) {
        if (nl == kMaxPostflopPlayers)
          throw std::invalid_argument("blueprint: flop root " + tree.path(id) + " has more than three live seats");
        r.seat[size_t(nl++)] = uint8_t(q);
      }
    if (nl < 2) throw std::invalid_argument("blueprint: flop root " + tree.path(id) + " has no two live seats");
    r.players = nl;
    r.oop = r.seat[0];
    r.ip = r.seat[size_t(nl - 1)];
    const auto commit = tree.commit(id);
    for (int k = 0; k < nl; ++k) {
      const int s = r.seat[size_t(k)];
      int64_t other = 0;
      for (int o = 0; o < nl; ++o)
        if (o != k) other = std::max(other, tree.behind(id, r.seat[size_t(o)]));
      r.behind[size_t(k)] = std::min(tree.behind(id, s), other);
      r.commit[size_t(k)] = commit[size_t(s)];
    }
    if (nl == 2 && commit[r.oop] != commit[r.ip])
      throw std::invalid_argument("blueprint: the live seats' commitments differ at flop root " + tree.path(id));
    r.c_pre = commit[r.oop];
    r.pot = tree.pot(id);
    r.eff = *std::min_element(r.behind.begin(), r.behind.begin() + nl);
    std::array<int64_t, kMaxPostflopPlayers> risk{};
    for (int k = 0; k < nl; ++k) risk[size_t(k)] = nl == 2 ? r.eff : r.behind[size_t(k)];
    const auto key = std::make_tuple(nl, int(r.entry), r.pot, risk);
    auto it = shared.find(key);
    if (it == shared.end()) {
      if (nl == 2) {
        const spot::HuSpot hs = spot::compile(spot::postflop_root_spot(spot_json_, tree, id, spot::kTemplateBoard));
        templates_.push_back(std::make_unique<ActionTree>(hs.tree));
        mw_.push_back(std::make_unique<spot::MultiwayTree>(
            options.multiway_heads_up ? spot::MultiwayTree(spot::MultiwayConfig::from_tree_config(hs.tree))
                                      : spot::MultiwayTree::from_action_tree(*templates_.back())));
      } else {
        const spot::MultiwaySpot ms =
            spot::compile_multiway(spot::postflop_root_spot_n(spot_json_, tree, id, spot::kTemplateBoard));
        templates_.push_back(nullptr);
        mw_.push_back(std::make_unique<spot::MultiwayTree>(ms.tree));
      }
      it = shared.emplace(key, int(mw_.size() - 1)).first;
    }
    r.tmpl = it->second;
    r.first = next;
    const spot::MultiwayTree& mt = *mw_[size_t(r.tmpl)];
    next += uint32_t(mt.size());
    root_of_pre_[size_t(id)] = int(roots_.size());
    roots_.push_back(r);
    if (nl > 2) {
      ++counts_.multiway_roots;
      counts_.multiway_nodes += int64_t(mt.size());
    }
    for (uint32_t i = 0; i < mt.size(); ++i) {
      const spot::MwNode& tn = mt.node(i);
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
  counts_.templates = int64_t(mw_.size());
  counts_.nodes = int64_t(total_nodes_ - preflop_nodes_);
}

const ActionTree& Blueprint::template_tree(int t) const {
  if (!templates_[size_t(t)]) throw std::logic_error("blueprint: template " + std::to_string(t) + " is three-way");
  return *templates_[size_t(t)];
}

std::pair<int, uint32_t> Blueprint::locate(uint32_t pub) const {
  if (pub < preflop_nodes_ || roots_.empty()) return {-1, 0};
  const auto it = std::upper_bound(roots_.begin(), roots_.end(), pub,
                                   [](uint32_t v, const PostflopRoot& r) { return v < r.first; });
  const int r = int(it - roots_.begin()) - 1;
  return {r, pub - roots_[size_t(r)].first};
}

int64_t Blueprint::pot_chips(int r, uint32_t i, bool contested) const {
  const spot::MultiwayTree& mt = mw_tree_of(r);
  const int64_t post = mt.pot(i) - int64_t(mt.config().starting_pot) - (contested ? mt.uncalled(i) : 0);
  return roots_[size_t(r)].pot + to_chips(post);
}

std::string Blueprint::root_spot(int r, const std::string& board, const std::array<std::string, 2>* ranges) const {
  return spot::postflop_root_spot(spot_json_, *tree_copy_, roots_[size_t(r)].pre, board, ranges);
}

std::string Blueprint::root_spot_n(int r, const std::string& board, const std::vector<std::string>* ranges) const {
  return spot::postflop_root_spot_n(spot_json_, *tree_copy_, roots_[size_t(r)].pre, board, ranges);
}

}  // namespace gs::mccfr::nlhe
