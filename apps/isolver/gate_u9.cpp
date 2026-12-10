// U9: gate steps for the Tree Editor window (Preview Tree, Extra lines Edit…, Tree ▸ Tree Editor… ⌥⌘E,
// LineView preview chips with % pot and D* chance placeholders, E8b bet-size provenance, add/remove/replace/cap
// edits, filter tabs, Apply -> Tab 1 Extra lines summary row + Undo, Refresh, Escape, light & dark screenshots).
#include "gate_steps.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

#include "app.hpp"
#include "app/file_io.hpp"
#include "app/tree_editor_model.hpp"
#include "document.hpp"
#include "tree_editor_controller.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace fs = std::filesystem;
namespace kc = slint::platform::key_codes;
using nlohmann::json;

namespace {

slint::SharedString u8(std::u8string_view s) { return slint::SharedString(s); }

void press(slint::Window& w, const slint::SharedString& k) {
  w.dispatch_key_press_event(k);
  w.dispatch_key_release_event(k);
}

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

struct U9State {
  Document* doc = nullptr;
  fs::path file;
  bool was_dark = false;
  std::string first_bet_token;
  std::string first_bet_label;
  int first_bet_row = -1;
  std::string orig_bet_token;
  std::string orig_spot_key;
  bool invalid_rejected = false;
  bool ok = false;
  std::string detail;
};

}  // namespace

