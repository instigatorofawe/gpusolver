// Test support for the rule compiler (MC3). See rules_testing.hpp.
#include "mccfr/rules_testing.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gs::mccfr::rules::testing {

json case_spot(const json& golden, const json& c) {
  const int n = c.at("seats").get<int>();
  const double bb = golden.at("game").at("bb").get<double>();
  const std::vector<std::string> names = position_names(n);
  json seats = json::array();
  for (int i = 0; i < n; ++i) {
    const double s =
        c.contains("stacks_bb") ? c["stacks_bb"][size_t(i)].get<double>() : c.at("stack_bb").get<double>();
    seats.push_back({{"id", names[size_t(i)]}, {"stack", std::llround(s * bb)}});
  }
  json game = golden.at("game");
  if (c.contains("game")) game.update(c["game"]);  // PL3r: case-level game members, e.g. {"limit": "pl"}
  if (c.contains("ante_bb"))
    game["ante"] = {{"mode", c.value("ante_mode", "each")},
                    {"amount", std::llround(c["ante_bb"].get<double>() * bb)}};
  json tree = golden.at("profiles").at(c.at("profile").get<std::string>()).at("tree");
  if (c.contains("max_postflop_players")) tree["max_postflop_players"] = c["max_postflop_players"];
  if (c.contains("capped_raises")) tree["capped_raises"] = c["capped_raises"];  // MC20a
  if (c.contains("open_limps")) tree["open_limps"] = c["open_limps"];  // MC21a
  if (c.contains("edits")) tree["edits"] = c["edits"];
  return {{"schema", "gs.spot/2"},
          {"game", game},
          {"seats", seats},
          {"start", {{"street", "preflop"}}},
          {"tree", tree}};
}

json counts_json(const TreeCounts& c) {
  json by_players = json::object(), by_type = json::object();
  for (size_t k = 0; k < c.allin_by_players.size(); ++k)
    if (c.allin_by_players[k]) by_players[std::to_string(k)] = c.allin_by_players[k];
  for (int t = 0; t < kPotTypes; ++t)
    if (c.flop_by_pot_type[size_t(t)]) by_type[pot_type_name(PotType(t))] = c.flop_by_pot_type[size_t(t)];
  return {{"decision_nodes", c.decisions},
          {"actions", c.actions},
          {"infosets", c.decisions * 169},
          {"infoset_actions", c.actions * 169},
          {"fold_terminals", c.fold_terminals},
          {"allin_terminals", c.allin_terminals},
          {"allin_terminals_by_players", by_players},
          {"flop_roots", c.flop_roots},
          {"flop_roots_by_pot_type", by_type},
          {"max_actions", c.max_actions}};
}

json path_vectors(const PreflopTree& t, const std::string& name) {
  json nodes = json::array();
  const int n = t.seats();
  for (int32_t id = 0; id < int32_t(t.size()); ++id) {
    const Node& nd = t.node(id);
    json committed = json::array(), stacks = json::array(), live = json::array();
    for (int q = 0; q < n; ++q) {
      committed.push_back(t.commit(id)[size_t(q)] + t.dead()[size_t(q)]);
      stacks.push_back(t.behind(id, q));
      live.push_back(t.is_live(id, q) ? 1 : 0);
    }
    const char* kind = nd.kind == NodeKind::kDecision   ? "N"
                       : nd.kind == NodeKind::kFold     ? "F"
                       : nd.kind == NodeKind::kShowdown ? "S"
                                                        : "D";
    json v = {{"path", t.path(id)},     {"kind", kind},     {"pot", t.pot(id)},
              {"committed", committed}, {"stacks", stacks}, {"live", live}};
    if (nd.kind == NodeKind::kDecision) {
      v["actor"] = nd.actor;
      json acts = json::array();
      for (const Edge& e : t.edges(id)) acts.push_back(PreflopTree::token(e));
      v["actions"] = acts;
    }
    if (nd.kind == NodeKind::kFlopRoot) v["pot_type"] = pot_type_name(nd.pot_type);
    if (!t.spot().edits.empty()) v["selector"] = t.selector(id);  // MC21a
    nodes.push_back(std::move(v));
  }
  return {{"schema", "gs.pathvectors/2"},
          {"name", name},
          {"seats", t.spot().ids},
          {"positions", t.positions()},
          {"nodes", nodes}};
}

