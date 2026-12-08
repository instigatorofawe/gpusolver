// U9 app-core tests: TreeEditorModel (E8 tree.edits, describe_tree, E8b bet-size provenance, navigation,
// async worker validation, dependency-safe edit deletion, refresh, and TreeTabModel summary integration).
#include <chrono>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

#include "app/spot_document.hpp"
#include "app/tree_editor_model.hpp"
#include "app/tree_tab_model.hpp"
#include "app/workspace.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;
using nlohmann::json;

namespace {

std::string small_flop_spot_json() {
  json s = {
      {"schema", "gs.spot/2"},
      {"game", {{"variant", "nlhe"}, {"bb", 2}, {"chip_unit", 1}, {"rake", {{"pct", 0}, {"cap", nullptr}}}}},
      {"seats",
       {{{"id", "BB"}, {"stack", 100}, {"range", "AA,KK,QQ,AKs,AQs"}},
        {{"id", "BTN"}, {"stack", 100}, {"range", "AA,KK,QQ,JJ,AKs,KQs"}}}},
      {"start", {{"street", "flop"}, {"board", "QsJh2h"}, {"pot", 40}}},
      {"tree",
       {{"kind", "sizes"},
        {"syntax", "pio"},
        {"sizes",
         {{"flop", {{{"seat", "BB"}, {"bet", "50"}, {"raise", "3x"}}, {{"seat", "BTN"}, {"bet", "50"}, {"raise", "3x"}}}},
          {"turn", {{{"seat", "BB"}, {"bet", "50"}, {"raise", "3x"}}, {{"seat", "BTN"}, {"bet", "50"}, {"raise", "3x"}}}},
          {"river", {{{"seat", "BB"}, {"bet", "75"}, {"raise", "3x"}}, {{"seat", "BTN"}, {"bet", "75"}, {"raise", "3x"}}}}}},
        {"add_allin_spr", 0},
        {"force_allin_spr", 0},
        {"merging", 0.1},
        {"raise_cap", {2, 2, 2}},
        {"cap_mode", "nl"},
        {"edits", json::array()}}},
  };
  return s.dump();
}

void wait_idle(TreeEditorModel& m, ManualPoster& poster) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    poster.drain();
    if (m.idle() && poster.pending() == 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  poster.drain();
}

int find_action_by_prefix(const LineBox& box, std::string_view prefix) {
  for (const auto& it : box.items)
    if (it.label.starts_with(prefix)) return it.action;
  return -1;
}

}  // namespace

TEST(app_tree_editor_open_navigate_and_provenance) {
  ManualPoster poster;
  Settings settings;
  TreeEditorModel m(poster.poster(), settings);
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu","isomorphism":true})";

  m.open(small_flop_spot_json(), opts);
  wait_idle(m, poster);

  CHECK(m.error_text().empty());
  CHECK(m.stats().valid);
  CHECK(m.stats().decision_nodes > 0);
  CHECK(m.stats().total_nodes > m.stats().decision_nodes);
  CHECK(!m.dirty());
  CHECK(m.current_path() == "-");
  CHECK(m.current_is_decision());
  CHECK(!m.current_is_facing());
  CHECK(m.can_add_size());
  CHECK(!m.can_remove_selected());
  CHECK(m.line_boxes().size() == 1);
  CHECK(m.line_boxes()[0].title == "OOP 40");

  // Root chips include both bet amount and % pot ("Bet 20 (50%)").
  const int bet_act = find_action_by_prefix(m.line_boxes()[0], "Bet 20");
  CHECK(bet_act >= 0);
  bool found_pct = false;
  for (const auto& it : m.line_boxes()[0].items)
    if (it.action == bet_act && it.label.find("(50%)") != std::string::npos) found_pct = true;
  CHECK(found_pct);

  // Clicking Bet 20 highlights it yellow in column 0, opens column 1 (IP), and shows E8b provenance.
  CHECK(m.take_action(0, bet_act));
  CHECK(m.current_path() == "B20");
  CHECK(m.line_boxes().size() == 2);
  CHECK(m.current_is_facing());
  CHECK(m.selected_action().has_action);
  CHECK(m.selected_action().parent_path == "-");
  CHECK(m.selected_action().token == "B20");
  CHECK(m.selected_action().removable);
  CHECK(m.can_remove_selected());
  CHECK(m.selected_action().provenance_known);
  CHECK(m.selected_action().provenance_summary.find("50") != std::string::npos);
  CHECK(m.selected_action().provenance_summary.find("Flop OOP bet") != std::string::npos);
  CHECK(!m.selected_action().provenance_entries.empty());

  // Navigate Check -> Check: auto-steps across TURN (D*) chance placeholder to Turn OOP.
  CHECK(m.select_box(0));
  CHECK(m.current_path() == "-");
  const int check0 = find_action_by_prefix(m.line_boxes()[0], "Check");
  CHECK(check0 >= 0);
  CHECK(m.take_action(0, check0));
  CHECK(m.current_path() == "X");
  CHECK(!m.selected_action().removable);
  CHECK(m.selected_action().provenance_summary.find("Mandatory") != std::string::npos);

  const int check1 = find_action_by_prefix(m.line_boxes()[1], "Check");
  CHECK(check1 >= 0);
  CHECK(m.take_action(1, check1));
  CHECK(m.current_path() == "X/X/D*");
  CHECK(m.line_boxes().size() == 4);
  CHECK(m.line_boxes()[2].kind == LineBox::Kind::kChance);
  CHECK(m.line_boxes()[2].title == "TURN");
  CHECK(m.line_boxes()[2].card == "D*");

  // Clicking the passed TURN chance chip selects X/X (the chance node itself); clicking again steps into D*.
  CHECK(m.click_chance(2));
  CHECK(m.current_path() == "X/X");
  CHECK(m.current_is_chance());
  CHECK(!m.can_add_size());
  CHECK(m.can_replace_sizes());
  CHECK(m.line_boxes().size() == 3);
  CHECK(m.line_boxes()[2].card.empty());  // "?" placeholder when stopped on chance node
  CHECK(m.click_chance(2));
  CHECK(m.current_path() == "X/X/D*");
}

