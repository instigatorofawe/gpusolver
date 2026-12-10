#include <chrono>
#include <cmath>
#include <filesystem>
#include <thread>

#include "app/cards.hpp"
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

TEST(app_node_lock_three_action_slider_with_zero) {
  // M2: 3-action node where one action is set to 0% and a second slider is moved must stay normalized (<= 100%)
  // and must not resurrect the zeroed action.
  const auto nav = gs::app::test::load_nav("nav_root");
  gs::api::NodeView node = nav.node;
  // Synthesize a clean 3-action node from nav_root's ranges.
  auto make_act = [](gs::api::ActionKind kind, std::string tok, std::string lbl, int64_t amt, double frac) {
    gs::api::Action a;
    a.kind = kind;
    a.street_to = amt;
    a.total_commit = amt;
    a.pot_fraction = frac;
    a.token = std::move(tok);
    a.label = std::move(lbl);
    return a;
  };
  node.header.actions.clear();
  node.header.actions.push_back(make_act(gs::api::ActionKind::kCheck, "X", "Check", 0, 0.0));
  node.header.actions.push_back(make_act(gs::api::ActionKind::kBet, "B18", "Bet 18", 18, 0.33));
  node.header.actions.push_back(make_act(gs::api::ActionKind::kBet, "B40", "Bet 40", 40, 0.73));
  node.strategy.assign(3 * size_t(kNumCombos), 0.0f);
  node.action_ev.assign(3 * size_t(kNumCombos), 0.0f);
  const int actor = node.header.actor;
  for (int c = 0; c < kNumCombos; ++c) {
    if (node.present[size_t(actor) * size_t(kNumCombos) + size_t(c)] &&
        node.reach[size_t(actor) * size_t(kNumCombos) + size_t(c)] > 0.0f) {
      node.strategy[0 * size_t(kNumCombos) + size_t(c)] = 0.4f;
      node.strategy[1 * size_t(kNumCombos) + size_t(c)] = 0.3f;
      node.strategy[2 * size_t(kNumCombos) + size_t(c)] = 0.3f;
      node.action_ev[0 * size_t(kNumCombos) + size_t(c)] = 20.0f;
      node.action_ev[1 * size_t(kNumCombos) + size_t(c)] = 20.0f;
      node.action_ev[2 * size_t(kNumCombos) + size_t(c)] = 20.0f;
    }
  }

  NodeLockModel m;
  NumberFormat fmt;
  ActionPalette pal;
  CHECK(m.open(node, "", false, false, {}, pal, BandOrder::kEngine, fmt));
  m.select_all();
  // Drag action 1 to 0%.
  CHECK(m.move_slider(1, 0.0));
  auto r1 = m.slider_rows();
  CHECK_EQ(r1.size(), size_t(3));
  CHECK_NEAR(r1[1].pct, 0.0, 0.2);
  CHECK_NEAR(r1[0].pct + r1[1].pct + r1[2].pct, 100.0, 0.5);
  // Now drag action 0 to 40%: action 1 must stay at 0%, action 2 must get 60%, total must be 100%.
  CHECK(m.move_slider(0, 40.0));
  auto r2 = m.slider_rows();
  CHECK_NEAR(r2[0].pct, 40.0, 1.0);
  CHECK_NEAR(r2[1].pct, 0.0, 0.2);
  CHECK_NEAR(r2[2].pct, 60.0, 1.0);
  CHECK_NEAR(r2[0].pct + r2[1].pct + r2[2].pct, 100.0, 0.5);
}

