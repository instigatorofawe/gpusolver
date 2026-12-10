// A step set of the S1 shell gate (gate_core.hpp), registered in key order (gate_steps.hpp).
#include "gate_core.hpp"

namespace isolver::gate_core {

// S1: the shell (tabs, menus, keys, text focus, components, clipboard, tooltip) with L1's tab strip, status bar
// and chrome in both themes (gate_s1.cpp).
void Gate::steps_s1() {
  add("solve-finished", [this] {
    if (A->solving()) return false;
    record("document-window",
           win(A).is_visible() && std::string(A->window()->get_window_title()) == "S3_QsJh2h",
           "one DocumentWindow per document; title '" + std::string(A->window()->get_window_title()) +
               "', state " + std::string(gs::app::state_name(A->job().state())) + ", iteration " +
               std::to_string(A->job().progress().iteration));
    record("go-stop-jobmodel", A->job().progress().iteration > 0 && saw("command:solver.go"),
           "Build -> Ready -> Go (autostart through the menu command path) -> " +
               std::string(gs::app::state_name(A->job().state())));
    return true;
  }, 200);
  add("tree-tab", [this] {
    record("tree-tab",
           A->tab() == Tab::kTree && A->window()->get_stats_rows()->row_count() >= 4 &&
               std::string(A->window()->get_board_text()) == "QsJh2h",
           "spot opens on the tree-building tab (Postflop Tree Building and Calculations): board " +
               std::string(A->window()->get_board_text()) + ", " +
               std::to_string(A->window()->get_stats_rows()->row_count()) + " stats rows, sparkline '" +
               std::string(A->window()->get_calc_spark().description) + "'");
    {
      auto& w = *A->window();
      const float y = w.get_log_scroll_y(), h = w.get_log_content_height(), v = w.get_log_visible_height();
      record("log-pane", w.get_log_lines()->row_count() > 5 && h > v && std::abs(y - (v - h)) < 1.5f,
             std::to_string(w.get_log_lines()->row_count()) + " job log lines in the tab's log, scrolled to the "
                 "newest (offset " + std::to_string(int(y)) + " of " + std::to_string(int(v - h)) + ")");
      // L3 + L1: the log lives in the tab's right column (since L2 the window has no other log pane).
      const float width = float(win(A).size().width) / win(A).scale_factor();
      record("log-pane-place",
             w.get_log_x() > 0.6f * width && w.get_log_height() >= 100.0f &&
                 w.get_log_y() + w.get_log_height() <= w.get_status_y() + 0.5f,
             "tab log at x " + std::to_string(int(w.get_log_x())) + " of " + std::to_string(int(width)) + ", " +
                 std::to_string(int(w.get_log_height())) + " px high, above the status bar");
    }
    shot(win(A), "s1_tree_tab.png");
    events.clear();
    chord(win(A), *find_shell_command("view.tab.browser")->shortcut.key.data() ? find_shell_command("view.tab.browser")->shortcut : gs::app::Shortcut{});
    return true;
  });
  add("tab-shortcut", [this] {
    record("tab-shortcut-1", saw("command:view.tab.browser") && A->tab() == Tab::kBrowser &&
                                 A->window()->get_tab() == 1,
           "Ctrl/⌘+1 through the window's key path -> MenuItem 'Browser' -> the Browser (the strip's first tab)");
    shot(win(A), "s1_browser_tab.png");
    events.clear();
    chord(win(A), find_shell_command("view.tab.tree")->shortcut);
    return true;
  });
  add("tab-shortcut-2", [this] {
    record("tab-shortcut-2", saw("command:view.tab.tree") && A->tab() == Tab::kTree,
           "Ctrl/⌘+2 -> Postflop Tree Building and Calculations (the strip's second tab)");
    A->command("view.tab.browser");
    return true;
  });
  // L1: the tab strip (a model of tabs, Browser first): a pointer click on the inactive and then on the active
  // tab, then ⌘1; the highlight follows the window's tab whichever way it changed.
  add("tab-buttons", [this] {
    const auto g = A->tab_geometry(Tab::kTree);
    if (!g) return false;  // the strip has not reported its layout yet
    events.clear();
    click(win(A), g->x + g->width / 2, g->y + g->height / 2);
    return true;
  });
  add("tab-buttons-again", [this] {
    const auto g = A->tab_geometry(Tab::kTree);
    click(win(A), g->x + g->width / 2, g->y + g->height / 2);  // the active tab
    return true;
  });
  add("tab-buttons-chord", [this] {
    tab_clicks_ok = saw("command:view.tab.tree") && A->tab() == Tab::kTree && strip_active() == "view.tab.tree";
    tab_clicks_detail = "after two clicks on 'Postflop Tree Building and Calculations': tab " +
                        std::string(A->tab() == Tab::kTree ? "tree" : "browser") + ", highlighted " + strip_active();
    chord(win(A), find_shell_command("view.tab.browser")->shortcut);
    return true;
  });
  add("tab-buttons-check", [this] {
    auto& w = *A->window();
    const auto tabs = w.get_tabs();
    std::string order;
    for (size_t i = 0; i < tabs->row_count(); ++i) order += (i ? " | " : "") + std::string(tabs->row_data(i)->title);
    record("tab-buttons", tab_clicks_ok && A->tab() == Tab::kBrowser && strip_active() == "view.tab.browser" &&
                              order == "Browser | Postflop Tree Building and Calculations",
           "tab strip '" + order + "'; " + tab_clicks_detail + "; then ⌘/Ctrl+1 -> highlight moves to 'Browser'");
    events.clear();
    A->command("solver.perf.max");  // Solver ▸ Performance ▸ Max
    return true;
  });
  // L1: no toolbar; the profile is Solver ▸ Performance (and the status bar's profile link, the same model).
  add("perf-profile", [this] {
    auto& w = *A->window();
    const bool picked = saw("command:solver.perf.max") && std::string(w.get_perf_shown()) == "Max" &&
                        perf_checked() == "Max";
    A->command("solver.perf.balanced");
    record("perf-profile", picked && std::string(w.get_perf_shown()) == "Balanced" && perf_checked() == "Balanced",
           "Solver ▸ Performance ▸ Max -> status bar shows 'Max' (radio item checked); then Balanced -> '" +
               std::string(w.get_perf_shown()) + "', checked '" + perf_checked() + "'");
    return true;
  });
#ifndef __APPLE__
  // L1: the status bar's profile link opens Solver ▸ Performance as a Slint popup, kept inside the window
  // (it opens at the link, at the window's bottom edge); a click on its Max item picks the profile.
  // The pointer goes onto the link first, so hover changes elsewhere (the tab strip) are not part of the diff.
  add("perf-popup", [this] {
    auto& w = *A->window();
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{
        w.get_profile_x() + w.get_profile_width() / 2, w.get_profile_y() + w.get_profile_height() / 2}));
    return true;
  });
  add("perf-popup-click", [this] {
    if (waited < 2) return false;
    auto& w = *A->window();
    events.clear();
    before = grab(win(A));
    click(win(A), w.get_profile_x() + w.get_profile_width() / 2, w.get_profile_y() + w.get_profile_height() / 2);
    return true;
  });
  add("perf-popup-open", [this] {
    if (waited < 2) return false;
    const auto after = grab(win(A));
    shot(win(A), "l1_perf_popup.png");
    // Only the area around the link counts (the popup opens there; the snapshot is the window, so whatever
    // shows in it is inside the window).
    const int top = int((A->window()->get_status_y() - 200) * win(A).scale_factor());
    perf_popup = before && after ? differing_box(*before, *after, top) : PxBox{};
    const auto items = A->window()->get_sub_perf();
    int max_row = -1;
    for (size_t i = 0; i < items->row_count(); ++i)
      if (std::string(items->row_data(i)->title) == "Max") max_row = int(i);
    if (perf_popup.y1 - perf_popup.y0 > 30 && max_row >= 0) {  // the rows split the popup evenly enough
      const float sc = win(A).scale_factor(), h = float(perf_popup.y1 - perf_popup.y0) / float(items->row_count());
      click(win(A), (perf_popup.x0 + perf_popup.x1) / 2.0f / sc, (perf_popup.y0 + (max_row + 0.5f) * h) / sc);
    }
    return true;
  });
  add("perf-popup-check", [this] {
    if (waited < 2) return false;
    auto& w = *A->window();
    const float sc = win(A).scale_factor();
    const bool shown = perf_popup.y1 - perf_popup.y0 > 30;
    const bool picked = saw("command:solver.perf.max") && std::string(w.get_perf_shown()) == "Max" && perf_checked() == "Max";
    record("perf-popup", shown && picked,
           "click on the status bar's profile -> popup at x " + std::to_string(int(perf_popup.x0 / sc)) + "-" +
               std::to_string(int(perf_popup.x1 / sc)) + ", y " + std::to_string(int(perf_popup.y0 / sc)) + "-" +
               std::to_string(int(perf_popup.y1 / sc)) + " inside the window (l1_perf_popup.png); click on Max -> "
               "status bar '" + std::string(w.get_perf_shown()) + "', checked '" + perf_checked() + "'");
    A->command("solver.perf.balanced");
    return true;
  });
