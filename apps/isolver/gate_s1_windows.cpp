// A step set of the S1 shell gate (gate_core.hpp), registered in key order (gate_steps.hpp).
#include "gate_core.hpp"

namespace isolver::gate_core {

// S1: context menu, Settings, About, Shortcuts, Numbers, Save As / Open / the path dialog, window state,
// undo, the close guard, gs.spot/2 and legacy files (gate_s1_windows.cpp).
void Gate::steps_s1_windows() {
#ifndef __APPLE__
  add("context-menu-tab", [this] {
    A->command("view.tab.tree");  // the tab's log (right column)
    return true;
  });
  add("context-menu", [this] {
    events.clear();
    auto& w = *A->window();
    record("log-pane-height", w.get_log_height() >= 100.0f,
           "Tree tab: its log is " + std::to_string(int(w.get_log_height())) + " px high");
    click(win(A), w.get_log_x() + 60, w.get_log_y() + 40, slint::PointerEventButton::Right);
    return true;
  });
  add("context-menu-open", [this] {
    shot(win(A), "s1_context_menu.png");
    auto& w = *A->window();
    click(win(A), w.get_log_x() + 60 + 30, w.get_log_y() + 40 + 14);  // the first item: Copy Log
    return true;
  });
  add("context-menu-check", [this] {
    record("context-menu", saw_prefix("copied:"),
           "right click on the tree tab's log -> ContextMenuArea menu -> click 'Copy Log' -> copy-log callback");
    A->window()->invoke_copy_to_clipboard(slint::SharedString(saved_clipboard));
    A->command("view.tab.browser");
    return true;
  });
#else
  add("context-menu", [this] {
    info("context-menu", "macOS: ContextMenuArea opens a native NSMenu popup, which runs a modal tracking loop "
                         "the gate cannot drive; checked on Linux (and by hand: right click on the log pane)");
    return true;
  });
#endif
  add("settings", [this] {
    app.show_settings(0);
    return true;
  });
  add("settings-check", [this] {
    auto* s = app.settings_window();
    if (!s) return false;
    shot((*s)->window(), "s1_settings.png");
    (*s)->set_units_index(1);
    (*s)->invoke_apply();
    const auto saved = gs::app::load_settings(app.model().paths().settings_file);
    record("settings",
           (*s)->window().is_visible() && saved.data.units == gs::app::Units::kPotPercent &&
               app.settings().data.units == gs::app::Units::kPotPercent,
           "Settings window (Appearance, Data, Solver, Files, Shortcuts) -> apply -> " +
               app.model().paths().settings_file.filename().string() +
               " in the --config-dir (AppModel's SettingsStore)");
    (*s)->set_units_index(0);
    (*s)->invoke_apply();
    (*s)->set_select_tab(2);
    return true;
  });
#ifdef __APPLE__
  // While an app window (here Settings) is key, the menu bar is the app windows' own (ui/platform/macos):
  // ⌘Q goes through App::request_quit (the close guard), not Slint's default [NSApp terminate:]. Dry run.
  add("app-window-menu", [this] {
    activate_app();
    if (waited < 3) return false;
    app.dry_run = true;
    events.clear();
    native_result.clear();
    native_result["app.quit"] = native_menu_key_equivalent("Q", true, false, false, false);
    native_result["file.close"] = native_menu_key_equivalent("W", true, false, false, false);
    native_result["help.shortcuts"] = native_menu_key_equivalent("Slash", true, false, false, false);
    native_result["quit-event"] = dispatch_quit_apple_event();
    return true;
  }, 20);
  add("app-window-menu-check", [this] {
    if (waited < 2) return false;
    std::string titles;
    bool file = false, window = false, help = false;
    for (const auto& t : native_menu_titles()) {
      titles += (titles.empty() ? "" : ", ") + t;
      file |= t == "File";
      window |= t == "Window";
      help |= t == "Help";
    }
    const bool keys = saw("app-window-command:app.quit") && saw("app-window-command:file.close") &&
                      saw("app-window-command:help.shortcuts");
    record("app-window-menu", file && window && help && keys && !saw("command:app.quit"),
           "Settings key -> menu bar " + titles + "; ⌘Q, ⌘W, ⌘/ handled by the app window's own items (" +
               std::to_string(native_result["app.quit"]) + std::to_string(native_result["file.close"]) +
               std::to_string(native_result["help.shortcuts"]) + "), Quit -> App::request_quit");
    record("quit-apple-event", native_result["quit-event"] == 1 && saw("quit-apple-event"),
           "kAEQuitApplication (Dock ▸ Quit, logout) -> App::request_quit, not [NSApp terminate:]");
    app.dry_run = false;
    return true;
  });
#else
  add("app-window-menu", [this] {
    info("app-window-menu", "Linux: app windows (Settings, About, ...) carry no menu bar; the menus are per "
                            "document window");
    return true;
  });
#endif
  add("settings-solver", [this] {
    auto* s = app.settings_window();
    shot((*s)->window(), "s1_settings_solver.png");
    (*s)->hide();
    app.show_about();
    return true;
  });
  add("about", [this] {
    auto* a = app.about_window();
    if (!a) return false;
    const std::string ver((*a)->get_version());
    const std::string lic((*a)->get_license());
    const std::string full((*a)->get_full_notices());
    const size_t tp_rows = (*a)->get_third_party() ? (*a)->get_third_party()->row_count() : 0;
    const bool ok = (*a)->window().is_visible() && !ver.empty() &&
                    lic.find("PolyForm Noncommercial") != std::string::npos &&
                    lic.find("Required Notice: Copyright 2026 Ran Liu") != std::string::npos && tp_rows >= 6 &&
                    full.find("BSD License") != std::string::npos && full.find("MIT License") != std::string::npos;
    record("about", ok,
           "About iSolver (" + ver + ", PolyForm + Required Notice, " + std::to_string(tp_rows) +
               " third-party notices, full license texts " + std::to_string(full.size()) + " B, Slint AboutSlint)");
    shot((*a)->window(), "s1_about.png");
    (*a)->hide();
    app.show_shortcuts();
    return true;
  });
  add("shortcuts", [this] {
    auto* s = app.shortcuts_window();
    if (!s) return false;
    const size_t rows = (*s)->get_rows()->row_count();
    const size_t want = cheat_rows("", -1, true).size();
    record("multi-window", (*s)->window().is_visible() && win(A).is_visible(), "DocumentWindow + ShortcutsWindow at once");
    record("table-view", rows == want, "Keyboard Shortcuts table rows " + std::to_string(rows) + " (catalog " + std::to_string(want) + ")");
    shot((*s)->window(), "s1_shortcuts.png");
    auto& w = (*s)->window();
    w.dispatch_key_press_event(u8(kc::Tab));
    w.dispatch_key_release_event(u8(kc::Tab));
    for (const char* ch : {"n", "a", "v"}) press(w, ch);
    return true;
  });
  add("shortcuts-filter", [this] {
    auto& s = **app.shortcuts_window();
    const size_t rows = s.get_rows()->row_count();
    record("text-input", std::string(s.get_filter()) == "nav" && rows > 0 && rows < cheat_rows("", -1, true).size(),
           "typed 'nav' into the filter -> " + std::to_string(rows) + " rows");
    s.set_filter("");
    s.invoke_filter_edited("");
    events.clear();
    click(s.window(), s.get_table_x() + 24, s.get_table_y() + 14);
    return true;
  });
  add("shortcuts-sort", [this] {
    auto& s = **app.shortcuts_window();
    record("table-sort", saw("sort:0+"), "header click -> sort-ascending(0)");
    s.hide();
    app.show_numbers();
    return true;
  });
  add("numbers", [this] {
    auto* n = app.numbers_window();
    if (!n) return false;
    bool clean_numbers = true;
    const auto rows = (*n)->get_rows();
    for (size_t i = 0; i < rows->row_count(); ++i) {
      std::string txt = std::string(rows->row_data(i)->label) + " " + std::string(rows->row_data(i)->value);
      for (char& ch : txt) ch = char(std::tolower(static_cast<unsigned char>(ch)));
      if (txt.find("v0.") != std::string::npos || txt.find("later") != std::string::npos ||
          txt.find("coming in") != std::string::npos || txt.find("arrives in") != std::string::npos)
        clean_numbers = false;
    }
    record("numbers-window", (*n)->window().is_visible() && rows->row_count() > 5 && clean_numbers,
           std::string("Help ▸ What the Numbers Mean") + (clean_numbers ? " (no version text)" : " (FOUND version text)"));
    (*n)->hide();
    // Scripted Save Spot As (the platform dialogs are covered by hand, gui_s1_shell.md §6).
    auto sd = std::make_unique<ScriptedDialogs>();
    scripted = sd.get();
    app.set_dialogs(std::move(sd));
    scripted->answers.push_back(app.config_dir() / "gate_saved");
    events.clear();
    A->command("file.save_as");
    return true;
  });
  add("save-as", [this] {
    const fs::path want = app.config_dir() / "gate_saved.ispot";
    if (!fs::exists(want)) return false;
    bool recent = false;
    std::error_code ec;
    for (const auto& r : app.model().recent().items()) recent |= fs::equivalent(r.path, want, ec);
    std::string title(A->window()->get_window_title());
    record("save-as",
           A->file() == want && title == "gate_saved" && recent && !scripted->requests.empty() &&
               scripted->requests.back().kind == DialogKind::kSave,
           "File ▸ Save Spot As -> save dialog (.ispot filter, default extension added) -> written "
           "atomically, title '" +
               title + "', in Open Recent");
    const auto d = gs::app::load_spot_document(want);
    info("save-as-content",
         d ? "saved document name '" + d->name + "', ui.view '" + d->view + "'" : std::string("unreadable"));
    scripted->answers.push_back(docs / "S4_QsJh2h.ispot");
    app.app_command("file.open", A);
    return true;
  });
  add("open", [this] {
    if (app.documents().size() < 2) return false;
    B = app.documents().back();
    record("open-dialog", B->file().filename() == "S4_QsJh2h.ispot" && win(B).is_visible(),
           "File ▸ Open -> open dialog -> a second DocumentWindow (" + B->display_name() + ")");
    scripted->answers.push_back(A->file());
    app.app_command("file.open", B);
    return true;
  });
  add("open-existing", [this] {
    if (waited < 2) return false;
    record("open-existing", app.documents().size() == 2, "opening a file that is already open brings its window forward");
    // The in-app path dialog (the fallback on Linux without zenity / kdialog).
    app.set_dialogs(make_inapp_dialogs());
    scripted = nullptr;
    set_inapp_dialog_observer([this](PathDialog& d) { path_dialog = &d; });
    app.app_command("file.open", A);
    return true;
  });
  add("path-dialog", [this] {
    if (!path_dialog) return false;
    if (waited < 2) return false;
    shot(path_dialog->window(), "s1_path_dialog.png");
    const size_t entries = path_dialog->get_entries()->row_count();
    info("path-dialog-list", std::string(path_dialog->get_directory()) + ": " + std::to_string(entries) + " entries");
    // L4: the dialog in the other theme too (l4_path_dialog_{light,dark}.png with s1_path_dialog.png).
    path_dark = path_dialog->global<ThemeState>().get_id() == ThemeId::Dark;
    path_dialog->global<ThemeState>().set_id(path_dark ? ThemeId::Light : ThemeId::Dark);
    return true;
  });
  add("l4-path-dialog-theme", [this] {
    if (!path_dialog) return true;
    if (waited < 2) return false;
    shot(path_dialog->window(), path_dark ? "l4_path_dialog_light.png" : "l4_path_dialog_dark.png");
    path_dialog->global<ThemeState>().set_id(path_dark ? ThemeId::Dark : ThemeId::Light);
    const std::string f = (docs / "S3_QsJh2d.ispot").string();
    path_dialog->set_file_name(slint::SharedString(f));
    path_dialog->invoke_accept(slint::SharedString(f));
    path_dialog = nullptr;
    set_inapp_dialog_observer(nullptr);
    return true;
  });
  add("path-dialog-check", [this] {
    if (app.documents().size() < 3) return false;
    C = app.documents().back();
    record("path-dialog", C->file().filename() == "S3_QsJh2d.ispot", "in-app path dialog: typed a path + Open -> third window");
    win(C).set_size(slint::LogicalSize({1010.0f, 690.0f}));
    win(C).set_position(slint::LogicalPosition({70.0f, 90.0f}));
    C->command("view.tab.browser");
    return true;
  });
  add("window-state-close", [this] {
    if (waited < 3) return false;
    c_frame = C->current_frame();
    C->command("view.panel.combo");  // hide the combo tiles in the 1010x690 layout: restored on reopen
    C->command("file.close");
    return true;
  });
  add("window-state-reopen", [this] {
    if (alive(C)) return false;
    const auto frame = app.model().ui_state().frame("spot");
    const auto doc = app.model().ui_state().document(fs::weakly_canonical(docs / "S3_QsJh2d.ispot"));
    info("window-state-stored", frame ? "state.json: spot frame " + std::to_string(frame->width) + "x" +
                                            std::to_string(frame->height) + " at " +
                                            std::to_string(frame->x) + "," + std::to_string(frame->y) +
                                            "; document view '" + (doc ? doc->view : std::string("-")) +
                                            "', panels '" + (doc ? doc->panels : std::string("-")) + "'"
                                      : std::string("nothing stored"));
    C = app.open_path(docs / "S3_QsJh2d.ispot");
    return C != nullptr;
  });
  add("window-state", [this] {
    if (waited < 3) return false;
    const auto now = C->current_frame();
    const bool size_ok =
        std::abs(now.width - c_frame.width) <= 2 && std::abs(now.height - c_frame.height) <= 2;
    const bool pos_ok = std::abs(now.x - c_frame.x) <= 4 && std::abs(now.y - c_frame.y) <= 40;
    const bool browser = C->tab() == gs::app::Tab::kBrowser;
    const bool log_hidden = C->workspace() && !C->workspace()->panels().combo;  // the combo tiles hidden
    record("window-state", size_ok && browser && log_hidden,
           "close + reopen restores size " + std::to_string(now.width) + "x" + std::to_string(now.height) +
               " (was " + std::to_string(c_frame.width) + "x" + std::to_string(c_frame.height) + "), tab " +
               (browser ? "browser" : "tree") + ", combo tiles " + (log_hidden ? "hidden" : "shown") +
               " (AppModel UiStateStore)");
    info("window-position", "position " + std::to_string(now.x) + "," + std::to_string(now.y) + " (was " +
                                std::to_string(c_frame.x) + "," + std::to_string(c_frame.y) + ")" +
                                (pos_ok ? "" : " (the window manager placed it)"));
    // An undoable spot edit: Tree ▸ Templates (a template whose tree differs from the spot's).
    const auto tree_of = [](const std::string& spot_json) {
      const auto j = nlohmann::json::parse(spot_json, nullptr, false);
      return j.is_object() && j.contains("tree") ? j["tree"].dump() : std::string();
    };
    const std::string mine = tree_of(C->workspace()->document().doc().spot_json);
    for (size_t i = 0; i < app.templates().size(); ++i)
      if (const auto t = gs::app::load_spot_document(app.templates()[i].path);
          t && tree_of(t->spot_json) != mine) {
        template_index = int(i);
        break;
      }
    events.clear();
    C->command("tree.template:" + std::to_string(template_index));
    return true;
  });
  add("undo", [this] {
    const std::string title(C->window()->get_window_title());
    const bool dirty = C->dirty() && title.find("Edited") != std::string::npos;
    const std::string undo_title = C->menus().title("edit.undo");
    C->command("edit.undo");
    record("undo", dirty && undo_title == "Undo Use Tree Template" && C->menus().title("edit.redo") == "Redo Use Tree Template",
           "Tree ▸ Templates ▸ " + std::string("(first)") + " -> title '" + title + "', Edit ▸ '" + undo_title +
               "' -> undone, Redo offered");
    C->command("edit.redo");  // an unsaved edit again (undo back to the saved state is not one)
    events.clear();
    C->command("file.close");
    return true;
  });
  add("close-guard-spot", [this] {
    auto* c = app.confirm_dialog();
    if (!c || !(*c)->window().is_visible()) return false;
    shot((*c)->window(), "s1_close_guard.png");
    app.answer_confirm(DialogChoice::kCancel);
    return true;
  });
  add("close-guard-spot-cancel", [this] {
    if (waited < 1) return false;
    record("close-guard-spot", alive(C) && saw_prefix("confirm:Save the changes"),
           "Close with unsaved spot edits -> 'Save… / Cancel / Don't Save'; Cancel keeps the window");
    if (alive(C)) C->command("file.close");
    return true;
  });
  add("close-guard-spot-discard", [this] {
    auto* c = app.confirm_dialog();
    if (!c || !(*c)->window().is_visible()) return false;
    app.answer_confirm(DialogChoice::kDestructive);
    return true;
  });
  add("close-guard-solve", [this] {
    if (alive(C)) return false;
    record("close-guard-discard", true, "Don't Save closes the window");
    events.clear();
    A->request_close();
    return true;
  });
  add("close-guard-solve-check", [this] {
    auto* c = app.confirm_dialog();
    if (!c || !(*c)->window().is_visible()) return false;
    const std::string accept((*c)->get_accept_text());
    shot((*c)->window(), "s1_close_guard_solve.png");
    app.answer_confirm(DialogChoice::kCancel);
    record("close-guard-solve", alive(A) && saw_prefix("confirm:Save the solve") && accept == "Save…",
           "Close with an unsaved solve (D25) -> asks (accept button '" + accept +
               "'); Cancel keeps the window");
    // A close that comes while another question is open waits for it, then runs the close guard.
    events.clear();
    A->command("tree.build");  // the rebuild question (an unsaved solve)
    return true;
  });
  add("close-deferred-ask", [this] {
    auto* c = app.confirm_dialog();
    if (!c || !(*c)->window().is_visible()) return false;
    A->request_close([this](bool closed) { deferred_close = closed ? 1 : 0; });
    const bool waited_for_question = deferred_close == -1 && !saw_prefix("command:file.close");
    events.clear();
    app.answer_confirm(DialogChoice::kCancel);  // the rebuild question: Cancel
    record("close-deferred-ask", waited_for_question && alive(A),
           "a close request while the rebuild question is open waits for the answer");
    return true;
  });
  add("close-deferred", [this] {
    auto* c = app.confirm_dialog();
    if (!c || !(*c)->window().is_visible()) return false;
    bool closing_question = false;
    for (const auto& e : events)
      closing_question |= e.starts_with("confirm:") && e.find("before closing") != std::string::npos;
    app.answer_confirm(DialogChoice::kCancel);
    record("close-deferred", closing_question && alive(A) && deferred_close == 0,
           "after the rebuild question is answered the close guard asks; Cancel -> done(false), the window "
           "stays");
    info("open-files", "macOS: Apple Event 'open documents' handler (Finder, Dock-icon drop, open -a) and "
                       "CFBundleDocumentTypes; in-window file drops: not supported by Slint's winit backend");
    // A bare gs.spot/2 .json: File ▸ Save must not rewrite it as gs.spotdoc/2 (it goes through Save As).
    const auto src = gs::app::load_spot_document(docs / "S3_QsJh2h.ispot");
    gs::app::write_file_atomic(docs / "bare_spot.json",
                               nlohmann::json::parse(src ? src->spot_json : "{}").dump(2) + "\n");
    J = app.open_path(docs / "bare_spot.json");
    if (!J) {
      record("json-save", false, "could not open bare_spot.json");
      return true;
    }
    auto sd = std::make_unique<ScriptedDialogs>();
    scripted = sd.get();
    app.set_dialogs(std::move(sd));
    scripted->answers.push_back(docs / "bare_spot_saved");
    J->command("file.save");
    return true;
  });
  add("json-save", [this] {
    if (!J) return true;
    const fs::path saved = docs / "bare_spot_saved.ispot";
    if (!fs::exists(saved)) return false;
    std::string schema;
    try {
      schema = nlohmann::json::parse(gs::app::read_file(docs / "bare_spot.json").value_or("{}"))
                   .value("schema", "");
    } catch (const std::exception& e) {
      schema = e.what();
    }
    const bool asked = !scripted->requests.empty() && scripted->requests.back().kind == DialogKind::kSave &&
                       scripted->requests.back().file_name == "bare_spot.ispot";
    record("json-save", asked && schema == "gs.spot/2" && J->file() == saved,
           "File ▸ Save on a gs.spot/2 .json -> save dialog with 'bare_spot.ispot'; the .json keeps schema '" +
               schema + "', the window now edits " + J->file().filename().string());
    // MC0b: gs.spot/1 documents and gs.sol/1 solutions no longer open; the app says why (an older version).
    // The .ispot is refused at once; the .isol opens a window whose probe fails (step legacy-open).
    {
      gs::app::write_file_atomic(docs / "old_spot.ispot",
                                 R"({"schema":"gs.spotdoc/1","spot":{"schema":"gs.spot/1","players":[]}})" "\n");
      std::string old_sol("GSSOL\0", 6);
      const char version1[4] = {1, 0, 0, 0}, header_len[8] = {2, 0, 0, 0, 0, 0, 0, 0};
      old_sol.append(version1, 4).append(header_len, 8).append("{}");
      gs::app::write_file_atomic(docs / "old_solution.isol", old_sol);
      events.clear();
      legacy_spot_refused = app.open_path(docs / "old_spot.ispot") == nullptr;
      for (const auto& e : events)
        if (e.starts_with("open-failed:") && e.find("older version") != std::string::npos) legacy_spot_msg = e.substr(12);
      L = app.open_path(docs / "old_solution.isol");
    }
    J->command("file.close");
    // File ▸ Save Solution... through the app core's asynchronous save (JobModel::save_solution).
    scripted->answers.push_back(docs / "gate_solution");
    A->command("file.save_solution");
    accept_save_sheet(*A);  // S2 U4a: the Save Solution sheet comes first
    return true;
  });
  add("legacy-open", [this] {
    using Phase = gs::app::SolutionLoader::Phase;
    const bool spot_ok = legacy_spot_refused && !legacy_spot_msg.empty();
    std::string sol_msg = "no window";
    bool sol_ok = false;
    if (L && alive(L) && L->workspace()) {
      const auto& ld = L->workspace()->loader();
      if (ld.phase() != Phase::kFailed) return false;  // the probe runs on a helper thread
      sol_msg = ld.error().message;
      sol_ok = ld.error().code == gs::api::Code::kFormat && sol_msg.find("older version") != std::string::npos;
      shot(win(L), "mc0b_legacy_isol.png");
      L->command("file.close");
    }
    record("legacy-open", spot_ok && sol_ok,
           "gs.spotdoc/1 .ispot refused: '" + legacy_spot_msg + "'; gs.sol/1 .isol: '" + sol_msg + "'");
    return true;
  });
  add(
      "save-solution",
      [this] {
        if (waited < 1 || A->saving_solution()) return false;
        const fs::path f = docs / "gate_solution.isol";
        std::error_code ec;
        const bool recorded = A->workspace() && !A->workspace()->document().doc().solutions.empty();
        record("save-solution", fs::exists(f, ec) && !A->has_unsaved_solve() && recorded,
               "File ▸ Save Solution... -> JobModel::save_solution (helper thread in the app core) -> "
               "outcome in "
               "poll -> " +
                   f.filename().string() + " (" +
                   std::to_string(fs::exists(f, ec) ? fs::file_size(f, ec) : 0) +
                   " bytes), recorded in the spot, the solve counts as saved");
        // The close guard's Save button (D25): solve B, then close it and answer Save….
        if (!alive(B)) return true;
        B->start_autostart();
        return true;
      },
      300);
  add(
      "close-guard-save-solve",
      [this] {
        if (!alive(B)) {
          record("close-guard-save", false, "the second window is gone");
          return true;
        }
        const auto st = B->job().state();
        if (st != gs::api::JobState::kFinished && st != gs::api::JobState::kStopped) return false;
        events.clear();
        B->request_close();
        return true;
      },
      300);
  add("close-guard-save-ask", [this] {
    if (!alive(B)) return true;
    auto* c = app.confirm_dialog();
    if (!c || !(*c)->window().is_visible()) return false;
    shot((*c)->window(), "s1_close_guard_save.png");
    scripted->answers.push_back(docs / "gate_close_save");
    app.answer_confirm(DialogChoice::kAccept);  // "Save…"
    return true;
  });
  add(
      "close-guard-save",
      [this] {
        const fs::path f = docs / "gate_close_save.isol";
        std::error_code ec;
        if (alive(B) && !saw("closed")) return false;
        record("close-guard-save",
               !alive(B) && fs::exists(f, ec) && saw_prefix("confirm:Save the solve") &&
                   saw("prompt-answer:Save…"),
               "Close with an unsaved solve -> 'Save…' -> save dialog -> JobModel::save_solution on its "
               "helper thread "
               "(the UI keeps running) -> the window closes once " +
                   f.filename().string() + " is written (" +
                   std::to_string(fs::exists(f, ec) ? fs::file_size(f, ec) : 0) + " bytes)");
        return true;
      },
      300);
}
const GateStepRegistration kGateSteps_s1_windows(800, "s1-windows",
                                                 [](const GateHooks& h) { h.gate->steps_s1_windows(); });

}  // namespace isolver::gate_core
