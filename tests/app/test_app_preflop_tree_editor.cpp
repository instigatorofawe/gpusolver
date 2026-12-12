// MC21b app-core tests (docs/design/mc21.md §8, §9 "App core"): the Preflop Tree Editor's model
// (PreflopTreeEditorModel: navigation, each op and scope, match counts, the below-this-spot diff, dependency delete,
// stale edits and re-anchor candidates, normal order and hints, Apply), the helpers the setup tab shares, the
// setup tab's Tree edits row, field marks and prompts, the pushfold_exact routing of edited spots and the spot list's
// sized titles.
#include <chrono>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/preflop_tree_editor.hpp"
#include "app/workspace.hpp"
#include "gpusolver/api/engine.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string preset_spot(const char* key) {
  const PreflopPreset* p = find_preflop_preset(key);
  return p ? preflop_spot_json(p->setup) : std::string();
}

void wait_idle(PreflopTreeEditorModel& m, ManualPoster& poster) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (std::chrono::steady_clock::now() < deadline) {
    poster.drain();
    if (m.idle() && poster.pending() == 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  poster.drain();
}

int row_of(const PreflopTreeEditorModel& m, const std::string& token) {
  for (size_t i = 0; i < m.rows().size(); ++i)
    if (m.rows()[i].token == token) return int(i);
  return -1;
}

int row_starting(const PreflopTreeEditorModel& m, char kind) {
  for (size_t i = 0; i < m.rows().size(); ++i)
    if (!m.rows()[i].token.empty() && m.rows()[i].token[0] == kind) return int(i);
  return -1;
}

bool step(PreflopTreeEditorModel& m, ManualPoster& ui, const std::string& token) {
  const int r = row_of(m, token);
  if (r < 0 || !m.take_action(size_t(r))) return false;
  wait_idle(m, ui);
  return true;
}

// UTG, HJ, CO fold, BTN opens 2.5bb, SB folds: the BB to act (6-max).
bool to_bb_vs_btn(PreflopTreeEditorModel& m, ManualPoster& ui) {
  for (const char* t : {"F", "F", "F", "R250", "F"})
    if (!step(m, ui, t)) return false;
  return true;
}

json edits_of(const std::string& spot) {
  json j = json::parse(spot);
  if (j.contains("spot")) j = j["spot"];
  return j["tree"].contains("edits") ? j["tree"]["edits"] : json::array();
}

struct Harness {
  ManualPoster ui;
  WorkspaceEnv env(const fs::path& root) {
    WorkspaceEnv e;
    e.engine_id = "hu_postflop_stub";
    e.force_engine_id = true;
    e.post_to_ui = ui.poster();
    e.library_root = root;
    return e;
  }
};

}  // namespace

// Helpers: selectors, the normal order, tree.edits in and out of a spot, the summary line.
TEST(app_mc21b_helpers) {
  const auto s = parse_pf_selector("UTG:F/BTN:R2of2/BB:A");
  CHECK(s.size() == 3 && s[0].seat == "UTG" && s[0].kind == 'F' && s[1].rank == 2 && s[1].count == 2 &&
        s[2].kind == 'A');
  CHECK(pf_selector_text(s) == "UTG:F/BTN:R2of2/BB:A" && pf_selector_text({}) == "-" && parse_pf_selector("-").empty());
  // Patterns first in list order, node edits by `at`, menu ops before raise removes by rank, repeats dropped.
  const std::vector<std::string> in = {
      R"({"op":"remove_action","at":"UTG:F","action":"R2of2"})", R"({"op":"add_size","at":"UTG:F","size":"3bb"})",
      R"({"op":"set_menu","when":{"position":["BB"]},"raise":["11bb"],"note":"x"})", R"({"op":"add_size","at":"-","size":"3bb"})",
      R"({"op":"remove_action","at":"UTG:F","action":"R1of2"})", R"({"op":"remove_action","at":"UTG:F","action":"R2of2"})"};
  const auto out = normal_edit_order(in);
  CHECK(out.size() == 5);
  CHECK(json::parse(out[0])["note"] == "x" && json::parse(out[1])["at"] == "-");
  CHECK(json::parse(out[2])["op"] == "add_size" && json::parse(out[3])["action"] == "R1of2" &&
        json::parse(out[4])["action"] == "R2of2");
  CHECK(normal_edit_order(out) == out);  // idempotent
  // tree.edits written in place (removed when empty), open limps when asked, the key order kept.
  const std::string spot = preset_spot("6max_100bb");
  const auto with = with_tree_edits(spot, {R"({"op":"add_size","at":"-","size":"3bb"})"}, true);
  CHECK(with && edits_of(*with).size() == 1 && json::parse(*with)["tree"]["open_limps"] == true);
  CHECK(spot_tree_edits(*with).size() == 1 && spot_tree_edits(spot).empty());
  const auto without = with_tree_edits(*with, {}, false);
  CHECK(without && !json::parse(*without)["tree"].contains("edits") &&
        !json::parse(*without)["tree"].contains("open_limps"));
  CHECK(!with_tree_edits("not json", {}));
  // The setup row's text.
  gs::api::TreeDescription d;
  CHECK(summarize_tree_edits({}, d).text == "No edits");
  d.edits.resize(3);
  d.edits[0].selector = "UTG:F";
  d.edits[1].selector = "UTG:F";
  d.edits[2].selector = "";
  const auto sum = summarize_tree_edits(
      {R"({"op":"add_size","at":"UTG:F","size":"3bb"})", R"({"op":"remove_action","at":"UTG:F","action":"C"})",
       R"({"op":"set_menu","when":{"position":["BB"]},"raise":["11bb"]})"},
      d);
  CHECK(sum.text == "1 spot, 1 pattern edited" && !sum.error && sum.spots == 1 && sum.patterns == 1);
  d.edits[1].status = "stale";
  CHECK(summarize_tree_edits({"{}", "{}", "{}"}, d).text == "1 edit no longer matches");
}

