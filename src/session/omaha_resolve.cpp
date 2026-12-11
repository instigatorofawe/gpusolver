#include "session/omaha_resolve.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

namespace gs::session {

ActionTree river_subtree(const ActionTree& t, uint32_t root, std::vector<int32_t>& node_map) {
  if (root >= t.size()) throw std::invalid_argument("river_subtree: no such node");
  const TreeNode& r = t.node(root);
  if (r.street != Street::kRiver || r.kind != NodeKind::kDecision || r.parent < 0 ||
      t.node(uint32_t(r.parent)).kind != NodeKind::kChance)
    throw std::invalid_argument("river_subtree: not a river decision below a deal");
  std::vector<uint32_t> ids, stack{root};
  while (!stack.empty()) {
    const uint32_t i = stack.back();
    stack.pop_back();
    ids.push_back(i);
    for (uint32_t c : t.children(i)) stack.push_back(c);
  }
  std::sort(ids.begin(), ids.end());  // the template's order restricted to the subtree stays an engine order
  node_map.assign(t.size(), -1);
  for (size_t i = 0; i < ids.size(); ++i) node_map[ids[i]] = int32_t(i);

  const int32_t c = r.commit[0];  // equal for both seats after a deal
  TreeConfig cfg = t.config();
  cfg.initial_street = Street::kRiver;
  cfg.starting_pot = t.pot(root);
  cfg.effective_stack -= c;
  cfg.edits.clear();  // the stored nodes are the tree; edits only shaped the template
  std::vector<StoredTreeNode> recs;
  recs.reserve(ids.size());
  for (uint32_t id : ids) {
    const TreeNode& n = t.node(id);
    StoredTreeNode s;
    s.kind = n.kind;
    s.street = n.street;
    s.player = n.kind == NodeKind::kDecision || n.kind == NodeKind::kFold ? n.player : uint8_t(0);
    s.num_children = n.num_children;
    s.runout = n.runout;
    s.commit = {n.commit[0] - c, n.commit[1] - c};
    s.pot = cfg.starting_pot + s.commit[0] + s.commit[1];
    if (id == root) {
      s.parent = -1;
      s.child_index = 0xFF;
      s.action = Action{};
    } else {
      s.parent = node_map[size_t(n.parent)];
      s.action = n.action;
      const auto ch = t.children(uint32_t(n.parent));
      s.child_index = uint8_t(std::find(ch.begin(), ch.end(), id) - ch.begin());
    }
    recs.push_back(s);
  }
  return ActionTree::from_stored(std::move(cfg), recs);
}

std::vector<float> RiverSubgame::strategy(const ActionTree& full_tree, uint32_t node, int full_hands) const {
  const TreeNode& n = full_tree.node(node);
  const int k = n.num_children;
  std::vector<float> out(size_t(k) * size_t(full_hands), 1.0f / float(k));
  if (!solved()) return out;
  const int32_t sub = node < node_map.size() ? node_map[node] : -1;
  if (sub < 0) throw std::logic_error("RiverSubgame: node outside the subgame");
  const std::vector<float>& st = avg[size_t(sub)];
  const auto& map = to_full[n.player];
  const size_t nh = map.size();
  for (int a = 0; a < k; ++a)
    for (size_t j = 0; j < nh; ++j)
      out[size_t(a) * size_t(full_hands) + size_t(map[j])] = st[size_t(a) * nh + j];
  return out;
}

size_t RiverSubgame::memory_bytes() const {
  size_t b = sizeof(RiverSubgame) + node_map.size() * sizeof(int32_t) + avg.size() * sizeof(std::vector<float>);
  for (int p = 0; p < 2; ++p) b += to_full[size_t(p)].size() * sizeof(int32_t) + weights[size_t(p)].size() * sizeof(float);
  if (tree) b += tree->size() * (sizeof(TreeNode) + sizeof(uint32_t));
  for (const auto& v : avg) b += v.size() * sizeof(float);
  return b;
}

std::shared_ptr<const RiverSubgame> resolve_river(const OmahaSolver& full, const ActionTree& tree, uint32_t root,
                                                  const std::vector<Card>& cards,
                                                  const std::array<std::vector<float>, 2>& reach,
                                                  const ResolveParams& params) {
  auto g = std::make_shared<RiverSubgame>();
  g->tree = std::make_unique<ActionTree>(river_subtree(tree, root, g->node_map));
  std::array<HandSet, 2> hs;
  for (int p = 0; p < 2; ++p) {
    const HandSet& h = full.hands(p);
    const auto& r = reach[size_t(p)];
    if (int(r.size()) != h.size()) throw std::invalid_argument("resolve_river: reach size");
    HandSet& o = hs[size_t(p)];
    o.k = h.k;
    for (int i = 0; i < h.size(); ++i) {
      const float w = r[size_t(i)];
      if (!(w > 0.f) || !std::isfinite(w)) continue;
      o.ids.push_back(h.ids[size_t(i)]);
      o.cards.push_back(h.cards[size_t(i)]);
      o.masks.push_back(h.masks[size_t(i)]);
      o.weights.push_back(w);
      g->to_full[size_t(p)].push_back(i);
    }
  }
  auto unreachable = [&] {
    g->avg.clear();
    g->to_full = {};
    g->weights = {};
    return g;
  };
  if (hs[0].size() == 0 || hs[1].size() == 0) return unreachable();
  for (int p = 0; p < 2; ++p) g->weights[size_t(p)] = hs[size_t(p)].weights;
  OmahaSolverOptions o;
  o.num_threads = params.threads;
  o.qos = params.qos;
  std::unique_ptr<OmahaSolver> solver;  // freed with its pool, regrets and workspaces when the solve ends
  try {
    solver = std::make_unique<OmahaSolver>(*g->tree, cards, std::move(hs), full.variant(), o);
  } catch (const std::invalid_argument& e) {
    // Every hand pair shares a card: the river is reached by both seats only in hands that cannot meet.
    if (std::string(e.what()).find("no valid hand pair") == std::string::npos) throw;
    return unreachable();
  }
  const int every = std::max(1, params.check_every);
  while (int(g->iterations) < params.max_iterations) {
    const int n = std::min(every, params.max_iterations - int(g->iterations));
    solver->iterate(n);
    g->iterations += uint32_t(n);
    g->exploitability_pct = solver->exploitability_pct();
    if (params.on_batch) params.on_batch(g->iterations);
    if (g->exploitability_pct <= params.target_pct) break;
  }
  g->avg.resize(g->tree->size());
  for (uint32_t i = 0; i < g->tree->size(); ++i)
    if (g->tree->node(i).kind == NodeKind::kDecision) g->avg[i] = solver->average_strategy({i, 0});
  return g;
}

// ---------------------------------------------------------------------------------------------------------
// PL6w: values of browse-only solutions at river nodes (pl6.md §10.3)
// ---------------------------------------------------------------------------------------------------------

std::unique_ptr<RiverEval> river_eval(const OmahaSolver& full, const ActionTree& tree, uint32_t root,
                                      const std::vector<Card>& cards,
                                      const std::array<std::vector<float>, 2>& reach,
                                      const std::function<std::vector<float>(uint32_t)>& strategy,
                                      int threads, ThreadQos qos) {
  auto e = std::make_unique<RiverEval>();
  if (tree.node(root).parent < 0 && tree.config().initial_street == Street::kRiver) {
    e->tree = &tree;
    e->node_map.resize(tree.size());
    for (uint32_t i = 0; i < tree.size(); ++i) e->node_map[i] = int32_t(i);
  } else {
    e->owned = std::make_unique<ActionTree>(river_subtree(tree, root, e->node_map));
    e->tree = e->owned.get();
  }
  std::array<HandSet, 2> hs;
  for (int p = 0; p < 2; ++p) {
    const HandSet& h = full.hands(p);
    const auto& r = reach[size_t(p)];
    if (int(r.size()) != h.size()) throw std::invalid_argument("river_eval: reach size");
    e->full_hands[size_t(p)] = h.size();
    HandSet& o = hs[size_t(p)];
    o.k = h.k;
    for (int i = 0; i < h.size(); ++i) {
      const float w = r[size_t(i)];
      if (!(w > 0.f) || !std::isfinite(w)) continue;
      o.ids.push_back(h.ids[size_t(i)]);
      o.cards.push_back(h.cards[size_t(i)]);
      o.masks.push_back(h.masks[size_t(i)]);
      o.weights.push_back(w);
      e->to_full[size_t(p)].push_back(i);
    }
  }
  if (hs[0].size() == 0 || hs[1].size() == 0) return e;  // unreachable: no solver
  OmahaSolverOptions o;
  o.num_threads = threads;
  o.qos = qos;
  try {
    e->solver = std::make_unique<OmahaSolver>(*e->tree, cards, std::move(hs), full.variant(), o);
  } catch (const std::invalid_argument& ex) {
    if (std::string(ex.what()).find("no valid hand pair") == std::string::npos) throw;
    return e;  // every pair shares a card
  }
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const int32_t sub = e->node_map[i];
    if (sub < 0 || tree.node(i).kind != NodeKind::kDecision) continue;
    const int p = tree.node(i).player;
    const std::vector<float> st = strategy(i);
    const auto& map = e->to_full[size_t(p)];
    const size_t nh = map.size(), fh = size_t(e->full_hands[size_t(p)]);
    const int k = tree.node(i).num_children;
    std::vector<float> row(size_t(k) * nh);
    for (int a = 0; a < k; ++a)
      for (size_t j = 0; j < nh; ++j) row[size_t(a) * nh + j] = st[size_t(a) * fh + size_t(map[j])];
    e->solver->set_average_strategy({uint32_t(sub), 0}, row.data());
  }
  return e;
}

