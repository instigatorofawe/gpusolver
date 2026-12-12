// MC20a (docs/design/mc20a.md): tree.capped_raises. "allin" (the default when absent) is rule 1 of spot_v2.md
// §5.3 as before MC20a: a capped actor folds, checks or goes all-in. "rules": it may also raise the sizes of
// its matching rule (cold 4-bets, squeezes); calls stay capped, so no flop root is above the cap. The goldens
// of both values run in mccfr_rules_tree_counts; the node-for-node comparison with tools/mccfr/rules_tree.py
// is the CTest gpusolver_mccfr_compiler_diff (half its spots draw "rules").
#include <fstream>
#include <sstream>

#include "../test_framework.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "mccfr/rules_testing.hpp"

using namespace gs::mccfr::rules;
using testing::json;

namespace {

std::string src(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel; }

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
  for (const json& c : golden()["cases"])
    if (c["name"] == name) return testing::case_spot(golden(), c);
  return {};
}

json with_capped(json doc, const char* value) {
  if (value)
    doc["tree"]["capped_raises"] = value;
  else
    doc["tree"].erase("capped_raises");
  return doc;
}

CompileResult compile_doc(const json& doc) { return compile_json(doc.dump()); }

bool has(const Diagnostics& d, int32_t severity, const std::string& pointer, const std::string& text = "") {
  for (const Diagnostic& x : d)
    if (x.severity == severity && x.pointer == pointer && x.message.find(text) != std::string::npos)
      return true;
  return false;
}

std::vector<std::string> tokens(const PreflopTree& t, const std::string& path) {
  const PathWalk w = t.walk(path);
  if (w.error != PathWalk::kOk) return {"<error>"};
  std::vector<std::string> out;
  for (const Edge& e : t.edges(w.line.back())) out.push_back(PreflopTree::token(e));
  return out;
}

int16_t rule_at(const PreflopTree& t, const std::string& path) {
  const PathWalk w = t.walk(path);
  return w.error == PathWalk::kOk ? t.node(w.line.back()).rule : int16_t(-100);
}

int max_flop_live(const PreflopTree& t) {
  int m = 0;
  for (const Node& nd : t.nodes())
    if (nd.kind == NodeKind::kFlopRoot) m = std::max<int>(m, nd.live);
  return m;
}

}  // namespace

// The member: absent or "allin" = kAllIn, "rules" = kRules; anything else an error at its pointer.
TEST(mc20a_capped_raises_parse) {
  const json base = case_spot("v1_6_100bb");
  CHECK(!base["tree"].contains("capped_raises"));
  CHECK(parse_rules_spot(base.dump()).spot.capped_raises == CappedRaises::kAllIn);
  CHECK(parse_rules_spot(with_capped(base, "allin").dump()).spot.capped_raises == CappedRaises::kAllIn);
  const ParsedSpot r = parse_rules_spot(with_capped(base, "rules").dump());
  CHECK(r.ok() && r.spot.capped_raises == CappedRaises::kRules);
  CHECK(std::string(capped_raises_name(CappedRaises::kRules)) == "rules");
  CHECK(std::string(capped_raises_name(CappedRaises::kAllIn)) == "allin");
  for (const json& bad : {json("Rules"), json("sizes"), json(true), json(1), json(nullptr), json::array()}) {
    json doc = base;
    doc["tree"]["capped_raises"] = bad;
    const CompileResult c = compile_doc(doc);
    CHECK(!c.ok);
    CHECK(has(c.diagnostics, Diagnostic::kError, "/tree/capped_raises", "capped_raises must be"));
  }
  // Inside a gs.spotdoc/2 the pointer carries /spot.
  const json doc = {{"schema", "gs.spotdoc/2"}, {"spot", with_capped(base, "all-in")}};
  CHECK(has(compile_json(doc.dump()).diagnostics, Diagnostic::kError, "/spot/tree/capped_raises"));
}

