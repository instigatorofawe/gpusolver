// MC21a (docs/design/mc21.md §7.2): describe_tree / spot_outline of preflop-rooted spots. The rules tree with
// tree.edits applied, per node its C4 path, edit selector, base rule, the edits applied, the rules' own actions where
// edits changed them and per action its sources; per edit its status. Stale edits are errors that still describe
// the tree (without them), so the editor can show where they went stale.
#include <fstream>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

using nlohmann::json;
namespace api = gs::api;

namespace {

json six_max() {
  std::ifstream f(std::string(GPUSOLVER_SOURCE_DIR) + "/schemas/examples/v2/6max_100bb.ispot");
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str())["spot"];
}

const api::OutlineNode* find(const api::TreeOutline& o, const std::string& path) {
  for (const api::OutlineNode& n : o.nodes)
    if (n.path == path) return &n;
  return nullptr;
}

std::string tokens(const api::ActionVec& v) {
  std::string out;
  for (const api::Action& a : v) out += (out.empty() ? "" : ",") + a.token;
  return out;
}

}  // namespace

TEST(api_mc21a_describe_preflop_no_edits) {
  const json s = six_max();
  const api::TreeDescription d = api::describe_tree(s.dump(), "-", -1);
  CHECK(d.status.ok());
  CHECK(d.preflop);
  CHECK_EQ(d.decision_nodes, int64_t(522));  // tree_counts.json v1_6_100bb
  CHECK_EQ(d.chance_nodes, int64_t(49));
  CHECK(d.edits.empty());
  CHECK(d.spot_key == api::check_spot(s.dump()).spot_key);
  CHECK_EQ(int64_t(d.outline.nodes.size()), d.total_nodes);
  const api::OutlineNode& root = d.outline.nodes[0];
  CHECK(root.path == "-" && root.selector == "-" && root.parent == -1 && root.actor == 2);
  CHECK_EQ(root.rule, 1);
  CHECK(tokens(root.actions) == "F,R250");
  CHECK(root.base_actions.empty() && root.edits.empty());
  CHECK(root.action_provenance.size() == size_t(2));
  CHECK(root.action_provenance[1].sources.size() == size_t(1));
  const api::SizeSource& r = root.action_provenance[1].sources[0];
  CHECK(r.kind == api::SizeSourceKind::kPreflopRule && r.rule_index == 1 && r.expr == "2.5bb");
  // A flop root: a childless chance node with its pot type.
  const api::OutlineNode* flop = find(d.outline, "F/F/F/F/C/X");
  CHECK(flop != nullptr);
  if (flop) CHECK(flop->kind == api::NodeKind::kChance && flop->child_count == 0 && flop->pot_type == "limped");
  // Depth-limited from a selector; spot_outline answers the same outline.
  const api::TreeDescription sub = api::describe_tree(s.dump(), "UTG:F/HJ:F/CO:F/BTN:R", 1);
  CHECK(sub.status.ok());
  CHECK(sub.outline.from_path == "F/F/F/R250");
  CHECK(sub.outline.nodes[0].selector == "UTG:F/HJ:F/CO:F/BTN:R");
  const api::TreeOutline o = api::spot_outline(s.dump(), "F/F/F/R250", 1);
  CHECK(o.status.ok());
  CHECK_EQ(o.nodes.size(), sub.outline.nodes.size());
  CHECK(api::spot_outline(s.dump(), "F/F/F/R999", 1).status.code == api::Code::kNotFound);
  // A gs.spotdoc/2 (the .ispot file) answers the same.
  std::ifstream f(std::string(GPUSOLVER_SOURCE_DIR) + "/schemas/examples/v2/6max_100bb.ispot");
  std::stringstream doc;
  doc << f.rdbuf();
  const api::TreeDescription dd = api::describe_tree(doc.str(), "-", 0);
  CHECK(dd.status.ok() && dd.preflop && dd.decision_nodes == d.decision_nodes);
}

