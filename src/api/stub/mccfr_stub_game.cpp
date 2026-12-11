// nlhe_mccfr_stub: gs.spot/2 parsing and the public preflop tree. The tree comes from MC3's rule compiler
// (include/gpusolver/mccfr/preflop_tree.hpp; the semantics of docs/design/spot_v2.md §5 as
// tools/mccfr/rules_tree.py executes them), copied into the stub's node form; tests/api/test_mccfr_stub.cpp pins
// it to the interpreter's goldens.
#include <algorithm>
#include <cmath>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/range.hpp"

namespace gs::api::stub {

namespace {

using nlohmann::json;

std::string first_error(const gs::mccfr::rules::Diagnostics& d) {
  for (const auto& x : d)
    if (x.severity >= gs::mccfr::rules::Diagnostic::kError) return x.pointer + ": " + x.message;
  return "invalid spot";
}

}  // namespace

std::vector<std::string> mc_position_names(int n) { return gs::mccfr::rules::position_names(n); }

const std::string& default_mc_spot_json() {
  static const std::string s =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50,"ante":{"mode":"none"},)"
      R"("rake":{"pct":0}},"seats":[{"id":"SB","stack":10000},{"id":"BB","stack":10000},{"id":"UTG","stack":10000},)"
      R"({"id":"HJ","stack":10000},{"id":"CO","stack":10000},{"id":"BTN","stack":10000}],"start":{"street":"preflop"},)"
      R"("tree":{"kind":"rules","max_postflop_players":2,"preflop":[)"
      R"({"when":{"facing":"unopened","position":["SB"]},"allow":["fold","call","raise"],"raise":["3bb"]},)"
      R"({"when":{"facing":"unopened"},"allow":["fold","raise"],"raise":["2.5bb"]},)"
      R"({"when":{"facing":"limp","position":["BB"]},"allow":["check","raise"],"raise":["4x"]},)"
      R"({"when":{"level":1,"position":["SB","BB"]},"allow":["fold","call","raise","allin"],"raise":["4x"]},)"
      R"({"when":{"level":1},"allow":["fold","call","raise","allin"],"raise":["3x"]},)"
      R"({"when":{"level":2},"allow":["fold","call","raise","allin"],"raise":["2.2x"]},)"
      R"({"allow":["fold","call","allin"]}]}})";
  return s;
}

McSpot parse_mc_spot(const std::string& text) {
  McSpot sp;
  const std::string& src = text.empty() ? default_mc_spot_json() : text;
  json doc;
  try {
    doc = json::parse(src);
  } catch (const json::exception& e) {
    throw std::invalid_argument(std::string("spot is not JSON: ") + e.what());
  }
  if (doc.is_object() && doc.value("schema", "") == "gs.spotdoc/2" && doc.contains("spot")) doc = doc["spot"];
  if (!doc.is_object() || doc.value("schema", "") != "gs.spot/2")
    throw std::invalid_argument("nlhe_mccfr_stub needs a gs.spot/2 document (schema)");
  try {
    if (doc.at("start").value("street", "") != "preflop")
      throw std::invalid_argument("nlhe_mccfr_stub needs a preflop-rooted spot (start.street)");
    if (doc.at("tree").value("kind", "") != "rules") throw std::invalid_argument("nlhe_mccfr_stub needs tree.kind rules");
    // Game, seats and rules: the rule compiler's reader (its errors carry the spot_v2.md §8 pointers).
    gs::mccfr::rules::ParsedSpot parsed = gs::mccfr::rules::parse_rules_spot(doc.dump());
    if (!parsed.ok()) throw std::invalid_argument(first_error(parsed.diagnostics));
    const gs::mccfr::rules::RulesSpot& r = parsed.spot;
    sp.n = r.seats();
    sp.ids = r.ids;
    sp.positions = mc_position_names(sp.n);
    sp.stack = r.stacks;
    sp.bb = r.bb;
    sp.sb = r.sb;
    sp.ante = r.ante;
    sp.chip_unit = double(r.chip_unit);
    sp.ante_mode = r.ante_mode == gs::mccfr::rules::AnteMode::kEach ? "each" : r.ante_mode == gs::mccfr::rules::AnteMode::kBb ? "bb" : "none";
    sp.max_post = r.max_postflop_players;
    sp.open_limps = r.open_limps;
    sp.rules = r;
    // Ranges: the stub deals synthetic strategies over them (the compiler does not read them).
    // PL8 second slice: an Omaha spot's ranges are K-card (the PLO grammar, read by the variant backend); the
    // 1,326-combo weights here are hold'em's, so an Omaha seat gets the full hold'em range as a placeholder.
    const bool holdem = r.variant == "nlhe";
    for (const json& s : doc.at("seats")) {
      const Range rg = holdem && s.contains("range") ? Range::parse(s["range"].get<std::string>()) : Range::full();
      if (rg.empty()) throw std::invalid_argument("empty range for seat " + s.at("id").get<std::string>());
      sp.weights.push_back(rg.weights());
    }
  } catch (const json::exception& e) {
    throw std::invalid_argument(std::string("bad gs.spot/2 document: ") + e.what());
  } catch (const RangeParseError& e) {
    throw std::invalid_argument(std::string("bad range: ") + e.what());
  }
  sp.spot_json = src;
  return sp;
}

