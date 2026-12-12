// MC21a: describe_tree / spot_outline for preflop-rooted spots (docs/design/mc21.md §7.2; gui_contracts.md §4.4).
// The rules tree with tree.edits applied, compiled with provenance: per node its C4 path and edit selector, the
// rule that gave the base menu, the edits applied, the actions of the rules alone where edits changed them, and
// per action its sources; per edit its status. Flop roots are chance nodes with no child (the outline of a
// preflop-rooted spot stops at the flop, as a preflop_only solution does).
#include <algorithm>
#include <nlohmann/json.hpp>

#include "api/stub/mccfr_stub.hpp"
#include "api/v02_queries.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "spot/spot.hpp"

namespace gs::api::detail {

namespace mc = gs::mccfr::rules;
using nlohmann::json;

namespace {

// The gs.spot/2 of a gs.spot/2 or gs.spotdoc/2 text (null if neither parses as an object).
json spot_of(const std::string& text) {
  json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
  if (!j.is_object()) return json();
  if (j.contains("schema") && j["schema"] == "gs.spotdoc/2" && j.contains("spot") && j["spot"].is_object())
    return std::move(j["spot"]);
  return j;
}

}  // namespace

bool preflop_rooted_spot(const std::string& text) {
  const json j = spot_of(text);
  if (!j.is_object()) return false;
  const json* s = &j;
  const json* st = s->contains("start") && (*s)["start"].is_object() ? &(*s)["start"] : nullptr;
  const json* tr = s->contains("tree") && (*s)["tree"].is_object() ? &(*s)["tree"] : nullptr;
  const bool has_street = st && st->contains("street");
  const bool preflop_street = has_street && (*st)["street"] == "preflop";
  const bool rules_tree = tr && tr->contains("kind") && (*tr)["kind"] == "rules";
  return preflop_street || (rules_tree && !has_street);  // check_spot's routing (spot.cpp)
}

namespace {

SizeSource api_source(const mc::PreflopTree& t, int32_t id, const mc::ActionSource& a) {
  const mc::RulesSpot& sp = t.spot();
  SizeSource s;
  s.street = Street::kPreflop;
  s.seat = t.node(id).actor;
  s.merged = a.merged;
  s.clamped_min = a.clamped_min;
  s.clamped_max = a.clamped_max;
  switch (a.kind) {
    case mc::ActionSource::kRule:
    case mc::ActionSource::kDefault:
      s.kind = SizeSourceKind::kPreflopRule;
      s.rule_index = a.kind == mc::ActionSource::kRule ? a.index : -1;
      if (a.kind == mc::ActionSource::kRule && a.size >= 0)
        s.expr = mc::raise_size_text(sp.preflop[size_t(a.index)].raise[size_t(a.size)]);
      break;
    case mc::ActionSource::kCap:
      s.kind = SizeSourceKind::kPreflopCap;
      break;
    case mc::ActionSource::kEditSetMenu:
    case mc::ActionSource::kEditAddSize:
    case mc::ActionSource::kEditPattern: {
      s.kind = a.kind == mc::ActionSource::kEditSetMenu   ? SizeSourceKind::kEditSetMenu
               : a.kind == mc::ActionSource::kEditAddSize ? SizeSourceKind::kEditAddSize
                                                          : SizeSourceKind::kEditPattern;
      s.edit_index = a.index;
      const mc::PreflopEdit& e = sp.edits[size_t(a.index)];
      if (a.size >= 0)
        s.expr = mc::raise_size_text(e.op == mc::PreflopEdit::Op::kAddSize ? e.size : e.raise[size_t(a.size)]);
      break;
    }
  }
  return s;
}

OutlineNode outline_node(const mc::PreflopTree& t, int32_t id) {
  const mc::Node& nd = t.node(id);
  OutlineNode o;
  o.path = t.path(id);
  o.selector = t.selector(id);
  o.kind = nd.kind == mc::NodeKind::kDecision ? NodeKind::kDecision
           : nd.kind == mc::NodeKind::kFold   ? NodeKind::kTerminalFold
           : nd.kind == mc::NodeKind::kFlopRoot ? NodeKind::kChance
                                                : NodeKind::kTerminalShowdown;
  o.actor = nd.kind == mc::NodeKind::kDecision ? nd.actor : -1;
  o.pot = t.pot(id);
  o.street = Street::kPreflop;
  o.index_in_parent = nd.parent < 0 ? -1 : int32_t(nd.index_in_parent);
  for (int q = 0; q < t.seats(); ++q) {
    o.stacks.push_back(t.behind(id, q));
    o.committed.push_back(t.commit(id)[size_t(q)] + t.dead()[size_t(q)]);
  }
  if (nd.kind == mc::NodeKind::kFlopRoot) o.pot_type = mc::pot_type_name(nd.pot_type);
  if (nd.kind != mc::NodeKind::kDecision) return o;
  o.rule = nd.rule;
  o.child_count = nd.num_edges;
  const auto es = t.edges(id);
  for (int i = 0; i < int(es.size()); ++i) {
    o.actions.push_back(stub::preflop_action(t, id, es[size_t(i)]));
    ActionProvenance prov;
    for (const mc::ActionSource& a : t.sources(id, i)) prov.sources.push_back(api_source(t, id, a));
    o.action_provenance.push_back(std::move(prov));
  }
  for (int16_t e : t.edits_at(id)) o.edits.push_back(e);
  for (const mc::Edge& e : t.base_actions(id)) o.base_actions.push_back(stub::preflop_action(t, id, e));
  return o;
}

}  // namespace

TreeDescription describe_preflop(const std::string& spot_json, const std::string& from_path, int32_t depth) {
  TreeDescription d;
  d.preflop = true;
  d.outline.from_path = from_path;
  const spot::CheckResult c = spot::check_preflop(spot_json);
  Status first;
  if (const Diagnostic* e = c.first_error())
    first = {c.legacy ? Code::kFormat : Code::kInvalidArgument, e->message, e->pointer};
  mc::CompileOptions o;
  o.provenance = true;
  const mc::CompileResult cr = mc::compile_json(spot_of(spot_json).dump(), o);
  if (!cr.built) {
    d.status = first.ok() ? Status{Code::kInvalidArgument, "the preflop tree could not be built", "/tree"} : first;
    d.outline.status = d.status;
    return d;
  }
  const mc::PreflopTree& t = cr.tree;
  // The whole tree: counts, the depth of every node.
  std::vector<int32_t> line_len(t.size(), 0);
  for (int32_t id = 1; id < int32_t(t.size()); ++id) {
    line_len[size_t(id)] = line_len[size_t(t.node(id).parent)] + 1;
    d.max_depth = std::max(d.max_depth, line_len[size_t(id)]);
  }
  // MC21b: subtree sizes (ids are pre-order, so a reverse pass adds every node into its parent), and the
  // decisions edits apply at.
  std::vector<int64_t> sub_dec(t.size(), 0), sub_flop(t.size(), 0);
  for (int32_t id = int32_t(t.size()) - 1; id >= 0; --id) {
    const mc::Node& nd = t.node(id);
    sub_dec[size_t(id)] += nd.kind == mc::NodeKind::kDecision ? 1 : 0;
    sub_flop[size_t(id)] += nd.kind == mc::NodeKind::kFlopRoot ? 1 : 0;
    if (nd.parent >= 0) {
      sub_dec[size_t(nd.parent)] += sub_dec[size_t(id)];
      sub_flop[size_t(nd.parent)] += sub_flop[size_t(id)];
    }
  }
  for (int32_t id = 0; id < int32_t(t.size()); ++id) {
    const mc::Node& nd = t.node(id);
    if (nd.kind != mc::NodeKind::kDecision || t.edits_at(id).empty()) continue;
    PreflopEditedNode e;
    e.path = t.path(id);
    e.selector = t.selector(id);
    e.actor = nd.actor;
    e.rule = nd.rule;
    for (int16_t x : t.edits_at(id)) e.edits.push_back(x);
    e.changed = !t.base_actions(id).empty();
    d.edited.push_back(std::move(e));
  }
  const mc::TreeCounts& k = t.counts();
  d.total_nodes = int64_t(t.size());
  d.decision_nodes = k.decisions;
  d.chance_nodes = k.flop_roots;
  d.fold_nodes = k.fold_terminals;
  d.showdown_nodes = k.allin_terminals;
  d.streets.push_back({Street::kPreflop, k.decisions, 0});
  d.flop_roots_by_pot_type.assign(k.flop_by_pot_type.begin(), k.flop_by_pot_type.end());
  d.allin_by_players.assign(k.allin_by_players.begin(), k.allin_by_players.end());
  for (size_t i = 0; i < cr.edits.size(); ++i) {
    const mc::EditStatus& s = cr.edits[i];
    PreflopEditStatus x;
    x.index = int32_t(i);
    x.status = mc::edit_status_name(s.status);
    x.decisions = s.decisions;
    x.changed = s.changed;
    if (s.node >= 0) {
      x.path = t.path(s.node);
      x.selector = t.selector(s.node);
    }
    x.stale_step = s.stale_step;
    x.message = s.message;
    d.edits.push_back(std::move(x));
  }
  d.spot_key = c.spot_key;
  d.normalized_json = c.normalized_json;
  d.status = first;

  // The outline from `from_path`: a C4 path, or an edit selector.
  TreeOutline& out = d.outline;
  out.total_nodes = int64_t(t.size());
  int32_t start = -1;
  const mc::PathWalk w = t.walk(from_path);
  if (w.error == mc::PathWalk::kOk) {
    start = w.line.back();
  } else {
    std::vector<mc::SelStep> sel;
    if (mc::parse_selector(from_path, sel)) {
      const mc::SelectorWalk sw = t.walk_selector(sel);
      if (sw.ok) start = sw.line.back();
    }
  }
  if (start < 0) {
    const bool bad = w.error == mc::PathWalk::kMalformed || w.error == mc::PathWalk::kSeatMismatch;
    out.status = {bad ? Code::kInvalidArgument : Code::kNotFound,
                  bad ? "malformed path or seat mismatch" : "no such node in the preflop tree", w.location};
    if (d.status.ok()) d.status = out.status;
    return d;
  }
  out.status = first;
  out.from_path = t.path(start);
  // Node ids are pre-order: the subtree of `start` is the run of ids after it whose parent is inside it.
  std::vector<int32_t> rel(t.size(), -1), index(t.size(), -1);
  rel[size_t(start)] = 0;
  for (int32_t id = start; id < int32_t(t.size()); ++id) {
    if (id != start) {
      const int32_t p = t.node(id).parent;
      if (p < start || rel[size_t(p)] < 0) break;
      rel[size_t(id)] = rel[size_t(p)] + 1;
    }
    if (depth >= 0 && rel[size_t(id)] > depth) continue;
    if (int32_t(out.nodes.size()) >= kOutlineMaxNodes) {
      out.truncated = true;
      break;
    }
    OutlineNode n = outline_node(t, id);
    n.depth = rel[size_t(id)];
    n.subtree_decisions = sub_dec[size_t(id)];
    n.subtree_flop_roots = sub_flop[size_t(id)];
    if (id == start) {
      n.index_in_parent = -1;
    } else {
      n.parent = index[size_t(t.node(id).parent)];
    }
    index[size_t(id)] = int32_t(out.nodes.size());
    out.nodes.push_back(std::move(n));
  }
  return d;
}

}  // namespace gs::api::detail