json diagnostics_json(const Diagnostics& d) {
  json out = json::array();
  for (const Diagnostic& x : d)
    out.push_back({{"severity", x.severity == Diagnostic::kError     ? "error"
                                : x.severity == Diagnostic::kWarning ? "warning"
                                                                     : "info"},
                   {"pointer", x.pointer},
                   {"message", x.message}});
  return out;
}

json edit_statuses_json(const CompileResult& r) {
  json out = json::array();
  for (const EditStatus& e : r.edits)
    out.push_back({edit_status_name(e.status), e.decisions, e.changed, e.stale_step});
  return out;
}

json edit_diagnostics_json(const CompileResult& r) {
  std::vector<std::pair<std::string, std::string>> v;
  for (const Diagnostic& d : r.diagnostics)
    if (d.pointer.rfind("/tree/edits", 0) == 0 && d.pointer.find("/when") == std::string::npos)  // not the parser's
      v.emplace_back(d.severity == Diagnostic::kError ? "error" : d.severity == Diagnostic::kWarning ? "warning" : "info",
                     d.pointer);
  std::sort(v.begin(), v.end());
  json out = json::array();
  for (const auto& [sev, ptr] : v) out.push_back({sev, ptr});
  return out;
}

std::vector<std::string> compare_expect(const json& expect, const json& got) {
  std::vector<std::string> out;
  for (const auto& [k, v] : expect.items())
    if (!got.contains(k) || got[k] != v)
      out.push_back(k + ": expected " + v.dump() + ", got " + (got.contains(k) ? got[k].dump() : "nothing"));
  return out;
}

