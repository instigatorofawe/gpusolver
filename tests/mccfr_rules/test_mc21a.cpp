// MC21a (docs/design/mc21.md): tree.edits on a rules tree. The menu at each decision is the base (the cap, the
// first matching rule, the default), then the pattern edits, then the node edits' menu ops, then the actions
// (rules 1, 4-7, spot_v2.md §5.4), then the node raise removes. Selectors (node_paths.md §9) name the node's
// final actions; stale ones are errors with the step named. The goldens with edits run in mccfr_rules_tree_counts
// and the path vectors; the node-for-node comparison with tools/mccfr/rules_tree.py on random edits is the CTest
// gpusolver_mccfr_compiler_diff*, the property fuzz gpusolver_mccfr_rules_fuzz_cpp_edits.
#include <fstream>
#include <sstream>

#include "../test_framework.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "mccfr/rules_testing.hpp"
#include "spot/spot.hpp"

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

json with_edits(json doc, json edits) {
  doc["tree"]["edits"] = std::move(edits);
  return doc;
}

CompileResult compile_doc(const json& doc, bool provenance = false) {
  CompileOptions o;
  o.provenance = provenance;
  return compile_json(doc.dump(), o);
}

bool has(const Diagnostics& d, int32_t severity, const std::string& pointer, const std::string& text = "") {
  for (const Diagnostic& x : d)
    if (x.severity == severity && x.pointer == pointer && x.message.find(text) != std::string::npos) return true;
  return false;
}

void dump(const Diagnostics& d) {
  for (const Diagnostic& x : d) std::cerr << "    [" << x.severity << "] " << x.pointer << ": " << x.message << "\n";
}

std::vector<std::string> tokens(const PreflopTree& t, const std::string& path) {
  const PathWalk w = t.walk(path);
  if (w.error != PathWalk::kOk) return {"<error>"};
  std::vector<std::string> out;
  for (const Edge& e : t.edges(w.line.back())) out.push_back(PreflopTree::token(e));
  return out;
}

using V = std::vector<std::string>;

std::string join(const V& v) {
  std::string o;
  for (const auto& x : v) o += (o.empty() ? "" : ",") + x;
  return o;
}
#define CHECK_TOK(t, path, ...) CHECK_STR(join(tokens(t, path)), join(V __VA_ARGS__))
#define CHECK_STR(a, b)                                                              \
  do {                                                                               \
    const std::string a_ = (a), b_ = (b);                                            \
    CHECK(a_ == b_);                                                                 \
    if (a_ != b_) std::cerr << "    got " << a_ << "\n    want " << b_ << "\n"; \
  } while (0)

}  // namespace

// No edits (absent or []) = the same tree; an edit that changes nothing = the same tree too.
TEST(mccfr_rules_edits_none_same_tree) {
  const json base = case_spot("v1_6_100bb");
  const CompileResult a = compile_doc(base);
  const CompileResult b = compile_doc(with_edits(base, json::array()));
  const CompileResult c =
      compile_doc(with_edits(base, json::parse(R"([{"op": "remove_action", "at": "-", "action": "C"}])")));
  CHECK(a.ok && b.ok && c.ok);
  CHECK(testing::path_vectors(a.tree, "") == testing::path_vectors(b.tree, ""));
  CHECK(testing::counts_json(a.tree.counts()) == testing::counts_json(c.tree.counts()));
  CHECK(b.edits.empty());
  CHECK_EQ(c.edits.size(), size_t(1));
  CHECK(c.edits[0].status == EditStatus::kNoEffect);
  CHECK(has(c.diagnostics, Diagnostic::kInfo, "/tree/edits/0"));
}

