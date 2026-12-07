#include "gsol/summaries.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "gpusolver/cards.hpp"
#include "gsol/json.hpp"

namespace gs::solfile {

namespace {

json::Value num(double d) { return json::Value::number(std::isfinite(d) ? d : 0.0); }
json::Value nums(const std::vector<double>& v) {
  json::Value a = json::Value::array();
  for (double d : v) a.mutable_array().push_back(num(d));
  return a;
}
const char* api_street(api::Street s) {
  switch (s) {
    case api::Street::kPreflop: return "preflop";
    case api::Street::kFlop: return "flop";
    case api::Street::kTurn: return "turn";
    case api::Street::kRiver: return "river";
  }
  return "flop";
}
const char* api_kind(api::NodeKind k) {
  switch (k) {
    case api::NodeKind::kDecision: return "decision";
    case api::NodeKind::kChance: return "chance";
    case api::NodeKind::kTerminalFold: return "terminal_fold";
    case api::NodeKind::kTerminalShowdown: return "terminal_showdown";
  }
  return "decision";
}

// One summary record (the index's `nodes` row without `source`), or null when the node cannot be read.
json::Value node_record(session::SolveBackend& b, const std::string& path) {
  api::NodeQuery q;
  q.path = path;
  q.fields = api::kStrategy | api::kReach | api::kValues | api::kActionValues | api::kEquity;
  q.allow_stale_values = true;
  q.with_line = false;
  const api::NodeView v = b.node(q);
  if (!v.status.ok()) return json::Value::null();
  json::Value r = json::Value::object();
  r.set("path", json::Value::string(v.header.path));
  r.set("street", json::Value::string(api_street(v.header.street)));
  r.set("kind", json::Value::string(api_kind(v.header.kind)));
  r.set("actor", json::Value::number(double(v.header.actor)));
  r.set("pot", json::Value::number(double(v.header.pot)));
  json::Value actions = json::Value::array();
  for (const api::Action& a : v.header.actions) actions.mutable_array().push_back(json::Value::string(a.token));
  r.set("actions", actions);
  r.set("action_freq", nums(v.action_freq));
  if (!v.action_ev_avg.empty()) r.set("action_ev", nums(v.action_ev_avg));
  if (!v.seat_ev.empty()) r.set("seat_ev", nums(v.seat_ev));
  if (!v.seat_equity.empty()) r.set("seat_equity", nums(v.seat_equity));
  if (!v.seat_eqr.empty()) r.set("seat_eqr", nums(v.seat_eqr));
  return r;
}

std::string wrap(uint32_t iteration, json::Value nodes) {
  json::Value v = json::Value::object();
  v.set("iteration", json::Value::number(double(iteration)));
  v.set("nodes", std::move(nodes));
  return json::canonical(v);
}

}  // namespace

std::string summary_nodes_json(session::SolveBackend& b, const Solver& s, uint32_t iteration) {
  const ActionTree& t = s.tree();
  const Street s0 = t.config().initial_street;
  json::Value nodes = json::Value::array();
  for (uint32_t i = 0; i < t.size() && nodes.as_array().size() < kSummaryMaxNodes; ++i) {
    const TreeNode& n = t.node(i);
    if (n.kind != NodeKind::kDecision || n.street != s0) continue;
    json::Value r = node_record(b, s.path(NodeRef{i, 0}));
    if (!r.is_null()) nodes.mutable_array().push_back(std::move(r));
  }
  if (nodes.as_array().empty()) return {};
  return wrap(iteration, std::move(nodes));
}

std::string summary_turns_json(session::SolveBackend& b, const Solver& s, uint32_t iteration) {
  const ActionTree& t = s.tree();
  if (t.config().initial_street != Street::kFlop) return {};
  json::Value nodes = json::Value::array();
  size_t chance = 0;
  for (uint32_t i = 0; i < t.size() && chance < kSummaryMaxChance; ++i) {
    const TreeNode& n = t.node(i);
    if (n.kind != NodeKind::kChance || n.street != Street::kFlop || n.runout) continue;
    ++chance;
    const std::string line = s.path(NodeRef{i, 0});
    const api::ChanceView cv = b.chance(line);
    if (!cv.status.ok()) continue;
    for (const api::CardOutcome& c : cv.cards) {
      if (c.state == api::CardState::kDead) continue;
      json::Value r = node_record(b, line + "/D" + card_string(Card(c.card)));
      if (!r.is_null()) nodes.mutable_array().push_back(std::move(r));
    }
  }
  if (nodes.as_array().empty()) return {};
  return wrap(iteration, std::move(nodes));
}

std::string summary_categories_json(session::SolveBackend&, const Solver&, uint32_t) {
  // E6 hook: classify_board (poker.hpp) answers kUnsupported until E6, so there is nothing to summarize yet.
  // E6 fills this with {"iteration","scheme":"nlhe/1","nodes":[{"path","seats":[{"made":[[id,freq,share]...],
  // "draw_classes":[...]}]}]} at the summary/nodes paths (gui.md §3.8) and documents it in gsol_format.md §4.6.
  return {};
}

std::string values_section(const Solver& s, ValueEvaluator& values, Street street) {
  if (!values.has_values() || street == Street::kRiver) return {};
  const ActionTree& t = s.tree();
  const auto nodes = street_decisions(t, street);
  if (nodes.empty()) return {};
  const uint64_t nb = uint64_t(s.layout().num_boards(street));
  return chunked_section(kChunkKindValues, uint64_t(nodes.size()) * nb, [&](uint64_t r, std::string& rec) {
    const NodeRef at{nodes[size_t(r / nb)], int(r % nb)};
    for (int seat = 0; seat < 2; ++seat) {
      const NodeValues nv = values.node_values(at, seat, ValueEvaluator::kValues | ValueEvaluator::kEquity);
      const size_t n = nv.reach.size();
      double mx = 0;
      for (size_t h = 0; h < n; ++h)
        if (nv.matchups[h] > 0 && std::isfinite(nv.ev[h])) mx = std::max(mx, std::fabs(double(nv.ev[h])));
      const float scale = mx > 0 ? float(mx / 32767.0) : 0.f;
      const size_t at0 = rec.size();
      rec.resize(at0 + 4 + n * 4);
      char* p = rec.data() + at0;
      std::memcpy(p, &scale, 4);
      p += 4;
      for (size_t h = 0; h < n; ++h, p += 2) {
        int16_t q = kNoValueI16;
        if (nv.matchups[h] > 0 && std::isfinite(nv.ev[h]))
          q = scale > 0 ? int16_t(std::clamp(std::lround(double(nv.ev[h]) / double(scale)), -32767L, 32767L)) : 0;
        std::memcpy(p, &q, 2);
      }
      for (size_t h = 0; h < n; ++h, p += 2) {
        const double e = std::isfinite(nv.equity[h]) ? std::clamp(double(nv.equity[h]), 0.0, 1.0) : 0.0;
        const uint16_t q = uint16_t(std::lround(e * 65535.0));
        std::memcpy(p, &q, 2);
      }
    }
  });
}

std::vector<OptionalSection> optional_sections(session::SolveBackend& b, const Solver& s, ValueEvaluator* values,
                                               uint32_t iteration) {
  std::vector<OptionalSection> out;
  if (std::string j = summary_nodes_json(b, s, iteration); !j.empty()) out.push_back({"summary/nodes", "json", "", std::move(j)});
  if (std::string j = summary_turns_json(b, s, iteration); !j.empty()) out.push_back({"summary/turns", "json", "", std::move(j)});
  if (std::string j = summary_categories_json(b, s, iteration); !j.empty())
    out.push_back({"summary/categories", "json", "", std::move(j)});
  if (values)
    for (Street st : {Street::kFlop, Street::kTurn})
      if (std::string v = values_section(s, *values, st); !v.empty())
        out.push_back({std::string("values/") + section_street(st), "chunked", section_street(st), std::move(v)});
  return out;
}

std::vector<OptionalSection> state_sections(const Solver& s, const Arena& arena) {
  std::vector<OptionalSection> out;
  for (Street st : {Street::kFlop, Street::kTurn, Street::kRiver})
    if (std::string b = state_section(s, arena, st); !b.empty())
      out.push_back({std::string("state/") + section_street(st), "chunked", section_street(st), std::move(b)});
  return out;
}

}  // namespace gs::solfile
