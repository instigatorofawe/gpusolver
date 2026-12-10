// U11: gate verification for Node Locking, Compare Nodes, Browser lock marks, Tree stop-on-gain,
// isomorphism conflict sheet, re-apply after rebuild, read-only browse mode, and Light/Dark screenshots.
#include "gate_steps.hpp"

#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/node_lock.hpp"
#include "app/settings.hpp"
#include "browser_views.hpp"
#include "compare_nodes_controller.hpp"
#include "document.hpp"
#include "node_lock_controller.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;

struct U11 {
  GateHooks h;
  Document* A = nullptr;
  Document* ro_doc = nullptr;
  gs::app::Settings saved_settings;
  fs::path ro_isol;
  size_t docs_before = 0;
  bool reapply_offered = false;
  bool unl_ok = false;
  bool mix_ok = false;
  bool dt_ok = false;
  bool cp_ok = false;
  int unl_mod = 0;
  bool locked_in_editor = false;
  bool conflict_can_all_runouts = false;
  bool conflict_all_on = false;
  bool conflict_shown = false;
  std::string conflict_mem_text;
  bool sibling_marks_ok = false;
  bool heading_stable_ok = false;
  bool rebuild_no_iso_triggered = false;

  void set_dark(bool dark) {
    auto s = h.app->settings();
    s.appearance.theme = dark ? gs::app::UiTheme::kDark : gs::app::UiTheme::kLight;
    h.app->set_settings(s);
  }

  void shot_both(const slint::Window& w, const std::string& stem) {
    set_dark(false);
    h.shot(w, stem + "_light.png");
    set_dark(true);
    h.shot(w, stem + "_dark.png");
    set_dark(false);
  }
};

}  // namespace