TEST(app_tree_editor_provenance_formatting) {
  gs::api::SeatVec seats{{0, "BB", "OOP"}, {1, "BTN", "IP"}};
  gs::api::ActionProvenance prov;
  prov.merging_threshold = 0.1;

  gs::api::SizeSource s1;
  s1.kind = gs::api::SizeSourceKind::kConfigRaise;
  s1.street = gs::api::Street::kFlop;
  s1.seat = 1;
  s1.expr = "2.8x";
  prov.sources.push_back(s1);

  gs::api::SizeSource s2;
  s2.kind = gs::api::SizeSourceKind::kConfigRaise;
  s2.street = gs::api::Street::kFlop;
  s2.seat = 1;
  s2.expr = "45";
  s2.merged = true;
  s2.original_amount = 52;
  prov.sources.push_back(s2);

  gs::api::SizeSource s3;
  s3.kind = gs::api::SizeSourceKind::kEditAddSize;
  s3.street = gs::api::Street::kFlop;
  s3.seat = 1;
  s3.expr = "e";
  s3.edit_index = 2;
  s3.clamped_min = true;
  prov.sources.push_back(s3);

  const std::string text = format_provenance_summary(prov, seats, 1.0);
  CHECK(text.find("Added by: ") == 0);
  CHECK(text.find("2.8x (Flop IP raise)") != std::string::npos);
  CHECK(text.find("45 (Flop IP raise, merged from 52, merging 10%)") != std::string::npos);
  CHECK(text.find("e (Edit #3 (add size), clamped to min)") != std::string::npos);
  CHECK(format_template_path("-") == "Root");
  CHECK(format_template_path("X/B18/C/D*") == "X / B18 / C / D*");
}