// The 6-max blueprint profile: squeezes and cold 4-bets get their rule's sizes; the opener facing them is
// capped too (no call); once the opener folds the pot is heads-up again and the 3-bettor may call or 5-bet.
TEST(mc20a_squeeze_and_cold_4bet) {
  using V = std::vector<std::string>;
  const json spot = case_spot("v1_6_100bb");
  const CompileResult a = compile_doc(spot), r = compile_doc(with_capped(spot, "rules"));
  CHECK(a.ok && r.ok);
  if (!a.ok || !r.ok) return;
  CHECK_EQ(a.tree.counts().decisions, int64_t(522));
  CHECK_EQ(a.tree.counts().flop_roots, int64_t(49));
  CHECK_EQ(r.tree.counts().decisions, int64_t(1596));
  CHECK_EQ(r.tree.counts().flop_roots, int64_t(144));
  // "allin" explicitly is the tree without the member.
  const CompileResult e = compile_doc(with_capped(spot, "allin"));
  CHECK(e.ok && e.tree.counts().decisions == 522 && e.tree.counts().actions == a.tree.counts().actions);
  // Squeeze: BTN opens, the SB calls, the BB 3-bets 4x (rule 3: level 1 from the blinds).
  CHECK(tokens(a.tree, "F/F/F/R250/C") == (V{"F", "A10000"}));
  CHECK(tokens(r.tree, "F/F/F/R250/C") == (V{"F", "R1000", "A10000"}));
  CHECK_EQ(rule_at(a.tree, "F/F/F/R250/C"), kRuleCap);
  CHECK_EQ(rule_at(r.tree, "F/F/F/R250/C"), int16_t(3));
  // The opener facing the squeeze with the caller live: capped, 4-bet 2.2x or all-in, no call.
  CHECK(tokens(r.tree, "F/F/F/R250/C/R1000") == (V{"F", "R2200", "A10000"}));
  // The opener folds: the SB and the BB are heads-up, the SB may call.
  CHECK(tokens(r.tree, "F/F/F/R250/C/R1000/F") == (V{"F", "C", "R2200", "A10000"}));
  // Cold 4-bet: BTN opens, the SB 3-bets 4x, the BB (not in the pot) 4-bets 2.2x (rule 5: level 2).
  CHECK(tokens(a.tree, "F/F/F/R250/R1000") == (V{"F", "A10000"}));
  CHECK(tokens(r.tree, "F/F/F/R250/R1000") == (V{"F", "R2200", "A10000"}));
  CHECK_EQ(rule_at(r.tree, "F/F/F/R250/R1000"), int16_t(5));
  // The opener facing the cold 4-bet: its rule (level 3: fold, call, all-in) has no raise, so fold or all-in.
  CHECK(tokens(r.tree, "F/F/F/R250/R1000/R2200") == (V{"F", "A10000"}));
  CHECK_EQ(rule_at(r.tree, "F/F/F/R250/R1000/R2200"), kRuleCap);
  // It folds: the SB faces the cold 4-bet heads-up and may call into a heads-up 4-bet pot.
  CHECK(tokens(r.tree, "F/F/F/R250/R1000/R2200/F") == (V{"F", "C", "A10000"}));
  const PathWalk w = r.tree.walk("F/F/F/R250/R1000/R2200/F/C");
  CHECK(w.error == PathWalk::kOk && r.tree.node(w.line.back()).kind == NodeKind::kFlopRoot &&
        r.tree.node(w.line.back()).pot_type == PotType::k4bp && r.tree.node(w.line.back()).live == 2);
  CHECK_EQ(max_flop_live(r.tree), 2);
  CHECK(testing::check_properties(a.tree).empty());
  CHECK(testing::check_properties(r.tree).empty());
  // A rule used only at capped nodes counts as used once it gives them sizes ("no decision uses the rule").
  auto unused = [](const CompileResult& c, int rule) {
    return has(c.diagnostics, Diagnostic::kInfo, "/tree/preflop/" + std::to_string(rule));
  };
  for (int k = 0; k < 7; ++k) CHECK(unused(a, k) == unused(r, k));
  // Heads-up nobody is ever capped: the same tree.
  const CompileResult hu = compile_doc(with_capped(case_spot("v1_2_100bb"), "rules"));
  CHECK(hu.ok && hu.tree.counts().decisions == 14 && hu.tree.counts().flop_roots == 7);
}