void add_u11_steps(const GateHooks& h) {
  auto st = std::make_shared<U11>();
  st->h = h;
  st->A = h.doc;

  // 1. Tree tab stop-on-gain control (Targets::target_seat).
  h.add(
      "u11-tree-stop-on",
      [st] {
        Document* A = st->A;
        st->saved_settings = st->h.app->settings();
        A->command("view.tab.tree");
        auto* tt = A->tree_tab();
        auto& ts = A->window()->global<TreeState>();
        const auto opts = ts.get_stop_on_options();
        const bool opts_ok = opts && opts->row_count() == 3 &&
                             std::string(*opts->row_data(0)) == "Exploitability (both)";
        const int initial_idx = ts.get_stop_on_index();
        const std::string initial_suffix(ts.get_stop_on_suffix());

        // Switch Stop on to seat 1 (IP gain).
        ts.invoke_choice_set(slint::SharedString("calc.stop_on"), 2);
        const int idx_after = ts.get_stop_on_index();
        const std::string suffix_after(ts.get_stop_on_suffix());
        const int target_seat = A->workspace()->go_targets().target_seat;

        st->shot_both(A->window()->window(), "u11_tree_stop_on");

        // Undo restores default (-1 / index 0).
        A->command("edit.undo");
        const int idx_undone = ts.get_stop_on_index();
        const int seat_undone = A->workspace()->go_targets().target_seat;

        const bool pass = opts_ok && initial_idx == 0 && idx_after == 2 && target_seat == 1 &&
                          suffix_after.find("gain") != std::string::npos && idx_undone == 0 && seat_undone == -1 &&
                          tt != nullptr;
        st->h.record("u11-tree-stop-on", pass,
                     "Stop-on selector: 3 options, initial=" + std::to_string(initial_idx) + " ('" + initial_suffix +
                         "'), seat1->target_seat=" + std::to_string(target_seat) + " ('" + suffix_after +
                         "'), undo->target_seat=" + std::to_string(seat_undone));
        return true;
      },
      20);

  // 2. Switch back to Browser at root, open Node Locking (let window render 1 tick before screenshot).
  h.add(
      "u11-nodelock-open",
      [st] {
        Document* A = st->A;
        A->command("view.tab.browser");
        A->browser().go_to("-");
        return true;
      },
      20);

  h.add(
      "u11-nodelock-show",
      [st] {
        Document* A = st->A;
        if (A->browser().loading() || !A->browser().snapshot() || A->browser().snapshot()->node().header.path != "-")
          return false;
        A->command("analysis.node_locking");
        return true;
      },
      30);

  h.add(
      "u11-nodelock-presentations",
      [st] {
        Document* A = st->A;
        auto* nl = A->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) {
          st->h.record("u11-nodelock-presentations", false, "Node Locking window did not open");
          return true;
        }
        if (st->h.waited() < 2 || nl->fetching()) return false;
        auto* w = nl->window();
        const bool init_ok = !w->get_read_only() && w->get_can_edit() && w->get_can_save() && !w->get_can_all_runouts();
        // Verify ActionSummary click filters grid (m6).
        w->invoke_whole_action_clicked(0, false);
        const bool af_set = w->get_whole_chip_selected() && w->get_whole_chip_selected()->row_count() == 1;
        w->invoke_whole_filter_cleared();
        const bool af_clr = !w->get_whole_chip_selected() || w->get_whole_chip_selected()->row_count() == 0;
        // Hover an offsuit class (AJo) so the click-to-select 3x4 combo tiles are visible in the screenshot.
        w->invoke_cell_hovered(gs::app::class_at(3, 0));
        st->shot_both(w->window(), "u11_nodelock");

        // Cycle all 5 presentations (0 Adjusted, 1 Original, 2 Equity, 3 EV, 4 EV mistakes).
        bool pres_ok = true;
        w->invoke_presentation_changed(1);
        pres_ok &= !w->get_show_heat();
        w->invoke_presentation_changed(2);
        pres_ok &= w->get_show_heat();
        w->invoke_presentation_changed(3);
        pres_ok &= w->get_show_heat();
        w->invoke_presentation_changed(4);  // EV mistakes
        pres_ok &= w->get_show_heat() &&
                   std::string(w->get_heat_description()).find("EV mistakes") != std::string::npos;

        // Screenshot EV mistakes in Light & Dark.
        st->shot_both(w->window(), "u11_nodelock_ev_mistakes");

        // Highlights toggle.
        w->invoke_presentation_changed(0);
        w->invoke_highlights_changed(true, true, true);
        const bool hl_ok = w->get_hl_selected() && w->get_hl_locked() && w->get_hl_unlocked();
        w->invoke_highlights_changed(true, true, false);

        st->h.record("u11-nodelock-presentations", init_ok && pres_ok && hl_ok && af_set && af_clr,
                     "NodeLockWindow opened live (all_runouts=false at root), ActionSummary filter, cycled "
                     "Adjusted/Original/Equity/EV/EV mistakes + highlights");
        return true;
      },
      30);

  // 3. Selection block: criterion, mini grid, expression + error, Range Explorer category, combo tiles 2x2 / 3x2 / 3x4.
  h.add(
      "u11-nodelock-selection-tiles",
      [st] {
        auto* nl = st->A->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) {
          st->h.record("u11-nodelock-selection-tiles", false, "Node Locking not open");
          return true;
        }
        auto* w = nl->window();
        // Criterion switch.
        w->invoke_criterion_changed(1);  // Unlocked
        const bool crit_ok = w->get_criterion() == 1;
        w->invoke_criterion_changed(0);  // All

        // Expression valid + invalid.
        w->invoke_expr_applied(slint::SharedString("99 || AJs"));
        const double sel_expr = nl->model().selected_combos();
        const bool expr_ok = std::string(w->get_expr_error()).empty() && sel_expr > 0.0;
        w->invoke_expr_applied(slint::SharedString("definitely_invalid_tok"));
        const bool err_ok = !std::string(w->get_expr_error()).empty();

        // Range Explorer category picker (pick first available category row).
        bool exp_ok = false;
        if (const auto rows = w->get_explorer_rows(); rows && rows->row_count() > 0) {
          w->invoke_explorer_row_selected(rows->row_data(0)->id);
          exp_ok = true;
        }

        // Mini grid toggle.
        w->invoke_action(slint::SharedString("clear_selection"));
        const int ajs_cls = gs::app::class_at(0, 3);  // AJs (suited: 2x2)
        const int jj_cls = gs::app::class_at(3, 3);   // JJ (pair: 3x2)
        const int ako_cls = gs::app::class_at(1, 0);  // AKo (offsuit: 3x4)
        w->invoke_mini_clicked(ajs_cls);
        const bool mini_ok = nl->model().selected_combos() > 0.0;

        // Verify combo tiles layout dimensions: suited 2x2, pair 3x2, offsuit 3x4.
        w->invoke_cell_hovered(ajs_cls);
        const bool suited_grid = w->get_tiles_columns() == 2 && w->get_tiles_rows() == 2;
        // Click a single live combo tile in AJs to toggle it off.
        int clicked_combo = -1;
        if (const auto tm = w->get_tiles()) {
          for (size_t i = 0; i < tm->row_count(); ++i) {
            if (auto t = tm->row_data(i); t && t->state == 0) {
              clicked_combo = t->combo;
              break;
            }
          }
        }
        const double before_tile = nl->model().selected_combos();
        if (clicked_combo >= 0) w->invoke_tile_clicked(clicked_combo);
        const double after_tile = nl->model().selected_combos();
        const bool tile_toggle_ok = clicked_combo >= 0 && std::abs(before_tile - after_tile) > 1e-4;

        w->invoke_cell_hovered(jj_cls);
        const bool pair_grid = w->get_tiles_columns() == 3 && w->get_tiles_rows() == 2;
        w->invoke_cell_hovered(ako_cls);
        const bool offsuit_grid = w->get_tiles_columns() == 3 && w->get_tiles_rows() == 4;

        st->h.record("u11-nodelock-selection-tiles",
                     crit_ok && expr_ok && err_ok && exp_ok && mini_ok && suited_grid && pair_grid && offsuit_grid &&
                         tile_toggle_ok,
                     "criterion, filter expr+error, Range Explorer pick, mini grid, combo tile grids (2x2/3x2/3x4), "
                     "tile click-to-toggle");
        return true;
      },
      20);

  // 4. Sliders (adjust_lock_strategy), Don't touch, mixing threshold, Copy/Paste, unlocked edit ("lock": false).
  h.add(
      "u11-nodelock-sliders-and-unlocked",
      [st] {
        auto* nl = st->A->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) {
          st->h.record("u11-nodelock-sliders-and-unlocked", false, "Node Locking not open");
          return true;
        }
        auto* w = nl->window();
        w->invoke_action(slint::SharedString("select_all"));
        w->invoke_mixing_threshold_changed(2.0f);
        st->mix_ok = std::abs(nl->model().mixing_threshold_pct() - 2.0) < 1e-3;
        w->invoke_mixing_threshold_changed(1.0f);

        // Move slider 0 -> changes strategy without locking ("lock": false).
        w->invoke_slider_moved(0, 85.0f);
        st->unl_mod = nl->model().unlocked_modified_combos();
        const std::string status_str(w->get_status_summary());
        st->unl_ok = st->unl_mod > 0 && status_str.find("Changed (unlocked)") != std::string::npos;

        // Don't touch toggle.
        w->invoke_dont_touch_toggled(0, true);
        const auto rows = nl->model().slider_rows();
        st->dt_ok = !rows.empty() && rows[0].dont_touch;
        w->invoke_dont_touch_toggled(0, false);

        // Copy / Paste round-trip.
        const std::string copied = nl->model().copy_strategy_json();
        const std::string paste_err = nl->model().paste_strategy(copied);
        st->cp_ok = !copied.empty() && paste_err.empty();

        // Save unlocked strategy edit ("lock": false) asynchronously -> applied without persistent lock mark.
        nl->trigger_save();
        return true;
      },
      20);

  h.add(
      "u11-nodelock-unlocked-verify",
      [st] {
        auto* nl = st->A->node_lock();
        if (nl && nl->busy()) return false;
        const bool closed = !nl || !nl->is_open();
        const bool no_persist = st->A->workspace()->locks_doc().locks.empty();
        st->h.record("u11-nodelock-sliders-and-unlocked",
                     st->mix_ok && st->unl_ok && st->dt_ok && st->cp_ok && closed && no_persist,
                     "sliders via adjust_lock_strategy, Don't touch, mixing threshold, Copy/Paste, async unlocked save "
                     "(modified=" +
                         std::to_string(st->unl_mod) + ", persistent locks=0)");
        return true;
      },
      30);

  // 5. Cell context menu -> Lock Selected -> Save -> Browser locked marks (grid, Node Info, Line chips).
  h.add(
      "u11-nodelock-lock-and-browser-marks",
      [st] {
        Document* A = st->A;
        if (A->browser().loading() || !A->browser().snapshot()) return false;
        const int ajs_cls = gs::app::class_at(0, 3);  // AJs
        A->window()->global<ViewsBridge>().invoke_context_cell(ajs_cls);
        // Open via cell.lock context menu (pre-selects AJs).
        A->views().cell_menu("cell.lock");
        auto* nl = A->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) {
          st->h.record("u11-nodelock-lock-and-browser-marks-apply", false, "cell.lock did not open Node Locking");
          return true;
        }
        auto* w = nl->window();
        w->invoke_action_set_full(0);  // 100% action 0 for selected hands
        w->invoke_action(slint::SharedString("lock_selected"));
        st->locked_in_editor = nl->model().locked_combos() > 0.0;
        nl->trigger_save();
        return true;
      },
      20);

  h.add(
      "u11-browser-marks-verify",
      [st] {
        Document* A = st->A;
        auto* nl = A->node_lock();
        if (nl && nl->busy()) return false;
        if (A->browser().loading() || !A->browser().snapshot()) return false;
        const bool saved = (!nl || !nl->is_open()) && !A->workspace()->locks_doc().locks.empty();
        st->h.record("u11-nodelock-lock-and-browser-marks-apply", st->locked_in_editor && saved,
                     "cell.lock -> Lock Selected -> Save and Close applied persistent lock");
        const auto& vb = A->window()->global<ViewsBridge>();
        const bool node_locked = vb.get_node_locked();
        const std::string lock_note(vb.get_node_lock_note());
        const bool grid_locked = !A->views().locked_classes().empty();
        const auto boxes = A->browser().line_boxes(&A->workspace()->locks_doc());
        const bool chip_locked = !boxes.empty() && boxes[0].locked;
        const bool compare_enabled = A->menu_state("analysis.compare_nodes").enabled;

        st->shot_both(A->window()->window(), "u11_browser_locked");

        st->h.record("u11-browser-marks", node_locked && !lock_note.empty() && grid_locked && chip_locked && compare_enabled,
                     "Browser lock marks: NodeInfo='" + lock_note + "', grid locked classes=" +
                         std::to_string(A->views().locked_classes().size()) + ", line chip locked, Compare enabled");
        return true;
      },
      30);

  // 6. Navigate to turn node X/B18/C/D8d -> test isomorphism conflict sheet & Apply to Whole Class + subtree mark.
  h.add(
      "u11-nav-turn",
      [st] {
        st->A->browser().go_to("X/B18/C/D8d");
        return true;
      },
      20);

  h.add(
      "u11-nodelock-conflict-trigger",
      [st] {
        Document* A = st->A;
        if (A->browser().loading() || !A->browser().snapshot() ||
            A->browser().snapshot()->node().header.path != "X/B18/C/D8d")
          return false;
        A->command("analysis.node_locking");
        auto* nl = A->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) {
          st->h.record("u11-nodelock-conflict", false, "Node Locking did not open at X/B18/C/D8d");
          return true;
        }
        auto* w = nl->window();
        st->conflict_can_all_runouts = w->get_can_all_runouts();
        w->invoke_all_runouts_changed(true);
        st->conflict_all_on = w->get_all_runouts();
        w->invoke_all_runouts_changed(false);

        w->invoke_action(slint::SharedString("select_all"));
        w->invoke_action_set_full(0);
        w->invoke_action(slint::SharedString("lock_selected"));
        nl->trigger_save();
        return true;
      },
      30);

  h.add(
      "u11-nodelock-conflict-sheet",
      [st] {
        Document* A = st->A;
        auto* nl = A->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) return true;
        if (nl->busy()) return false;
        auto* w = nl->window();
        st->conflict_shown = nl->conflict_open() && nl->conflict_can_apply_class() && nl->conflict_can_rebuild();
        st->conflict_mem_text = std::string(w->get_conflict_memory_text());
        st->shot_both(w->window(), "u11_nodelock_conflict");
        // Resolve via Apply to Whole Class (async).
        nl->trigger_conflict_apply_class();
        return true;
      },
      30);

  h.add(
      "u11-nodelock-conflict-verify",
      [st] {
        Document* A = st->A;
        auto* nl = A->node_lock();
        if (nl && nl->busy()) return false;
        const bool resolved = (!nl || (!nl->is_open() && !nl->conflict_open()));
        // Verify root line box now has subtree_locked == true!
        const auto boxes = A->browser().line_boxes(&A->workspace()->locks_doc());
        const bool subtree_mark = !boxes.empty() && boxes[0].subtree_locked;
        st->h.record("u11-nodelock-conflict",
                     st->conflict_can_all_runouts && st->conflict_all_on && st->conflict_shown &&
                         !st->conflict_mem_text.empty() && resolved && subtree_mark,
                     "turn X/B18/C/D8d: all_runouts enabled, isomorphism conflict sheet (" + st->conflict_mem_text +
                         ") -> Apply to Whole Class -> subtree padlock on ancestor");
        // Navigate to isomorphic sibling X/B18/C/D8c to verify sibling lock marks (m2).
        A->browser().go_to("X/B18/C/D8c");
        return true;
      },
      30);

  h.add(
      "u11-sibling-and-second-node-trigger",
      [st] {
        Document* A = st->A;
        if (A->browser().loading() || !A->browser().snapshot() ||
            A->browser().snapshot()->node().header.path != "X/B18/C/D8c")
          return false;
        const auto& vb = A->window()->global<ViewsBridge>();
        const auto boxes = A->browser().line_boxes(&A->workspace()->locks_doc());
        const bool chip_locked = !boxes.empty() && boxes.back().locked;
        st->sibling_marks_ok = vb.get_node_locked() && !A->views().locked_classes().empty() && chip_locked;

        // Open Node Locking at root '-' while an apply_to_class turn lock exists (M6), and verify heading stays
        // on '-' if Browser navigates away (M7).
        A->browser().go_to("-");
        return true;
      },
      30);

  h.add(
      "u11-second-node-open-and-save",
      [st] {
        Document* A = st->A;
        if (A->browser().loading() || !A->browser().snapshot() ||
            A->browser().snapshot()->node().header.path != "-")
          return false;
        A->command("analysis.node_locking");
        auto* nl = A->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) return true;
        const std::string heading_at_root(nl->window()->get_node_heading());
        // Navigate Browser elsewhere while NodeLockWindow is open; interact with NodeLockWindow -> heading must stay.
        A->browser().go_to("X");
        nl->window()->invoke_mixing_threshold_changed(1.0f);
        st->heading_stable_ok = std::string(nl->window()->get_node_heading()) == heading_at_root;
        // Save root lock again: must NOT re-trigger suit-isomorphism conflict sheet for the prior turn lock (M6).
        nl->trigger_save();
        return true;
      },
      30);

  h.add(
      "u11-sibling-and-second-node-verify",
      [st] {
        Document* A = st->A;
        auto* nl = A->node_lock();
        if (nl && nl->busy()) return false;
        const bool second_save_clean = (!nl || (!nl->is_open() && !nl->conflict_open()));
        st->h.record("u11-sibling-and-second-node",
                     st->sibling_marks_ok && st->heading_stable_ok && second_save_clean,
                     "m2 sibling D8c lock marks=" + std::to_string(st->sibling_marks_ok) +
                         ", M7 heading stable across browse=" + std::to_string(st->heading_stable_ok) +
                         ", M6 second-node save without conflict re-prompt=" + std::to_string(second_save_clean));
        return true;
      },
      30);

  // 7. Compare Nodes window: open first, wait 2 ticks so backing buffer renders, then test & screenshot.
  h.add(
      "u11-compare-nodes-open",
      [st] {
        st->A->command("analysis.compare_nodes");
        return true;
      },
      20);

  h.add(
      "u11-compare-nodes",
      [st] {
        Document* A = st->A;
        auto* cmp = A->compare_nodes();
        if (!cmp || !cmp->is_open() || !cmp->window()) {
          st->h.record("u11-compare-nodes", false, "Compare Nodes window did not open");
          return true;
        }
        if (st->h.waited() < 2 || cmp->busy()) return false;
        auto* w = cmp->window();
        const bool seats_ok = w->get_seat_labels() && w->get_seat_labels()->row_count() >= 2;
        const bool deltas_ok = w->get_seat_deltas() && w->get_seat_deltas()->row_count() >= 2;

        // Click a live in-range class at this node so the bottom combo delta table populates.
        int live_cls = gs::app::class_at(5, 5);  // 99
        if (const auto cells = w->get_before_cells()) {
          for (size_t i = 0; i < cells->row_count(); ++i) {
            if (auto c = cells->row_data(i); c && c->state == 0) {
              live_cls = int(i);
              break;
            }
          }
        }
        w->invoke_cell_clicked(live_cls);
        const bool combos_ok = w->get_combo_rows() && w->get_combo_rows()->row_count() > 0;

        // Screenshot Strategy side-by-side in Light & Dark.
        w->invoke_mode_changed(0);
        st->shot_both(w->window(), "u11_compare_strategy");

        // Cycle EV, EV Diff, Strategy Diff.
        w->invoke_mode_changed(1);
        const bool ev_heat = w->get_show_heat() && std::string(w->get_heat_high()) != "1.00";
        w->invoke_mode_changed(2);
        const bool diff_heat = w->get_show_heat();
        st->shot_both(w->window(), "u11_compare_ev_diff");
        w->invoke_mode_changed(3);
        const bool sdiff_heat = w->get_show_heat();

        // Seat switch updates both selected_seat and heading (M4).
        const std::string heading0(w->get_heading());
        w->invoke_seat_changed(1);
        const std::string heading1(w->get_heading());
        const bool seat_sw = w->get_selected_seat() == 1 && heading1 != heading0;

        cmp->close();
        st->h.record("u11-compare-nodes",
                     seats_ok && deltas_ok && combos_ok && ev_heat && diff_heat && sdiff_heat && seat_sw,
                     "Compare Nodes opened: seats=" + std::to_string(seats_ok) + " deltas=" + std::to_string(deltas_ok) +
                         " combos(cls=" + std::to_string(live_cls) + ")=" + std::to_string(combos_ok) +
                         " heat=" + std::to_string(ev_heat && diff_heat && sdiff_heat) +
                         " seat_sw(heading='" + heading1 + "')=" + std::to_string(seat_sw));
        return true;
      },
      30);

  // 8. Re-apply locks after a manual rebuild (Workspace::reapply_offer).
  h.add(
      "u11-reapply-rebuild-trigger",
      [st] {
        Document* A = st->A;
        A->command("tree.build");
        // If an unsaved-solve rebuild confirmation appeared immediately (not a re-apply prompt), discard & rebuild.
        if (st->h.app->confirm_open() && !A->workspace()->reapply_offer())
          st->h.app->answer_confirm(DialogChoice::kDestructive);
        return true;
      },
      20);

  h.add(
      "u11-reapply-rebuild-accept",
      [st] {
        Document* A = st->A;
        auto* ws = A->workspace();
        if (!ws || ws->job().state() == gs::api::JobState::kBuilding) return false;
        if (!ws->reapply_offer() && !st->h.app->confirm_open() && st->h.waited() < 30) return false;
        st->reapply_offered = ws->reapply_offer().has_value() || st->h.app->confirm_open();
        if (st->h.app->confirm_open()) {
          st->h.app->answer_confirm(DialogChoice::kAccept);
        } else if (ws->reapply_offer()) {
          ws->accept_reapply_locks();
        }
        return true;
      },
      40);

  h.add(
      "u11-reapply-rebuild-verify",
      [st] {
        Document* A = st->A;
        auto* ws = A->workspace();
        const bool restored = ws && !ws->locks_doc().locks.empty();
        st->h.record("u11-reapply-after-rebuild", st->reapply_offered && restored,
                     "Rebuild dropped locks -> offered=" + std::to_string(st->reapply_offered) +
                         " state=" + std::string(ws ? gs::app::state_name(ws->job().state()) : "null") +
                         " status='" + (ws ? ws->status_message() : "") + "' restored=" +
                         std::to_string(ws ? ws->locks_doc().locks.size() : 0));
        // Stop any autostarted solve before testing Rebuild Without Isomorphism (m7).
        if (ws && ws->job().is_solving()) A->command("solver.stop");
        A->browser().go_to("X/B18/C/D8d");
        return true;
      },
      20);

  // 8b. Rebuild Without Isomorphism from conflict sheet (m7).
  h.add(
      "u11-rebuild-no-iso-trigger",
      [st] {
        Document* A = st->A;
        auto* ws = A->workspace();
        if (!ws || ws->job().is_solving()) return false;
        if (A->browser().loading() || !A->browser().snapshot() ||
            A->browser().snapshot()->node().header.path != "X/B18/C/D8d")
          return false;
        ws->clear_locks();
        A->command("analysis.node_locking");
        auto* nl = A->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) return true;
        auto* w = nl->window();
        w->invoke_action(slint::SharedString("select_all"));
        w->invoke_action_set_full(0);
        w->invoke_action(slint::SharedString("lock_selected"));
        nl->trigger_save();
        return true;
      },
      40);

  h.add(
      "u11-rebuild-no-iso-accept",
      [st] {
        Document* A = st->A;
        auto* nl = A->node_lock();
        if (!nl || !nl->is_open()) return true;
        if (nl->busy()) return false;
        if (nl->conflict_open() && nl->conflict_can_rebuild()) {
          st->rebuild_no_iso_triggered = true;
          nl->trigger_conflict_rebuild();
        }
        return true;
      },
      30);

  h.add(
      "u11-rebuild-no-iso-verify",
      [st] {
        Document* A = st->A;
        auto* ws = A->workspace();
        if (st->h.app->confirm_open() && !ws->reapply_offer()) {
          st->h.app->answer_confirm(DialogChoice::kDestructive);
          return false;
        }
        if (!ws || ws->job().state() == gs::api::JobState::kBuilding) return false;
        if (ws->locks_doc().locks.empty() && st->h.waited() < 15) return false;
        const bool applied = !ws->locks_doc().locks.empty() && ws->locks_doc().locks[0].path == "X/B18/C/D8d";
        st->h.record("u11-rebuild-without-iso", st->rebuild_no_iso_triggered && applied,
                     "Conflict sheet -> Rebuild Without Isomorphism -> rebuilt & auto-reapplied X/B18/C/D8d lock");
        return true;
      },
      40);

  // 9. Read-only mode on opened .isol file (reuse u4a_nav.isol created earlier in the gate run).
  h.add(
      "u11-readonly-open-isol",
      [st] {
        st->ro_isol = st->h.docs / "u4a_nav.isol";
        std::error_code ec;
        if (!fs::exists(st->ro_isol, ec)) {
          st->h.record("u11-readonly-browse-mode", false, "u4a_nav.isol not found");
          return true;
        }
        st->docs_before = st->h.app->documents().size();
        st->h.app->open_path(st->ro_isol);
        return true;
      },
      20);

  h.add(
      "u11-readonly-show",
      [st] {
        const auto docs = st->h.app->documents();
        if (docs.size() <= st->docs_before) return false;
        st->ro_doc = docs.back();
        auto* ws = st->ro_doc->workspace();
        if (!ws || ws->loader().busy() || !st->ro_doc->has_source() || !st->ro_doc->browser().snapshot())
          return false;
        st->ro_doc->command("analysis.node_locking");
        return true;
      },
      50);

  h.add(
      "u11-readonly-verify",
      [st] {
        if (!st->ro_doc) return true;
        auto* nl = st->ro_doc->node_lock();
        if (!nl || !nl->is_open() || !nl->window()) {
          st->h.record("u11-readonly-browse-mode", false, "Node Locking did not open on read-only .isol");
          return true;
        }
        if (st->h.waited() < 2) return false;
        auto* w = nl->window();
        const bool ro_ok = w->get_read_only() && !w->get_can_edit() && !w->get_can_save() &&
                           std::string(w->get_banner_text()).find("Read-only") != std::string::npos;
        st->shot_both(w->window(), "u11_nodelock_readonly");
        nl->close();
        st->ro_doc->close_now();
        st->ro_doc = nullptr;
        st->h.app->set_settings(st->saved_settings);
        st->h.record("u11-readonly-browse-mode", ro_ok,
                     "Opened .isol in browse mode -> Node Locking opens read-only with edit/save disabled and banner");
        return true;
      },
      50);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1500, "u11", add_u11_steps);

}  // namespace isolver