TEST(app_tree_editor_add_remove_dependency_and_spot_key) {
  ManualPoster poster;
  Settings settings;
  TreeEditorModel m(poster.poster(), settings);
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu","isomorphism":true})";

  m.open(small_flop_spot_json(), opts);
  wait_idle(m, poster);
  const std::string base_key = m.spot_key();
  const int64_t base_decisions = m.stats().decision_nodes;

  // Invalid add_size at opening node ("3x" is raise-only) is refused without dirtying edits.
  CHECK(m.add_size("3x"));
  wait_idle(m, poster);
  CHECK(!m.error_text().empty());
  CHECK(!m.dirty());
  CHECK(m.edit_entries().empty());

  // Valid add_size("100") at Root adds B40 (100% of pot 40).
  CHECK(m.add_size("100"));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(m.dirty());
  CHECK_EQ(m.edit_entries().size(), size_t(1));
  CHECK(m.extra_lines_summary() == "1 added, 0 removed");
  CHECK(m.spot_key() != base_key);
  CHECK(m.stats().decision_nodes > base_decisions);

  // Select the newly added B40 chip and verify E8b provenance names Edit #1.
  const int b40 = find_action_by_prefix(m.line_boxes()[0], "Bet 40");
  CHECK(b40 >= 0);
  CHECK(m.take_action(0, b40));
  CHECK(m.current_path() == "B40");
  CHECK(m.selected_action().provenance_summary.find("Edit #1 (add size)") != std::string::npos);
  CHECK(m.selected_action().provenance_summary.find("100") != std::string::npos);

  // Add a dependent edit under B40 (all-in raise facing B40).
  CHECK(m.add_size("a"));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK_EQ(m.edit_entries().size(), size_t(2));

  // Deleting edit #0 while edit #1 depends on B40 must be refused cleanly without corrupting edits.
  CHECK(m.delete_edit(0));
  wait_idle(m, poster);
  CHECK(m.error_text().find("Cannot remove edit #1") != std::string::npos);
  CHECK_EQ(m.edit_entries().size(), size_t(2));

  // Delete dependent edit #1, then remove original B20 at Root.
  CHECK(m.delete_edit(1));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK_EQ(m.edit_entries().size(), size_t(1));

  CHECK(m.select_box(0));
  const int b20 = find_action_by_prefix(m.line_boxes()[0], "Bet 20");
  CHECK(b20 >= 0);
  CHECK(m.take_action(0, b20));
  CHECK(m.remove_selected_action());
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(m.current_path() == "-");  // stepped back to parent after removal
  CHECK_EQ(m.edit_entries().size(), size_t(2));
  CHECK(m.extra_lines_summary() == "1 added, 1 removed");
  CHECK(find_action_by_prefix(m.line_boxes()[0], "Bet 20") < 0);

  // Revert restores clean state and original spot_key.
  CHECK(m.revert());
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(!m.dirty());
  CHECK(m.edit_entries().empty());
  CHECK(m.spot_key() == base_key);
}

TEST(app_tree_editor_replace_cap_refresh_and_tab_sync) {
  ManualPoster poster;
  Settings settings;
  TreeEditorModel m(poster.poster(), settings);
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu","isomorphism":true})";

  const std::string spot = small_flop_spot_json();
  m.open(spot, opts);
  wait_idle(m, poster);

  // replace_sizes (node scope) at Root + raise_cap at Root.
  CHECK(m.replace_sizes("33, 75", "", true, "", {}, "custom flop opens"));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK_EQ(m.edit_entries().size(), size_t(1));
  CHECK(m.edit_entries()[0].kind == TreeEditKind::kReplace);
  CHECK(m.edit_entries()[0].detail.find("custom flop opens") != std::string::npos);

  CHECK(m.set_raise_cap(1));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK_EQ(m.edit_entries().size(), size_t(2));
  CHECK(m.filtered_edits(TreeEditFilter::kOther).size() == 2);
  CHECK(m.filtered_edits(TreeEditFilter::kAdded).empty());
  CHECK(m.extra_lines_summary() == "0 added, 0 removed, 2 other edits");

  // Refresh base with updated pot (60) preserves dirty draft edits on top of the new base.
  json updated = json::parse(spot);
  updated["start"]["pot"] = 60;
  m.refresh_base(updated.dump(), opts);
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(m.dirty());
  CHECK_EQ(m.edit_entries().size(), size_t(2));
  CHECK(m.line_boxes()[0].title == "OOP 60");

  // Clear all edits drops them cleanly.
  CHECK(m.clear_all_edits());
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(m.edit_entries().empty());

  // Integration with Workspace + TreeTabModel: add + remove -> commit -> summary row updates -> Undo reverts.
  CHECK(m.add_size("100"));
  wait_idle(m, poster);
  const int b30 = find_action_by_prefix(m.line_boxes()[0], "Bet 30");
  CHECK(b30 >= 0);
  CHECK(m.take_action(0, b30));
  CHECK(m.remove_selected_action());
  wait_idle(m, poster);
  CHECK(m.extra_lines_summary() == "1 added, 1 removed");

  SpotDocument doc;
  doc.spot_json = updated.dump();
  WorkspaceEnv env;
  env.post_to_ui = poster.poster();
  Workspace ws(env, settings, doc);
  TreeTabModel tab(ws, settings, poster.poster());
  CHECK(tab.extra_lines_text() == "No extra lines");
  CHECK(!tab.has_extra_lines());

  const std::string edited_spot = m.spot_json();
  CHECK(ws.document().update("Edit Tree Lines", [&](SpotDocument& d) { d.spot_json = edited_spot; }));
  CHECK(tab.sync());
  CHECK(tab.extra_lines_text() == "1 added, 1 removed");
  CHECK(tab.has_extra_lines());

  // Single undo step reverts the tree edits.
  CHECK(ws.document().undo_stack().undo_title() == "Undo Edit Tree Lines");
  CHECK(ws.document().undo());
  CHECK(tab.sync());
  CHECK(tab.extra_lines_text() == "No extra lines");
  CHECK(!tab.has_extra_lines());
}

