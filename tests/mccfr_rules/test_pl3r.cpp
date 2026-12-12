// PL3r (docs/design/pl3r.md): the pot-limit rule compiler. The raise maximum (plo.md §5.1), the ladder of plo.md
// §7, `max` / `allin` (one action, pl3r.md §3), sizes above the maximum (§4, the plo.md §5.3 warning), the cap's
// options under pot-limit, the variant and limit of the spot (§5), and PV1 for the preflop: a pot-limit tree is
// the no-limit tree wherever the no-limit tree stays within the maximum (§6). The goldens and path vectors of the
// new profiles run in mccfr_rules_tree_counts / mccfr_rules_path_vectors; the node-for-node comparison with the
// interpreter is the CTest gpusolver_mccfr_compiler_diff_pl.
#include <algorithm>
#include <fstream>
#include <limits>
#include <sstream>

#include "../test_framework.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "mccfr/rules_testing.hpp"

using namespace gs::mccfr::rules;
using testing::json;

namespace {

std::string src(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel; }

// A reference to the static: a range-for over golden()["cases"] must not walk a destroyed temporary.
const json& golden() {
  static const json g = [] {
    std::ifstream f(src("tests/fixtures/mccfr/tree_counts.json"));
    std::stringstream ss;
    ss << f.rdbuf();
    return json::parse(ss.str());
  }();
  return g;
}

json case_spot(const std::string& name) {
  const json g = golden();
  for (const json& c : g["cases"])
    if (c["name"] == name) return testing::case_spot(g, c);
  return {};
}

CompileResult compile_doc(const json& doc) { return compile_json(doc.dump()); }

bool has(const Diagnostics& d, int32_t severity, const std::string& pointer, const std::string& text = "") {
  for (const Diagnostic& x : d)
    if (x.severity == severity && x.pointer == pointer && x.message.find(text) != std::string::npos) return true;
  return false;
}

int count_at(const Diagnostics& d, const std::string& prefix) {
  int k = 0;
  for (const Diagnostic& x : d) k += x.pointer.rfind(prefix, 0) == 0;
  return k;
}

void dump(const Diagnostics& d) {
  for (const Diagnostic& x : d) std::cerr << "    [" << x.severity << "] " << x.pointer << ": " << x.message << "\n";
}

// The action tokens of the node at `path`, or {"<error>"}.
std::vector<std::string> tokens(const PreflopTree& t, const std::string& path) {
  const PathWalk w = t.walk(path);
  if (w.error != PathWalk::kOk) return {"<error>"};
  std::vector<std::string> out;
  for (const Edge& e : t.edges(w.line.back())) out.push_back(PreflopTree::token(e));
  return out;
}

// A spot of n seats (named by position), equal stacks, the given rules and settings.
json make_spot(int n, int64_t bb, int64_t stack, const json& preflop, const char* limit, int cap = 2) {
  json seats = json::array();
  const auto names = position_names(n);
  for (int i = 0; i < n; ++i) seats.push_back({{"id", names[size_t(i)]}, {"stack", stack}});
  json game = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", bb}, {"sb", bb / 2}};
  if (limit) game["limit"] = limit;
  return {{"schema", "gs.spot/2"},
          {"game", game},
          {"seats", seats},
          {"start", {{"street", "preflop"}}},
          {"tree", {{"kind", "rules"}, {"max_postflop_players", cap}, {"preflop", preflop}}}};
}

const json kPotRules = json::parse(R"([{"allow":["fold","check","call","max"]}])");

// Replaces every `from` in the rules' allow lists by `to`.
json respell(json doc, const std::string& from, const std::string& to) {
  for (json& r : doc["tree"]["preflop"])
    for (json& a : r["allow"])
      if (a == from) a = to;
  return doc;
}

// True if some raise or all-in edge of the tree is above the pot-limit maximum of its node.
bool exceeds_pot_limit(const PreflopTree& t) {
  for (int32_t id = 0; id < int32_t(t.size()); ++id) {
    const Node& nd = t.node(id);
    if (nd.kind != NodeKind::kDecision) continue;
    int64_t cur = t.spot().bb;
    for (int q = 0; q < t.seats(); ++q) cur = std::max(cur, t.commit(id)[size_t(q)]);
    const int64_t pmax = pot_limit_max(cur, t.pot(id), t.commit(id)[size_t(nd.actor)]);
    for (const Edge& e : t.edges(id))
      if ((e.kind == ActKind::kRaise || e.kind == ActKind::kAllIn) && e.to > pmax) return true;
  }
  return false;
}

}  // namespace