// Navigation, provenance in words, a node add_size and remove, the diff below the node, undo / redo, Apply with
// hints in the normal order.
TEST(app_mc21b_editor_node_ops) {
  ManualPoster ui;
  PreflopTreeEditorModel m(ui.poster());
  const std::string spot = preset_spot("6max_100bb");
  m.open(spot, false);
  wait_idle(m, ui);
  CHECK(m.error_text().empty());
  CHECK(m.at_decision() && m.path() == "-" && m.selector() == "-");
  CHECK(m.seats().size() == 6 && m.seats()[0].position == "UTG" && m.seats()[0].state == SeatChip::State::kToAct);
  CHECK(row_of(m, "F") >= 0 && row_of(m, "R250") >= 0);
  CHECK(m.rows()[size_t(row_of(m, "R250"))].source.starts_with("Rule "));
  const int64_t base = m.decisions();
  CHECK(base > 100 && m.base_decisions() == base);
  CHECK(to_bb_vs_btn(m, ui));
  CHECK(m.selector() == "UTG:F/HJ:F/CO:F/BTN:R/SB:F");
  CHECK(m.node_title().starts_with("BB facing BTN open 2.5bb · Pot "));
  CHECK(m.seats().back().position == "BB" && m.seats().back().state == SeatChip::State::kToAct);
  const int call = row_starting(m, 'C');
  CHECK(call >= 0 && m.rows()[size_t(call)].label == "Call 2.5bb" && m.rows()[size_t(call)].steppable == false);
  const int bb3 = row_starting(m, 'R');
  CHECK(bb3 >= 0 && m.rows()[size_t(bb3)].steppable && m.rows()[size_t(bb3)].below.find("decisions") != std::string::npos);
  // Add size 11bb at this spot: a new row, edited, new below; the header's delta.
  CHECK(!m.add_size("11"));  // not a size of the grammar
  CHECK(m.edits().empty());
  m.preview_size("11bb");
  wait_idle(m, ui);
  CHECK(m.size_preview() == "→ Raise 11bb" && !m.size_preview_error());
  m.preview_size("11.5bb");  // a preview in flight does not hold an op back (typing, then Return)
  CHECK(m.busy());
  CHECK(m.add_size("11bb"));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 1 && m.dirty() && m.can_apply());
  const int r11 = row_of(m, "R1100");
  CHECK(r11 >= 0 && m.rows()[size_t(r11)].edited && m.rows()[size_t(r11)].changed &&
        m.rows()[size_t(r11)].source.starts_with("Edit #1 · this spot"));
  CHECK(m.decisions() > base && m.stats_text().find(" → ") != std::string::npos);
  CHECK(m.edit_rows().size() == 1 && m.edit_rows()[0].badge == "Add" && m.edit_rows()[0].here &&
        m.edit_rows()[0].title == "BB vs BTN open 2.5bb" && m.edit_rows()[0].status == "applied");
  // Uncheck the call: a node remove_action, the row struck (to re-check).
  CHECK(m.toggle_action(size_t(row_starting(m, 'C'))));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 2);
  const int struck = row_starting(m, 'C');
  CHECK(struck >= 0 && m.rows()[size_t(struck)].struck && !m.rows()[size_t(struck)].offered &&
        m.rows()[size_t(struck)].enabled && m.rows()[size_t(struck)].below.starts_with("−"));
  // Undo / redo step through the staged edits; re-checking the struck row removes the remove.
  CHECK(m.undo());
  wait_idle(m, ui);
  CHECK(m.edits().size() == 1 && m.rows()[size_t(row_starting(m, 'C'))].offered);
  CHECK(m.redo());
  wait_idle(m, ui);
  CHECK(m.edits().size() == 2);
  CHECK(m.toggle_action(size_t(row_starting(m, 'C'))));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 1);
  // Unchecking the added 11bb drops its add_size (not a remove on top of it).
  CHECK(m.toggle_action(size_t(row_of(m, "R1100"))));
  wait_idle(m, ui);
  CHECK(m.edits().empty() && !m.dirty());
  CHECK(m.undo());
  wait_idle(m, ui);
  // Remove the rules' 3-bet (the BB's one size, 5x): named by rank of count, so R1of2 with the 11bb beside it; the
  // row struck; Reset this spot clears both node edits.
  CHECK(m.toggle_action(size_t(row_of(m, "R1250"))));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 2 && m.rows()[size_t(row_of(m, "R1250"))].struck);
  bool has_rank = false;
  for (const auto& e : m.edits()) has_rank = has_rank || json::parse(e).value("action", "") == "R2of2";
  CHECK(has_rank);
  // Apply: the normal order with hints (the C4 path of the node).
  const json applied = edits_of(m.applied_spot_json());
  CHECK(applied.size() == 2 && applied[0]["hint"] == "F/F/F/R250/F" && applied[0]["at"] == m.selector());
  CHECK(m.reset_spot());
  wait_idle(m, ui);
  CHECK(m.edits().empty());
  // Back and Root.
  CHECK(m.back());
  wait_idle(m, ui);
  CHECK(m.path() == "F/F/F/R250");
  CHECK(m.root());
  wait_idle(m, ui);
  CHECK(m.path() == "-");
}