void add_u9_steps(const GateHooks& h) {
  auto st = std::make_shared<U9State>();
  App* app = h.app;
  const fs::path docs = h.docs;
  auto add = [fn = h.add](std::string name, std::function<bool()> step, int max_ticks = 20) {
    fn(std::move(name), std::move(step), max_ticks);
  };
  auto record = h.record;
  auto shot = h.shot;
  auto waited = h.waited;

  auto alive = [app, st] {
    if (!st->doc) return false;
    for (auto* d : app->documents())
      if (d == st->doc) return true;
    return false;
  };
  auto editor = [st]() -> TreeEditorController* { return st->doc ? st->doc->tree_editor() : nullptr; };
  auto ewin = [editor]() -> TreeEditorWindow* {
    auto* e = editor();
    return (e && e->window()) ? &**e->window() : nullptr;
  };
  auto set_theme = [st, ewin](bool dark) {
    const ThemeId id = dark ? ThemeId::Dark : ThemeId::Light;
    if (st->doc) st->doc->window()->global<ThemeState>().set_id(id);
    if (auto* w = ewin()) w->global<ThemeState>().set_id(id);
  };

  // ---- 1. Open a fresh S3 copy and verify entry points (Tree ▸ Tree Editor…, Preview Tree, Extra lines).
  add("u9-open-doc", [=] {
    st->file = docs / "u9_tree_editor.ispot";
    const auto text = gs::app::read_file(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "S3_QsJh2h.ispot");
    if (!text || !gs::app::write_file_atomic(st->file, *text)) {
      record("u9-entry-points", false, "cannot copy S3 spot for U9 gate");
      return true;
    }
    st->doc = app->open_path(st->file);
    if (!st->doc) record("u9-entry-points", false, "U9 document did not open");
    return true;
  }, 10);

  add("u9-open-via-menu", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    st->was_dark = st->doc->window()->global<ThemeState>().get_id() == ThemeId::Dark;
    const auto& ts = st->doc->window()->global<TreeState>();
    const bool menu_en = st->doc->menus().enabled("tree.editor");
    const bool avail = ts.get_tree_editor_available();
    const bool no_extra = std::string(ts.get_extra_lines_text()) == "No extra lines" && !ts.get_has_extra_lines();
    st->ok = menu_en && avail && no_extra;
    st->detail = "menu enabled=" + std::to_string(menu_en) + ", available=" + std::to_string(avail) +
                 ", extra='" + std::string(ts.get_extra_lines_text()) + "'";
    st->doc->command("tree.editor");
    return true;
  }, 20);

  add("u9-entry-points-check", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || !e->visible() || e->model().busy() || !e->model().stats().valid) {
      if (waited() < 40) return false;
      record("u9-entry-points", false, "Tree Editor did not load preview after Tree ▸ Tree Editor...");
      return true;
    }
    st->orig_spot_key = e->model().spot_key();
    const auto boxes = w->get_line_boxes();
    bool has_pct_chip = false;
    if (boxes && boxes->row_count() == 1) {
      const auto b0 = boxes->row_data(0);
      if (b0 && b0->entries) {
        for (size_t j = 0; j < b0->entries->row_count(); ++j) {
          const auto ent = b0->entries->row_data(j);
          if (ent && std::string(ent->label).find("Bet ") == 0 && std::string(ent->label).find("%)") != std::string::npos) {
            has_pct_chip = true;
            if (st->first_bet_row < 0) {
              st->first_bet_row = int(j);
              st->first_bet_label = std::string(ent->label);
            }
          }
        }
      }
    }
    const bool ok = st->ok && boxes && boxes->row_count() == 1 && has_pct_chip && st->first_bet_row >= 0;
    record("u9-entry-points", ok,
           st->detail + "; Tree ▸ Tree Editor... opened preview with " +
               std::to_string(e->model().stats().decision_nodes) + " decisions, first bet chip '" +
               st->first_bet_label + "'");
    // Close via Cancel, then re-open via Preview Tree button callback.
    w->invoke_cancel_requested();
    return true;
  }, 50);

  add("u9-reopen-preview", [=] {
    if (!alive()) return true;
    auto* e = editor();
    if (e && e->visible()) {
      if (waited() < 5) return false;
    }
    // Scroll Tab 1's parameters column so the Preview Tree button (tree_slot::kPreview) is in view, then click it.
    const auto& ts = st->doc->window()->global<TreeState>();
    const auto ed = tree_probe_rect(ts, tree_slot::kEditor);
    const auto prev = tree_probe_rect(ts, tree_slot::kPreview);
    if (ed.h > 0 && prev.y > 0 && prev.y + prev.h + 16 > ed.y + ed.h) {
      const float dy = (ed.y + ed.h) - (prev.y + prev.h + 24);
      const slint::LogicalPosition p(slint::Point<float>{ed.cx(), ed.y + ed.h * 0.5f});
      st->doc->window()->window().dispatch_pointer_move_event(p);
      st->doc->window()->window().dispatch_pointer_scroll_event(p, 0, dy);
      st->doc->window()->window().dispatch_pointer_exit_event();
    }
    return true;
  }, 15);

  add("u9-click-preview-button", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    const auto& ts = st->doc->window()->global<TreeState>();
    const auto prev = tree_probe_rect(ts, tree_slot::kPreview);
    const bool prev_ok = prev.w > 0 && prev.h > 0;
    if (prev_ok) click(st->doc->window()->window(), prev.cx(), prev.cy());
    return true;
  }, 15);

  // ---- 2. Navigate chips by real pointer click + check E8b provenance + chance D* placeholder + screenshots.
  add("u9-click-bet-chip", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || !e->visible() || e->model().busy() || !e->model().stats().valid || waited() < 2) return false;
    // Click the first bet chip in column 0 of LineView (asserting real pointer hit without silent fallback).
    const float cx = w->get_line_origin_x() + w->get_line_box_width() * 0.5f;
    const auto b0 = w->get_line_boxes()->row_data(0);
    const int k = std::max(1, int(b0->entries->row_count()));
    const float chip_h = w->get_line_chip_height();
    const float cy = w->get_line_y() + w->get_line_chip_top() + (float(st->first_bet_row) + 0.5f) * (chip_h + 2.0f);
    if (k > 0) click(w->window(), cx, cy);
    return true;
  }, 40);

  add("u9-provenance-check", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w) return true;
    const bool pointer_hit = e->model().current_path() != "-";
    const auto& sel = e->model().selected_action();
    st->first_bet_token = sel.token;
    const std::string prov(w->get_provenance_summary());
    const bool prov_ok = pointer_hit && sel.has_action && sel.removable && sel.provenance_known &&
                         prov.find("Added by: ") == 0 && w->get_provenance_rows()->row_count() >= 1 &&
                         w->get_can_remove_selected() && w->get_line_boxes()->row_count() == 2;
    record("u9-provenance", prov_ok,
           "Preview Tree button reopened editor; LineView pointer click selected '" + sel.label + "' (" + sel.token +
               ") -> E8b provenance: '" + prov + "', rows=" +
               std::to_string(w->get_provenance_rows()->row_count()));
    set_theme(false);
    return true;
  }, 20);

  add("u9-shot-prov-light", [=] {
    if (!alive() || !ewin()) return true;
    if (waited() < 2) return false;
    shot(ewin()->window(), "u9_tree_editor_provenance_light.png");
    set_theme(true);
    return true;
  });

  add("u9-shot-prov-dark", [=] {
    if (!alive() || !ewin()) return true;
    if (waited() < 2) return false;
    shot(ewin()->window(), "u9_tree_editor_provenance_dark.png");
    set_theme(false);
    // Navigate Root -> Check -> Check to verify TURN D* placeholder auto-step.
    ewin()->invoke_box_clicked(0);
    return true;
  });

  add("u9-chance-placeholder", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w) return true;
    auto find_check = [&](size_t box_i) {
      const auto b = w->get_line_boxes()->row_data(box_i);
      if (!b || !b->entries) return -1;
      for (size_t j = 0; j < b->entries->row_count(); ++j)
        if (std::string(b->entries->row_data(j)->label) == "Check") return b->entries->row_data(j)->action;
      return -1;
    };
    const int x0 = find_check(0);
    if (x0 >= 0) w->invoke_action_clicked(0, x0);
    const int x1 = find_check(1);
    if (x1 >= 0) w->invoke_action_clicked(1, x1);
    const bool auto_turn = e->model().current_path() == "X/X/D*" && w->get_line_boxes()->row_count() == 4 &&
                           std::string(w->get_line_boxes()->row_data(2)->title) == "TURN" &&
                           std::string(w->get_line_boxes()->row_data(2)->card) == "D*";
    // Click TURN chip -> selects chance node X/X; click again -> steps back into X/X/D*.
    w->invoke_chance_clicked(2);
    const bool on_chance = e->model().current_path() == "X/X" && e->model().current_is_chance();
    w->invoke_chance_clicked(2);
    const bool back_turn = e->model().current_path() == "X/X/D*";
    record("u9-chance-placeholder", auto_turn && on_chance && back_turn,
           "Check -> Check auto-steps across TURN (D*) to X/X/D*; clicking TURN toggles X/X <-> X/X/D*");
    // Return to Root for add / remove tests.
    w->invoke_box_clicked(0);
    // First test an invalid add_size ("3x" at opening node).
    w->invoke_add_size_requested("3x");
    return true;
  }, 20);

  // ---- 3. Invalid add_size rejected; valid add_size("100") + remove_action + filter tabs + screenshots.
  add("u9-invalid-add-check", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    st->invalid_rejected = !std::string(w->get_error_text()).empty() && w->get_total_edit_count() == 0 && !w->get_dirty();
    // Now add a valid 100% pot size at Root.
    w->invoke_add_size_requested("100");
    return true;
  }, 40);

  add("u9-add-size-check", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    // Find the newly added B55 (100% of pot 55 on S3) and also pick an original bet to remove.
    const auto b0 = w->get_line_boxes()->row_data(0);
    int added_act = -1, orig_act = -1;
    if (b0 && b0->entries) {
      for (size_t j = 0; j < b0->entries->row_count(); ++j) {
        const auto ent = b0->entries->row_data(j);
        const std::string lbl(ent->label);
        if (lbl.find("Bet 55") == 0) added_act = ent->action;
        else if (lbl.find("Bet ") == 0 && orig_act < 0) orig_act = ent->action;
      }
    }
    bool added_prov_ok = false;
    if (added_act >= 0) {
      w->invoke_action_clicked(0, added_act);
      added_prov_ok = std::string(w->get_provenance_summary()).find("Edit #1 (add size)") != std::string::npos;
    }
    const bool ok = st->invalid_rejected && std::string(w->get_error_text()).empty() && w->get_dirty() &&
                    w->get_total_edit_count() == 1 && w->get_added_edit_count() == 1 && added_act >= 0 &&
                    added_prov_ok && e->model().spot_key() != st->orig_spot_key;
    record("u9-add-size", ok,
           "invalid '3x' refused; add_size '100' at Root -> Bet 55 chip with E8b 'Edit #1 (add size)', spot_key changed");
    // Select original bet chip and remove it.
    if (orig_act >= 0) {
      w->invoke_box_clicked(0);
      w->invoke_action_clicked(0, orig_act);
      st->orig_bet_token = e->model().selected_action().token;
      w->invoke_remove_selected_requested();
    }
    return true;
  }, 40);

  add("u9-remove-line-check", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    w->invoke_filter_changed(1);
    const size_t added_rows = w->get_edit_rows()->row_count();
    w->invoke_filter_changed(2);
    const size_t removed_rows = w->get_edit_rows()->row_count();
    w->invoke_filter_changed(0);
    const size_t all_rows = w->get_edit_rows()->row_count();
    const bool ok = std::string(w->get_error_text()).empty() && e->model().current_path() == "-" &&
                    w->get_total_edit_count() == 2 && w->get_added_edit_count() == 1 &&
                    w->get_removed_edit_count() == 1 && added_rows == 1 && removed_rows == 1 && all_rows == 2 &&
                    std::string(w->get_extra_lines_text()) == "1 added, 1 removed";
    record("u9-remove-line", ok,
           "removed " + st->orig_bet_token + " at Root -> stepped back to Root, edits='" +
               std::string(w->get_extra_lines_text()) + "', filters All=2/Added=1/Removed=1");
    set_theme(false);
    return true;
  }, 40);

  add("u9-shot-edited-light", [=] {
    if (!alive() || !ewin()) return true;
    if (waited() < 2) return false;
    shot(ewin()->window(), "u9_tree_editor_edited_light.png");
    set_theme(true);
    return true;
  });

  add("u9-shot-edited-dark", [=] {
    if (!alive() || !ewin()) return true;
    if (waited() < 2) return false;
    shot(ewin()->window(), "u9_tree_editor_edited_dark.png");
    set_theme(false);
    // Test replace_sizes with seat filter (seat 1 = BB/OOP, subtree) + raise_cap, then check dependency error banner.
    ewin()->invoke_replace_sizes_requested("40, 80", "", 0, 1);
    return true;
  });

  add("u9-replace-sizes-next", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    const auto rows = w->get_edit_rows();
    bool has_seat_detail = false;
    if (rows && rows->row_count() >= 3) {
      const auto r = rows->row_data(2);
      if (r && std::string(r->detail).find("seat ") != std::string::npos) has_seat_detail = true;
    }
    // Also verify invalid raise cap goes through model and populates error_text.
    w->invoke_raise_cap_requested("abc");
    const bool bad_cap_in_model = !e->model().error_text().empty() && !w->get_can_apply();
    st->ok = has_seat_detail && bad_cap_in_model && w->get_other_edit_count() == 1;
    w->invoke_raise_cap_requested("1");
    return true;
  }, 40);

  add("u9-raise-cap-next", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    st->ok = st->ok && std::string(w->get_error_text()).empty() && w->get_other_edit_count() == 2 &&
             w->get_total_edit_count() == 4;
    // Delete edit #3 (raise_cap), then edit #2 (replace_sizes).
    w->invoke_delete_edit_requested(3);
    return true;
  }, 40);

  add("u9-delete-edit-2", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    w->invoke_delete_edit_requested(2);
    return true;
  }, 40);

  add("u9-advanced-ops-check", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    record("u9-advanced-ops",
           st->ok && std::string(w->get_error_text()).empty() && w->get_total_edit_count() == 2 &&
               w->get_other_edit_count() == 0,
           "replace_sizes (subtree, seat filter) + invalid cap rejected + raise_cap 1 added, then deleted back");
    // Now test edit-row jump + dependency-blocked deletion error banner visibility (M1) + Refresh/Revert/Clear.
    const auto b0 = w->get_line_boxes()->row_data(0);
    int b55 = -1;
    if (b0 && b0->entries) {
      for (size_t j = 0; j < b0->entries->row_count(); ++j)
        if (std::string(b0->entries->row_data(j)->label).find("Bet 55") == 0) b55 = b0->entries->row_data(j)->action;
    }
    if (b55 >= 0) w->invoke_action_clicked(0, b55);
    w->invoke_add_size_requested("a");  // edit #2 depends on edit #0 (B55)
    return true;
  }, 40);

  add("u9-dep-error-trigger", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    // Jump to edit #0 (Root) then jump back to edit #2 (B55) via edit-row click.
    w->invoke_edit_row_clicked(0);
    const bool jumped_root = e->model().current_path() == "-";
    w->invoke_edit_row_clicked(2);
    const bool jumped_b55 = e->model().current_path() == "B55";
    st->ok = jumped_root && jumped_b55 && w->get_total_edit_count() == 3;
    // Try deleting edit #0 while edit #2 depends on it -> must show error banner visibly above bottom bar.
    w->invoke_delete_edit_requested(0);
    return true;
  }, 40);

  add("u9-dep-error-check", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    if (waited() < 2) return false;
    const std::string err(w->get_error_text());
    const float by = w->get_error_banner_y();
    const float bh = w->get_error_banner_height();
    const float wh = w->get_window_height();
    const bool banner_in_view = bh > 0 && by >= 0 && (by + bh) <= wh;
    const bool err_ok = err.find("Cannot remove edit #1") != std::string::npos && !w->get_can_apply() && banner_in_view;
    st->ok = st->ok && err_ok;
    st->detail = "jump OK; dep-error banner y=" + std::to_string(int(by)) + " h=" + std::to_string(int(bh)) +
                 " win_h=" + std::to_string(int(wh)) + " can_apply=" + std::to_string(w->get_can_apply());
    set_theme(false);
    shot(w->window(), "u9_tree_editor_error_banner_light.png");
    set_theme(true);
    return true;
  }, 40);

  add("u9-dep-error-shot-dark", [=] {
    if (!alive() || !ewin()) return true;
    if (waited() < 2) return false;
    shot(ewin()->window(), "u9_tree_editor_error_banner_dark.png");
    set_theme(false);
    // Test Refresh, Clear All, and Revert, then restore the 2 edits cleanly.
    ewin()->invoke_delete_edit_requested(2);
    return true;
  });

  add("u9-refresh-and-clear", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    st->ok = st->ok && std::string(w->get_error_text()).empty() && w->get_total_edit_count() == 2;
    w->invoke_refresh_requested();
    return true;
  }, 40);

  add("u9-clear-all-step", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    st->ok = st->ok && std::string(w->get_error_text()).empty() && w->get_total_edit_count() == 2;
    w->invoke_clear_all_requested();
    return true;
  }, 40);

  add("u9-clear-all-verify", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    st->ok = st->ok && w->get_total_edit_count() == 0 && !w->get_dirty();
    // Add one edit and test Revert back to clean.
    w->invoke_box_clicked(0);
    w->invoke_add_size_requested("100");
    return true;
  }, 40);

  add("u9-revert-step", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    st->ok = st->ok && w->get_total_edit_count() == 1 && w->get_dirty();
    w->invoke_revert_requested();
    return true;
  }, 40);

  add("u9-revert-verify", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    const bool reverted = w->get_total_edit_count() == 0 && !w->get_dirty();
    record("u9-error-banner-and-controls", st->ok && reverted,
           st->detail + "; Refresh, Clear All, and Revert verified");
    // Re-add the 2 edits (add 100 + remove original bet) for Apply & Tab 1 summary verification.
    w->invoke_box_clicked(0);
    w->invoke_add_size_requested("100");
    return true;
  }, 40);

  add("u9-reapply-remove", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    const auto b0 = w->get_line_boxes()->row_data(0);
    int orig_act = -1;
    if (b0 && b0->entries) {
      for (size_t j = 0; j < b0->entries->row_count(); ++j) {
        const auto ent = b0->entries->row_data(j);
        const std::string lbl(ent->label);
        if (lbl.find("Bet ") == 0 && lbl.find("Bet 55") != 0) {
          orig_act = ent->action;
          break;
        }
      }
    }
    if (orig_act >= 0) {
      w->invoke_action_clicked(0, orig_act);
      w->invoke_remove_selected_requested();
    }
    return true;
  }, 40);

  add("u9-invoke-apply", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || e->model().busy()) return false;
    w->invoke_apply_requested();
    return true;
  }, 40);

  // ---- 4. Verify Apply updated document tree.edits, Tab 1 Extra lines summary row, and Undo.
  add("u9-apply-check", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    auto* e = editor();
    const auto& ts = st->doc->window()->global<TreeState>();
    const json j = json::parse(st->doc->workspace()->document().doc().spot_json, nullptr, false);
    const bool json_ok = j.is_object() && j.contains("tree") && j["tree"].contains("edits") &&
                         j["tree"]["edits"].is_array() && j["tree"]["edits"].size() == 2 &&
                         j["tree"]["edits"][0].value("op", "") == "add_size" &&
                         j["tree"]["edits"][1].value("op", "") == "remove_action";
    const std::string extra(ts.get_extra_lines_text());
    const std::string undo_title = st->doc->menus().title("edit.undo");
    record("u9-apply-and-summary",
           (!e || !e->visible()) && json_ok && extra == "1 added, 1 removed" && ts.get_has_extra_lines() &&
               undo_title == "Undo Edit Tree Lines",
           "Apply closed editor, wrote 2 tree.edits to spot JSON, Tab 1 Extra lines='" + extra +
               "', Edit ▸ '" + undo_title + "'");
    set_theme(false);
    // Scroll Tab 1's parameters column so Preview Tree and Extra lines: 1 added, 1 removed Edit… are in view.
    const auto ed = tree_probe_rect(ts, tree_slot::kEditor);
    const auto ex = tree_probe_rect(ts, tree_slot::kExtraEdit);
    if (ed.h > 0 && ex.y > 0 && ex.y + ex.h + 16 > ed.y + ed.h) {
      const float dy = (ed.y + ed.h) - (ex.y + ex.h + 24);
      const slint::LogicalPosition p(slint::Point<float>{ed.cx(), ed.y + ed.h * 0.5f});
      st->doc->window()->window().dispatch_pointer_move_event(p);
      st->doc->window()->window().dispatch_pointer_scroll_event(p, 0, dy);
      st->doc->window()->window().dispatch_pointer_exit_event();
    }
    return true;
  }, 20);

  add("u9-shot-tab1-light", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot(st->doc->window()->window(), "u9_tab1_extra_lines_light.png");
    set_theme(true);
    return true;
  });

  add("u9-shot-tab1-dark", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot(st->doc->window()->window(), "u9_tab1_extra_lines_dark.png");
    set_theme(st->was_dark);
    // Reopen via Tab 1's Extra lines ▸ Edit… link (pointer click when visible, else command) to confirm saved edits load cleanly.
    const auto& ts = st->doc->window()->global<TreeState>();
    const auto ed = tree_probe_rect(ts, tree_slot::kEditor);
    const auto ex = tree_probe_rect(ts, tree_slot::kExtraEdit);
    if (ex.w > 0 && ex.cy() > ed.y && ex.cy() < ed.y + ed.h) {
      click(st->doc->window()->window(), ex.cx(), ex.cy());
    } else {
      st->doc->command("tree.editor");
    }
    return true;
  });

  add("u9-reopen-escape", [=] {
    if (!alive()) return true;
    auto* e = editor();
    auto* w = ewin();
    if (!e || !w || !e->visible() || e->model().busy()) return false;
    st->ok = w->get_total_edit_count() == 2 && !w->get_dirty() &&
             std::string(w->get_extra_lines_text()) == "1 added, 1 removed";
    press(w->window(), u8(kc::Escape));
    return true;
  }, 40);

  add("u9-undo-and-close", [=] {
    if (!alive()) return true;
    auto* e = editor();
    if (e && e->visible() && waited() < 3) return false;
    const bool escaped = !e || !e->visible();
    st->doc->command("edit.undo");
    const auto& ts = st->doc->window()->global<TreeState>();
    const bool undone = std::string(ts.get_extra_lines_text()) == "No extra lines" && !ts.get_has_extra_lines();
    record("u9-escape-and-undo", st->ok && escaped && undone,
           "reopened with 2 saved edits (clean), Escape closed window, Undo reverted Tab 1 to 'No extra lines'");
    st->doc->close_now();
    return true;
  }, 20);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1200, "u9", add_u9_steps);

}  // namespace isolver