// plo.md §5.1 / plo_scope.md §2.1 with 10 chips per big blind, 6-max: the numbers of the pinned ladder.
TEST(pl3r_pot_limit_max) {
  CHECK_EQ(pot_limit_max(10, 15, 0), int64_t(35));      // open over the blinds: 3.5bb
  CHECK_EQ(pot_limit_max(10, 15, 5), int64_t(30));      // the SB raising first in: 3bb
  CHECK_EQ(pot_limit_max(35, 50, 10), int64_t(110));    // the BB 3-bets an open of 35 (SB folded)
  CHECK_EQ(pot_limit_max(35, 50, 0), int64_t(120));     // in position, nothing in yet
  CHECK_EQ(pot_limit_max(110, 150, 35), int64_t(335));  // the 4-bet
  CHECK_EQ(pot_limit_max(335, 450, 110), int64_t(1010));  // the 5-bet: above 100bb, so the all-in
  // Antes are pot: 6 x 1 chip of ante raise the open from 35 to 41.
  CHECK_EQ(pot_limit_max(10, 15 + 6, 0), int64_t(41));
}

// The ladder through the compiler (plo.md §7): open 35, 3-bet 110 (BB) / 120 (in position), 4-bet 335, 5-bet
// all-in at 1,000; the SB raises first in to at most 30.
TEST(pl3r_ladder_6max) {
  const CompileResult r = compile_doc(make_spot(6, 10, 1000, kPotRules, "pl"));
  CHECK(r.ok);
  if (!r.ok) return dump(r.diagnostics);
  const PreflopTree& t = r.tree;
  using V = std::vector<std::string>;
  CHECK(tokens(t, "-") == (V{"F", "R35"}));                     // UTG: no open limp, the pot open
  CHECK(tokens(t, "F/F/F/F") == (V{"F", "C", "R30"}));          // SB folded to: complete or 3bb
  CHECK(tokens(t, "F/F/F/F/C") == (V{"X", "R30"}));             // BB over the completion
  CHECK(tokens(t, "R35/F/F/F/F") == (V{"F", "C", "R110"}));     // BB 3-bets to 110
  CHECK(tokens(t, "R35/F/F/F/F/R110") == (V{"F", "C", "R335"}));  // UTG 4-bets to 335
  CHECK(tokens(t, "R35/F/F/F/F/R110/R335") == (V{"F", "C", "A1000"}));  // BB: the pot 5-bet is the all-in
  CHECK(tokens(t, "R35/F/F/F/F/R110/R335/A1000") == (V{"F", "C"}));
  // The BTN 3-bets in position to 120. The blinds behind it would be third players (cap 2): fold or the
  // maximum, SB 120 + 170 + 115, BB 120 + 170 + 110. Then UTG's pot 4-bet is 120 + 170 + 85 = 375.
  CHECK(tokens(t, "R35/F/F/R120") == (V{"F", "R405"}));
  CHECK(tokens(t, "R35/F/F/R120/F") == (V{"F", "R400"}));
  CHECK(tokens(t, "R35/F/F/R120/F/F") == (V{"F", "C", "R375"}));
}

// HU pot-limit, pot raises only (plo_scope.md §2.6, §5.5): 12 decisions, 33 actions, 9 flop roots, counted by
// hand (pl3r.md §6); also the golden plo_pot_2_100bb and its path vectors.
TEST(pl3r_hu_pot_tree) {
  const CompileResult r = compile_doc(make_spot(2, 100, 10000, kPotRules, "pl"));
  CHECK(r.ok);
  if (!r.ok) return dump(r.diagnostics);
  const TreeCounts& c = r.tree.counts();
  CHECK_EQ(c.decisions, int64_t(12));
  CHECK_EQ(c.actions, int64_t(33));
  CHECK_EQ(c.flop_roots, int64_t(9));
  CHECK_EQ(c.allin_terminals, int64_t(2));
  CHECK_EQ(c.fold_terminals, int64_t(11));
  using V = std::vector<std::string>;
  CHECK(tokens(r.tree, "-") == (V{"F", "C", "R300"}));
  CHECK(tokens(r.tree, "R300/R900/R2700/R8100") == (V{"F", "C", "A10000"}));
  CHECK(tokens(r.tree, "C/R300/R900/R2700/R8100") == (V{"F", "C", "A10000"}));
  // A variant whose default limit is pot-limit compiles the same tree without game.limit.
  json plo = make_spot(2, 100, 10000, kPotRules, nullptr);
  plo["game"]["variant"] = "plo4";
  const CompileResult r4 = compile_doc(plo);
  CHECK(r4.ok && r4.tree.spot().limit == Limit::kPotLimit);
  CHECK(testing::path_vectors(r4.tree, "") == testing::path_vectors(r.tree, ""));
}