TEST(app_node_lock_ev_mistakes_heat_legend_consistency) {
  // M3: EV mistakes grid cell colors must match active_heat_legend() in both Light (RedGreen) and Dark (Standard).
  const auto nav = gs::app::test::load_nav("nav_root");
  gs::api::NodeView node = nav.node;
  const int k = int(node.header.actions.size());
  const int actor = node.header.actor;
  CHECK(k >= 2);
  // Make class 0 (AA) have 0 EV mistake (plays best action 100%), and another in-range class have a large mistake.
  int cls_zero = -1, cls_big = -1;
  node.action_ev.assign(size_t(k) * size_t(kNumCombos), 10.0f);
  node.strategy.assign(size_t(k) * size_t(kNumCombos), 0.0f);
  for (int c = 0; c < kNumCombos; ++c) {
    if (!node.present[size_t(actor) * size_t(kNumCombos) + size_t(c)] ||
        node.reach[size_t(actor) * size_t(kNumCombos) + size_t(c)] <= 0.0f)
      continue;
    const int cl = class_of_combo()[size_t(c)];
    if (cls_zero < 0) cls_zero = cl;
    else if (cls_big < 0 && cl != cls_zero) cls_big = cl;
  }
  CHECK(cls_zero >= 0 && cls_big >= 0);
  for (int c = 0; c < kNumCombos; ++c) {
    if (!node.present[size_t(actor) * size_t(kNumCombos) + size_t(c)] ||
        node.reach[size_t(actor) * size_t(kNumCombos) + size_t(c)] <= 0.0f)
      continue;
    const int cl = class_of_combo()[size_t(c)];
    node.action_ev[0 * size_t(kNumCombos) + size_t(c)] = 20.0f;
    node.action_ev[1 * size_t(kNumCombos) + size_t(c)] = 10.0f;
    if (cl == cls_big) {
      node.strategy[0 * size_t(kNumCombos) + size_t(c)] = 0.0f;
      node.strategy[1 * size_t(kNumCombos) + size_t(c)] = 1.0f;  // mistake = 10.0
    } else {
      node.strategy[0 * size_t(kNumCombos) + size_t(c)] = 1.0f;  // mistake = 0.0
      node.strategy[1 * size_t(kNumCombos) + size_t(c)] = 0.0f;
    }
  }

  for (auto heat_pal : {HeatScale::Palette::kRedGreen, HeatScale::Palette::kStandard}) {
    ActionPalette pal;
    pal.heat = heat_pal;
    NumberFormat fmt;
    NodeLockModel m;
    CHECK(m.open(node, "", false, false, {}, pal, BandOrder::kAggressiveFirst, fmt));
    m.set_presentation(LockPresentation::kEvMistakes);
    const GridModel g = m.build_grid();
    const HeatLegend leg = m.active_heat_legend(fmt);
    CHECK_EQ(leg.stops.size(), size_t(kLegendStops));
    // 0-mistake cell background must equal the left (low) stop of the legend.
    const Rgb& c0 = g.cells[size_t(cls_zero)].background;
    const Rgb& low = leg.stops.front();
    CHECK_NEAR(c0.r, low.r, 1e-4);
    CHECK_NEAR(c0.g, low.g, 1e-4);
    CHECK_NEAR(c0.b, low.b, 1e-4);
    // Max-mistake cell background must equal the right (high) stop of the legend.
    const Rgb& c1 = g.cells[size_t(cls_big)].background;
    const Rgb& hi = leg.stops.back();
    CHECK_NEAR(c1.r, hi.r, 1e-4);
    CHECK_NEAR(c1.g, hi.g, 1e-4);
    CHECK_NEAR(c1.b, hi.b, 1e-4);
  }
}

TEST(app_compare_nodes_ev_scale_and_seat_heading) {
  // M4: CompareMode::kEv diff_scale() must use actual EV range (not 0..1) and heading() must reflect set_seat().
  const auto nav = gs::app::test::load_nav("nav_root");
  gs::api::NodeView after = nav.node;
  for (float& v : after.ev) v += 5.0f;
  for (double& sv : after.seat_ev) sv += 5.0;

  CompareNodesModel cmp;
  ActionPalette pal;
  pal.heat = HeatScale::Palette::kStandard;
  NumberFormat fmt;
  cmp.set_appearance(pal, BandOrder::kAggressiveFirst, fmt);
  cmp.set_nodes(nav.node, after, "Before", "After");
  cmp.set_mode(CompareMode::kEv);

  const HeatScale sc = cmp.diff_scale();
  CHECK(sc.kind == HeatScale::Kind::kDiverging);
  CHECK(sc.upper > 5.0);  // Real EV scale in chips, NOT bogus [0.0, 1.0]

  // Before and after grids share the same EV scale.
  const GridModel bg = cmp.before_grid();
  const GridModel ag = cmp.after_grid();
  CHECK_EQ(bg.cells.size(), size_t(kNumClasses));
  CHECK_EQ(ag.cells.size(), size_t(kNumClasses));

  // Seat switching updates heading().
  cmp.set_seat(0);
  const std::string h0 = cmp.heading();
  cmp.set_seat(1);
  const std::string h1 = cmp.heading();
  CHECK(h0 != h1);
  CHECK(h1.find("IP") != std::string::npos || h1.find("BTN") != std::string::npos);
}