TEST(api_mc21a_describe_preflop_edits) {
  json s = six_max();
  s["tree"]["edits"] = json::parse(R"([
      {"op": "add_size", "at": "UTG:F/HJ:F/CO:F", "size": "2bb", "note": "small steal"},
      {"op": "remove_action", "at": "UTG:F/HJ:F/CO:F/BTN:R2of2/SB:F", "action": "A"},
      {"op": "set_menu", "when": {"level": 2, "aggressor_position": ["SB", "BB"]}, "raise": ["2.5x"]}])");
  const api::TreeDescription d = api::describe_tree(s.dump(), "-", -1);
  CHECK(d.status.ok());
  CHECK(d.edits.size() == size_t(3));
  CHECK(d.edits[0].status == "applied" && d.edits[0].path == "F/F/F" && d.edits[0].selector == "UTG:F/HJ:F/CO:F");
  CHECK(d.edits[1].status == "applied" && d.edits[1].path == "F/F/F/R250/F");
  CHECK(d.edits[2].status == "applied" && d.edits[2].decisions > 0 && d.edits[2].path.empty());
  const api::OutlineNode* btn = find(d.outline, "F/F/F");
  CHECK(btn != nullptr);
  if (btn) {
    CHECK(tokens(btn->actions) == "F,R200,R250");
    CHECK(tokens(btn->base_actions) == "F,R250");
    CHECK(btn->edits.size() == size_t(1) && btn->edits[0] == 0);
    const api::SizeSource& a = btn->action_provenance[1].sources[0];
    CHECK(a.kind == api::SizeSourceKind::kEditAddSize && a.edit_index == 0 && a.expr == "2bb");
  }
  const api::OutlineNode* bb = find(d.outline, "F/F/F/R250/F");
  CHECK(bb != nullptr);
  if (bb) {
    CHECK(tokens(bb->actions) == "F,C,R1000");
    CHECK(tokens(bb->base_actions) == "F,C,R1000,A10000");
    CHECK(bb->selector == "UTG:F/HJ:F/CO:F/BTN:R2of2/SB:F");
  }
  // The 4-bet facing a blind 3-bet: the pattern's size. The BB facing it is capped (three would see the flop) and
  // gets the size too (edits may give capped seats raise sizes, never calls; mc21.md §11).
  const api::OutlineNode* capped = find(d.outline, "F/F/F/R250/R1000");
  CHECK(capped != nullptr);
  if (capped) CHECK(tokens(capped->actions) == "F,R2500,A10000");
  const api::OutlineNode* four = find(d.outline, "F/F/F/R250/R1000/F");
  CHECK(four != nullptr);
  if (four) {
    CHECK(tokens(four->actions) == "F,C,R2500,A10000");
    const api::SizeSource& a = four->action_provenance[2].sources[0];
    CHECK(a.kind == api::SizeSourceKind::kEditPattern && a.edit_index == 2 && a.expr == "2.5x");
  }
}

// A stale edit: the spot is an error (check_spot's), but the description is filled from the tree without it.
TEST(api_mc21a_describe_preflop_stale) {
  json s = six_max();
  s["tree"]["edits"] = json::parse(R"([
      {"op": "add_size", "at": "UTG:F/HJ:F/CO:F", "size": "2bb"},
      {"op": "remove_action", "at": "UTG:F/HJ:F/CO:F/BTN:R/SB:F", "action": "A"}])");
  const api::TreeDescription d = api::describe_tree(s.dump(), "-", 2);
  CHECK(d.status.code == api::Code::kInvalidArgument && d.status.location == "/tree/edits/1/at");
  CHECK(d.edits.size() == size_t(2));
  CHECK(d.edits[0].status == "applied");
  CHECK(d.edits[1].status == "stale" && d.edits[1].stale_step == 3);
  CHECK(d.edits[1].message.find("BTN has 2 sized raises") != std::string::npos);
  CHECK(d.decision_nodes > 0 && !d.outline.nodes.empty());
  CHECK(d.spot_key.empty());
  CHECK(api::check_spot(s.dump()).status.location == "/tree/edits/1/at");
}

// MC21b: per outline node its subtree's decisions and flop roots (the root's are the tree's), and the decisions
// edits apply at (whole tree, whatever the depth asked), with `changed` where the actions differ from the rules'.
TEST(api_mc21b_describe_subtree_counts_and_edited) {
  json s = six_max();
  const api::TreeDescription full = api::describe_tree(s.dump(), "-", -1);
  CHECK(full.status.ok());
  const api::OutlineNode& root = full.outline.nodes[0];
  CHECK_EQ(root.subtree_decisions, full.decision_nodes);
  CHECK_EQ(root.subtree_flop_roots, int64_t(49));
  // A child's counts sum to its parent's (less the parent's own decision).
  int64_t sum = 0, flops = 0;
  for (const api::OutlineNode& n : full.outline.nodes)
    if (n.parent == 0) {
      sum += n.subtree_decisions;
      flops += n.subtree_flop_roots;
    }
  CHECK_EQ(sum + 1, root.subtree_decisions);
  CHECK_EQ(flops, root.subtree_flop_roots);
  CHECK(full.edited.empty());
  s["tree"]["edits"] = json::array(
      {json{{"op", "add_size"}, {"at", "UTG:F/HJ:F/CO:F/BTN:R/SB:F"}, {"size", "11bb"}},
       json{{"op", "remove_action"}, {"when", {{"position", {"BB"}}, {"facing", "raise"}}}, {"action", "A"}},
       json{{"op", "add_size"}, {"at", "UTG:F/HJ:F/CO:F/BTN:R/SB:F"}, {"size", "5x"}}});  // the rules' own 3-bet
  const api::TreeDescription d = api::describe_tree(s.dump(), "-", 0);
  CHECK(d.status.ok());
  CHECK(d.outline.nodes.size() == size_t(1));
  CHECK(d.edited.size() > size_t(1));  // the pattern's decisions too, though depth 0
  bool node = false;
  for (const api::PreflopEditedNode& n : d.edited) {
    CHECK(!n.edits.empty() && n.actor >= 0 && n.rule >= -2);  // -1 the default rule, -2 the cap
    if (n.selector == "UTG:F/HJ:F/CO:F/BTN:R/SB:F") {
      node = true;
      CHECK(n.path == "F/F/F/R250/F" && n.changed && n.edits.size() == size_t(3));
    }
  }
  CHECK(node);
  CHECK_EQ(d.outline.nodes[0].subtree_decisions, d.decision_nodes);
}