// Pattern scope: the terms of the node, the match count, a pattern add_size, the in-this-line anchor.
TEST(app_mc21b_editor_patterns) {
  ManualPoster ui;
  PreflopTreeEditorModel m(ui.poster());
  m.open(preset_spot("6max_100bb"), false);
  wait_idle(m, ui);
  CHECK(to_bb_vs_btn(m, ui));
  m.set_scope(PfEditScope::kSimilar);
  wait_idle(m, ui);
  CHECK(m.terms().size() == 4 && m.terms()[0].label == "BB" && m.terms()[1].label == "facing an open" &&
        m.terms()[2].label == "from BTN" && m.terms()[3].label == "heads-up");
  CHECK(m.scope_text() == "similar = BB · facing an open · from BTN · heads-up   matches 1 decision");
  m.set_term(2, false);  // any opener
  wait_idle(m, ui);
  // The dropped term stays dropped once the answer arrives (review finding 1): chip off, count and `when` agree.
  CHECK(!m.terms()[2].on && m.terms()[0].on);
  CHECK(m.scope_text() == "similar = BB · facing an open · heads-up   matches 5 decisions");  // UTG .. SB opens
  CHECK(m.add_size("14bb"));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 1 && !m.terms()[2].on);
  {
    const json w = json::parse(m.edits()[0])["when"];
    CHECK(!w.contains("aggressor_position") && w["position"] == json({"BB"}) && w["level"] == 1);
    CHECK(m.edit_rows()[0].status == "applied at 5 spots");
  }
  CHECK(m.undo());
  wait_idle(m, ui);
  m.set_term(2, true);
  wait_idle(m, ui);
  CHECK(m.terms()[2].on && m.scope_text().ends_with("matches 1 decision"));
  CHECK(m.add_size("13bb"));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 1);
  const json e = json::parse(m.edits()[0]);
  CHECK(!e.contains("at") && e["when"]["position"] == json({"BB"}) && e["when"]["aggressor_position"] == json({"BTN"}) &&
        e["when"]["level"] == 1 && e["when"]["in_pot_after_lte"] == 2);
  const int r13 = row_of(m, "R1300");
  CHECK(r13 >= 0 && m.rows()[size_t(r13)].source.starts_with("Every BB · facing an open · from BTN · heads-up (edit #1)"));
  CHECK(m.edit_rows()[0].badge == "Pattern" && m.edit_rows()[0].scope == "Every similar spot" &&
        m.edit_rows()[0].status == "applied at 1 spot");
  // A node edit after it: patterns stay first (index 0).
  m.set_scope(PfEditScope::kThisSpot);
  wait_idle(m, ui);
  CHECK(m.add_size("11bb"));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 2 && json::parse(m.edits()[0]).contains("when"));
  CHECK(m.filtered_edits(PfEditFilter::kPatterns).size() == 1 && m.filtered_edits(PfEditFilter::kThisSpot).size() == 2);
  // In this line: the anchor is the line's first raise (BTN's open), written as `at` with the `when`.
  m.set_scope(PfEditScope::kInLine);
  wait_idle(m, ui);
  CHECK(m.anchors().size() == 2 && m.anchors()[0].selector == "UTG:F/HJ:F/CO:F/BTN:R" &&
        m.anchors()[0].label == "From BTN's open to 2.5bb");
  CHECK(m.toggle_action(size_t(row_starting(m, 'A'))));  // no all-in at every similar spot in this line
  wait_idle(m, ui);
  bool anchored = false;
  for (const auto& x : m.edits()) {
    const json j = json::parse(x);
    anchored = anchored || (j.contains("when") && j.value("at", "") == "UTG:F/HJ:F/CO:F/BTN:R" && j["action"] == "A");
  }
  CHECK(anchored && row_starting(m, 'A') >= 0 && m.rows()[size_t(row_starting(m, 'A'))].struck);
  CHECK(m.clear_all());
  wait_idle(m, ui);
  CHECK(m.edits().empty() && !m.dirty());
}