// mc21.md §4.5: a node edit below an added size follows the selector the user saw; one written for the tree
// before the size was added is stale, with the step named, and the tree is built without it.
TEST(mccfr_rules_edits_follow_and_stale) {
  const json base = case_spot("v1_6_100bb");
  const json add = R"({"op": "add_size", "at": "UTG:F/HJ:F/CO:F", "size": "2bb"})"_json;
  const json after = R"({"op": "remove_action", "at": "UTG:F/HJ:F/CO:F/BTN:R2of2/SB:F", "action": "A"})"_json;
  const json stale = R"({"op": "remove_action", "at": "UTG:F/HJ:F/CO:F/BTN:R/SB:F", "action": "A"})"_json;
  const CompileResult ok = compile_doc(with_edits(base, json::array({add, after})));
  CHECK(ok.ok);
  CHECK_TOK(ok.tree, "F/F/F", {"F", "R200", "R250"});
  CHECK_TOK(ok.tree, "F/F/F/R250/F", {"F", "C", "R1000"});
  CHECK_TOK(ok.tree, "F/F/F/R200/F", {"F", "C", "R800", "A10000"});
  const CompileResult bad = compile_doc(with_edits(base, json::array({add, stale})));
  CHECK(!bad.ok && bad.built);
  CHECK(bad.edits[1].status == EditStatus::kStale);
  CHECK_EQ(bad.edits[1].stale_step, 3);
  CHECK(has(bad.diagnostics, Diagnostic::kError, "/tree/edits/1/at", "BTN has 2 sized raises"));
  if (!has(bad.diagnostics, Diagnostic::kError, "/tree/edits/1/at", "BTN has 2 sized raises")) dump(bad.diagnostics);
  // The tree without the stale edit.
  const CompileResult only = compile_doc(with_edits(base, json::array({add})));
  CHECK(testing::path_vectors(bad.tree, "") == testing::path_vectors(only.tree, ""));
  // Steps past a terminal, unknown seats and a non-decision target are stale too.
  for (const char* at : {"UTG:F/HJ:F/CO:F/BTN:F/SB:F/BB:F", "UTG:F/HJ:F/CO:F/BTN:F/SB:C/BB:X", "UTG:C", "CO:F"}) {
    const CompileResult r = compile_doc(
        with_edits(base, json::array({{{"op", "add_size"}, {"at", at}, {"size", "3x"}}})));
    CHECK(!r.ok && r.built);
    CHECK(r.edits[0].status == EditStatus::kStale);
    CHECK(has(r.diagnostics, Diagnostic::kError, "/tree/edits/0/at"));
  }
  // A raise remove that no raise matches is stale at /action.
  const CompileResult r =
      compile_doc(with_edits(base, json::parse(R"([{"op": "remove_action", "at": "-", "action": "R2of2"}])")));
  CHECK(!r.ok && r.edits[0].status == EditStatus::kStale);
  CHECK(has(r.diagnostics, Diagnostic::kError, "/tree/edits/0/action"));
}