// Pot-limit: a capped seat raises its rule's sizes, clamped to the maximum (with the warning), or the
// maximum.
TEST(mc20a_pot_limit) {
  using V = std::vector<std::string>;
  const json spot = case_spot("plo_menu_6_100bb");
  const CompileResult a = compile_doc(spot), r = compile_doc(with_capped(spot, "rules"));
  CHECK(a.ok && r.ok);
  if (!a.ok || !r.ok) return;
  // UTG opens 2.5bb, HJ calls: the CO is capped. Maximum 250 + 650 + 250 = 1,150; 3x = 750.
  CHECK(tokens(a.tree, "R250/C") == (V{"F", "R1150"}));
  CHECK(tokens(r.tree, "R250/C") == (V{"F", "R750", "R1150"}));
  // The BTN behind the 3-bet: 4x (3,000) is above the maximum (750 + 1,400 + 750 = 2,900), plays as it and
  // merges with it.
  CHECK(tokens(r.tree, "R250/C/R750") == (V{"F", "R2900"}));
  CHECK(has(r.diagnostics, Diagnostic::kWarning, "/tree/preflop/4/raise/0", "above the pot-limit maximum"));
  CHECK(testing::check_properties(r.tree).empty());
  CHECK_EQ(max_flop_live(r.tree), 2);
  // A profile without sized raises: the same tree under both values.
  const json pot = case_spot("plo_pot_6_100bb");
  const CompileResult p0 = compile_doc(pot), p1 = compile_doc(with_capped(pot, "rules"));
  CHECK(p0.ok && p1.ok && p0.tree.counts().decisions == p1.tree.counts().decisions &&
        p0.tree.counts().actions == p1.tree.counts().actions);
}

// Caps 3 and 4: three- and four-way flop roots at most; with 3 seats and cap 3 nobody is capped (the same
// tree).
TEST(mc20a_caps_and_short_stacks) {
  using V = std::vector<std::string>;
  for (int cap : {3, 4}) {
    json s = with_capped(case_spot("v1_6_100bb"), "rules");
    s["tree"]["max_postflop_players"] = cap;
    const CompileResult r = compile_doc(s);
    CHECK(r.ok);
    CHECK_EQ(max_flop_live(r.tree), cap);
    CHECK(testing::check_properties(r.tree).empty());
  }
  const CompileResult c3a = compile_doc(case_spot("v1_3_100bb_cap3")),
                      c3r = compile_doc(case_spot("v1_3_100bb_cap3_capped_rules"));
  CHECK(c3a.ok && c3r.ok && c3a.tree.size() == c3r.tree.size() &&
        c3a.tree.counts().actions == c3r.tree.counts().actions);
  // A 3.5bb BB: its all-in over an open and a call is an incomplete raise; the opener, already in, is not
  // reopened (call or fold under both values).
  const CompileResult sa = compile_doc(case_spot("v1_3_short_bb")),
                      sr = compile_doc(case_spot("v1_3_short_bb_capped_rules"));
  CHECK(sa.ok && sr.ok);
  CHECK(tokens(sa.tree, "R250/C/A350") == (V{"F", "C"}));
  CHECK(tokens(sr.tree, "R250/C/A350") == (V{"F", "C"}));
  // It calls all-in behind an open and a 3-bet: the capped opener may 4-bet; the 3-bettor then may not call
  // (a three-way flop with the all-in BB, rule 5).
  CHECK(tokens(sa.tree, "R250/R1000/C") == (V{"F", "A10000"}));
  CHECK(tokens(sr.tree, "R250/R1000/C") == (V{"F", "R2200", "A10000"}));
  CHECK(tokens(sr.tree, "R250/R1000/C/R2200") == (V{"F", "A10000"}));
  CHECK(testing::check_properties(sr.tree).empty());
  // 20bb: a cold 4-bet 2.2x over a 3-bet to 10bb is above the all-in and dropped; over 7.5bb it stays.
  const CompileResult t = compile_doc(case_spot("v1_6_20bb_capped_rules"));
  CHECK(t.ok);
  CHECK(tokens(t.tree, "F/F/F/R250/R1000") == (V{"F", "A2000"}));
  CHECK(tokens(t.tree, "F/F/R250/R750") == (V{"F", "R1650", "A2000"}));
}

// The fuzz: random spots under both values keep every guarantee (no flop root above the cap; with "allin" no
// sized raise by a capped seat).
TEST(mc20a_fuzz) {
  testing::FuzzOptions fo;
  fo.max_seats = 10;
  fo.max_cap = 5;
  fo.capped_rules_pct = 50;
  CompileOptions o;
  o.max_nodes = 100000;
  int done = 0, failed = 0, rules = 0;
  for (uint64_t i = 0; i < 2000; ++i) {
    const json doc = testing::random_spot(20, i, fo);
    const CompileResult r = compile_json(doc.dump(), o);
    if (r.too_large) continue;
    ++done;
    rules += doc["tree"].value("capped_raises", "allin") == "rules";
    const std::string why =
        r.ok ? testing::check_properties(r.tree) : testing::diagnostics_json(r.diagnostics).dump();
    if (!why.empty() && failed++ < 3) std::cerr << "    " << why << "\n    " << doc.dump() << "\n";
  }
  CHECK_EQ(failed, 0);
  CHECK(done > 1500);
  CHECK(rules > 700);
}