// Delete of an edit others sit below asks; stale edits, their candidates and Re-anchor.
TEST(app_mc21b_editor_dependents_and_stale) {
  ManualPoster ui;
  PreflopTreeEditorModel m(ui.poster());
  m.open(preset_spot("6max_100bb"), false);
  wait_idle(m, ui);
  // UTG gets a 3bb open (two sizes); below its 3bb open HJ may not call.
  CHECK(m.add_size("3bb"));
  wait_idle(m, ui);
  CHECK(step(m, ui, "R300"));
  CHECK(m.selector() == "UTG:R2of2");
  CHECK(m.toggle_action(size_t(row_starting(m, 'C'))));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 2);
  // Deleting the add_size leaves the remove without its node: the question names it.
  CHECK(m.delete_edit(0));
  wait_idle(m, ui);
  CHECK(m.question().has_value() && m.question()->also.size() == 1 && m.question()->message == "Also remove the 1 edit below it?");
  m.answer(1);  // cancel
  CHECK(!m.question() && m.edits().size() == 2);
  CHECK(m.delete_edit(0));
  wait_idle(m, ui);
  m.answer(2);  // only this one: the other goes stale
  wait_idle(m, ui);
  CHECK(m.edits().size() == 1 && m.stale_count() == 1 && !m.can_apply());
  CHECK(m.filtered_edits(PfEditFilter::kStale).size() == 1);
  const PfEditRow& st = m.edit_rows()[0];
  CHECK(st.stale && st.message.find("UTG") != std::string::npos);
  // Candidates: UTG's one raise now (R250), the all-in.
  CHECK(!st.candidates.empty() && st.candidates[0].at.starts_with("UTG:R"));
  CHECK(m.reanchor(0, 0));
  wait_idle(m, ui);
  CHECK(m.stale_count() == 0 && json::parse(m.edits()[0])["at"] == "UTG:R" && m.can_apply());
  // Undo brings the stale edit back; Remove takes it.
  CHECK(m.undo());
  wait_idle(m, ui);
  CHECK(m.stale_count() == 1);
  CHECK(m.remove_edits({0}));
  wait_idle(m, ui);
  CHECK(m.edits().empty() && m.stale_count() == 0);
}

// A stale edit from a structural change, re-anchored by its hint (the exact amount preselected; mc21.md §4.5 ex. 4).
TEST(app_mc21b_stale_hint_preselect) {
  ManualPoster ui;
  PreflopTreeEditorModel m(ui.poster());
  const std::string spot = preset_spot("6max_100bb");
  m.open(spot, false);
  wait_idle(m, ui);
  CHECK(to_bb_vs_btn(m, ui));
  CHECK(m.add_size("11bb"));
  wait_idle(m, ui);
  const std::string applied = m.applied_spot_json();
  // The BTN opens 2bb and 2.5bb now: the edit's `BTN:R` step no longer resolves.
  PreflopSetup s = *preflop_setup_from_spot(applied);
  s.sizes.open_at["BTN"] = "2bb, 2.5bb";
  const auto changed = patch_preflop_spot(applied, s);
  CHECK(changed.has_value() && edits_of(*changed).size() == 1);
  const gs::api::TreeDescription d = gs::api::describe_tree(*changed, "-", 0);
  CHECK(!d.status.ok() && d.edits.size() == 1 && d.edits[0].status == "stale" && d.edits[0].stale_step == 3);
  const auto stale = stale_edits(*changed, spot_tree_edits(*changed), d);
  CHECK(stale.size() == 1 && stale[0].candidates.size() >= 2);
  CHECK(stale[0].preselect >= 0 && stale[0].candidates[size_t(stale[0].preselect)].exact &&
        stale[0].candidates[size_t(stale[0].preselect)].at == "UTG:F/HJ:F/CO:F/BTN:R2of2/SB:F");
  // Opened in the editor: the stale row, its candidates; Re-anchor makes it apply again.
  m.open(*changed, false);
  wait_idle(m, ui);
  CHECK(m.stale_count() == 1 && m.edit_rows()[0].preselect == stale[0].preselect);
  CHECK(m.reanchor(0, size_t(stale[0].preselect)));
  wait_idle(m, ui);
  CHECK(m.stale_count() == 0 && m.can_apply());
}