// `max` and `allin` are one action in both limits (pl3r.md §3.1).
TEST(pl3r_max_and_allin_alias) {
  for (const char* name : {"v1_6_100bb", "v1_3_short_bb", "pushfold_6_10bb", "limps_6_100bb"}) {
    const json nl = case_spot(name);
    const CompileResult a = compile_doc(nl), b = compile_doc(respell(nl, "allin", "max"));
    CHECK(a.ok && b.ok);
    CHECK(testing::path_vectors(a.tree, "") == testing::path_vectors(b.tree, ""));
    CHECK(!has(b.diagnostics, Diagnostic::kInfo, "/tree/preflop/0/allow/1"));  // no info under no-limit
  }
  const json pl = case_spot("plo_pot_6_100bb");
  const CompileResult m = compile_doc(pl), al = compile_doc(respell(pl, "max", "allin"));
  CHECK(m.ok && al.ok);
  CHECK(testing::path_vectors(m.tree, "") == testing::path_vectors(al.tree, ""));
  // "allin" under pot-limit is the maximum, said by an info at the token; "max" needs none.
  CHECK(has(al.diagnostics, Diagnostic::kInfo, "/tree/preflop/0/allow/3", "pot-limit maximum"));
  CHECK(count_at(m.diagnostics, "/tree/preflop/0/allow") == 0);
}

// Sizes above the maximum play as it, merge with `max` and get one warning per size (pl3r.md §4; plo.md §5.3).
TEST(pl3r_size_clamp_and_warning) {
  using V = std::vector<std::string>;
  const json menu = case_spot("plo_menu_6_100bb");
  const CompileResult r = compile_doc(menu);
  CHECK(r.ok);
  if (!r.ok) return dump(r.diagnostics);
  // UTG opens 2.5bb; the BB 3-bets 3x (750) or the maximum (250 + 400 + 150 = 800); UTG's 4x (3,200) is above
  // the maximum (800 + 1,100 + 550 = 2,450), plays as it and merges with `max`.
  CHECK(tokens(r.tree, "R250/F/F/F/F") == (V{"F", "C", "R750", "R800"}));
  CHECK(tokens(r.tree, "R250/F/F/F/F/R800") == (V{"F", "C", "R2450"}));
  CHECK(has(r.diagnostics, Diagnostic::kWarning, "/tree/preflop/4/raise/0", "above the pot-limit maximum"));
  CHECK(has(r.diagnostics, Diagnostic::kWarning, "/tree/preflop/4/raise/0", "it plays as the maximum"));
  CHECK_EQ(count_at(r.diagnostics, "/tree/preflop/0/raise") + count_at(r.diagnostics, "/tree/preflop/1/raise") +
               count_at(r.diagnostics, "/tree/preflop/2/raise") + count_at(r.diagnostics, "/tree/preflop/3/raise"),
           0);
  // The same menu under no-limit: the 4x is a raise and nothing is clamped.
  json nl = menu;
  nl["game"].erase("limit");
  const CompileResult n = compile_doc(nl);
  CHECK(n.ok);
  CHECK(tokens(n.tree, "R250/F/F/F/F") == (V{"F", "C", "R750", "A10000"}));
  CHECK(count_at(n.diagnostics, "/tree/preflop/4/raise") == 0);
  // 10bb stacks: where the all-in is legal a size at or above it is dropped as under no-limit.
  json short_stacks = menu;
  for (json& s : short_stacks["seats"]) s["stack"] = 1000;
  const CompileResult s = compile_doc(short_stacks);
  CHECK(s.ok);
  CHECK(tokens(s.tree, "R250/F/F/F/F") == (V{"F", "C", "R750", "R800"}));
  CHECK(tokens(s.tree, "R250/F/F/F/F/R800") == (V{"F", "C", "A1000"}));
  CHECK(count_at(s.diagnostics, "/tree/preflop/4/raise") == 0);
}