TEST(app_tree_editor_destroy_while_busy) {
  ManualPoster poster;
  Settings settings;
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu","isomorphism":true})";

  // Destroy immediately after open() while worker thread is running describe_tree/estimate.
  {
    TreeEditorModel m(poster.poster(), settings);
    m.open(small_flop_spot_json(), opts);
  }
  poster.drain();

  // Destroy immediately after add_size() while worker thread is busy.
  {
    TreeEditorModel m(poster.poster(), settings);
    m.open(small_flop_spot_json(), opts);
    wait_idle(m, poster);
    CHECK(m.add_size("100"));
  }
  poster.drain();
  CHECK(true);
}

TEST(app_tree_editor_concurrent_base_and_failed_refresh) {
  ManualPoster poster;
  Settings settings;
  TreeEditorModel m(poster.poster(), settings);
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu","isomorphism":true})";

  const std::string orig_spot = small_flop_spot_json();
  m.open(orig_spot, opts);
  wait_idle(m, poster);
  CHECK(!m.can_apply());  // clean

  // Stage two edits: add 100% (B40) and remove original B20.
  CHECK(m.add_size("100"));
  wait_idle(m, poster);
  const int b20 = find_action_by_prefix(m.line_boxes()[0], "Bet 20");
  CHECK(b20 >= 0);
  CHECK(m.take_action(0, b20));
  CHECK(m.remove_selected_action());
  wait_idle(m, poster);
  CHECK(m.can_apply());
  CHECK(m.base_spot_matches(orig_spot));

  // Concurrent Tab 1 edit removes the 50% flop OOP bet (replacing with 33%), invalidating draft `remove_action B20`.
  json conflict = json::parse(orig_spot);
  conflict["tree"]["sizes"]["flop"][0]["bet"] = "33";
  const std::string conflict_spot = conflict.dump();
  CHECK(!m.base_spot_matches(conflict_spot));

  bool cb_called = false;
  bool cb_ok = true;
  m.refresh_base(conflict_spot, opts, [&](bool ok) {
    cb_called = true;
    cb_ok = ok;
  });
  wait_idle(m, poster);
  CHECK(cb_called);
  CHECK(!cb_ok);
  CHECK(!m.error_text().empty());
  CHECK(!m.can_apply());
  // Failed refresh must NOT corrupt base_spot_json_ to the conflicting spot.
  CHECK(m.base_spot_matches(orig_spot));
  CHECK(!m.base_spot_matches(conflict_spot));

  // Drop the conflicting remove_action edit, keep add_size("100"), then rebase onto a compatible Tab 1 edit.
  CHECK(m.delete_edit(1));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(m.can_apply());

  json compatible = json::parse(orig_spot);
  compatible["start"]["pot"] = 60;
  compatible["seats"][0]["range"] = "AA,KK,QQ,JJ,AKs,AQs";
  const std::string compatible_spot = compatible.dump();
  CHECK(!m.base_spot_matches(compatible_spot));

  cb_called = false;
  cb_ok = false;
  m.refresh_base(compatible_spot, opts, [&](bool ok) {
    cb_called = true;
    cb_ok = ok;
  });
  wait_idle(m, poster);
  CHECK(cb_called);
  CHECK(cb_ok);
  CHECK(m.error_text().empty());
  CHECK(m.can_apply());
  CHECK(m.base_spot_matches(compatible_spot));

  // Verify base_stats_ updated to match the pot-60 base tree (not stuck on the old pot-40 base).
  const auto expected_base = gs::api::describe_tree(compatible_spot, "-", 0);
  CHECK(expected_base.status.ok());
  CHECK_EQ(m.base_stats().decision_nodes, expected_base.decision_nodes);
  CHECK_EQ(m.base_stats().total_nodes, expected_base.total_nodes);

  // Committed spot_json preserves BOTH the Tab 1 edits and the draft tree.edits.
  const json committed = json::parse(m.spot_json());
  CHECK_EQ(committed["start"]["pot"].get<int>(), 60);
  CHECK(committed["seats"][0]["range"].get<std::string>() == "AA,KK,QQ,JJ,AKs,AQs");
  CHECK_EQ(committed["tree"]["edits"].size(), size_t(1));
  CHECK(committed["tree"]["edits"][0]["op"] == "add_size");
}