int64_t McNode::pot() const {
  int64_t p = 0;
  for (size_t q = 0; q < commit.size(); ++q) p += commit[q] + dead[q];
  return p;
}
int McNode::live() const {
  int k = 0;
  for (uint8_t f : folded) k += !f;
  return k;
}

McTree::McTree(McSpot spot) : spot_(std::move(spot)) {
  namespace mc = gs::mccfr::rules;
  const McSpot& sp = spot_;
  const int n = sp.n;
  const int sb_seat = mc::sb_seat(n);
  mc::CompileResult res = mc::compile(sp.rules);
  if (!res.ok) {
    const std::string why = first_error(res.diagnostics);
    if (why.rfind("/tree:", 0) == 0) throw std::logic_error(why + " (internal error: spot_v2.md §5.5)");
    throw std::invalid_argument(why);
  }
  const mc::PreflopTree& t = res.tree;
  const mc::TreeCounts& tc = t.counts();
  counts_.decisions = tc.decisions;
  counts_.actions = tc.actions;
  counts_.fold_terminals = tc.fold_terminals;
  counts_.allin_terminals = tc.allin_terminals;
  counts_.flop_roots = tc.flop_roots;
  for (size_t k = 0; k < counts_.allin_by_players.size() && k < tc.allin_by_players.size(); ++k)
    counts_.allin_by_players[k] = tc.allin_by_players[k];

  // The stub's action form (labels, pot fractions, size buckets) from a compiled edge.
  auto make_action = [&](int32_t id, const mc::Node& nd, const McNode& m, const mc::Edge& e) {
    const int p = nd.actor;
    Action x;
    x.seat = p;
    x.street_to = e.to;
    x.total_commit = e.to;
    int64_t current_bet = sp.bb;
    for (int q = 0; q < n; ++q) current_bet = std::max(current_bet, m.commit[size_t(q)]);
    const int64_t to_call = current_bet - m.commit[size_t(p)];
    const int64_t pot = t.pot(id);
    switch (e.kind) {
      case mc::ActKind::kFold:
        x.kind = ActionKind::kFold;
        x.token = "F";
        x.label = "Fold";
        break;
      case mc::ActKind::kCheck:
        x.kind = ActionKind::kCheck;
        x.token = "X";
        x.label = "Check";
        break;
      case mc::ActKind::kCall:
        x.kind = ActionKind::kCall;
        x.token = "C";
        x.label = nd.level == 0 ? (p == sb_seat && nd.facing == mc::Facing::kUnopened ? "Complete" : "Limp") : "Call";
        break;
      case mc::ActKind::kRaise:
      case mc::ActKind::kAllIn: {
        const bool raise = e.kind == mc::ActKind::kRaise;
        x.kind = raise ? ActionKind::kRaise : ActionKind::kAllIn;
        x.token = mc::PreflopTree::token(e);
        const double denom = double(pot + to_call);
        x.pot_fraction = denom > 0 ? double(e.to) / denom : 0;
        char buf[64];
        std::snprintf(buf, sizeof buf, "%s %g bb", raise ? "Raise to" : "All-in", double(e.to) / double(sp.bb));
        x.label = buf;
        const double f = x.pot_fraction;
        x.bucket = !raise     ? SizeBucket::kAllIn
                   : f < 0.40 ? SizeBucket::kSmall
                   : f <= 0.80 ? SizeBucket::kMedium
                   : f <= 1.25 ? SizeBucket::kLarge
                               : SizeBucket::kOverbet;
      }
    }
    return x;
  };

  nodes_.resize(t.size());
  const auto dead = t.dead();
  for (int32_t id = 0; id < int32_t(t.size()); ++id) {
    const mc::Node& nd = t.node(id);
    McNode& m = nodes_[size_t(id)];
    m.kind = nd.kind == mc::NodeKind::kDecision ? McKind::kDecision
             : nd.kind == mc::NodeKind::kFold   ? McKind::kFold
             : nd.kind == mc::NodeKind::kShowdown ? McKind::kShowdown
                                                  : McKind::kFlop;
    m.parent = nd.parent;
    m.index_in_parent = nd.parent < 0 ? -1 : int32_t(nd.index_in_parent);
    m.actor = nd.kind == mc::NodeKind::kDecision ? nd.actor : -1;
    m.level = nd.level;
    m.path = t.path(id);
    const auto c = t.commit(id);
    m.commit.assign(c.begin(), c.end());
    m.dead.assign(dead.begin(), dead.end());
    m.behind.resize(size_t(n));
    m.folded.resize(size_t(n));
    for (int q = 0; q < n; ++q) {
      m.behind[size_t(q)] = t.behind(id, q);
      m.folded[size_t(q)] = t.is_live(id, q) ? 0 : 1;
    }
    if (nd.kind == mc::NodeKind::kFlopRoot) m.pot_type = mc::pot_type_name(nd.pot_type);
    for (const mc::Edge& e : t.edges(id)) {
      m.actions.push_back(make_action(id, nd, m, e));
      m.children.push_back(e.child);
    }
  }
}