// The cap (rule 1) offers fold, check and the maximum: a pot raise at 100bb, the all-in at 10bb (pl3r.md §3.2).
TEST(pl3r_cap_offers_the_max) {
  using V = std::vector<std::string>;
  const CompileResult r = compile_doc(case_spot("plo_pot_6_100bb"));
  CHECK(r.ok);
  // UTG opens 350, HJ calls: the CO would be a third player: fold or the maximum, 350 + 850 + 350.
  CHECK(tokens(r.tree, "R350/C") == (V{"F", "R1550"}));
  const PathWalk w = r.tree.walk("R350/C");
  CHECK(w.error == PathWalk::kOk && r.tree.node(w.line.back()).rule == kRuleCap);
  // The opener and the caller are then capped as well: fold or re-pot, no call (rule 1 has none).
  CHECK(tokens(r.tree, "R350/C/R1550/F/F/F") == (V{"F", "R5150"}));  // 1,550 + 2,400 + 1,200
  const CompileResult s = compile_doc(case_spot("plo_pot_6_10bb"));
  CHECK(s.ok);
  CHECK(tokens(s.tree, "R350/C") == (V{"F", "A1000"}));
  // Cap 3: the CO may call into a three-way pot; the BTN behind it is capped.
  const CompileResult c3 = compile_doc(case_spot("plo_pot_6_100bb_cap3"));
  CHECK(c3.ok);
  CHECK(tokens(c3.tree, "R350/C") == (V{"F", "C", "R1550"}));
  CHECK(tokens(c3.tree, "R350/C/C") == (V{"F", "R1900"}));
}

// game.variant and game.limit (plo.md §2.1, §2.3; pl3r.md §5).
TEST(pl3r_limit_and_variant_parse) {
  auto parse = [](const json& doc) { return parse_rules_spot(doc.dump()); };
  const json base = make_spot(3, 100, 10000, kPotRules, nullptr);
  CHECK(parse(base).ok() && parse(base).spot.limit == Limit::kNoLimit && parse(base).spot.variant == "nlhe");
  for (const char* v : {"plo4", "plo5", "plo6"}) {
    json d = base;
    d["game"]["variant"] = v;
    const ParsedSpot p = parse(d);
    CHECK(p.ok() && p.spot.limit == Limit::kPotLimit && p.spot.variant == v);
    d["game"]["limit"] = "nl";  // no-limit Omaha stays expressible
    CHECK(parse(d).ok() && parse(d).spot.limit == Limit::kNoLimit);
  }
  json d = base;
  d["game"]["limit"] = "fl";
  CHECK(has(parse(d).diagnostics, Diagnostic::kError, "/game/limit", "reserved"));
  d["game"]["limit"] = "potlimit";
  CHECK(has(parse(d).diagnostics, Diagnostic::kError, "/game/limit"));
  d["game"]["limit"] = 1;
  CHECK(has(parse(d).diagnostics, Diagnostic::kError, "/game/limit"));
  d = base;
  d["game"]["variant"] = "plo7";
  CHECK(has(parse(d).diagnostics, Diagnostic::kError, "/game/variant", "unknown variant"));
  d["game"]["variant"] = 4;
  CHECK(has(parse(d).diagnostics, Diagnostic::kError, "/game/variant"));
  // One deck deals PLO6 to at most 7 seats and PLO5 to at most 9.
  for (const auto& [v, n, ok] : {std::tuple{"plo6", 7, true}, std::tuple{"plo6", 8, false},
                                 std::tuple{"plo5", 9, true}, std::tuple{"plo5", 10, false},
                                 std::tuple{"plo4", 10, true}}) {
    json s = make_spot(n, 100, 10000, kPotRules, nullptr);
    s["game"]["variant"] = v;
    const ParsedSpot p = parse(s);
    CHECK(p.ok() == ok);
    if (!ok) CHECK(has(p.diagnostics, Diagnostic::kError, "/seats", "at most"));
  }
  // Inside a gs.spotdoc/2 the pointers carry /spot.
  json doc = {{"schema", "gs.spotdoc/2"}, {"spot", base}};
  doc["spot"]["game"]["limit"] = "fl";
  CHECK(has(parse(doc).diagnostics, Diagnostic::kError, "/spot/game/limit"));
  // The `allin` info points into the rule's allow list, only under pot-limit.
  json al = make_spot(3, 100, 10000, json::parse(R"([{"allow":["fold","check","call","allin"]}])"), "pl");
  CHECK(has(parse(al).diagnostics, Diagnostic::kInfo, "/tree/preflop/0/allow/3"));
  al["game"]["limit"] = "nl";
  CHECK(!has(parse(al).diagnostics, Diagnostic::kInfo, "/tree/preflop/0/allow/3"));
  json unknown = make_spot(3, 100, 10000, json::parse(R"([{"allow":["fold","jam"]}])"), "pl");
  CHECK(has(parse(unknown).diagnostics, Diagnostic::kError, "/tree/preflop/0/allow/1", "max"));
}