TEST(app_node_lock_isomorphic_sibling_and_revert_all) {
  // m2 + m3 + M6: isomorphic sibling matching via resolved_path, build_current_node_locks_json, and revert_all().
  const auto nav = gs::app::test::load_nav("nav_root");
  gs::api::NodeView sibling = nav.node;
  sibling.header.path = "X/B18/C/D8c";
  sibling.resolved_path = "X/B18/C/D8c";

  LockDoc doc;
  doc.isomorphism = "apply_to_class";
  LockEntry e;
  e.path = "X/B18/C/D8d";
  e.resolved_path = "X/B18/C/D8c";
  e.lock = true;
  for (const auto& a : sibling.header.actions) e.actions.push_back(a.token);
  e.strategy = sibling.strategy;
  e.combos.assign(kNumCombos, 1);
  doc.locks.push_back(e);

  // Sibling path matches via resolved_path under apply_to_class.
  CHECK(lock_entry_matches_path(e, "X/B18/C/D8c", "X/B18/C/D8c", true));
  CHECK(!lock_entry_matches_path(e, "X/B18/C/D8c", "X/B18/C/D8c", false));
  const LineBoxLockState ls = line_box_lock_state(doc, "X/B18/C/D8c", "X/B18/C/D8c");
  CHECK(ls.locked_here);
  const NodeLockSummary sum = summarize_node_locks(doc, sibling);
  CHECK(sum.any_locked && sum.all_locked);

  // Opening NodeLockModel on the sibling loads the locked state and replaces the sibling entry on unlock.
  NodeLockModel m;
  ActionPalette pal;
  NumberFormat fmt;
  CHECK(m.open(sibling, doc, false, false, {}, pal, BandOrder::kAggressiveFirst, fmt));
  CHECK(m.locked_combos() > 0.0);
  CHECK(m.existing_isomorphism() == "apply_to_class");

  // Unlocking all on the sibling removes the X/B18/C/D8d entry cleanly.
  m.unlock_all();
  CHECK(m.build_locks_doc("apply_to_class").empty());

  // M6: editing root when an existing apply_to_class turn lock is present keeps turn lock in build_locks_doc,
  // while build_current_node_locks_json() contains only root's own entry.
  NodeLockModel root_m;
  CHECK(root_m.open(nav.node, doc, false, false, {}, pal, BandOrder::kAggressiveFirst, fmt));
  CHECK(root_m.existing_isomorphism() == "apply_to_class");
  root_m.select_all();
  root_m.set_selection_to_action(0);
  root_m.lock_selected();
  const auto cur_only = parse_locks_json(root_m.build_current_node_locks_json("reject"));
  CHECK(cur_only.has_value() && cur_only->locks.size() == size_t(1));
  CHECK(cur_only->locks[0].path == "-");

  // m3: revert_all() reverts locked AND unlocked hands even when criterion is kUnlocked, preserving selection.
  root_m.set_criterion(LockSelectCriterion::kUnlocked);
  root_m.clear_selection();
  CHECK_NEAR(root_m.selected_combos(), 0.0, 1e-9);
  root_m.revert_all();
  root_m.unlock_all();
  CHECK_EQ(root_m.unlocked_modified_combos(), 0);
  CHECK_NEAR(root_m.selected_combos(), 0.0, 1e-9);  // selection was preserved
}