std::vector<int32_t> McTree::walk(const std::string& path, Status& err) const {
  err = {};
  std::vector<int32_t> ids{0};
  if (path == "-" || path.empty()) return ids;
  size_t pos = 0;
  while (pos <= path.size()) {
    size_t end = path.find('/', pos);
    if (end == std::string::npos) end = path.size();
    std::string step = path.substr(pos, end - pos);
    if (step.empty()) {
      err = {Code::kInvalidArgument, "empty path step", std::to_string(pos)};
      return {};
    }
    const McNode& cur = nodes_[size_t(ids.back())];
    std::string seat;
    const size_t colon = step.find(':');
    if (colon != std::string::npos) {
      seat = step.substr(0, colon);
      step = step.substr(colon + 1);
    }
    if (!step.empty() && step[0] == 'D') {
      err = {Code::kNotFound, cur.kind == McKind::kFlop ? "postflop is not part of this solution" : "not a chance node",
             step};
      return {};
    }
    if (cur.kind != McKind::kDecision) {
      err = {Code::kNotFound, "no action after a terminal", step};
      return {};
    }
    if (!seat.empty() && seat != spot_.ids[size_t(cur.actor)]) {
      err = {Code::kInvalidArgument, "seat prefix does not match the actor", seat + ":" + step};
      return {};
    }
    int32_t next = -1;
    for (size_t i = 0; i < cur.actions.size(); ++i)
      if (cur.actions[i].token == step) next = cur.children[i];
    if (next < 0) {
      const bool well_formed = step == "F" || step == "X" || step == "C" ||
                               ((step[0] == 'R' || step[0] == 'A' || step[0] == 'B') && step.size() > 1 &&
                                std::all_of(step.begin() + 1, step.end(), [](char c) { return c >= '0' && c <= '9'; }));
      err = {well_formed ? Code::kNotFound : Code::kInvalidArgument, well_formed ? "no such action" : "malformed step",
             step};
      return {};
    }
    ids.push_back(next);
    if (end == path.size()) break;
    pos = end + 1;
  }
  return ids;
}

}  // namespace gs::api::stub
