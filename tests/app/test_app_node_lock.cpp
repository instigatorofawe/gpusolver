#include <cmath>
#include <filesystem>

#include "app/compare_nodes.hpp"
#include "app/node_lock.hpp"
#include "app/spot_document.hpp"
#include "app/tree_tab_model.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

namespace {

using namespace gs::app;

TEST(app_node_lock_doc_roundtrip_and_marks) {
  const auto nav = gs::app::test::load_nav("nav_root");
  const auto& node = nav.node;

  CHECK(canonical_template_path("-") == "-");
  CHECK(canonical_template_path("X/B18/C/D8d/X") == "X/B18/C/D*/X");
  CHECK(canonical_template_path("X/X/D8d/X/X/D3c") == "X/X/D*/X/X/D*");
  CHECK(!path_has_deal_step("-"));
  CHECK(!path_has_deal_step("X/B18"));
  CHECK(path_has_deal_step("X/X/D8d"));

  // Build a LockDoc with a root lock on partial combos and a deep turn all-runouts lock.
  LockDoc doc;
  LockEntry root_e;
  root_e.path = "-";
  root_e.lock = true;
  for (const auto& a : node.header.actions) root_e.actions.push_back(a.token);
  root_e.strategy = node.strategy;
  root_e.combos.assign(kNumCombos, 0);
  int marked = 0;
  for (int c = 0; c < kNumCombos && marked < 5; ++c) {
    if (node.reach[size_t(c)] > 0.0f && node.present[size_t(c)]) {
      root_e.combos[size_t(c)] = 1;
      ++marked;
    }
  }
  doc.locks.push_back(root_e);

  LockEntry turn_e;
  turn_e.path = "X/X/D*";
  turn_e.all_runouts = true;
  turn_e.lock = true;
  turn_e.actions = {"X", "B40"};
  turn_e.strategy.assign(2 * kNumCombos, 0.5f);
  doc.locks.push_back(turn_e);

  const std::string raw = format_locks_json(doc);
  std::string err;
  const auto parsed = parse_locks_json(raw, &err);
  CHECK(parsed.has_value());
  CHECK(err.empty());
  CHECK_EQ(parsed->locks.size(), size_t(2));
  CHECK(parsed->locks[1].all_runouts);

  // Line box lock marks: root is locked directly and has a subtree lock; X has subtree lock; X/X/D8d matches all_runouts.
  const auto st_root = line_box_lock_state(*parsed, "-");
  CHECK(st_root.locked_here && st_root.subtree_locked);
  const auto st_x = line_box_lock_state(*parsed, "X");
  CHECK(!st_x.locked_here && st_x.subtree_locked);
  const auto st_turn = line_box_lock_state(*parsed, "X/X/D8d");
  CHECK(st_turn.locked_here && !st_turn.subtree_locked);
  const auto st_other = line_box_lock_state(*parsed, "B18");
  CHECK(!st_other.locked_here && !st_other.subtree_locked);

  // Node lock summary at root.
  const NodeLockSummary sum = summarize_node_locks(*parsed, node);
  CHECK(sum.any_locked && !sum.all_locked);
  CHECK(sum.locked_combos > 0.0 && sum.locked_combos < sum.total_combos);
  CHECK(!sum.locked_classes.empty());
  CHECK(sum.note.find("Locked:") != std::string::npos);

  // remove_lock_entries drops bad indices cleanly.
  const LockDoc cleaned = remove_lock_entries(*parsed, {1});
  CHECK_EQ(cleaned.locks.size(), size_t(1));
  CHECK(cleaned.locks[0].path == "-");
}

TEST(app_node_lock_model_sliders_lock_unlock_and_e10b) {
  const auto nav = gs::app::test::load_nav("nav_root");
  NodeLockModel m;
  NumberFormat fmt;
  ActionPalette pal;
  CHECK(m.open(nav.node, "", false, false, {}, pal, BandOrder::kAggressiveFirst, fmt));
  CHECK(m.is_open() && m.can_edit() && m.can_save());
  CHECK(!m.can_all_runouts());  // flop root has no deal step
  CHECK(m.selected_combos() > 0.0);

  // Select a single class and toggle one combo via tile click.
  const auto chips0 = m.whole_range_chips();
  CHECK(chips0.size() == nav.node.header.actions.size());
  int first_in_range_cls = -1;
  for (int c = 0; c < kNumCombos; ++c) {
    if (nav.node.present[size_t(c)] && nav.node.reach[size_t(c)] > 0.0f) {
      first_in_range_cls = class_of_combo()[size_t(c)];
      break;
    }
  }
  CHECK(first_in_range_cls >= 0);
  m.click_class(first_in_range_cls, false);
  const double cls_combos = m.selected_combos();
  CHECK(cls_combos > 0.0);
  const auto tv = m.combo_tiles(first_in_range_cls);
  CHECK(!tv.combos.empty());
  int toggle_c = -1;
  for (size_t i = 0; i < tv.combos.size(); ++i)
    if (tv.selected[i]) {
      toggle_c = tv.combos[i];
      break;
    }
  CHECK(toggle_c >= 0);
  m.toggle_combo(toggle_c);
  CHECK(m.selected_combos() < cls_combos);
  m.toggle_combo(toggle_c);
  CHECK_NEAR(m.selected_combos(), cls_combos, 1e-6);

  // Select all and move slider 0 to 80% via gs::api::adjust_lock_strategy.
  m.select_all();
  CHECK(m.move_slider(0, 80.0));
  const auto rows = m.slider_rows();
  CHECK(!rows.empty());
  CHECK_NEAR(rows[0].pct, 80.0, 1.5);
  CHECK(m.unlocked_modified_combos() > 0);

  // Without clicking Lock, build_locks_doc emits an E10b "lock": false entry (change strategy without locking).
  const LockDoc unlk_doc = m.build_locks_doc("reject");
  CHECK_EQ(unlk_doc.locks.size(), size_t(1));
  CHECK(!unlk_doc.locks[0].lock);

  // Clicking Lock Selected turns them into a persistent "lock": true entry.
  m.lock_selected();
  CHECK(m.locked_combos() > 0.0);
  CHECK_EQ(m.unlocked_modified_combos(), 0);
  const LockDoc lk_doc = m.build_locks_doc("reject");
  CHECK_EQ(lk_doc.locks.size(), size_t(1));
  CHECK(lk_doc.locks[0].lock);

  // Criterion filtering: kUnlocked leaves nothing selected when all are locked.
  m.set_criterion(LockSelectCriterion::kUnlocked);
  CHECK_NEAR(m.selected_combos(), 0.0, 1e-9);
  m.set_criterion(LockSelectCriterion::kLocked);
  m.select_all();
  CHECK(m.selected_combos() > 0.0);
  m.set_criterion(LockSelectCriterion::kAll);

  // Revert restores original strategy.
  m.select_all();
  m.unlock_all();
  m.revert_selected();
  CHECK_EQ(m.unlocked_modified_combos(), 0);
  CHECK(m.build_locks_doc("reject").empty());

  // Presentation modes including EV mistakes build valid grids.
  for (auto p : {LockPresentation::kAdjusted, LockPresentation::kOriginal, LockPresentation::kEquity,
                 LockPresentation::kEv, LockPresentation::kEvMistakes}) {
    m.set_presentation(p);
    const GridModel g = m.build_grid();
    CHECK_EQ(g.cells.size(), size_t(kNumClasses));
  }

  // Copy / Paste round-trip.
  m.set_selection_to_action(0);
  const std::string copied = m.copy_strategy_json();
  CHECK(!copied.empty());
  m.revert_selected();
  CHECK(m.paste_strategy(copied).empty());
  CHECK(m.unlocked_modified_combos() > 0 || m.locked_combos() > 0);

  // Read-only mode blocks edits.
  NodeLockModel ro;
  CHECK(ro.open(nav.node, "", true, false, {}, pal, BandOrder::kAggressiveFirst, fmt));
  CHECK(ro.read_only() && !ro.can_edit() && !ro.can_save());
  CHECK(!ro.move_slider(0, 50.0));
  CHECK(!ro.paste_strategy(copied).empty());
}

TEST(app_node_lock_expression_selection_and_compare) {
  const auto nav = gs::app::test::load_nav("nav_root");
  NodeLockModel m;
  NumberFormat fmt;
  ActionPalette pal;
  CHECK(m.open(nav.node, "", false, false, {}, pal, BandOrder::kAggressiveFirst, fmt));

  // Filter expression selects matching hands; invalid expression reports column error.
  CHECK(m.apply_expression("99 || AJs").empty());
  const double sub = m.selected_combos();
  CHECK(sub > 0.0 && sub < m.total_combos());
  CHECK(!m.apply_expression("top_pair &&").empty());
  CHECK(!m.expression_error().empty());

  // CompareNodesModel compares before and after snapshots across all 4 modes.
  m.select_all();
  m.move_slider(0, 75.0);
  CompareNodesModel cmp;
  cmp.set_appearance(pal, BandOrder::kAggressiveFirst, fmt);
  cmp.set_nodes(nav.node, m.adjusted_node_view(), "Before", "After");
  CHECK(cmp.valid());
  CHECK_EQ(cmp.before_grid().cells.size(), size_t(kNumClasses));
  CHECK_EQ(cmp.after_grid().cells.size(), size_t(kNumClasses));
  cmp.set_mode(CompareMode::kEvDiff);
  CHECK_EQ(cmp.diff_grid().cells.size(), size_t(kNumClasses));
  cmp.set_mode(CompareMode::kStrategyDiff);
  CHECK_EQ(cmp.diff_grid().cells.size(), size_t(kNumClasses));
  CHECK(!cmp.seat_deltas().empty());
  CHECK(!cmp.action_deltas().empty());
}

TEST(app_targets_target_seat_and_tree_stop_on) {
  SpotDocument doc = default_spot_document();
  gs::api::Targets t;
  t.target_metric = 0.5;
  t.target_seat = 1;
  doc.targets = t;
  const std::string js = doc.to_json();
  CHECK(js.find("\"target_seat\": 1") != std::string::npos);
  const auto parsed = SpotDocument::parse(js);
  CHECK(parsed.has_value() && parsed->targets.has_value());
  CHECK_EQ(parsed->targets->target_seat, 1);

  Settings s;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = [](UiTask fn) { fn(); };
  Workspace ws(env, s, doc);
  TreeTabModel tree(ws, s, env.post_to_ui);
  CHECK_EQ(tree.stop_on_options().size(), size_t(3));  // Exploitability, OOP gain, IP gain
  CHECK_EQ(tree.stop_on_index(), 2);
  CHECK(tree.stop_on_suffix().find("gain") != std::string::npos);
  CHECK(tree.set_stop_on_index(0));
  CHECK_EQ(ws.go_targets().target_seat, -1);
  CHECK(tree.stop_on_suffix().find("exploitability") != std::string::npos);
}

}  // namespace