TEST(app_tree_editor_truncated_lazy_subtree_fetch) {
  ManualPoster poster;
  Settings settings;
  TreeEditorModel m(poster.poster(), settings);
  m.set_initial_outline_depth_for_test(1);
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu","isomorphism":true})";

  m.open(small_flop_spot_json(), opts);
  wait_idle(m, poster);
  CHECK(m.outline_truncated());
  CHECK(m.error_text().empty());

  // Step 1: Root -> Check (already at depth 1, synchronous).
  const int x0 = find_action_by_prefix(m.line_boxes()[0], "Check");
  CHECK(x0 >= 0);
  CHECK(m.take_action(0, x0));
  CHECK(m.current_path() == "X");

  // Step 2: Check -> Check (depth 2 is truncated -> triggers lazy subtree fetch and auto-steps across TURN D*).
  const int x1 = find_action_by_prefix(m.line_boxes()[1], "Check");
  CHECK(x1 >= 0);
  CHECK(m.take_action(1, x1));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(m.current_path() == "X/X/D*");
  CHECK_EQ(m.line_boxes().size(), size_t(4));
  CHECK(m.line_boxes()[2].kind == LineBox::Kind::kChance);
  CHECK(m.line_boxes()[2].card == "D*");

  // Direct navigate_to across an uncached branch fetches the ancestor chain + subtree.
  CHECK(m.navigate_to("B20/C/D*"));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(m.current_path() == "B20/C/D*");
  CHECK_EQ(m.line_boxes().size(), size_t(4));
  CHECK(m.selected_action().has_action);
  CHECK(m.selected_action().token == "C");

  // Editing at a lazily-fetched node preserves current_path after describe_tree refreshes.
  CHECK(m.add_size("100"));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK(m.current_path() == "B20/C/D*");
  CHECK_EQ(m.edit_entries().size(), size_t(1));
  CHECK(m.edit_entries()[0].at == "B20/C/D*");
}

TEST(app_tree_editor_capabilities_stats_and_parsing) {
  ManualPoster poster;
  Settings settings;

  // m1: Capabilities.tree_editing via Workspace::supports_tree_editing().
  {
    SpotDocument doc;
    doc.spot_json = small_flop_spot_json();
    WorkspaceEnv env;
    env.engine_id = "hu_postflop";
    env.post_to_ui = poster.poster();
    Workspace ws(env, settings, doc);
    CHECK(ws.supports_tree_editing());
  }
  {
    SpotDocument doc;
    doc.spot_json = small_flop_spot_json();
    WorkspaceEnv env;
    env.engine_id = "hu_postflop_stub";
    env.post_to_ui = poster.poster();
    Workspace ws(env, settings, doc);
    CHECK(ws.supports_tree_editing());
  }
  {
    SpotDocument doc;
    doc.spot_json = small_flop_spot_json();
    WorkspaceEnv env;
    env.engine_id = "nlhe_mccfr_stub";
    env.force_engine_id = true;
    env.post_to_ui = poster.poster();
    Workspace ws(env, settings, doc);
    CHECK(!ws.supports_tree_editing());
  }

  // m2: Header stats places per-street decision breakdown right after Decisions: (before Nodes:),
  // and normalizes hu_postflop_stub via estimate_engine_id().
  TreeEditorModel m(poster.poster(), settings);
  gs::api::EngineOptions stub_opts;
  stub_opts.engine_id = "hu_postflop_stub";
  stub_opts.engine_json = R"({"backend":"cpu","isomorphism":true})";
  m.open(small_flop_spot_json(), stub_opts);
  wait_idle(m, poster);
  CHECK(m.stats().valid);
  CHECK(m.stats().est_bytes > 0);
  const std::string summary = m.stats_summary_text();
  const size_t pos_dec = summary.find("Decisions:");
  const size_t pos_flop = summary.find("(Flop ");
  const size_t pos_nodes = summary.find("Nodes:");
  CHECK(pos_dec != std::string::npos);
  CHECK(pos_flop != std::string::npos);
  CHECK(pos_nodes != std::string::npos);
  CHECK(pos_dec < pos_flop && pos_flop < pos_nodes);

  // m5: Non-integer raise cap error lives in TreeEditorModel; "None"/"NONE" are case-insensitive; seat_id filter works.
  CHECK(!m.set_raise_cap_text("abc"));
  CHECK(!m.error_text().empty());
  CHECK(m.edit_entries().empty());
  CHECK(m.set_raise_cap_text(" 1 "));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK_EQ(m.edit_entries().size(), size_t(1));

  CHECK(m.replace_sizes("None", "NONE", false, "BB"));
  wait_idle(m, poster);
  CHECK(m.error_text().empty());
  CHECK_EQ(m.edit_entries().size(), size_t(2));
  CHECK(m.edit_entries()[1].detail.find("seat BB") != std::string::npos);
  const json e1 = json::parse(m.edit_entries()[1].raw_json);
  CHECK(e1["bet"] == "");
  CHECK(e1["raise"] == "");
  CHECK(e1["seat"] == "BB");
}