namespace {
std::vector<float> sub_of(const std::vector<float>& full, const std::vector<int32_t>& map) {
  std::vector<float> s(map.size());
  for (size_t j = 0; j < map.size(); ++j) s[j] = full[size_t(map[j])];
  return s;
}
std::vector<float> full_of(const std::vector<float>& sub, const std::vector<int32_t>& map, int full_n,
                           int rows = 1) {
  std::vector<float> f(size_t(rows) * size_t(full_n), 0.f);
  const size_t nh = map.size();
  for (int a = 0; a < rows; ++a)
    for (size_t j = 0; j < nh; ++j) f[size_t(a) * size_t(full_n) + size_t(map[j])] = sub[size_t(a) * nh + j];
  return f;
}
}  // namespace

OmahaNodeValues RiverEval::values(uint32_t node, const std::array<std::vector<float>, 2>& reach,
                                  bool action_ev) {
  OmahaNodeValues out;
  if (!solver) {
    for (int p = 0; p < 2; ++p) {
      out.ev[size_t(p)].assign(size_t(full_hands[size_t(p)]), 0.f);
      out.matchups[size_t(p)].assign(size_t(full_hands[size_t(p)]), 0.f);
    }
    return out;
  }
  const int32_t sub = node < node_map.size() ? node_map[node] : -1;
  if (sub < 0) throw std::logic_error("RiverEval: node outside the subtree");
  const std::array<std::vector<float>, 2> r = {sub_of(reach[0], to_full[0]), sub_of(reach[1], to_full[1])};
  const OmahaNodeValues v = solver->node_values({uint32_t(sub), 0}, r, action_ev);
  for (int p = 0; p < 2; ++p) {
    out.ev[size_t(p)] = full_of(v.ev[size_t(p)], to_full[size_t(p)], full_hands[size_t(p)]);
    out.matchups[size_t(p)] = full_of(v.matchups[size_t(p)], to_full[size_t(p)], full_hands[size_t(p)]);
  }
  if (!v.action_ev.empty()) {
    const int p = tree->node(uint32_t(sub)).player;
    const int k = tree->node(uint32_t(sub)).num_children;
    out.action_ev = full_of(v.action_ev, to_full[size_t(p)], full_hands[size_t(p)], k);
  }
  return out;
}

std::vector<float> RiverEval::equity(uint32_t node, int trav, const std::vector<float>& opp_reach) {
  if (!solver) return std::vector<float>(size_t(full_hands[size_t(trav)]), 0.f);
  const int32_t sub = node < node_map.size() ? node_map[node] : -1;
  if (sub < 0) throw std::logic_error("RiverEval: node outside the subtree");
  const std::vector<float> e =
      solver->node_equity({uint32_t(sub), 0}, trav, sub_of(opp_reach, to_full[size_t(1 - trav)]));
  if (e.empty()) return {};
  return full_of(e, to_full[size_t(trav)], full_hands[size_t(trav)]);
}

size_t RiverEval::memory_bytes() const {
  size_t b = sizeof(RiverEval) + node_map.size() * sizeof(int32_t);
  for (const auto& m : to_full) b += m.size() * sizeof(int32_t);
  if (owned) b += owned->size() * (sizeof(TreeNode) + sizeof(uint32_t));
  if (solver) b += solver->memory_bytes();
  return b;
}

}  // namespace gs::session