#else
  add("perf-popup", [this] {
    info("perf-popup", "macOS: the profile link opens a native NSMenu popup (AppKit keeps it on the screen), whose "
                       "modal tracking loop the gate cannot drive; checked on Linux; the same menu model as "
                       "Solver ▸ Performance (perf-profile)");
    return true;
  });
#endif
  // L1: the status bar (Connected: engine, threads, profile | messages | readout, sparkline, Go / Stop).
  add("status-bar", [this] {
    auto& w = *A->window();
    const std::string conn(w.get_connection_text()), readout(w.get_readout_text());
    const bool conn_ok = conn.starts_with("Connected: ") && conn.find(" threads,") != std::string::npos;
    const bool readout_ok = readout.starts_with("it ") && readout.find(" · ") != std::string::npos &&
                            readout.find("% pot") != std::string::npos;
    // The tab strip is the first row of the window's content: nothing, in particular no toolbar (28 px and
    // more), comes between the title or menu bar and it. macOS: the menu bar is outside the window, the strip
    // is at y 0. Linux: it sits under Slint's in-window menu bar (about 40 px).
    const float strip_y = w.get_tab_strip_y();
#ifdef __APPLE__
    const bool strip_top = strip_y < 1;
#else
    const bool strip_top = strip_y < 45;
#endif
    const bool geometry_ok = w.get_go_y() > w.get_status_y() - 1 && w.get_go_width() > 10 &&
                             w.get_stop_x() > w.get_go_x() && strip_top && w.get_tab_strip_height() > 15;
    record("status-bar", conn_ok && readout_ok && geometry_ok,
           "left '" + conn + " " + std::string(w.get_perf_shown()) + "', right '" + readout +
               "' with Go / Stop in the bar; tab strip at y " + std::to_string(static_cast<int>(strip_y)) +
               " (no toolbar)");
    return true;
  });
  add("menus", [this] {
    const auto items = A->menus().items();
    int enabled = 0, bad = 0;
    std::string bad_ids;
    for (const auto& [id, en] : items) {
      enabled += en;
      const auto c = find_shell_command(id);
      if (c && !c->available()) {
        ++bad;
        bad_ids += " hidden:" + id;
      }
      if (A->menus().title(id).find("v0.") != std::string::npos) {
        ++bad;
        bad_ids += " version:" + id;
      }
    }
    record("menu-items", bad == 0 && enabled >= 30 && items.size() >= 60,
           std::to_string(items.size()) + " visible catalog items, " + std::to_string(enabled) +
               " enabled; unbuilt features hidden (no v0.2/v0.3 items)" +
               (bad ? "; WRONG:" + bad_ids : ""));
    const auto dups = merged_duplicate_shortcuts();
    const auto unplaced = unplaced_core_commands();
    std::string d;
    for (const auto& [a, b] : dups) d += " " + a + "=" + b;
    for (const auto& u : unplaced) d += " unplaced:" + u;
    record("menu-catalog", dups.empty() && unplaced.empty(),
           "merged catalog (core + shell): no duplicate shortcuts (system ⌘H / ⌥⌘H included), every core command "
           "placed" + d);
    record("save-solution-enabled", A->menus().enabled("file.save_solution"),
           "File ▸ Save Solution... is enabled after the solve (JobModel::save_solution in the app core)");
    return true;
  });
  add("slint-menu-keys", [this] {
    // Every menu shortcut through the window's key path in dry-run mode: enabled items fire their command,
    // disabled ones do not.
    A->window()->invoke_focus_browser();
    app.dry_run = true;
    events.clear();
    expected_keys.clear();
    for (const auto& c : all_commands()) {
      if (c.shortcut.empty() || c.bare_key) continue;
      const bool app_item = c.menu == ShellMenu::kApp;
      expected_keys.emplace_back(c.id, app_item || A->menus().enabled(c.id));
      chord(win(A), c.shortcut);
    }
    return true;
  });
  add("slint-menu-keys-check", [this] {
    int ok = 0;
    std::string bad;
    for (const auto& [id, fire] : expected_keys) {
      const bool fired = saw("command:" + id);
      if (fired == fire)
        ++ok;
      else
        bad += " " + id + (fire ? "(missed)" : "(fired while disabled)");
    }
    record("menu-shortcuts", ok == int(expected_keys.size()),
           std::to_string(ok) + "/" + std::to_string(expected_keys.size()) +
               " menu shortcuts behave (enabled fire, disabled do not), dispatched as key events to the window" + bad);
#ifdef __APPLE__
    // The native NSMenu: the AppKit path of a real key press (performKeyEquivalent: on the main menu).
    activate_app();
    events.clear();
    native_unsupported = 0;
    for (const auto& c : all_commands()) {
      if (c.shortcut.empty() || c.bare_key) continue;
      const int r = native_menu_key_equivalent(c.shortcut.key, c.shortcut.primary, c.shortcut.shift, c.shortcut.alt,
                                               c.shortcut.control);
      native_result[c.id] = r;
      if (r < 0) ++native_unsupported;
    }
#endif
    return true;
  });