// PV1 for the preflop (pl3r.md §6): compiled under pot-limit, every no-limit golden and 2,000 random spots give
// the no-limit tree node for node whenever the no-limit tree stays within the maximum and no rule size is above
// it; when the no-limit tree has an edge above the maximum the trees differ.
TEST(pl3r_nl_equivalence) {
  std::vector<json> spots;
  for (const json& c : golden()["cases"])  // MC21a: not the cases with tree.edits (their selectors name the NL tree)
    if (!c.contains("game") && !c.contains("edits")) spots.push_back(testing::case_spot(golden(), c));
  testing::FuzzOptions fo;
  fo.max_seats = 6;
  for (uint64_t i = 0; i < 2000; ++i) spots.push_back(testing::random_spot(71, i, fo));
  CompileOptions o;
  o.max_nodes = 50000;
  int same = 0, differ = 0, skipped = 0;
  for (const json& nl : spots) {
    const CompileResult a = compile_json(nl.dump(), o);
    json pld = nl;
    pld["game"]["limit"] = "pl";
    const CompileResult b = compile_json(pld.dump(), o);
    if (!a.ok || !b.ok) {
      CHECK(a.ok == b.ok || a.too_large || b.too_large);
      ++skipped;
      continue;
    }
    bool clamped = false;
    for (const Diagnostic& d : b.diagnostics) clamped |= d.severity == Diagnostic::kWarning &&
                                                         d.message.find("pot-limit maximum") != std::string::npos;
    const bool eq = testing::path_vectors(a.tree, "") == testing::path_vectors(b.tree, "");
    if (exceeds_pot_limit(a.tree)) {
      CHECK(!eq);
      ++differ;
    } else if (!clamped) {
      CHECK(eq);
      ++same;
    }
    CHECK(testing::check_properties(b.tree).empty());
  }
  std::printf("  %d equal (within the maximum), %d differ (above it), %d skipped\n", same, differ, skipped);
  CHECK(same > 100 && differ > 100);
}

// The property fuzz under pot-limit (the CTest gpusolver_mccfr_rules_fuzz_cpp_pl runs 5,000 with 10 seats).
TEST(pl3r_fuzz_properties) {
  testing::FuzzOptions fo;
  fo.max_seats = 6;
  fo.max_cap = 3;
  fo.pot_limit_pct = 100;
  CompileOptions o;
  o.max_nodes = 50000;
  int checked = 0;
  for (uint64_t i = 0; i < 1000; ++i) {
    const json doc = testing::random_spot(5, i, fo);
    CHECK(doc["game"]["limit"] == "pl");
    const CompileResult r = compile_json(doc.dump(), o);
    if (r.too_large) continue;
    CHECK(r.ok);
    if (!r.ok) {
      dump(r.diagnostics);
      continue;
    }
    const std::string why = testing::check_properties(r.tree);
    CHECK(why.empty());
    if (!why.empty()) std::cerr << "    " << why << ": " << doc.dump() << "\n";
    ++checked;
  }
  CHECK(checked > 900);
  // pot_limit_pct 0 leaves the no-limit stream unchanged.
  testing::FuzzOptions nl = fo;
  nl.pot_limit_pct = 0;
  json a = testing::random_spot(5, 3, nl), b = testing::random_spot(5, 3, fo);
  b["game"].erase("limit");
  CHECK(respell(b, "max", "allin") == a);
}