// mc21.md §4.5 examples 1-3 and a seat-count change: value changes follow, structural ones go stale.
TEST(mccfr_rules_edits_worked_examples) {
  const json base = case_spot("v1_6_100bb");
  const json bb_vs_btn = json::parse(R"([{"op": "set_menu", "at": "UTG:F/HJ:F/CO:F/BTN:R/SB:F",
                                          "raise": ["11bb", "13bb"]}])");
  // 1. BB vs BTN open: two 3-bet sizes; the BTN facing the 13bb 3-bet is .../BB:R2of2 (2.2x: R2860).
  const CompileResult one = compile_doc(with_edits(base, bb_vs_btn));
  CHECK(one.ok);
  CHECK_TOK(one.tree, "F/F/F/R250/F", {"F", "C", "R1100", "R1300", "A10000"});
  CHECK_STR(one.tree.selector_of_path("F/F/F/R250/F/R1300"), "UTG:F/HJ:F/CO:F/BTN:R/SB:F/BB:R2of2");
  CHECK_TOK(one.tree, "F/F/F/R250/F/R1300", {"F", "C", "R2860", "A10000"});
  // 2. The open 2.5bb -> 2.3bb (the rule's size): the edit follows, the bb sizes stay.
  json open23 = base;
  open23["tree"]["preflop"][1]["raise"] = {"2.3bb"};
  const CompileResult two = compile_doc(with_edits(open23, bb_vs_btn));
  CHECK(two.ok);
  CHECK_TOK(two.tree, "F/F/F/R230/F", {"F", "C", "R1100", "R1300", "A10000"});
  // 3. Stacks 25bb: 2.2 x 13bb is above the all-in, so the BTN has no sized raise there; an edit at
  // .../BB:R2of2/BTN:R is stale and names the step.
  json short25 = with_edits(base, bb_vs_btn);
  for (json& s : short25["seats"]) s["stack"] = 2500;
  short25["tree"]["edits"].push_back(json::parse(R"({"op": "remove_action",
      "at": "UTG:F/HJ:F/CO:F/BTN:R/SB:F/BB:R2of2/BTN:R", "action": "C"})"));
  const CompileResult three = compile_doc(short25);
  CHECK(!three.ok && three.built);
  CHECK(three.edits[0].status == EditStatus::kApplied);
  CHECK(three.edits[1].status == EditStatus::kStale && three.edits[1].stale_step == 6);
  CHECK(has(three.diagnostics, Diagnostic::kError, "/tree/edits/1/at", "BTN:R"));
  CHECK_TOK(three.tree, "F/F/F/R250/F/R1300", {"F", "C", "A2500"});
  // 6 -> 9 seats: the seat prefixes no longer match the actors.
  json nine = case_spot("v1_9_100bb");
  const CompileResult four = compile_doc(with_edits(nine, bb_vs_btn));
  CHECK(!four.ok && four.edits[0].status == EditStatus::kStale && four.edits[0].stale_step == 1);
}