#ifdef __APPLE__
  add("native-menu-keys", [this] {
    if (waited < 2) return false;  // muda delivers menu activations through the event loop
    int ok = 0;
    std::string bad;
    for (const auto& [id, fire] : expected_keys) {
      const bool fired = saw("command:" + id);
      if (fired == fire)
        ++ok;
      else
        bad += " " + id + (fire ? "(missed: " : "(fired while disabled: ") +
               native_menu_item_info(A->menus().title(id)) + " handled=" + std::to_string(native_result[id]) + ")";
    }
    std::string titles;
    for (const auto& t : native_menu_titles()) titles += (titles.empty() ? "" : ", ") + t;
    record("native-menu-keys", ok == int(expected_keys.size()) && native_unsupported == 0,
           std::to_string(ok) + "/" + std::to_string(expected_keys.size()) +
               " key equivalents of the native NSMenu: Quartz key-down events (CGEventCreateKeyboardEvent, current "
               "layout) offered to [NSApp.mainMenu performKeyEquivalent:], AppKit's path for a real key press; not "
               "posted through the HID system" + bad);
    info("native-menu", "menu bar: " + titles);
    {  // L1 (gui.md §2.12 "Menu order"): the familiar menu order, with macOS's Edit and Window (Favorites hidden until U5).
      std::string order;
      const auto all = native_menu_titles();
      for (size_t i = 1; i < all.size(); ++i) order += (order.empty() ? "" : ", ") + all[i];
      const std::string want = gs::app::feature_available(gs::app::Feature::kFavorites)
                                   ? "File, Edit, Favorites, View, Navigate, Tree, Solver, Analysis, Window, Help"
                                   : "File, Edit, View, Navigate, Tree, Solver, Analysis, Window, Help";
      record("menu-order", order == want, "native menu bar after the app menu: " + order);
    }
    // Clicks on the native items (the mouse path): every enabled item with a unique title.
    events.clear();
    expected_clicks.clear();
    std::map<std::string, int> count;
    for (const auto& [id, en] : A->menus().items()) ++count[A->menus().title(id)];
    for (const auto& [id, en] : A->menus().items()) {
      if (!en || count[A->menus().title(id)] != 1) continue;
      if (id == "window.minimize" || id == "window.zoom" || id == "view.fullscreen") continue;  // dry run anyway
      if (native_menu_activate(A->menus().title(id)) == 1) expected_clicks.push_back(id);
    }
    return true;
  }, 20);
  add("native-menu-click", [this] {
    if (waited < 2) return false;
    int ok = 0;
    std::string bad;
    for (const auto& id : expected_clicks) {
      if (saw("command:" + id))
        ++ok;
      else
        bad += " " + id;
    }
    record("native-menu-click", ok == int(expected_clicks.size()) && ok > 20,
           std::to_string(ok) + "/" + std::to_string(expected_clicks.size()) +
               " enabled native NSMenu items, activated as a click does (performActionForItemAtIndex:), run "
               "their own command" + (bad.empty() ? "" : "; wrong:" + bad));
    app.dry_run = false;
    return true;
  }, 20);