namespace {

// splitmix64: a portable stream (std:: distributions differ between standard libraries).
struct Rng {
  uint64_t s;
  uint64_t next() {
    uint64_t z = (s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
  }
  double uniform() { return double(next() >> 11) * 0x1.0p-53; }
  int range(int lo, int hi) { return lo + int(next() % uint64_t(hi - lo + 1)); }  // inclusive
  template <class T>
  const T& pick(const std::vector<T>& v) {
    return v[next() % v.size()];
  }
  template <class T>
  std::vector<T> sample(std::vector<T> v, int k) {  // k distinct elements, random order
    for (int i = 0; i < k; ++i) std::swap(v[size_t(i)], v[size_t(i) + next() % (v.size() - size_t(i))]);
    v.resize(size_t(k));
    return v;
  }
};

// MC21a (compiler_diff.py random_edits): 1-12 edits drawn from the base tree's decisions.
json random_edits(const json& doc, Rng& r) {
  CompileOptions co;
  co.max_nodes = 20000;
  const CompileResult base = compile_json(doc.dump(), co);
  if (!base.ok || base.tree.decision_nodes().empty()) return json::array();
  const PreflopTree& t = base.tree;
  const bool pl = doc["game"].value("limit", "nl") == "pl";
  const std::vector<std::string> sizes{"2bb", "2.5bb", "3x", "4x", "2.2x", "3x+1bb/caller", "1c", "0.5bb", "500bb",
                                       "11bb", "13bb", "1.1x", "9x", "250c"};
  const std::vector<std::string> positions{"SB", "BB", "BTN", "CO", "HJ", "UTG", "LJ"};
  const std::vector<std::string> facings{"unopened", "limp", "raise", "allin"};
  const std::vector<std::string> acts{"fold", "check", "call", "raise", "allin"};
  auto when = [&]() {
    json w = json::object();
    const int k = r.range(1, 3);
    for (int i = 0; i < k; ++i) switch (r.range(0, 7)) {
        case 0: w["level"] = r.range(0, 3); break;
        case 1: w["facing"] = r.sample(facings, r.range(1, 2)); break;
        case 2: w["position"] = r.sample(positions, r.range(1, 3)); break;
        case 3: w["aggressor_position"] = r.sample(positions, r.range(1, 3)); break;
        case 4: w["opener_position"] = r.sample(positions, r.range(1, 3)); break;
        case 5: w["in_pot_after_lte"] = r.range(1, 3); break;
        case 6: w["ip_vs_aggressor"] = r.uniform() < 0.5; break;
        default: w["level_gte"] = r.range(0, 3); break;
      }
    return w;
  };
  json edits = json::array();
  const int n = r.range(1, 12);
  for (int k = 0; k < n; ++k) {
    const int32_t id = r.pick(t.decision_nodes());
    json e = json::object();
    const double tgt = r.uniform();
    const bool node = tgt < 0.55;
    if (node || tgt >= 0.85) {
      std::string at = t.selector(id);
      const double f = r.uniform();
      if (f < 0.15) {
        at = t.path(id);
      } else if (f < 0.25 && at != "-") {  // steps without seats
        std::string x;
        size_t b = 0;
        while (b <= at.size()) {
          const size_t end = std::min(at.find('/', b), at.size());
          const std::string step = at.substr(b, end - b);
          x += (x.empty() ? "" : "/") + step.substr(step.find(':') + 1);
          b = end + 1;
        }
        at = x;
      }
      if (r.uniform() < 0.1) at = at == "-" ? "R2of2" : at + "/" + r.pick(std::vector<std::string>{"F", "R", "R1of2", "A"});
      e["at"] = at;
    }
    if (!node) e["when"] = when();
    const double op = r.uniform();
    if (op < 0.4) {
      e["op"] = "set_menu";
      if (r.uniform() < 0.7) {
        json allow = r.sample(acts, r.range(1, 4));
        for (json& a : allow)
          if (pl && a == "allin" && r.uniform() < 0.5) a = "max";
        e["allow"] = allow;
      }
      if (!e.contains("allow") || r.uniform() < 0.6) e["raise"] = r.sample(sizes, r.range(0, 3));
    } else if (op < 0.7) {
      e["op"] = "add_size";
      e["size"] = r.pick(sizes);
    } else {
      e["op"] = "remove_action";
      int nraise = 0;
      for (const Edge& x : t.edges(id)) nraise += x.kind == ActKind::kRaise;
      if (e.contains("when") || nraise == 0 || r.uniform() < 0.5) {
        e["action"] = r.pick(std::vector<std::string>{"F", "X", "C", "A"});
      } else {
        if (r.uniform() < 0.25) nraise = r.range(1, 3);
        const int rank = r.range(1, nraise);
        e["action"] = nraise == 1 ? std::string("R") : "R" + std::to_string(rank) + "of" + std::to_string(nraise);
      }
    }
    edits.push_back(std::move(e));
  }
  return edits;
}

}  // namespace

json random_spot(uint64_t seed, uint64_t index, const FuzzOptions& o) {
  Rng r{seed * 0x100000001b3ull ^ (index + 1) * 0x9e3779b97f4a7c15ull};
  r.next();
  const std::vector<std::string> acts{"fold", "check", "call", "raise", "allin"};
  const std::vector<std::string> facings{"unopened", "limp", "raise", "allin"};
  const std::vector<std::string> positions{"SB", "BB",  "BTN",   "CO",    "HJ",
                                           "LJ", "UTG", "UTG+1", "UTG+2", "UTG+3"};
  const std::vector<std::string> sizes{"2bb",           "2.5bb", "3x",   "4x",    "2.2x",
                                       "3x+1bb/caller", "1c",    "250c", "2.25bb"};
  std::vector<int> seat_counts;
  for (int n = 2; n <= std::max(2, o.max_seats); ++n)
    for (int w = 0; w < (n <= 4 ? 2 : 1); ++w) seat_counts.push_back(n);  // small tables twice as often
  const int n = r.pick(seat_counts);
  auto rule = [&]() {
    json w = json::object();
    if (r.uniform() < 0.5) w["level"] = r.range(0, 3);
    if (r.uniform() < 0.1) w["level_gte"] = r.range(1, 3);
    if (r.uniform() < 0.3) w["facing"] = r.sample(facings, r.range(1, 2));
    if (r.uniform() < 0.2) w["position"] = r.sample(positions, r.range(1, 3));
    if (r.uniform() < 0.05) w["seat"] = json::array({"s" + std::to_string(r.range(0, n - 1))});
    if (r.uniform() < 0.1) w["ip_vs_aggressor"] = r.uniform() < 0.5;
    if (r.uniform() < 0.1) w["in_pot_after_lte"] = r.range(1, 3);
    if (r.uniform() < 0.05) w["in_pot_after_gte"] = r.range(2, 3);
    if (r.uniform() < 0.05) w["limpers_gte"] = r.range(1, 2);
    if (r.uniform() < 0.05) w["callers_gte"] = r.range(1, 2);
    if (r.uniform() < 0.05) w["eff_bb_lte"] = r.pick(std::vector<double>{2, 10, 25.5});
    if (r.uniform() < 0.05) w["eff_bb_gte"] = r.pick(std::vector<double>{1, 20, 100});
    std::vector<std::string> allow = r.sample(acts, r.range(1, 5));
    allow.push_back("fold");
    allow.push_back("check");
    std::sort(allow.begin(), allow.end());
    allow.erase(std::unique(allow.begin(), allow.end()), allow.end());
    json x = {{"allow", allow}};
    if (!w.empty()) x["when"] = w;
    if (std::find(allow.begin(), allow.end(), "raise") != allow.end())
      x["raise"] = r.sample(sizes, r.range(1, 2));
    return x;
  };
  const std::vector<double> stacks{0.1, 0.3, 0.5, 0.6, 0.9, 1,   1.2, 1.5, 2,
                                   2.5, 3.5, 6,   12,  40,  100, 100, 200};
  json seats = json::array();
  for (int i = 0; i < n; ++i)
    seats.push_back({{"id", "s" + std::to_string(i)}, {"stack", std::llround(r.pick(stacks) * 100)}});
  json preflop = json::array();
  const int k = r.range(1, 4);
  for (int i = 0; i < k; ++i) preflop.push_back(rule());
  preflop.push_back({{"allow", {"call", "check", "fold"}}});
  const int cap = r.uniform() < 0.5 ? 2 : r.range(2, std::max(2, o.max_cap));
  json doc = {{"schema", "gs.spot/2"},
              {"game",
               {{"variant", "nlhe"},
                {"chip_unit", r.pick(std::vector<int>{1, 1, 1, 10, 25})},
                {"bb", 100},
                {"sb", r.pick(std::vector<int>{50, 50, 100, 40})}}},
              {"seats", seats},
              {"start", {{"street", "preflop"}}},
              {"tree",
               {{"kind", "rules"},
                {"max_postflop_players", cap},
                {"open_limps", r.uniform() < o.open_limps_p},
                {"preflop", preflop}}}};
  const int ante = r.range(0, 3);
  if (ante == 2)
    doc["game"]["ante"] = {{"mode", "each"}, {"amount", r.pick(std::vector<int>{10, 50, 100, 300})}};
  if (ante == 3) doc["game"]["ante"] = {{"mode", "bb"}, {"amount", r.pick(std::vector<int>{50, 100, 300})}};
  // PL3r: pot-limit, drawn after every no-limit draw and only when asked, so the no-limit streams are unchanged.
  if (o.pot_limit_pct > 0 && r.uniform() * 100 < o.pot_limit_pct) {
    doc["game"]["limit"] = "pl";
    const bool spell_max = r.uniform() < 0.5;  // "max" and "allin" are one action; spell half of them "max"
    for (json& x : doc["tree"]["preflop"])
      for (json& a : x["allow"])
        if (spell_max && a == "allin") a = "max";
  }
  // MC20a: tree.capped_raises, drawn last (and only when asked) so the earlier draws are those of before
  // MC20a: "rules" in capped_rules_pct percent of the spots, the rest absent or "allin" (the same trees).
  if (o.capped_rules_pct > 0) {
    if (r.uniform() * 100 < o.capped_rules_pct)
      doc["tree"]["capped_raises"] = "rules";
    else if (r.uniform() < 0.5)
      doc["tree"]["capped_raises"] = "allin";
  }
  // MC21a: tree.edits, drawn after everything else (and only when asked).
  if (o.edits_pct > 0 && r.uniform() * 100 < o.edits_pct) {
    json e = random_edits(doc, r);
    if (!e.empty()) doc["tree"]["edits"] = std::move(e);
  }
  return doc;
}

std::string check_properties(const PreflopTree& t) {
  const RulesSpot& sp = t.spot();
  const int n = t.seats();
  const int sb = sb_seat(n), bb = bb_seat(n);
  auto where = [&](int32_t id, const std::string& what) { return what + " at " + t.path(id); };
  // Per node, the seats that have acted other than by folding on the line to it (rules_tree.py State.vol;
  // node ids are pre-order, so a parent's entry is set before its children's).
  std::vector<uint16_t> vol(t.size(), 0);
  // MC21a: per node the reopening state (rules_tree.py apply): seats that may raise, seats that acted since the
  // last raise, the last full raise increment, the current bet.
  struct Open {
    uint16_t can_raise = 0, acted = 0;
    int64_t mri = 0, cur = 0;
  };
  std::vector<Open> op(t.size());
  const uint16_t all = uint16_t((1u << n) - 1);
  op[0].can_raise = all;
  op[0].mri = sp.bb;
  op[0].cur = sp.bb;
  for (int q = 0; q < n; ++q) op[0].cur = std::max(op[0].cur, t.commit(0)[size_t(q)]);
  for (int32_t id = 1; id < int32_t(t.size()); ++id) {
    const Node& nd = t.node(id);
    const Node& par = t.node(nd.parent);
    vol[size_t(id)] = vol[size_t(nd.parent)];
    if (nd.parent < id && nd.index_in_parent < par.num_edges &&
        t.edges(nd.parent)[nd.index_in_parent].kind != ActKind::kFold)
      vol[size_t(id)] |= uint16_t(1u << par.actor);
    if (nd.parent >= id || nd.index_in_parent >= par.num_edges) continue;  // reported below
    Open o = op[size_t(nd.parent)];
    const Edge& e = t.edges(nd.parent)[nd.index_in_parent];
    const uint16_t pb = uint16_t(1u << par.actor);
    if (e.kind != ActKind::kFold && e.to > o.cur) {
      const int64_t inc = e.to - o.cur;
      const bool full = inc >= o.mri;
      const uint16_t others = uint16_t(all & ~pb);
      if (full)
        o.can_raise |= others;
      else
        o.can_raise &= uint16_t(~(o.acted & others));
      o.acted &= pb;
      if (full) o.mri = inc;
      o.cur = e.to;
    }
    o.acted |= pb;
    op[size_t(id)] = o;
  }
  const bool edited = !sp.edits.empty();
  for (int32_t id = 0; id < int32_t(t.size()); ++id) {
    const Node& nd = t.node(id);
    const auto c = t.commit(id);
    int64_t cur = sp.bb, max_live = 0, pot = 0;
    int live = 0, with_chips = 0;
    for (int q = 0; q < n; ++q) {
      if (t.behind(id, q) < 0) return where(id, "negative stack of seat " + std::to_string(q));
      cur = std::max(cur, c[size_t(q)]);
      pot += c[size_t(q)] + t.dead()[size_t(q)];
      if (t.is_live(id, q)) {
        ++live;
        max_live = std::max(max_live, c[size_t(q)]);
        with_chips += t.behind(id, q) > 0;
      }
    }
    if (live != nd.live || pot != t.pot(id)) return where(id, "inconsistent live count or pot");
    if (id > 0) {
      const Node& par = t.node(nd.parent);
      if (nd.parent >= id || nd.index_in_parent >= par.num_edges ||
          t.edges(nd.parent)[nd.index_in_parent].child != id)
        return where(id, "broken parent link");
    }
    const PathWalk w = t.walk(t.path(id));
    if (w.error != PathWalk::kOk || w.line.back() != id)
      return where(id, "the path does not walk back to the node");
    if (edited) {  // MC21a: the selector walks back too
      std::vector<SelStep> sel;
      const SelectorWalk sw = parse_selector(t.selector(id), sel) ? t.walk_selector(sel) : SelectorWalk{};
      if (!sw.ok || sw.line.back() != id) return where(id, "the selector " + t.selector(id) + " does not walk back");
    }
    switch (nd.kind) {
      case NodeKind::kFold:
        if (live != 1) return where(id, "fold terminal with " + std::to_string(live) + " live seats");
        break;
      case NodeKind::kShowdown:
        if (live < 2 || with_chips > 1) return where(id, "showdown with more than one seat with chips");
        break;
      case NodeKind::kFlopRoot:
        if (live > sp.max_postflop_players) return where(id, "multiway flop root");
        if (with_chips < 2) return where(id, "flop root with fewer than two seats with chips");
        for (int q = 0; q < n; ++q)
          if (t.is_live(id, q) && t.behind(id, q) > 0 && c[size_t(q)] != max_live)
            return where(id, "flop root before every seat with chips has matched");
        if (!sp.open_limps && nd.level == 0 && nd.live_mask != uint16_t((1u << sb) | (1u << bb)))
          return where(id, "limped flop beyond the blinds without open_limps");
        break;
      case NodeKind::kDecision: {
        const int p = nd.actor;
        if (p < 0 || !t.is_live(id, p) || t.behind(id, p) <= 0) return where(id, "the actor cannot act");
        if (nd.num_edges == 0) return where(id, "empty decision");
        int64_t other = 0;  // the effective all-in
        bool others_with_chips = false;
        for (int q = 0; q < n; ++q)
          if (q != p && t.is_live(id, q)) {
            other = std::max(other, c[size_t(q)] + t.behind(id, q));
            others_with_chips |= t.behind(id, q) > 0;
          }
        const int64_t allin_to = std::min(c[size_t(p)] + t.behind(id, p), other);
        const int64_t to_call = cur - c[size_t(p)];
        // Pot-limit (pl3r.md §2): no raise above the maximum, an all-in only where it is at most the maximum.
        const int64_t pmax = sp.limit == Limit::kPotLimit ? pot_limit_max(cur, pot, c[size_t(p)])
                                                          : std::numeric_limits<int64_t>::max();
        // Rule 1 (spot_v2.md §5.3): an actor whose entry would put more than max_postflop_players seats in
        // the pot (live and entered, or all-in) raises only all-in (under pot-limit: the maximum) unless
        // capped_raises is "rules" (MC20a); either way no flop root above the cap (checked at the roots
        // above).
        int in_pot_after = 0;
        for (int q = 0; q < n; ++q)
          in_pot_after +=
              t.is_live(id, q) && (((vol[size_t(id)] >> q) & 1) || t.behind(id, q) == 0 || q == p);
        const bool capped = in_pot_after > sp.max_postflop_players;
        const bool may_raise = (op[size_t(id)].can_raise >> p) & 1;
        // Other live seats with chips behind that have matched the current bet (rules 5-6).
        int matched = 0;
        for (int q = 0; q < n; ++q)
          matched += q != p && t.is_live(id, q) && t.behind(id, q) > 0 && c[size_t(q)] >= cur;
        const bool node_edited = t.has_provenance() && !t.edits_at(id).empty();
        int raises = 0;
        int last_kind = -1;
        int64_t last_raise = cur;
        for (const Edge& e : t.edges(id)) {
          if ((e.kind == ActKind::kRaise || e.kind == ActKind::kAllIn) && !may_raise)
            return where(id, "a raise or all-in by a seat for which betting is not reopened");
          raises += e.kind == ActKind::kRaise;
          if (capped && e.kind == ActKind::kCall &&
              (c[size_t(p)] + t.behind(id, p) > e.to ? matched != 0 : matched > 1))
            return where(id, "a capped call that rules 5-6 forbid");
          if (int(e.kind) < last_kind || (int(e.kind) == last_kind && e.kind != ActKind::kRaise))
            return where(id, "actions out of canonical order");
          last_kind = int(e.kind);
          switch (e.kind) {
            case ActKind::kFold:
              if (to_call <= 0) return where(id, "fold without a bet to face");
              break;
            case ActKind::kCheck:
              if (to_call != 0) return where(id, "check facing a bet");
              break;
            case ActKind::kCall:
              if (to_call <= 0 || e.to > cur || e.to <= c[size_t(p)] || e.to > allin_to)
                return where(id, "bad call amount");
              break;
            case ActKind::kRaise:
              if (e.to <= last_raise || e.to >= allin_to) return where(id, "raise outside (bet, all-in)");
              if (e.to > pmax) return where(id, "raise above the pot-limit maximum");
              if (capped && sp.capped_raises == CappedRaises::kAllIn && e.to != pmax && !node_edited &&
                  !(edited && !t.has_provenance()))
                return where(id, "a sized raise by a capped seat (capped_raises \"allin\")");
              last_raise = e.to;
              break;
            case ActKind::kAllIn:
              if (e.to != allin_to || e.to <= cur) return where(id, "bad all-in amount");
              if (allin_to > pmax) return where(id, "all-in above the pot-limit maximum");
              break;
          }
          if (raises > kMaxRaiseSizes + (sp.limit == Limit::kPotLimit ? 1 : 0))
            return where(id, "more sized raises than 8 sizes (and the pot-limit maximum) give");
          if (!sp.open_limps && (e.kind == ActKind::kCall || e.kind == ActKind::kCheck) && nd.level == 0 &&
              p != bb) {
            // rules_tree.py is_limp / folded_to_sb (rule 4a)
            const bool keeps = t.behind(id, p) - (e.to - c[size_t(p)]) > 0;
            bool folded_to = p == sb;
            for (int q = 0; q < n; ++q) folded_to &= q == sb || q == bb || !t.is_live(id, q);
            if (keeps && others_with_chips && !folded_to) return where(id, "a limp without open_limps");
          }
        }
        break;
      }
    }
  }
  return {};
}

}  // namespace gs::mccfr::rules::testing