// Chip paths and seat-less steps are input forms of the same selector; raise removes count the node's raises
// after the menu ops (step 4 of the pipeline).
TEST(mccfr_rules_edits_selector_forms) {
  const json base = case_spot("v1_6_100bb");
  const CompileResult a = compile_doc(
      with_edits(base, json::parse(R"([{"op": "add_size", "at": "UTG:F/HJ:F/CO:F/BTN:R", "size": "5x"}])")));
  const CompileResult b =
      compile_doc(with_edits(base, json::parse(R"([{"op": "add_size", "at": "F/F/F/R250", "size": "5x"}])")));
  const CompileResult c =
      compile_doc(with_edits(base, json::parse(R"([{"op": "add_size", "at": "F/F/F/BTN:R", "size": "5x"}])")));
  CHECK(a.ok && b.ok && c.ok);
  CHECK(a.edits[0].node == b.edits[0].node && a.edits[0].node == c.edits[0].node);
  CHECK_STR(a.tree.selector(a.edits[0].node), std::string("UTG:F/HJ:F/CO:F/BTN:R"));
  CHECK_STR(a.tree.selector_of_path("F/F/F/R250"), std::string("UTG:F/HJ:F/CO:F/BTN:R"));
  CHECK_TOK(a.tree, "F/F/F/R250", {"F", "C", "R1000", "R1250", "A10000"});
  // The seat must match the actor.
  const CompileResult d =
      compile_doc(with_edits(base, json::parse(R"([{"op": "add_size", "at": "HJ:F", "size": "4x"}])")));
  CHECK(!d.ok && d.edits[0].status == EditStatus::kStale);
  // add_size + R1of2 remove at one node: the remove counts the added size.
  const CompileResult e = compile_doc(with_edits(base, json::parse(R"([
      {"op": "remove_action", "at": "UTG:F/HJ:F/CO:F", "action": "R1of2"},
      {"op": "add_size", "at": "UTG:F/HJ:F/CO:F", "size": "2bb"}])")));
  CHECK(e.ok);
  CHECK_TOK(e.tree, "F/F/F", {"F", "R250"});
}

// Patterns: aggressor_position / opener_position; anchored patterns apply at or below `at` only.
TEST(mccfr_rules_edits_patterns) {
  const json base = case_spot("v1_6_100bb");
  const CompileResult r = compile_doc(with_edits(base, json::parse(R"([
      {"op": "set_menu", "when": {"level": 1, "opener_position": ["BTN"]}, "allow": ["fold", "raise"]},
      {"op": "add_size", "at": "UTG:R", "when": {"level": 1}, "size": "5x"}])")));
  CHECK(r.ok);
  if (!r.ok) dump(r.diagnostics);
  CHECK_TOK(r.tree, "F/F/F/R250", {"F", "R1000"});  // SB vs the BTN: no call, no all-in
  CHECK_TOK(r.tree, "R250", {"F", "C", "R750", "R1250", "A10000"});  // HJ vs UTG: 3x and 5x
  CHECK_TOK(r.tree, "F/R250", {"F", "C", "R750", "A10000"});          // CO vs HJ: no 5x
  // A pattern that matches no decision is a warning; the tree is unchanged.
  const CompileResult u = compile_doc(
      with_edits(base, json::parse(R"([{"op": "add_size", "when": {"level": 0, "aggressor_position": ["BB"]},
                                         "size": "3x"}])")));
  CHECK(u.ok && u.edits[0].status == EditStatus::kUnmatched);
  CHECK(has(u.diagnostics, Diagnostic::kWarning, "/tree/edits/0"));
}

// Edits change menus, never the rules: capped seats get sizes but no calls; a limp needs open_limps; betting
// that is not reopened stays closed; the pot-limit maximum clamps; add_size stops at 8 sizes; a decision left
// with no action is an error.
TEST(mccfr_rules_edits_rules_hold) {
  const json base = case_spot("v1_6_100bb");
  // UTG open, HJ call: CO is capped (three in the pot after a call).
  const CompileResult cap = compile_doc(with_edits(base, json::parse(R"([
      {"op": "set_menu", "at": "UTG:R/HJ:C", "allow": ["fold", "call", "raise"], "raise": ["4x"]}])")));
  CHECK(cap.ok);
  CHECK_TOK(cap.tree, "R250/C", {"F", "R1000"});
  CHECK(has(cap.diagnostics, Diagnostic::kWarning, "/tree/edits/0/allow/1", "cap"));
  const CompileResult limp =
      compile_doc(with_edits(base, json::parse(R"([{"op": "set_menu", "at": "-", "allow": ["fold", "call", "raise"]}])")));
  CHECK(limp.ok && limp.edits[0].status == EditStatus::kNoEffect);
  CHECK(has(limp.diagnostics, Diagnostic::kWarning, "/tree/edits/0/allow/1", "open_limps"));
  json open = base;
  open["tree"]["open_limps"] = true;
  const CompileResult limp2 =
      compile_doc(with_edits(open, json::parse(R"([{"op": "set_menu", "at": "-", "allow": ["fold", "call", "raise"]}])")));
  CHECK(limp2.ok && limp2.edits[0].status == EditStatus::kApplied);
  CHECK_TOK(limp2.tree, "-", {"F", "C", "R250"});
  // Too many sizes: refused (an error), the tree built without it.
  json many = json::array();
  for (const char* s : {"2bb", "2.2bb", "2.4bb", "2.6bb", "2.8bb", "3bb", "3.2bb", "3.4bb"})
    many.push_back({{"op", "add_size"}, {"at", "-"}, {"size", s}});
  const CompileResult over = compile_doc(with_edits(base, many));
  CHECK(!over.ok && over.built);
  CHECK(over.edits[7].status == EditStatus::kError);
  CHECK(has(over.diagnostics, Diagnostic::kError, "/tree/edits/7/size"));
  // Nothing left: the compile fails at the last edit applied there.
  const CompileResult empty = compile_doc(with_edits(base, json::parse(R"([
      {"op": "remove_action", "at": "-", "action": "F"},
      {"op": "remove_action", "at": "-", "action": "R"}])")));
  CHECK(!empty.ok && !empty.built);
  CHECK(has(empty.diagnostics, Diagnostic::kError, "/tree/edits/1"));
  // Pot-limit: a size above the maximum is the maximum (a warning), merged with it.
  const CompileResult pl = compile_doc(with_edits(case_spot("plo_menu_6_100bb"), json::parse(R"([
      {"op": "set_menu", "at": "UTG:R1of2", "raise": ["50bb"]}])")));
  CHECK(pl.ok);
  CHECK(has(pl.diagnostics, Diagnostic::kWarning, "/tree/edits/0/raise/0"));
  CHECK_TOK(pl.tree, "R250", {"F", "C", "R900"});
}

// Provenance (CompileOptions::provenance): edits applied per node, the rules' actions where edits changed them,
// per action its sources.
TEST(mccfr_rules_edits_provenance) {
  const CompileResult r = compile_doc(case_spot("v1_3_100bb_edits"), true);
  CHECK(r.ok && r.tree.has_provenance());
  const PreflopTree& t = r.tree;
  CHECK(t.edits_at(0).size() == size_t(1) && t.edits_at(0)[0] == 0);
  V base;
  for (const Edge& e : t.base_actions(0)) base.push_back(PreflopTree::token(e));
  CHECK(base == (V{"F", "R250"}));
  CHECK_TOK(t, "-", {"F", "R200", "R250"});
  auto src0 = [&](int32_t id, int edge) { return t.sources(id, edge)[0]; };
  CHECK(src0(0, 0).kind == ActionSource::kRule && src0(0, 0).index == 1);
  CHECK(src0(0, 1).kind == ActionSource::kEditAddSize && src0(0, 1).index == 0 && src0(0, 1).size == 0);
  CHECK(src0(0, 2).kind == ActionSource::kRule && src0(0, 2).index == 1 && src0(0, 2).size == 0);
  // The SB facing the 2.5bb open: the remove took its all-in (edit 2); its base actions still list it.
  const PathWalk w = t.walk("R250");
  CHECK(w.error == PathWalk::kOk);
  const int32_t sb = w.line.back();
  CHECK(t.edits_at(sb).size() == size_t(1) && t.edits_at(sb)[0] == 2);
  CHECK(t.base_actions(sb).size() == t.edges(sb).size() + 1);
  CHECK_STR(t.selector(sb), std::string("BTN:R2of2"));
  // A node no edit touched has no edits and no base actions; without provenance nothing is kept.
  const int32_t sb2 = t.walk("R200").line.back();
  CHECK(t.edits_at(sb2).empty() && t.base_actions(sb2).empty());
  CHECK(!compile_doc(case_spot("v1_3_100bb_edits")).tree.has_provenance());
}

// Parse errors, by pointer.
TEST(mccfr_rules_edits_parse_errors) {
  const json base = case_spot("v1_6_100bb");
  const std::vector<std::pair<const char*, const char*>> bad = {
      {R"({"op": "insert", "at": "-"})", "/tree/edits/0/op"},
      {R"({"op": "add_size", "size": "3x"})", "/tree/edits/0"},
      {R"({"op": "add_size", "at": "-"})", "/tree/edits/0/size"},
      {R"({"op": "add_size", "at": "-", "size": "3"})", "/tree/edits/0/size"},
      {R"({"op": "add_size", "at": "UTG:R1of1", "size": "3x"})", "/tree/edits/0/at"},
      {R"({"op": "add_size", "at": "UTG:F/", "size": "3x"})", "/tree/edits/0/at"},
      {R"({"op": "set_menu", "at": "-", "allow": ["limp"]})", "/tree/edits/0/allow/0"},
      {R"({"op": "set_menu", "at": "-"})", "/tree/edits/0"},
      {R"({"op": "remove_action", "when": {"level": 1}, "action": "R1of2"})", "/tree/edits/0/action"},
      {R"({"op": "remove_action", "at": "-", "action": "R250"})", "/tree/edits/0/action"},
      {R"({"op": "add_size", "when": {"aggressor": ["BB"]}, "size": "3x"})", "/tree/edits/0/when/aggressor"},
      {R"({"op": "add_size", "at": "-", "size": "3x", "extra": 1})", "/tree/edits/0/extra"},
  };
  for (const auto& [e, ptr] : bad) {
    const CompileResult r = compile_doc(with_edits(base, json::array({json::parse(e)})));
    CHECK(!r.ok);
    bool found = false;
    for (const Diagnostic& d : r.diagnostics) found |= d.severity == Diagnostic::kError && d.pointer == ptr;
    CHECK(found);
    if (!found) {
      std::cerr << "    " << e << " (expected " << ptr << ")\n";
      dump(r.diagnostics);
    }
  }
}

// The spot layer (spot_v2.md §7): normalization writes `at` as the selector with every seat, drops note and hint,
// omits an empty list and orders the edits; none of these changes the key of a spot without edits.
TEST(mccfr_rules_edits_spot_normalization) {
  const json base = case_spot("v1_6_100bb");
  const gs::spot::CheckResult plain = gs::spot::check_preflop(base.dump());
  CHECK(plain.first_error() == nullptr);
  CHECK(gs::spot::check_preflop(with_edits(base, json::array()).dump()).spot_key == plain.spot_key);
  CHECK(json::parse(gs::spot::check_preflop(with_edits(base, json::array()).dump()).normalized_json)["tree"]
            .contains("edits") == false);
  const json e1 = json::parse(R"([
      {"op": "add_size", "at": "F/F/F/R250", "size": "4.0x", "note": "wider", "hint": "F/F/F/R250"},
      {"op": "remove_action", "at": "UTG:R2of2/HJ:F", "action": "C"},
      {"op": "remove_action", "at": "UTG:R2of2/HJ:F", "action": "R"},
      {"op": "set_menu", "when": {"opener_position": ["BTN", "UTG"], "level": 1}, "allow": ["raise", "fold"],
       "raise": ["3x"]},
      {"op": "remove_action", "at": "UTG:R2of2/HJ:F", "action": "R"},
      {"op": "add_size", "at": "-", "size": "2bb"}])");
  const gs::spot::CheckResult a = gs::spot::check_preflop(with_edits(base, e1).dump());
  CHECK(a.first_error() == nullptr);
  if (a.first_error()) std::cerr << "    " << a.first_error()->pointer << ": " << a.first_error()->message << "\n";
  const json n = json::parse(a.normalized_json)["tree"]["edits"];
  const json want = json::parse(R"([
      {"op": "set_menu", "when": {"level": 1, "opener_position": ["UTG", "BTN"]}, "allow": ["fold", "raise"],
       "raise": ["3x"]},
      {"op": "add_size", "at": "-", "size": "2bb"},
      {"op": "add_size", "at": "UTG:F/HJ:F/CO:F/BTN:R", "size": "4x"},
      {"op": "remove_action", "at": "UTG:R2of2/HJ:F", "action": "C"},
      {"op": "remove_action", "at": "UTG:R2of2/HJ:F", "action": "R"}])");
  CHECK_STR(n.dump(), want.dump());
  // Idempotent; note / hint and list order (of node edits) do not change the key.
  CHECK_STR(gs::spot::check_preflop(a.normalized_json).normalized_json, a.normalized_json);
  json e2 = json::array({e1[5], e1[3], e1[2], e1[1], e1[0]});
  e2[4].erase("note");
  e2[4]["hint"] = "elsewhere";
  CHECK_STR(gs::spot::check_preflop(with_edits(base, e2).dump()).spot_key, a.spot_key);
  CHECK(a.spot_key != plain.spot_key);
  // A stale edit is a spot error.
  const gs::spot::CheckResult s = gs::spot::check_preflop(
      with_edits(base, json::parse(R"([{"op": "add_size", "at": "UTG:R2of2", "size": "3x"}])")).dump());
  CHECK(s.first_error() != nullptr && s.first_error()->pointer == "/tree/edits/0/at");
  CHECK(s.spot_key.empty());
}