// Disabled rows (open limps off: "Turn on open limps"; the cap's call), read-only, Spots ▾ with sized titles.
TEST(app_mc21b_editor_limps_cap_readonly_spots) {
  ManualPoster ui;
  PreflopTreeEditorModel m(ui.poster());
  m.open(preset_spot("6max_100bb"), false);
  wait_idle(m, ui);
  int limp = -1;
  for (size_t i = 0; i < m.rows().size(); ++i)
    if (m.rows()[i].label == "Limp") limp = int(i);
  CHECK(limp >= 0 && m.rows()[size_t(limp)].disabled_row && m.rows()[size_t(limp)].offer_open_limps);
  CHECK(m.toggle_action(size_t(limp)));  // turns open limps on (staged)
  wait_idle(m, ui);
  CHECK(m.open_limps_pending());
  limp = -1;
  for (size_t i = 0; i < m.rows().size(); ++i)
    if (m.rows()[i].label == "Limp") limp = int(i);
  // The rules for open limps (as the setup tab's checkbox writes them) give UTG its limp; the spot stays the
  // standard profile (review finding 3: the flag alone read as a custom rule list).
  CHECK(row_starting(m, 'C') == limp && limp >= 0 && !m.rows()[size_t(limp)].disabled_row &&
        m.rows()[size_t(limp)].offered && m.rows()[size_t(limp)].source.starts_with("Rule ") &&
        m.rows()[size_t(row_starting(m, 'C'))].enabled);
  {
    const std::string applied = m.applied_spot_json();
    CHECK(json::parse(applied)["tree"]["open_limps"] == true);
    const auto st = preflop_setup_from_spot(applied);
    CHECK(st && st->profile == PreflopProfile::kStandard && st->open_limps);
  }
  CHECK(m.toggle_action(size_t(row_starting(m, 'C'))));  // no limp at this spot after all
  wait_idle(m, ui);
  CHECK(row_starting(m, 'C') >= 0 && m.rows()[size_t(row_starting(m, 'C'))].struck && m.edits().size() == 1);
  // The cap: BTN opens, SB calls, the BB facing an open and a caller may not call (heads-up cap): a disabled row.
  CHECK(m.revert());
  wait_idle(m, ui);
  for (const char* t : {"F", "F", "F", "R250", "C"}) CHECK(step(m, ui, t));
  CHECK(m.node_capped());
  bool cap_row = false;
  for (const auto& r : m.rows()) cap_row = cap_row || (r.disabled_row && r.label == "Call");
  CHECK(cap_row);
  // A capped seat may get a squeeze size by edit (decision 4).
  CHECK(m.add_size("15bb"));
  wait_idle(m, ui);
  CHECK(row_of(m, "R1500") >= 0 && m.error_text().empty());
  // Spots ▾ over the edited tree; with two BTN opens the titles name the size.
  CHECK(m.revert());
  wait_idle(m, ui);
  CHECK(m.navigate("UTG:F/HJ:F/CO:F"));
  wait_idle(m, ui);
  CHECK(m.add_size("2bb"));
  wait_idle(m, ui);
  m.request_spots();
  wait_idle(m, ui);
  CHECK(m.spots_ready() && !m.spots().empty());
  bool sized = false;
  for (const auto& e : m.spots()) sized = sized || e.title == "BB vs BTN open 2bb";
  CHECK(sized);
  // Read-only: nothing stages.
  m.open(preset_spot("6max_100bb"), true);
  wait_idle(m, ui);
  CHECK(m.read_only() && !m.add_size("3bb") && !m.toggle_action(0) && !m.can_apply());
}

// The pushfold_exact routing ignores a push/fold spot with edits (mc21.md §7.3, §13 deviation 8).
TEST(app_mc21b_pushfold_routing) {
  const PreflopPreset* pf = nullptr;
  for (const auto& p : preflop_presets())
    if (p.setup.profile == PreflopProfile::kPushFold && p.setup.seats == 2) pf = &p;
  CHECK(pf != nullptr);
  if (!pf) return;
  const std::string spot = preflop_spot_json(pf->setup);
  const std::string edited =
      *with_tree_edits(spot, {R"({"op":"remove_action","at":"-","action":"F"})"});
  if (engine_runs_spot("pushfold_exact", spot)) CHECK(!engine_runs_spot("pushfold_exact", edited));
  CHECK(engine_runs_spot("nlhe_mccfr_stub", edited) == engine_runs_spot("nlhe_mccfr_stub", spot));
}