TEST(app_workspace_rebuild_without_iso_cancel_and_seat_gains) {
  // M5 + n1: Workspace::rebuild_without_isomorphism(), cancel_pending() clearing pending locks, and seat labels
  // in JobModel::status_line() / stats().
  auto spin = [](Workspace& w, ManualPoster& ui, auto&& pred) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::duration<double>(5 * gs::test::time_scale());
    while (std::chrono::steady_clock::now() < deadline) {
      w.tick();
      ui.drain();
      if (pred()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
  };

  SpotDocument doc = default_spot_document();
  Settings s;
  ManualPoster ui;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = ui.poster();
  Workspace ws(env, s, doc);

  // Build on stub backend.
  CHECK(ws.perform("tree.build").ok());
  CHECK(spin(ws, ui, [&] { return ws.job().state() == gs::api::JobState::kReady; }));

  // Navigate to turn node X/B18/C/D8d and build a lock JSON for it.
  ws.browser().go_to("X/B18/C/D8d");
  CHECK(spin(ws, ui, [&] {
    return ws.browser().snapshot() && ws.browser().snapshot()->node().header.path == "X/B18/C/D8d";
  }));
  if (!ws.browser().snapshot()) return;

  NodeLockModel m;
  CHECK(m.open(ws.browser().snapshot()->node(), ws.locks_doc(), false, false, {}, s.action_palette(),
               s.appearance.band_order, ws.browser().number_format()));
  m.select_all();
  m.set_selection_to_action(0);
  m.lock_selected();
  const std::string turn_lock = m.build_locks_json("reject");

  // Checking under "reject" produces a suit-isomorphism conflict on stub.
  const auto chk = ws.check_locks(turn_lock);
  CHECK(!chk.conflicts.empty() && chk.rebuild_offer);

  // Rebuild without isomorphism auto-applies the turn lock once rebuild finishes.
  const auto rb = ws.rebuild_without_isomorphism(turn_lock);
  CHECK(rb.ok());
  bool saw_locks = false;
  CHECK(spin(ws, ui, [&] {
    if (!ws.locks_doc().locks.empty()) saw_locks = true;
    return ws.job().state() == gs::api::JobState::kReady && saw_locks;
  }));
  CHECK(!ws.locks_doc().locks.empty());
  if (!ws.locks_doc().locks.empty()) CHECK(ws.locks_doc().locks[0].path == "X/B18/C/D8d");
  // Review fix (U10): a lock change bumps the generation the runout reports' cache key includes.
  const uint64_t lock_gen = ws.locks_generation();
  CHECK(lock_gen >= 1);

  // Run a short solve and verify JobModel::status_line() / stats() use seat labels cleanly (n1).
  CHECK(ws.perform("solver.go").ok());
  CHECK(spin(ws, ui, [&] { return ws.job().progress().iteration > 0; }));
  ws.perform("solver.stop");
  CHECK(spin(ws, ui, [&] { return ws.job().state() == gs::api::JobState::kStopped; }));
  const std::string custom_line = ws.job().status_line({"Hero", "Villain"});
  const auto custom_stats = ws.job().stats({"Hero", "Villain"});
  CHECK(custom_line.find("Hero ") != std::string::npos);
  CHECK(custom_stats.gains.find("Villain ") != std::string::npos);

  // Review fix: Rebuild Without Isomorphism over an unsaved solve asks first (Save / Cancel / Discard); Cancel
  // keeps the solve.
  const auto rp = ws.rebuild_without_isomorphism(turn_lock);
  CHECK(rp.kind == Outcome::Kind::kPrompt && rp.prompt.kind == Prompt::Kind::kRebuildUnsaved);
  CHECK(ws.answer(Answer::kCancel).ok());
  CHECK(ws.job().state() == gs::api::JobState::kStopped);

  // cancel_pending() clears pending_reapply_locks_json_ so a cancelled memory prompt doesn't auto-apply later.
  ManualPoster ui2;
  WorkspaceEnv env2 = env;
  env2.post_to_ui = ui2.poster();
  env2.preflight_estimate = [](const std::string&, const gs::api::EngineOptions&) {
    gs::api::Estimate e;
    e.bytes = 80ULL * 1024 * 1024 * 1024;
    e.bytes_available = 100ULL * 1024 * 1024 * 1024;  // 80% > 70% warning -> triggers kBuildLargeMemory prompt
    e.fits_ram = false;
    return e;
  };
  Workspace ws2(env2, s, doc);
  const auto pr = ws2.rebuild_without_isomorphism(turn_lock);
  CHECK(pr.kind == Outcome::Kind::kPrompt);
  CHECK(ws2.answer(Answer::kCancel).ok());
  // Review fix: the cancelled rebuild takes its "Disable Isomorphism" engine edit with it.
  CHECK(!ws2.document().doc().engine ||
        ws2.document().doc().engine->options_json.find("\"isomorphism\":false") == std::string::npos);
  CHECK(!ws2.document().undo_stack().can_redo());
  // Now trigger an unrelated build: locks must NOT auto-apply.
  const auto pr2 = ws2.perform("tree.build");
  CHECK(pr2.kind == Outcome::Kind::kPrompt);
  CHECK(ws2.answer(Answer::kBuildAnyway).ok());
  CHECK(spin(ws2, ui2, [&] { return ws2.job().state() == gs::api::JobState::kReady; }));
  CHECK(ws2.locks_doc().empty());
}


TEST(app_node_lock_all_runouts_survive_this_card_and_cover_dealt_card) {
  // Review fixes (U11): "This card" on a runout an all-runouts lock covers keeps that lock; an all-runouts lock
  // covers the combos holding the card dealt on the runout it was edited on; a save from another runout keeps
  // the combos that are dead there.
  const auto nav = gs::app::test::load_nav("nav_X_B18_C_D8d");
  const auto& node = nav.node;
  ActionPalette pal;
  NumberFormat fmt;
  NodeLockModel m;
  CHECK(m.open(node, LockDoc{}, false, false, {}, pal, BandOrder::kAggressiveFirst, fmt));
  CHECK(m.can_all_runouts());
  m.set_all_runouts(true);
  m.lock_all();
  const LockDoc d1 = m.build_locks_doc("reject");
  CHECK(d1.locks.size() == 1 && d1.locks[0].all_runouts && d1.locks[0].path == "X/B18/C/D*");

  // "This card" without edits: the all-runouts entry stays, this runout's entry follows it.
  NodeLockModel m2;
  CHECK(m2.open(node, d1, false, false, {}, pal, BandOrder::kAggressiveFirst, fmt));
  m2.set_all_runouts(false);
  CHECK(m2.save_problem().empty());
  const LockDoc d2 = m2.build_locks_doc("reject");
  CHECK(d2.locks.size() == 2);
  if (d2.locks.size() == 2) {
    CHECK(d2.locks[0].all_runouts && d2.locks[0].path == "X/B18/C/D*");
    CHECK(!d2.locks[1].all_runouts && d2.locks[1].path == "X/B18/C/D8d");
  }
  // Unlocking on this card only what the all-runouts lock holds cannot be written: Save explains it.
  m2.unlock_all();
  CHECK(!m2.save_problem().empty());

  // A sibling runout D8c: the 8c combos are dead there; an 8d combo has the reach its clubs<->diamonds twin
  // has on D8d (the same hand up to suits).
  gs::api::NodeView sib = node;
  sib.header.path = "X/B18/C/D8c";
  const int a = node.header.actor;
  const int c8d = make_card(6, 1), c8c = make_card(6, 0);
  auto swap_cd = [](int card) {
    const int st = card_suit(card);
    return make_card(card_rank(card), st == 0 ? 1 : st == 1 ? 0 : st);
  };
  for (int c = 0; c < kNumCombos; ++c) {
    const auto cc = combo_table()[size_t(c)];
    const size_t i = size_t(a) * kNumCombos + size_t(c);
    const bool has8d = int(cc.hi) == c8d || int(cc.lo) == c8d, has8c = int(cc.hi) == c8c || int(cc.lo) == c8c;
    if (has8c) {
      if (sib.present.size() > i) sib.present[i] = 0;
      sib.reach[i] = 0;
    } else if (has8d) {
      const size_t t = size_t(a) * kNumCombos + size_t(combo_index(swap_cd(int(cc.lo)), swap_cd(int(cc.hi))));
      if (sib.present.size() > i) sib.present[i] = sib.present.size() > t ? node.present[t] : 1;
      sib.reach[i] = node.reach[t];
    }
  }
  const NodeLockSummary s = summarize_node_locks(d1, sib);
  int live_unlocked_8d = 0;
  for (int c = 0; c < kNumCombos; ++c) {
    const auto cc = combo_table()[size_t(c)];
    const size_t i = size_t(a) * kNumCombos + size_t(c);
    if ((int(cc.hi) == c8d || int(cc.lo) == c8d) && sib.reach[i] > 0 && !s.locked_mask[size_t(c)]) ++live_unlocked_8d;
  }
  CHECK_EQ(live_unlocked_8d, 0);
  CHECK(s.all_locked);

  // Re-save from D8c without edits: nothing dropped from the all-runouts mask.
  NodeLockModel m3;
  CHECK(m3.open(sib, d1, false, false, {}, pal, BandOrder::kAggressiveFirst, fmt));
  CHECK(m3.all_runouts());
  const LockDoc d3 = m3.build_locks_doc("reject");
  CHECK(d3.locks.size() == 1);
  int dropped = 0;
  if (d3.locks.size() == 1)
    for (int c = 0; c < kNumCombos; ++c)
      if (d1.locks[0].combos[size_t(c)] && !d3.locks[0].combos[size_t(c)]) ++dropped;
  CHECK_EQ(dropped, 0);
}


TEST(app_node_lock_adjusted_view_moves_actor_ev) {
  // Review fix (U11): Compare's "Original vs Adjusted" EV modes saw the original EVs (EV Diff all 0.00).
  auto nav = gs::app::test::load_nav("nav_X_B18_C_D8d");
  gs::api::NodeView node = nav.node;
  const int k = int(node.header.actions.size());
  const int actor = node.header.actor;
  CHECK(k >= 2 && actor >= 0);
  node.action_ev.assign(size_t(k) * size_t(kNumCombos), 0.0f);
  for (int a = 0; a < k; ++a)
    for (int c = 0; c < kNumCombos; ++c) node.action_ev[size_t(a) * size_t(kNumCombos) + size_t(c)] = float(a);
  node.ev.assign(node.seats.size() * size_t(kNumCombos), 0.0f);
  node.seat_ev.assign(node.seats.size(), 0.0);
  NodeLockModel m;
  CHECK(m.open(node, LockDoc{}, false, false, {}, ActionPalette{}, BandOrder::kAggressiveFirst, NumberFormat{}));
  m.select_all();
  m.set_selection_to_action(1);
  const gs::api::NodeView v = m.adjusted_node_view();
  int checked = 0;
  for (int c = 0; c < kNumCombos; ++c) {
    const size_t i = size_t(actor) * size_t(kNumCombos) + size_t(c);
    if (node.reach[i] <= 0.0f || (!node.present.empty() && !node.present[i])) continue;
    CHECK(std::abs(v.ev[i] - 1.0f) < 1e-5f);
    ++checked;
  }
  CHECK(checked > 0);
  CHECK(std::abs(v.seat_ev[size_t(actor)] - 1.0) < 1e-6);
}

TEST(app_node_lock_has_edits) {
  auto nav = gs::app::test::load_nav("nav_X_B18_C_D8d");
  NodeLockModel m;
  CHECK(m.open(nav.node, LockDoc{}, false, false, {}, ActionPalette{}, BandOrder::kAggressiveFirst, NumberFormat{}));
  CHECK(!m.has_edits());
  m.select_all();
  CHECK(!m.has_edits());  // selecting is not an edit
  m.lock_selected();
  CHECK(m.has_edits());
  m.unlock_selected();
  CHECK(!m.has_edits());
}

}  // namespace