#else
  add("native-menu-keys", [this] {
    app.dry_run = false;
    info("native-menu", "Linux: the menu bar is drawn by Slint inside the window (in the screenshots)");
    return true;
  });
#endif
  // UIHIDE: hidden items are absent from menus and their shortcuts / commands are inert (no version status line).
  add("uihide-hidden-inert", [this] {
    A->window()->invoke_focus_browser();
    const std::string status_before(A->window()->get_status_message());
    std::string bad;
    int checked = 0;
    for (const auto& c : all_commands()) {
      if (c.available()) continue;
      ++checked;
      if (!A->menus().title(c.id).empty()) bad += " in-menu:" + c.id;
      events.clear();
      if (!c.shortcut.empty() && !c.bare_key) chord(win(A), c.shortcut);
      if (saw("command:" + c.id)) bad += " key-fired:" + c.id;
    }
    A->command("file.new_from_template");
    A->command("view.data:blockers:0");
    A->command("analysis.console");
    A->command("window.job_queue");
    const std::string status_after(A->window()->get_status_message());
    if (status_after != status_before) bad += " status:'" + status_after + "'";
    auto has_version_text = [](std::string s) {
      for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
      return s.find("v0.") != std::string::npos || s.find("later") != std::string::npos ||
             s.find("coming in") != std::string::npos || s.find("arrives in") != std::string::npos;
    };
    A->command("help.help");
    const std::string help_status(A->window()->get_status_message());
    if (help_status.empty() || has_version_text(help_status)) bad += " help-status:'" + help_status + "'";
#ifdef __APPLE__
    for (const char* title : {"Solve Subtree from Here...", "Round Strategies...", "Console", "Job Queue",
                              "Grid Player", "Cycle Grid Player", "New from Template..."})
      if (!native_menu_item_info(title).empty()) bad += std::string(" native:") + title;
#endif
    record("uihide-hidden-inert", bad.empty() && checked >= 5,
           std::to_string(checked) + " hidden commands absent from menus, shortcuts and commands inert (status unchanged); Help status clean" +
               (bad.empty() ? "" : "; WRONG:" + bad));
    return true;
  });
  add("text-focus", [this] {
    A->window()->set_node_path("");
    A->window()->invoke_focus_node_field();
    return true;
  });
  add("text-focus-check", [this] {
    const bool dropped = !A->menus().has_shortcut("edit.copy") && !A->menus().has_shortcut("nav.rank_next") &&
                         A->menus().has_shortcut("solver.go");
    record("text-field-keys", A->window()->get_text_focused() && dropped,
           "node field focused -> ⌘C/⌘V/⌘Z/⌘A/⌘arrows dropped from the menus (reach the field), ⌘R kept");
    events.clear();
    chord(win(A), find_shell_command("edit.copy")->shortcut);
    press(win(A), "X");
    press(win(A), u8(kc::Return));
    return true;
  });
  add("text-input-node", [this] {
    record("text-input-node", saw("node-entered:X") && !saw("command:edit.copy"),
           "typed 'X' + Return in the node LineEdit -> node-entered; ⌘C went to the field, not Edit ▸ Copy");
    A->window()->invoke_focus_browser();
    return true;
  });
  add("bare-keys", [this] {
    record("text-focus-restored", !A->window()->get_text_focused() && A->menus().has_shortcut("edit.copy"),
           "browser focused -> shortcuts back in the menus");
    events.clear();
    press(win(A), "2");
    press(win(A), u8(kc::Backspace));
    press(win(A), u8(kc::Escape));
    press(win(A), u8(kc::Space));
    return true;
  });
  add("bare-keys-check", [this] {
    const std::string seen = std::string(saw("take-action:1") ? "2" : "-") +
                             (saw("command:nav.up") ? "B" : "-") + (saw("command:nav.clear") ? "E" : "-") +
                             (saw("command:view.units") ? "S" : "-");
    record("key-binding", seen == "2BES",
           "browser FocusScope: '2' -> take-action(1), Backspace -> nav.up, Escape -> nav.clear, Space -> "
           "view.units (" +
               seen + ")");
    A->command("view.units.chips");
    A->command("nav.root");
    return true;
  });
  add("cell-click", [this] {
    if (A->browser().loading()) return false;
    auto& w = *A->window();
    clicked_cls = gs::app::class_at(0, 3);  // AJs
    const float cw = w.get_grid_width() / 13, ch = w.get_grid_height() / 13;
    events.clear();
    click(win(A), w.get_grid_x() + 3.5f * cw, w.get_grid_y() + 0.5f * ch);
    return true;
  });
  add("cell-click-check", [this] {
    auto& w = *A->window();
    const auto& vb = w.global<ViewsBridge>();  // S2 U4b: the views read the ViewsBridge global
    const size_t rows = vb.get_combo_rows()->row_count();
    record("cell-click", saw("cell-clicked:" + std::to_string(clicked_cls)) && vb.get_pinned_cell() == clicked_cls && rows > 0,
           "pointer click on AJs -> cell-clicked, pinned, combo detail rows " + std::to_string(rows));
    shot(win(A), "s1_browser_pinned.png");
    // The S1 components' integration (gui_s1_components.md §4.2): ⇧/⌘-click selection, keyboard focus, the
    // action filter, the combo table's sort, through the window's callbacks as the components report them.
    events.clear();
    vb.invoke_cell_toggled(gs::app::class_at(0, 0));  // AA
    vb.invoke_cell_toggled(gs::app::class_at(1, 1));  // KK
    vb.invoke_focus_moved(gs::app::class_at(2, 2));   // QQ
    const auto& chips = A->browser().snapshot()->grid.actions;
    if (!chips.empty()) vb.invoke_action_clicked(chips.front().action, false);
    return true;
  });
  add("components", [this] {
    auto& w = *A->window();
    const auto& vb = w.global<ViewsBridge>();  // S2 U4b: the views read the ViewsBridge global
    const auto sel = vb.get_grid_selected();
    const auto states = vb.get_chip_states();
    int dimmed_chips = 0, selected_chips = 0, faded = 0;
    for (size_t i = 0; i < states->row_count(); ++i) {
      dimmed_chips += *states->row_data(i) == 2;
      selected_chips += *states->row_data(i) == 1;
    }
    const auto bands = vb.get_grid_bands();
    for (size_t i = 0; i < bands->row_count(); ++i) faded += bands->row_data(i)->color.alpha() < 128;
    const size_t matrix = vb.get_combo_matrix()->row_count();
    const size_t boxes = w.get_line_boxes()->row_count();
    const size_t descriptions = vb.get_grid_descriptions()->row_count();
    const bool ok = sel->row_count() == 2 && vb.get_pinned_cell() == clicked_cls &&
                    vb.get_grid_focus_cell() == gs::app::class_at(2, 2) && selected_chips == 1 &&
                    (states->row_count() < 2 || dimmed_chips >= 1) &&
                    (states->row_count() < 2 || faded > 0) && matrix == 16 && boxes >= 1 &&
                    descriptions == 169 && vb.get_combo_rows()->row_count() > 0;
    record("components", ok,
           "selection " + std::to_string(sel->row_count()) +
               " (AA, KK), pin kept, focus QQ, filter: " + std::to_string(selected_chips) +
               " chip selected / " + std::to_string(dimmed_chips) + " dimmed, " + std::to_string(faded) +
               " bands at 25% alpha; combo suit matrix " + std::to_string(matrix) + ", line view " +
               std::to_string(boxes) + " box(es), " + std::to_string(descriptions) + " cell descriptions");
    // Combo sort: a click on the combo column, then again (direction flips).
    const int before_col = vb.get_combo_sort_column();
    vb.invoke_combo_sort_requested(0);
    const int col = vb.get_combo_sort_column();
    const bool desc1 = vb.get_combo_sort_descending();
    vb.invoke_combo_sort_requested(0);
    record("combo-sort", before_col != 0 && col == 0 && vb.get_combo_sort_descending() != desc1,
           "header click -> sorted by combo (column " + std::to_string(col) + "), again -> direction flips");
    A->command("view.mode.ev");
    return true;
  });
  add("components-heat", [this] {
    if (A->browser().loading()) return false;
    auto& w = *A->window();
    const auto& vb = w.global<ViewsBridge>();  // S2 U4b: the views read the ViewsBridge global
    record(
        "heat-legend",
        vb.get_show_heat() && vb.get_heat_stops()->row_count() == 9 && !std::string(vb.get_heat_low()).empty(),
        "View ▸ EV -> HeatLegend under the grid: " + std::to_string(vb.get_heat_stops()->row_count()) +
            " stops, '" + std::string(vb.get_heat_low()) + "' .. '" + std::string(vb.get_heat_high()) + "'");
    shot(win(A), "s1_browser_components.png");
    A->command("view.mode.strategy");
    events.clear();
    press(win(A), u8(kc::Escape));  // 1: pin, focus cell and selection
    return true;
  });
  add("esc-order", [this] {
    auto& w = *A->window();
    const auto& vb = w.global<ViewsBridge>();  // S2 U4b: the views read the ViewsBridge global
    // Esc 1 (in the previous step): the pin and the focus cell; Esc 2: the selection; Esc 3: the filter.
    const bool first = vb.get_pinned_cell() == -1 && vb.get_grid_focus_cell() == -1 &&
                       vb.get_grid_selected()->row_count() == 2 && !A->filter().empty();
    press(win(A), u8(kc::Escape));
    const bool second = vb.get_grid_selected()->row_count() == 0 && !A->filter().empty();
    press(win(A), u8(kc::Escape));
    record("esc-order", first && second && A->filter().empty(),
           std::string("Esc clears the pin and focus cell, then the selection, then the action filter "
                       "(gui.md §2.12): ") +
               (first ? "1" : "-") + (second ? "2" : "-") + (A->filter().empty() ? "3" : "-"));
    // Line view: take the first action of the root box (re-branch) -> a child node.
    const auto boxes = A->browser().line_boxes();
    if (!boxes.empty() && !boxes.front().items.empty()) {
      events.clear();
      w.invoke_line_action_clicked(0, boxes.front().items.front().action);
    }
    return true;
  });
  add("line-view", [this] {
    if (A->browser().loading()) return false;
    const std::string path = A->browser().path();
    record("line-view",
           saw_prefix("line-action:0:") && path != "-" && A->window()->get_line_boxes()->row_count() >= 2,
           "LineView action click on the root box -> re-branch to " + path + " (" +
               std::to_string(A->window()->get_line_boxes()->row_count()) + " boxes)");
    A->command("nav.root");
    events.clear();
    press(win(A), u8(kc::Escape));
    return true;
  });
  add("clipboard", [this] {
    if (A->browser().loading()) return false;
    record("cell-unpin", saw("command:nav.clear") && A->window()->global<ViewsBridge>().get_pinned_cell() == -1, "Escape -> nav.clear -> unpinned");
    saved_clipboard = std::string(A->window()->invoke_paste_from_clipboard());
    A->command("browser.copy_node_id");
    return true;
  });
  add("clipboard-check", [this] {
    const std::string got(A->window()->invoke_paste_from_clipboard());
    record("clipboard", !A->node_id().empty() && got == A->node_id(),
           "Copy (node id '" + A->node_id() + "') -> clipboard -> paste reads '" + got +
               "' (hidden TextInput copy() / paste(): Slint's C++ API has no clipboard)");
    A->window()->invoke_copy_to_clipboard(slint::SharedString(saved_clipboard));  // put the user's text back
    // Tooltip: hover the status bar's Go button.
    before = grab(win(A));
    auto& w = *A->window();
    win(A).dispatch_pointer_move_event(
        slint::LogicalPosition(slint::Point<float>{w.get_go_x() + w.get_go_width() / 2, w.get_go_y() + w.get_go_height() / 2}));
    return true;
  });
  add("tooltip", [this] {
    if (waited < 10) return false;  // the tooltip's delay
    auto after = grab(win(A));
    auto& w = *A->window();
    const float sc = win(A).scale_factor();
    int diff = -1;
    if (before && after)
      // The button sits at the window's bottom edge: the tooltip may open above or beside it.
      diff = differing(*before, *after, int((w.get_go_x() - 320) * sc), int((w.get_go_y() - 80) * sc),
                       int((w.get_go_x() + 320) * sc), int((w.get_go_y() - 1) * sc)) +
             differing(*before, *after, int((w.get_go_x() - 320) * sc), int((w.get_go_y() + w.get_go_height() + 1) * sc),
                       int((w.get_go_x() + 320) * sc), int((w.get_go_y() + w.get_go_height() + 80) * sc));
    shot(win(A), "s1_tooltip.png");
    record("tooltip", diff > 30,
           "hover over the status bar's Go -> Tooltip next to the button (" + std::to_string(diff) +
               " pixels changed around it; see s1_tooltip.png)");
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{5, 400}));
    theme_before = app.settings().appearance.theme;
    A->command("app.theme.dark");  // Linux: Settings ▸ Theme ▸ Dark
    return true;
  }, 30);
  // L1: the chrome in both themes (tab strip, status bar, menus on Linux, log pane), on both tabs. Dark through
  // the theme command (Linux Settings ▸ Theme), Light through Settings ▸ Appearance ▸ Theme (the only theme
  // control on macOS). The tab strip's empty right end must show Surface.base of the theme.
  add("l1-dark-browser", [this] {
    if (waited < 2) return false;
    theme_ok = A->window()->global<ThemeState>().get_id() == ThemeId::Dark &&
               app.settings().appearance.theme == gs::app::UiTheme::kDark;
    theme_detail = "dark: " + chrome_sample();
    shot(win(A), "l1_browser_dark.png");
    A->command("view.tab.tree");
    return true;
  });
  add("l1-dark-tree", [this] {
    if (waited < 2) return false;
    shot(win(A), "l1_tree_dark.png");
    app.show_settings(0);
    return true;
  });
  add("l1-settings-light", [this] {
    auto* s = app.settings_window();
    if (!s) return false;
    theme_ok = theme_ok && (*s)->get_theme_index() == 1;  // the combo shows the current theme
    (*s)->set_theme_index(0);
    (*s)->invoke_theme_picked(0);
    (*s)->hide();
    return true;
  });
  add("l1-light-tree", [this] {
    if (waited < 2) return false;
    theme_ok = theme_ok && A->window()->global<ThemeState>().get_id() == ThemeId::Light &&
               app.settings().appearance.theme == gs::app::UiTheme::kLight &&
               gs::app::load_settings(app.model().paths().settings_file).appearance.theme == gs::app::UiTheme::kLight;
    theme_detail += "; light: " + chrome_sample();
    shot(win(A), "l1_tree_light.png");
    A->command("view.tab.browser");
    return true;
  });
  add("l1-light-browser", [this] {
    if (waited < 2) return false;
    shot(win(A), "l1_browser_light.png");
    record("theme-switch", theme_ok && theme_detail.find("MISMATCH") == std::string::npos,
           "app.theme.dark, then Settings ▸ Appearance ▸ Theme ▸ Light -> ThemeState and the stored setting "
           "follow; tab strip background vs Surface.base: " + theme_detail + "; l1_{browser,tree}_{dark,light}.png");
    auto s = app.settings();  // put back exactly what was there (an unpicked theme stays unpicked)
    s.appearance.theme = theme_before;
    app.set_settings(s);
    return true;
  });
}
const GateStepRegistration kGateSteps_s1(100, "s1", [](const GateHooks& h) { h.gate->steps_s1(); });

}  // namespace isolver::gate_core