// The setup tab (mc21.md §8.4): the Tree edits row, the field marks, the prompts before a change that leaves edits
// without their spot (Re-anchor / Remove them / Cancel), a seat count over node edits, a preset over edits; each
// answer one undo step.
TEST(app_mc21b_setup_tab) {
  test::TempDir tmp("mc21b");
  Harness h;
  SpotDocument doc = preflop_document(find_preflop_preset("6max_100bb")->setup);
  const std::string node = "UTG:F/HJ:F/CO:F/BTN:R/SB:F";
  doc.spot_json = *with_tree_edits(
      doc.spot_json, {R"({"op":"add_size","at":")" + node + R"(","size":"11bb","hint":"F/F/F/R250/F"})",
                      R"({"op":"set_menu","when":{"position":["SB"],"level":0},"raise":["3.5bb"]})"});
  Workspace w(h.env(tmp / "lib"), Settings{}, doc);
  PreflopTabModel m(w);
  CHECK(m.tree_edits_text() == "1 spot, 1 pattern edited" && !m.tree_edits_error() && m.tree_edit_count() == 2);
  CHECK(m.fields()[PreflopTabModel::kThreebetBb].mark == "edited at 1 spot" &&
        m.fields()[PreflopTabModel::kThreebetBb].mark_path == "F/F/F/R250/F");
  CHECK(m.fields()[PreflopTabModel::kSbOpen].mark == "edited at 1 spot");
  CHECK(m.fields()[PreflopTabModel::kOpen].mark.empty() && m.fields()[PreflopTabModel::kThreebetIp].mark.empty());
  // A change that keeps every edit's spot does not ask.
  const size_t undo0 = w.document().undo_stack().size();
  m.edit_field(PreflopTabModel::kThreebetBb, "4x");
  m.commit_field(PreflopTabModel::kThreebetBb);
  CHECK(!m.prompt() && w.document().undo_stack().size() == undo0 + 1);
  // BTN opens 2bb and 2.5bb: BTN:R no longer names one node; the prompt lists the edit and its re-anchor.
  m.edit_field(PreflopTabModel::kOpenAt0 + 3, "2bb, 2.5bb");
  m.commit_field(PreflopTabModel::kOpenAt0 + 3);
  CHECK(m.prompt().has_value() && m.prompt()->kind == PreflopTabModel::Prompt::Kind::kStale);
  CHECK(m.prompt()->message.find("1 tree edit without its spot") != std::string::npos &&
        m.prompt()->detail.find("BTN:R → BTN:R2of2 (Raise 2.5bb, the same amount)") != std::string::npos && m.prompt()->accept == "Re-anchor");
  CHECK(w.document().undo_stack().size() == undo0 + 1);  // nothing written yet
  m.answer_prompt(1);                                     // Cancel: nothing changes
  CHECK(!m.prompt() && w.document().undo_stack().size() == undo0 + 1 && m.fields()[PreflopTabModel::kOpenAt0 + 3].text.empty());
  m.edit_field(PreflopTabModel::kOpenAt0 + 3, "2bb, 2.5bb");
  m.commit_field(PreflopTabModel::kOpenAt0 + 3);
  m.answer_prompt(0);  // Re-anchor: the field and the moved edit in one step
  CHECK(w.document().undo_stack().size() == undo0 + 2);
  json e = edits_of(w.document().doc().spot_json);
  CHECK(e.size() == 2 && e[1]["at"] == "UTG:F/HJ:F/CO:F/BTN:R2of2/SB:F");
  CHECK(m.tree_edits_text() == "1 spot, 1 pattern edited");
  w.document().undo();
  m.sync();
  CHECK(edits_of(w.document().doc().spot_json)[0]["at"] == node && m.fields()[PreflopTabModel::kOpenAt0 + 3].text.empty());
  // Remove them: the field written, the edit gone, one step.
  m.edit_field(PreflopTabModel::kOpenAt0 + 3, "2bb, 2.5bb");
  m.commit_field(PreflopTabModel::kOpenAt0 + 3);
  m.answer_prompt(2);
  e = edits_of(w.document().doc().spot_json);
  CHECK(e.size() == 1 && e[0].contains("when") && w.document().undo_stack().size() == undo0 + 2);
  w.document().undo();
  m.sync();
  // The seat count: node edits go, patterns stay (asked up front).
  m.set_choice("pf.seats", 7);  // 9 seats
  CHECK(m.prompt() && m.prompt()->kind == PreflopTabModel::Prompt::Kind::kSeats &&
        m.prompt()->detail.find("1 pattern edit is kept") != std::string::npos);
  m.answer_prompt(0);
  e = edits_of(w.document().doc().spot_json);
  CHECK(e.size() == 1 && e[0].contains("when") && m.setup().seats == 9);
  w.document().undo();
  m.sync();
  CHECK(m.setup().seats == 6 && edits_of(w.document().doc().spot_json).size() == 2);
  // A preset over edits: "Discard the 2 tree edits?"; Cancel keeps them, accept loads in one step.
  m.load_preset(0);
  CHECK(m.prompt() && m.prompt()->message == "Discard the 2 tree edits?");
  m.answer_prompt(1);
  CHECK(edits_of(w.document().doc().spot_json).size() == 2);
  const size_t before = w.document().undo_stack().size();
  m.load_preset(1);
  m.answer_prompt(0);
  CHECK(edits_of(w.document().doc().spot_json).empty() && w.document().undo_stack().size() == before + 1 &&
        m.tree_edits_text() == "No edits");
}

