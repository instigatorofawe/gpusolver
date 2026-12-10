// A step set of the S1 shell gate (gate_core.hpp), registered in key order (gate_steps.hpp).
#include "gate_core.hpp"

namespace isolver::gate_core {

// S2 U4b: the browser's content views (gate_u4b.cpp).
void Gate::steps_u4b() {
  // ---- S2 U4b, L2: the browser's content views (ui/browser/views.slint, browser_views.cpp) ---------------
  // Driven through pointer and key events on the window: the data buttons (a seat's EV, a seat's Range, the
  // strategy view), the node info box's Refresh, the right column's tabs, the cell context menu (a real right
  // click on Linux) and the Okabe-Ito preset through the Settings window. Controls are found through their
  // ViewsBridge probes (browser_views.hpp views_slot). Units and Show Folded Hands have no on-screen control
  // since L2: they run through their commands (View menu, Space).
  add("u4b-view-column", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s) return false;
    A->window()->invoke_focus_browser();
    u4b_row = 0;
    for (size_t r = 0; r < s->node().seats.size(); ++r)
      if (s->node().seats[r].index == s->node().header.actor) u4b_row = int(r);
    const auto p = probe(views_slot::kSeat0 + views_slot::kSeatButtons * u4b_row + 2);  // the acting seat's EV
    events.clear();
    click(win(A), p.cx(), p.cy());
    return true;
  });
  add("u4b-view-column-check", [this] {
    if (A->browser().loading() || waited < 2) return false;
    const auto& v = vb();
    const auto row = v.get_data_seats()->row_data(size_t(u4b_row));
    const auto ev = row ? row->buttons->row_data(2) : std::nullopt;
    const bool mode = saw_prefix("command:view.data:ev:") && A->browser().view().mode == gs::app::ViewMode::kEv &&
                      ev && ev->checked && v.get_show_heat();
    // Value views colour the whole in-range cell with its heat colour (not the darkened backdrop).
    int checked = 0, wrong = 0;
    if (const auto px = grab(win(A))) {
      const float sc = win(A).scale_factor();
      const auto gr = v.get_geometry().grid;
      const int n = v.get_grid_columns();
      const auto cells = v.get_grid_cells();
      const float cw = gr.width / float(n), ch = gr.height / float((int(cells->row_count()) + n - 1) / n);
      for (int k = 0; k < int(cells->row_count()); ++k) {
        const auto c = cells->row_data(size_t(k));
        if (!c || c->state != 0) continue;
        const int x = int((gr.x + (k % n + 0.85f) * cw) * sc), y = int((gr.y + (k / n + 0.45f) * ch) * sc);
        if (x < 0 || y < 0 || x >= px->width || y >= px->height) continue;
        const size_t i = (size_t(y) * size_t(px->width) + size_t(x)) * 4;
        ++checked;
        wrong += std::abs(px->rgba[i] - c->background.red()) + std::abs(px->rgba[i + 1] - c->background.green()) +
                     std::abs(px->rgba[i + 2] - c->background.blue()) >
                 30;
      }
    }
    record("u4b-view-column", mode && checked > 20 && wrong == 0,
           "click on the acting seat's EV data button -> view.data:ev, the button checked, the heat legend shown; " +
               std::to_string(checked) + " in-range cells sampled in full heat colour, " + std::to_string(wrong) +
               " wrong");
    shot(win(A), "u4b_ev_view.png");
    // The click handed the keyboard back to the browser: a bare Space cycles the units (D14).
    events.clear();
    press(win(A), u8(kc::Space));
    return true;
  });
  add("u4b-units", [this] {
    if (A->browser().loading() || waited < 1) return false;
    const auto& v = vb();
    u4b_ok = saw("command:view.units") && A->browser().view().units == gs::app::Units::kPotPercent &&
             std::string(v.get_node_ev_header()) == "EV (% pot)";
    events.clear();
    A->command("view.units.chips");  // View ▸ Units ▸ Chips (the on-screen segment went with L2)
    return true;
  });
  add("u4b-units-check", [this] {
    if (A->browser().loading() || waited < 1) return false;
    record("u4b-units", u4b_ok && saw("command:view.units.chips") && A->browser().view().units == gs::app::Units::kChips &&
                            std::string(vb().get_node_ev_header()) != "EV (% pot)",
           "Space in the browser -> view.units (% pot, values header 'EV (% pot)'); View ▸ Units ▸ Chips -> chips");
    const auto* s = A->browser().snapshot();
    u4b_other = 1;
    for (size_t r = 0; s && r < s->node().seats.size(); ++r)
      if (s->node().seats[r].index != s->node().header.actor) u4b_other = int(r);
    const auto p = probe(views_slot::kSeat0 + views_slot::kSeatButtons * u4b_other);  // the other seat's Range
    events.clear();
    click(win(A), p.cx(), p.cy());
    return true;
  });
  add("u4b-grid-player", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || waited < 1) return false;
    const auto& v = vb();
    const int seat_index = s->node().seats[size_t(u4b_other)].index;
    const auto row = v.get_data_seats()->row_data(size_t(u4b_other));
    const auto range = row ? row->buttons->row_data(0) : std::nullopt;
    const auto seat = v.get_node_seats()->row_data(size_t(u4b_other));
    const std::string name = s->node().seats[size_t(u4b_other)].role;
    record("u4b-grid-player",
           saw("command:view.data:range:" + std::to_string(seat_index)) && range && range->checked &&
               A->browser().view().mode == gs::app::ViewMode::kRange && s->grid.seat == seat_index && seat &&
               seat->shown && std::string(v.get_heading()).find(name) == 0 &&
               v.get_actions()->row_count() == s->node().header.actions.size(),
           "click on " + name + "'s Range data button -> view.data:range, the grid shows seat " +
               std::to_string(seat_index) + " ('" + std::string(v.get_heading()).substr(0, 40) +
               "'), the values table marks it, the action boxes keep the actor's " +
               std::to_string(v.get_actions()->row_count()) + " actions");
    shot(win(A), "u4b_range_view.png");
    const auto p = probe(views_slot::kStrategy0);  // Strategy: back to the actor
    click(win(A), p.cx(), p.cy());
    events.clear();
    const auto r = probe(views_slot::kRefresh);
    click(win(A), r.cx(), r.cy());
    return true;
  });
  add("u4b-refresh", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || waited < 2) return false;
    const auto& v = vb();
    const std::string note(v.get_node_values_note());
    record("u4b-strategy-button", A->browser().view().mode == gs::app::ViewMode::kStrategy && A->browser().view().grid.kind == gs::app::GridSelection::Kind::kActor &&
                                      v.get_data_strategy()->row_data(0)->checked,
           "click on Strategy -> the strategy view of the acting seat, the button checked");
    record("u4b-refresh", saw("command:nav.refresh") && note == "values @ it " + std::to_string(s->node().iteration) &&
                              v.get_node_values_state() == int(gs::app::ValuesState::kCurrent) && v.get_refresh_enabled(),
           "click on the node info box's Refresh -> nav.refresh -> '" + note + "'");
    A->browser().go_to(u4b_folded_path);
    return true;
  });
  add("u4b-folded", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || s->node().header.path != u4b_folded_path) return false;
    events.clear();
    A->command("view.folded_hands");  // View ▸ Show Folded Hands (the checkbox went with L2)
    return true;
  });
  add("u4b-folded-check", [this] {
    if (A->browser().loading() || waited < 1) return false;
    const auto& v = vb();
    const auto* s = A->browser().snapshot();
    const size_t outlined = v.get_grid_outlined()->row_count();
    // The overlay is the app core's folded_classes of the grid's seat against the spot's starting range.
    const int seat = s->grid.seat;
    const auto init = gs::app::initial_weights(A->browser().source()->spot_json(), s->node().seats);
    const auto want = seat >= 0 && size_t(seat) < init.size() ? gs::app::folded_classes(s->node(), seat, init[size_t(seat)])
                                                              : std::vector<int>{};
    const bool on = saw("command:view.folded_hands") && app.settings().data.show_folded_hands;
    // The stub engine's strategies are never pure, so its lines fold no class completely: the outline count
    // is then 0 (the drawing of outlined cells is checked by the component testbed, --gallery).
    record("u4b-folded-hands", on && outlined == want.size() && A->views().folded() == want,
           "View ▸ Show Folded Hands at " + u4b_folded_path + " -> the setting on, " + std::to_string(outlined) +
               " classes outlined = the app core's folded_classes of the grid's seat" +
               (want.empty() ? " (none: the stub engine never folds a class completely)" : ""));
    shot(win(A), "u4b_folded_hands.png");
    A->command("view.folded_hands");  // off again
    A->command("nav.root");
    return true;
  });
  add("u4b-dock", [this] {
    if (A->browser().loading() || waited < 1) return false;
    const auto& v = vb();
    u4b_ok = !app.settings().data.show_folded_hands && v.get_grid_outlined()->row_count() == 0;
    events.clear();
    const auto re = probe(views_slot::kTab0 + gs::app::kDockRangeExplorerTab);
    click(win(A), re.cx(), re.cy());
    u4b_ok = u4b_ok && saw("dock-tab:0") && v.get_dock_tab() == gs::app::kDockRangeExplorerTab;
    shot(win(A), "l2_range_explorer.png");
    const auto co = probe(views_slot::kTab0 + gs::app::kDockCombosTab);
    click(win(A), co.cx(), co.cy());
    u4b_ok = u4b_ok && saw("dock-tab:1") && v.get_dock_tab() == gs::app::kDockCombosTab;
    A->command("solver.show_log");  // the log lives on the tree-building tab since L2
    return true;
  });
  add("u4b-dock-check", [this] {
    if (waited < 1) return false;
    const auto& w = *A->window();
    const bool tree = A->tab() == gs::app::Tab::kTree && w.get_log_height() > 60 && w.get_log_lines()->row_count() > 5;
    record("u4b-dock", u4b_ok && tree,
           "Folded hands off again; right column: Range Explorer, then Combos; Solver ▸ Show Log -> the tree "
           "tab's log, " + std::to_string(w.get_log_lines()->row_count()) + " lines in " +
               std::to_string(int(w.get_log_height())) + " px");
    A->command("view.tab.browser");
    return true;
  });
  add("u4b-cell-menu-hover", [this] {
    if (waited < 2) return false;
    // Cell context menu: hover AJs (the menu is for the cell under the pointer).
    const auto gr = vb().get_geometry().grid;
    win(A).dispatch_pointer_move_event(
        slint::LogicalPosition(slint::Point<float>{gr.x + 3.5f * gr.width / 13, gr.y + 0.5f * gr.height / 13}));
    saved_clipboard = std::string(A->window()->invoke_paste_from_clipboard());
    return true;
  });
  add("u4b-cell-menu", [this] {
    if (waited < 1) return false;
    const auto& v = vb();
    const auto first = v.get_menu_copy()->row_data(0);
    const auto later_menu = v.get_menu_later();
    const bool has_lock = later_menu->row_count() == 2 &&
                          std::string(later_menu->row_data(0)->id) == "cell.range_explorer" &&
                          std::string(later_menu->row_data(1)->id) == "cell.lock";
    u4b_ok = A->views().context_cell() == gs::app::class_at(0, 3) && first &&
             std::string(first->title) == "Copy Range of AJs (range text)" && first->enabled && has_lock;
    events.clear();
#ifndef __APPLE__
    const auto gr = v.get_geometry().grid;
    u4b_menu_x = gr.x + 3.5f * gr.width / 13;
    u4b_menu_y = gr.y + 0.5f * gr.height / 13;
    click(win(A), u4b_menu_x, u4b_menu_y, slint::PointerEventButton::Right);
#else
    info("u4b-cell-menu", "macOS: the cell menu is a native NSMenu popup (modal tracking loop); its item runs "
                          "through the bridge here, the real right click is checked on Linux");
    v.invoke_cell_menu("cell.copy_range");
#endif
    return true;
  });