TEST(app_tree_editor_end_to_end_build_with_edits) {
  ManualPoster poster;
  Settings settings;
  TreeEditorModel m(poster.poster(), settings);
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu","isomorphism":true})";

  // Use a small river spot so real Job::build completes in milliseconds.
  json s = {
      {"schema", "gs.spot/2"},
      {"game", {{"variant", "nlhe"}, {"bb", 2}, {"chip_unit", 1}, {"rake", {{"pct", 0}, {"cap", nullptr}}}}},
      {"seats",
       {{{"id", "BB"}, {"stack", 100}, {"range", "AA,KK,QQ"}},
        {{"id", "BTN"}, {"stack", 100}, {"range", "AA,KK,JJ"}}}},
      {"start", {{"street", "river"}, {"board", "QsJh2h7c3d"}, {"pot", 40}}},
      {"tree",
       {{"kind", "sizes"},
        {"syntax", "pio"},
        {"sizes",
         {{"flop", {{{"seat", "BB"}, {"bet", "50"}, {"raise", "3x"}}, {{"seat", "BTN"}, {"bet", "50"}, {"raise", "3x"}}}},
          {"turn", {{{"seat", "BB"}, {"bet", "50"}, {"raise", "3x"}}, {{"seat", "BTN"}, {"bet", "50"}, {"raise", "3x"}}}},
          {"river", {{{"seat", "BB"}, {"bet", "50"}, {"raise", "3x"}}, {{"seat", "BTN"}, {"bet", "50"}, {"raise", "3x"}}}}}},
        {"add_allin_spr", 0},
        {"force_allin_spr", 0},
        {"merging", 0.1},
        {"raise_cap", {2, 2, 2}},
        {"cap_mode", "nl"},
        {"edits", json::array()}}},
  };
  m.open(s.dump(), opts);
  wait_idle(m, poster);
  CHECK(m.add_size("100"));
  wait_idle(m, poster);
  const int b20 = find_action_by_prefix(m.line_boxes()[0], "Bet 20");
  CHECK(b20 >= 0);
  CHECK(m.take_action(0, b20));
  CHECK(m.remove_selected_action());
  wait_idle(m, poster);
  CHECK(m.can_apply());

  // Build the edited spot with the real hu_postflop engine and verify the built ActionTree reflects both edits.
  gs::api::Status st;
  gs::api::Job* job = gs::api::job_create("hu_postflop", st);
  CHECK(job != nullptr);
  CHECK(st.ok());
  CHECK(job->build(m.spot_json(), opts).ok());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto p = job->progress(0);
    if (p.state == gs::api::JobState::kReady || p.state == gs::api::JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(job->progress(0).state == gs::api::JobState::kReady);
  gs::api::Solution* sol = job->solution();
  CHECK(sol != nullptr);
  gs::api::NodeQuery q;
  q.path = "-";
  const gs::api::NodeView root = sol->node(q);
  CHECK(root.status.ok());
  bool has_b40 = false, has_b20 = false;
  for (const auto& a : root.header.actions) {
    if (a.token == "B40") has_b40 = true;
    if (a.token == "B20") has_b20 = true;
  }
  CHECK(has_b40);
  CHECK(!has_b20);
  gs_api_solution_release(sol);
  job->close();
  gs_api_job_release(job);
}