// 10-max (the largest standard tree): opening, a step, an edit and the setup tab's reading stay bounded (depth-1
// queries; the whole outline only for Spots ▾). Prints the times; the bound is loose (a slow CI machine).
TEST(app_mc21b_ten_max_bounded) {
  PreflopSetup s = find_preflop_preset("6max_100bb")->setup;
  s.seats = 10;
  const std::string spot = preflop_spot_json(s);
  ManualPoster ui;
  PreflopTreeEditorModel m(ui.poster());
  auto t0 = std::chrono::steady_clock::now();
  m.open(spot, false);
  wait_idle(m, ui);
  const double open_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  CHECK(m.error_text().empty() && m.seats().size() == 10 && m.decisions() > 10000);
  t0 = std::chrono::steady_clock::now();
  CHECK(step(m, ui, "F"));
  CHECK(m.add_size("3bb"));
  wait_idle(m, ui);
  const double edit_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  CHECK(m.edits().size() == 1);
  t0 = std::chrono::steady_clock::now();
  const gs::api::TreeDescription d = gs::api::describe_tree(m.applied_spot_json(), "-", 0);
  const double tab_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  CHECK(d.status.ok() && d.edited.size() == 1);
  std::printf("  10-max: %lld decisions; open %.1f ms, step + edit %.1f ms, setup read %.1f ms\n",
              (long long)m.decisions(), open_ms, edit_ms, tab_ms);
  CHECK(open_ms < 2000 && edit_ms < 4000 && tab_ms < 1000);
}

// Review fixes: raise removes ranked over the same list as the engine (offered and struck sizes, added ones
// included) and renamed when a size is added or its add goes; ops wait for a question and for the view; a
// refresh's callback survives later queries; chip clicks wait for the answer.
TEST(app_mc21b_review_ranks_and_gates) {
  ManualPoster ui;
  PreflopTreeEditorModel m(ui.poster());
  m.open(preset_spot("6max_100bb"), false);
  wait_idle(m, ui);
  // A second click before the first step's answer is refused (it would append a token of the old node).
  {
    const int f = row_of(m, "F");
    CHECK(f >= 0 && m.take_action(size_t(f)));
    CHECK(!m.take_action(size_t(f)));
    wait_idle(m, ui);
    CHECK(m.path() == "F");
    CHECK(m.root());
    wait_idle(m, ui);
  }
  CHECK(to_bb_vs_btn(m, ui));
  auto remove_actions = [&] {
    std::vector<std::string> v;
    for (const auto& e : m.edits()) {
      const json j = json::parse(e);
      if (j["op"] == "remove_action") v.push_back(j["action"]);
    }
    return v;
  };
  // Add 11bb, uncheck the rules' 12.5bb (R2of2 of [11bb, 12.5bb]), re-check it: the remove goes, no add_size.
  CHECK(m.add_size("11bb"));
  wait_idle(m, ui);
  CHECK(m.toggle_action(size_t(row_of(m, "R1250"))));
  wait_idle(m, ui);
  CHECK((remove_actions() == std::vector<std::string>{"R2of2"}) && m.rows()[size_t(row_of(m, "R1250"))].struck);
  CHECK(m.toggle_action(size_t(row_of(m, "R1250"))));
  wait_idle(m, ui);
  CHECK(m.edits().size() == 1 && remove_actions().empty() && m.rows()[size_t(row_of(m, "R1250"))].offered);
  CHECK(m.clear_all());
  wait_idle(m, ui);
  // Uncheck 12.5bb first ("R": the one size), then add 11bb: the remove becomes R2of2 and still names 12.5bb.
  CHECK(m.toggle_action(size_t(row_of(m, "R1250"))));
  wait_idle(m, ui);
  CHECK((remove_actions() == std::vector<std::string>{"R"}));
  CHECK(m.add_size("11bb"));
  wait_idle(m, ui);
  CHECK((remove_actions() == std::vector<std::string>{"R2of2"}));
  CHECK(m.stale_count() == 0 && m.error_text().empty() && row_of(m, "R1100") >= 0 &&
        m.rows()[size_t(row_of(m, "R1100"))].offered && m.rows()[size_t(row_of(m, "R1250"))].struck);
  CHECK(m.add_size("15bb"));
  wait_idle(m, ui);
  CHECK((remove_actions() == std::vector<std::string>{"R2of3"}) && m.rows()[size_t(row_of(m, "R1500"))].offered);
  // Unchecking the added 11bb drops its add_size: [12.5bb, 15bb], the remove is R1of2 again on 12.5bb.
  CHECK(m.toggle_action(size_t(row_of(m, "R1100"))));
  wait_idle(m, ui);
  CHECK((remove_actions() == std::vector<std::string>{"R1of2"}) && m.rows()[size_t(row_of(m, "R1250"))].struck &&
        m.stale_count() == 0);
  CHECK(m.clear_all());
  wait_idle(m, ui);
  // A refresh's callback is answered even when a size preview supersedes its query (Apply after a rebase).
  bool called = false, ok = false;
  m.refresh_base(m.draft_spot_json(), [&](bool r) {
    called = true;
    ok = r;
  });
  m.preview_size("12bb");
  wait_idle(m, ui);
  CHECK(called && ok);
}