#ifndef __APPLE__
  add("u4b-cell-menu-open", [this] {
    if (waited < 1) return false;
    shot(win(A), "u4b_cell_menu.png");
    click(win(A), u4b_menu_x + 30, u4b_menu_y + 14);  // the first item: Copy Range of AJs (range text)
    return true;
  });
#endif
  add("u4b-cell-menu-check", [this] {
    if (waited < 1) return false;
    const auto* s = A->browser().snapshot();
    const std::string got(A->window()->invoke_paste_from_clipboard());
    const std::string want =
        s ? gs::app::class_range_text(s->node(), s->grid.seat, {gs::app::class_at(0, 3)}) : std::string();
    record("u4b-cell-menu", u4b_ok && saw("cell-menu:cell.copy_range:" + std::to_string(gs::app::class_at(0, 3))) &&
                                !want.empty() && got == want,
#ifdef __APPLE__
           "hover AJs -> the menu reads 'Copy Range of AJs (range text)'; its item -> clipboard '" + got.substr(0, 60) + "'");
#else
           "hover AJs, right click -> menu -> 'Copy Range of AJs (range text)' -> clipboard '" + got.substr(0, 60) + "'");
#endif
    // Pin from the menu, then unpin (the pointer back on AJs: the menu item's click may have hovered another
    // cell after the popup closed).
    {
      const auto gr = vb().get_geometry().grid;
      win(A).dispatch_pointer_move_event(
          slint::LogicalPosition(slint::Point<float>{gr.x + 3.5f * gr.width / 13, gr.y + 0.5f * gr.height / 13}));
    }
    vb().invoke_cell_menu("cell.pin");
    const bool pinned = A->interaction().pinned == gs::app::class_at(0, 3);
    vb().invoke_cell_menu("cell.pin");
    record("u4b-cell-menu-pin", pinned && A->interaction().pinned == -1, "cell menu Pin AJs / Unpin AJs");
    A->window()->invoke_copy_to_clipboard(slint::SharedString(saved_clipboard));
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{5, 400}));
    app.show_settings(0);
    return true;
  });
  add("u4b-palette", [this] {
    auto* s = app.settings_window();
    if (!s) return false;
    u4b_palette_before = (*s)->get_palette_index();
    (*s)->set_palette_index(1);
    (*s)->invoke_apply();
    return true;
  });
  add("u4b-palette-check", [this] {
    if (A->browser().loading() || waited < 1) return false;
    const auto& v = vb();
    std::string check;
    for (size_t i = 0; i < v.get_actions()->row_count(); ++i)
      if (const auto c = v.get_actions()->row_data(i); c && std::string(c->label) == "Check")
        check = gs::app::Rgb{c->color.red() / 255.0, c->color.green() / 255.0, c->color.blue() / 255.0}.hex();
    int okabe = 0;
    for (size_t i = 0; i < v.get_grid_bands()->row_count(); ++i) {
      const auto b = v.get_grid_bands()->row_data(i);
      okabe += b && b->color.red() == 0x00 && b->color.green() == 0x9E && b->color.blue() == 0x73;
    }
    record("u4b-palette", app.settings().appearance.palette == gs::app::PalettePreset::kColourBlind &&
                              check == "#009E73" && okabe > 10,
           "Settings ▸ Appearance ▸ Colour-blind (Okabe-Ito) -> Check chip " + check + ", " + std::to_string(okabe) +
               " grid bands in #009E73 (gui.md §2.13)");
    shot(win(A), "u4b_okabe_ito.png");
    if (auto* s = app.settings_window()) {
      (*s)->set_palette_index(u4b_palette_before);  // back to the default (Warm since L2)
      (*s)->invoke_apply();
      (*s)->hide();
    }
    return true;
  });
  // ---- end S2 U4b ----------------------------------------------------------------------------------------
}
const GateStepRegistration kGateSteps_u4b(300, "u4b", [](const GateHooks& h) { h.gate->steps_u4b(); });

}  // namespace isolver::gate_core