// Delete's question holds the list: no op runs while it is open, and the answer applies to the edit asked about.
TEST(app_mc21b_review_question_blocks) {
  ManualPoster ui;
  PreflopTreeEditorModel m(ui.poster());
  m.open(preset_spot("6max_100bb"), false);
  wait_idle(m, ui);
  CHECK(m.add_size("3bb"));
  wait_idle(m, ui);
  CHECK(step(m, ui, "R300"));
  CHECK(m.toggle_action(size_t(row_starting(m, 'C'))));
  wait_idle(m, ui);
  CHECK(m.root());
  wait_idle(m, ui);
  CHECK(to_bb_vs_btn(m, ui));
  m.set_scope(PfEditScope::kSimilar);
  wait_idle(m, ui);
  CHECK(m.add_size("13bb"));  // a pattern: index 0, the root's add 1, the remove below it 2
  wait_idle(m, ui);
  CHECK(m.edits().size() == 3 && json::parse(m.edits()[1])["at"] == "-");
  const std::string first = m.edits()[1];
  CHECK(m.delete_edit(1));
  wait_idle(m, ui);
  CHECK(m.question().has_value());
  CHECK(!m.can_edit() && !m.undo() && !m.add_size("5bb") && !m.delete_edit(0) && !m.remove_edits({2}) &&
        !m.clear_all() && !m.can_undo());
  CHECK(m.edits().size() == 3 && m.edits()[1] == first);
  CHECK(m.root());  // navigating meanwhile is fine; the answer lands while the view query is in flight
  m.answer(2);      // only this one
  wait_idle(m, ui);
  CHECK(m.edits().size() == 2 && std::find(m.edits().begin(), m.edits().end(), first) == m.edits().end());
}

// Review fixes in the setup tab: an anchored pattern names seats (a seat count asks, as for node edits); an open
// prompt holds further changes; an answer after the document changed is dropped.
TEST(app_mc21b_review_setup_prompts) {
  test::TempDir tmp("mc21b_review");
  Harness h;
  SpotDocument doc = preflop_document(find_preflop_preset("6max_100bb")->setup);
  doc.spot_json = *with_tree_edits(
      doc.spot_json,
      {R"({"op":"remove_action","at":"UTG:F/HJ:F/CO:F/BTN:R","when":{"position":["BB"]},"action":"A"})"});
  Workspace w(h.env(tmp / "lib"), Settings{}, doc);
  PreflopTabModel m(w);
  m.set_choice("pf.seats", 7);  // 9 seats
  CHECK(m.prompt() && m.prompt()->kind == PreflopTabModel::Prompt::Kind::kSeats);
  // Held: another change and a preset do nothing while it is open.
  const size_t undo0 = w.document().undo_stack().size();
  m.edit_field(PreflopTabModel::kThreebetBb, "4x");
  m.commit_field(PreflopTabModel::kThreebetBb);
  m.load_preset(1);
  CHECK(w.document().undo_stack().size() == undo0 && m.prompt()->kind == PreflopTabModel::Prompt::Kind::kSeats);
  // The document changes under the prompt (another window's Apply): the answer is dropped.
  w.document().update("Elsewhere", [](SpotDocument& d) {
    d.spot_json = *with_tree_edits(d.spot_json, {R"({"op":"remove_action","when":{"position":["BB"]},"action":"A"})"});
  });
  m.answer_prompt(0);
  CHECK(!m.prompt() && m.setup().seats == 6 && edits_of(w.document().doc().spot_json).size() == 1);
  // An unanchored pattern alone does not ask; with the anchored one back, the seat count asks, and accepting drops
  // the anchored one and keeps the plain pattern.
  w.document().update("Both", [](SpotDocument& d) {
    d.spot_json = *with_tree_edits(
        d.spot_json, {R"({"op":"remove_action","at":"UTG:F/HJ:F/CO:F/BTN:R","when":{"position":["BB"]},"action":"A"})",
                      R"({"op":"remove_action","when":{"position":["BB"]},"action":"A"})"});
  });
  m.set_choice("pf.seats", 7);
  CHECK(m.prompt().has_value());
  m.answer_prompt(0);
  CHECK(m.setup().seats == 9 && edits_of(w.document().doc().spot_json).size() == 1 &&
        !edits_of(w.document().doc().spot_json)[0].contains("at"));
}
