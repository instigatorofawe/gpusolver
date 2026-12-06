#include "gate.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/commands.hpp"
#include "app/file_io.hpp"
#include "app/settings.hpp"
#include "app/spot_document.hpp"
#include "document.hpp"
#include "file_dialog.hpp"
#include "gate_tree.hpp"  // S2 U3
#include "gate_nav.hpp"  // S2 U4a
#include "platform.hpp"
#include "shell_catalog.hpp"

namespace isolver {

namespace fs = std::filesystem;
namespace kc = slint::platform::key_codes;

namespace {

constexpr int kTickMs = 150;

slint::SharedString u8(std::u8string_view s) { return slint::SharedString(s); }

// The text a key event carries for a Slint Key name ("Digit1" -> "1", "UpArrow" -> U+F700).
slint::SharedString key_text(std::string_view name) {
  struct M {
    std::string_view name;
    std::u8string_view code;
  };
  static const M kMap[] = {
      {"UpArrow", kc::UpArrow},     {"DownArrow", kc::DownArrow}, {"LeftArrow", kc::LeftArrow},
      {"RightArrow", kc::RightArrow}, {"Backspace", kc::Backspace}, {"Escape", kc::Escape},
      {"Space", kc::Space},         {"Return", kc::Return},       {"Tab", kc::Tab},
      {"F11", kc::F11},             {"Delete", kc::Delete},
  };
  for (const auto& m : kMap)
    if (m.name == name) return u8(m.code);
  static const std::pair<std::string_view, const char*> kChars[] = {
      {"Comma", ","}, {"Period", "."}, {"Slash", "/"}, {"OpenBracket", "["}, {"CloseBracket", "]"},
      {"Plus", "+"},  {"HyphenMinus", "-"}, {"Equal", "="}, {"Semicolon", ";"}};
  for (const auto& [n, c] : kChars)
    if (n == name) return slint::SharedString(c);
  if (name.size() == 6 && name.starts_with("Digit")) return slint::SharedString(name.substr(5));
  if (name.size() == 1) {
    const char c = char(std::tolower(static_cast<unsigned char>(name[0])));
    return slint::SharedString(std::string_view(&c, 1));
  }
  return slint::SharedString(name);
}

void press(slint::Window& w, const slint::SharedString& k) {
  w.dispatch_key_press_event(k);
  w.dispatch_key_release_event(k);
}

// A chord through the window's key path (Slint's menu-bar shortcut handling, then the focused item).
void chord(slint::Window& w, const gs::app::Shortcut& s) {
  std::vector<slint::SharedString> mods;
  if (s.primary) mods.push_back(u8(kc::Control));
  if (s.control) mods.push_back(u8(kc::Meta));
  if (s.alt) mods.push_back(u8(kc::Alt));
  if (s.shift) mods.push_back(u8(kc::Shift));
  for (const auto& m : mods) w.dispatch_key_press_event(m);
  press(w, key_text(s.key));
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) w.dispatch_key_release_event(*it);
}

void click(slint::Window& w, float x, float y, slint::PointerEventButton b = slint::PointerEventButton::Left) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, b);
  w.dispatch_pointer_release_event(p, b);
}

struct Pixels {
  int width = 0, height = 0;
  std::vector<uint8_t> rgba;
};
std::optional<Pixels> grab(const slint::Window& w) {
  const auto buf = w.take_snapshot();
  if (!buf) return std::nullopt;
  Pixels p;
  p.width = int(buf->width());
  p.height = int(buf->height());
  const auto* b = reinterpret_cast<const uint8_t*>(buf->begin());
  p.rgba.assign(b, b + size_t(p.width) * size_t(p.height) * 4);
  return p;
}
// Pixels that differ in a rectangle (physical pixels).
int differing(const Pixels& a, const Pixels& b, int x0, int y0, int x1, int y1) {
  if (a.width != b.width || a.height != b.height) return -1;
  int n = 0;
  for (int y = std::max(0, y0); y < std::min(a.height, y1); ++y)
    for (int x = std::max(0, x0); x < std::min(a.width, x1); ++x) {
      const size_t i = (size_t(y) * size_t(a.width) + size_t(x)) * 4;
      n += std::abs(a.rgba[i] - b.rgba[i]) + std::abs(a.rgba[i + 1] - b.rgba[i + 1]) +
               std::abs(a.rgba[i + 2] - b.rgba[i + 2]) >
           24;
    }
  return n;
}

struct Gate {
  Gate(App& a, std::string d) : app(a), dir(std::move(d)), docs(fs::path(dir) / "docs") {}
  App& app;
  std::string dir;
  fs::path docs;
  std::vector<std::string> events, lines;
  int deferred_close = -1;  // the deferred close's done(): -1 not yet, 0 cancelled, 1 closed
  int failures = 0;
  slint::Timer timer;
  size_t step = 0;
  int waited = 0;
  struct Step {
    std::string name;
    std::function<bool()> run;  // true: done, go on; false: run again next tick
    int max_ticks = 60;
  };
  std::vector<Step> steps;
  Document* A = nullptr;  // S3_QsJh2h.ispot, solved with the stub engine
  Document* B = nullptr;  // S4_QsJh2h.ispot (scripted Open)
  Document* C = nullptr;  // S3_QsJh2d.ispot (in-app path dialog), then reopened for window state
  ScriptedDialogs* scripted = nullptr;
  PathDialog* path_dialog = nullptr;
  std::optional<Pixels> before;
  std::string saved_clipboard;
  std::vector<std::pair<std::string, bool>> expected_keys;  // command id -> should fire
  int native_unsupported = 0;
  std::map<std::string, int> native_result;
  std::vector<std::string> expected_clicks;
  gs::app::WindowFrame c_frame;
  int clicked_cls = -1;
  bool tab_clicks_ok = false;
  std::string tab_clicks_detail;
  Document* J = nullptr;  // bare_spot.json (gs.spot/1): File ▸ Save goes through Save As
  int template_index = 0;  // Tree ▸ Templates: one whose tree differs from C's

  void record(const std::string& feature, bool pass, const std::string& detail) {
    char buf[900];
    std::snprintf(buf, sizeof buf, "GATE %-22s %s  %s", feature.c_str(), pass ? "PASS" : "FAIL", detail.c_str());
    lines.emplace_back(buf);
    failures += !pass;
    std::printf("%s\n", buf);
    std::fflush(stdout);
  }
  void info(const std::string& feature, const std::string& detail) {
    char buf[900];
    std::snprintf(buf, sizeof buf, "GATE %-22s INFO  %s", feature.c_str(), detail.c_str());
    lines.emplace_back(buf);
    std::printf("%s\n", buf);
    std::fflush(stdout);
  }
  bool saw(const std::string& e) const {
    for (const auto& x : events)
      if (x == e) return true;
    return false;
  }
  bool saw_prefix(const std::string& p) const {
    for (const auto& x : events)
      if (x.starts_with(p)) return true;
    return false;
  }
  slint::Window& win(Document* d) { return d->window()->window(); }
  bool shot(const slint::Window& w, const std::string& name) {
    std::string err;
    const bool ok = snapshot_window(w, dir + "/" + name, &err);
    info("screenshot", name + (ok ? " written" : " failed: " + err));
    return ok;
  }
  bool alive(Document* d) const {
    for (auto* x : app.documents())
      if (x == d) return true;
    return false;
  }

  void build_steps();
  // One step per tick, so Slint renders and processes events in between.
  bool tick() {
    if (step >= steps.size()) return false;
    auto& s = steps[step];
    if (s.run()) {
      ++step;
      waited = 0;
    } else if (++waited > s.max_ticks) {
      record(s.name, false, "timed out after " + std::to_string(waited * kTickMs) + " ms");
      ++step;
      waited = 0;
    }
    return step < steps.size();
  }
};

void Gate::build_steps() {
  using gs::app::Tab;
  auto add = [&](std::string name, std::function<bool()> f, int max_ticks = 60) {
    steps.push_back({std::move(name), std::move(f), max_ticks});
  };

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
           "spot opens on tab 1 (Tree building & calculation): board " +
               std::string(A->window()->get_board_text()) + ", " +
               std::to_string(A->window()->get_stats_rows()->row_count()) + " stats rows, sparkline '" +
               std::string(A->window()->get_calc_spark().description) + "'");
    {
      auto& w = *A->window();
      const float y = w.get_log_scroll_y(), h = w.get_log_content_height(), v = w.get_log_visible_height();
      record("log-pane", w.get_log_lines()->row_count() > 5 && h > v && std::abs(y - (v - h)) < 1.5f,
             std::to_string(w.get_log_lines()->row_count()) + " job log lines, scrolled to the newest (offset " +
                 std::to_string(int(y)) + " of " + std::to_string(int(v - h)) + ")");
    }
    shot(win(A), "s1_tree_tab.png");
    events.clear();
    chord(win(A), *find_shell_command("view.tab.browser")->shortcut.key.data() ? find_shell_command("view.tab.browser")->shortcut : gs::app::Shortcut{});
    return true;
  });
  add("tab-shortcut", [this] {
    record("tab-shortcut-2", saw("command:view.tab.browser") && A->tab() == Tab::kBrowser &&
                                 A->window()->get_tab() == 1,
           "Ctrl/⌘+2 through the window's key path -> MenuItem 'Browser' -> tab 2");
    shot(win(A), "s1_browser_tab.png");
    events.clear();
    chord(win(A), find_shell_command("view.tab.tree")->shortcut);
    return true;
  });
  add("tab-shortcut-1", [this] {
    record("tab-shortcut-1", saw("command:view.tab.tree") && A->tab() == Tab::kTree, "Ctrl/⌘+1 -> tab 1");
    A->command("view.tab.browser");
    return true;
  });
  // The toolbar's tab buttons: a pointer click on the inactive and then on the active button, then ⌘2; the
  // highlight must keep following the tab (a checkable Button would drop its `checked` binding on click).
  add("tab-buttons", [this] {
    auto& w = *A->window();
    events.clear();
    click(win(A), w.get_tab_tree_x(), w.get_tab_tree_y());
    return true;
  });
  add("tab-buttons-again", [this] {
    auto& w = *A->window();
    click(win(A), w.get_tab_tree_x(), w.get_tab_tree_y());  // the active tab's button
    return true;
  });
  add("tab-buttons-chord", [this] {
    auto& w = *A->window();
    tab_clicks_ok = saw("command:view.tab.tree") && A->tab() == Tab::kTree && w.get_tab_tree_highlighted() &&
                    !w.get_tab_browser_highlighted();
    tab_clicks_detail = std::string("after two clicks on 'Tree building & calculation': tab ") +
                        (A->tab() == Tab::kTree ? "1" : "2") + ", highlighted " +
                        (w.get_tab_tree_highlighted() ? "tree" : "") + (w.get_tab_browser_highlighted() ? "browser" : "");
    chord(win(A), find_shell_command("view.tab.browser")->shortcut);
    return true;
  });
  add("tab-buttons-check", [this] {
    auto& w = *A->window();
    record("tab-buttons", tab_clicks_ok && A->tab() == Tab::kBrowser && w.get_tab_browser_highlighted() &&
                              !w.get_tab_tree_highlighted(),
           tab_clicks_detail + "; then ⌘/Ctrl+2 -> highlight moves to 'Browser'");
    events.clear();
    w.invoke_select_perf_as_user(2);  // as the combo's popup does: assigns current-index, calls selected
    return true;
  });
  add("perf-combo", [this] {
    auto& w = *A->window();
    const bool picked = saw("command:solver.perf.max") && w.get_perf_shown() == 2;
    A->command("solver.perf.balanced");  // Solver ▸ Performance ▸ Balanced
    record("perf-combo", picked && w.get_perf_shown() == 0,
           "toolbar combo: pick Max -> solver.perf.max; then Solver ▸ Performance ▸ Balanced -> the combo shows "
           "index " + std::to_string(w.get_perf_shown()));
    return true;
  });
  add("menus", [this] {
    const auto items = A->menus().items();
    int enabled = 0, bad = 0;
    std::string bad_ids;
    for (const auto& [id, en] : items) {
      enabled += en;
      const auto c = find_shell_command(id);
      if (c && en && (c->later() || !c->owner.empty())) {
        ++bad;
        bad_ids += " " + id;
      }
    }
    record("menu-items", bad == 0 && enabled >= 30 && items.size() >= 100,
           std::to_string(items.size()) + " catalog items in 10 menus (+ the app menu), " + std::to_string(enabled) +
               " enabled; v0.2/v0.3 and later-package items disabled, never hidden" +
               (bad ? "; ENABLED BY MISTAKE:" + bad_ids : ""));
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
    const size_t rows = w.get_combo_rows()->row_count();
    record("cell-click", saw("cell-clicked:" + std::to_string(clicked_cls)) && w.get_pinned_cell() == clicked_cls && rows > 0,
           "pointer click on AJs -> cell-clicked, pinned, combo detail rows " + std::to_string(rows));
    shot(win(A), "s1_browser_pinned.png");
    // The S1 components' integration (gui_s1_components.md §4.2): ⇧/⌘-click selection, keyboard focus, the
    // action filter, the combo table's sort, through the window's callbacks as the components report them.
    events.clear();
    w.invoke_cell_toggled(gs::app::class_at(0, 0));  // AA
    w.invoke_cell_toggled(gs::app::class_at(1, 1));  // KK
    w.invoke_focus_moved(gs::app::class_at(2, 2));   // QQ
    const auto& chips = A->browser().snapshot()->grid.actions;
    if (!chips.empty()) w.invoke_action_clicked(chips.front().action, false);
    return true;
  });
  add("components", [this] {
    auto& w = *A->window();
    const auto sel = w.get_grid_selected();
    const auto states = w.get_chip_states();
    int dimmed_chips = 0, selected_chips = 0, faded = 0;
    for (size_t i = 0; i < states->row_count(); ++i) {
      dimmed_chips += *states->row_data(i) == 2;
      selected_chips += *states->row_data(i) == 1;
    }
    const auto bands = w.get_grid_bands();
    for (size_t i = 0; i < bands->row_count(); ++i) faded += bands->row_data(i)->color.alpha() < 128;
    const size_t matrix = w.get_combo_matrix()->row_count();
    const size_t boxes = w.get_line_boxes()->row_count();
    const size_t descriptions = w.get_grid_descriptions()->row_count();
    const bool ok = sel->row_count() == 2 && w.get_pinned_cell() == clicked_cls &&
                    w.get_grid_focus_cell() == gs::app::class_at(2, 2) && selected_chips == 1 &&
                    (states->row_count() < 2 || dimmed_chips >= 1) &&
                    (states->row_count() < 2 || faded > 0) && matrix == 16 && boxes >= 1 &&
                    descriptions == 169 && w.get_combo_rows()->row_count() > 0;
    record("components", ok,
           "selection " + std::to_string(sel->row_count()) +
               " (AA, KK), pin kept, focus QQ, filter: " + std::to_string(selected_chips) +
               " chip selected / " + std::to_string(dimmed_chips) + " dimmed, " + std::to_string(faded) +
               " bands at 25% alpha; combo suit matrix " + std::to_string(matrix) + ", line view " +
               std::to_string(boxes) + " box(es), " + std::to_string(descriptions) + " cell descriptions");
    // Combo sort: a click on the combo column, then again (direction flips).
    const int before_col = w.get_combo_sort_column();
    w.invoke_combo_sort_requested(0);
    const int col = w.get_combo_sort_column();
    const bool desc1 = w.get_combo_sort_descending();
    w.invoke_combo_sort_requested(0);
    record("combo-sort", before_col != 0 && col == 0 && w.get_combo_sort_descending() != desc1,
           "header click -> sorted by combo (column " + std::to_string(col) + "), again -> direction flips");
    A->command("view.mode.ev");
    return true;
  });
  add("components-heat", [this] {
    if (A->browser().loading()) return false;
    auto& w = *A->window();
    record(
        "heat-legend",
        w.get_show_heat() && w.get_heat_stops()->row_count() == 9 && !std::string(w.get_heat_low()).empty(),
        "View ▸ EV -> HeatLegend under the grid: " + std::to_string(w.get_heat_stops()->row_count()) +
            " stops, '" + std::string(w.get_heat_low()) + "' .. '" + std::string(w.get_heat_high()) + "'");
    shot(win(A), "s1_browser_components.png");
    A->command("view.mode.strategy");
    events.clear();
    press(win(A), u8(kc::Escape));  // 1: pin, focus cell and selection
    return true;
  });
  add("esc-order", [this] {
    auto& w = *A->window();
    // Esc 1 (in the previous step): the pin and the focus cell; Esc 2: the selection; Esc 3: the filter.
    const bool first = w.get_pinned_cell() == -1 && w.get_grid_focus_cell() == -1 &&
                       w.get_grid_selected()->row_count() == 2 && !A->filter().empty();
    press(win(A), u8(kc::Escape));
    const bool second = w.get_grid_selected()->row_count() == 0 && !A->filter().empty();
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
    record("cell-unpin", saw("command:nav.clear") && A->window()->get_pinned_cell() == -1, "Escape -> nav.clear -> unpinned");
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
    // Tooltip: hover the toolbar's Go button.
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
      diff = differing(*before, *after, int((w.get_go_x() - 40) * sc), int((w.get_go_y() + w.get_go_height()) * sc),
                       int((w.get_go_x() + 320) * sc), int((w.get_go_y() + w.get_go_height() + 60) * sc));
    shot(win(A), "s1_tooltip.png");
    record("tooltip", diff > 30,
           "hover over Go -> Tooltip under the button (" + std::to_string(diff) + " pixels changed below it; see s1_tooltip.png)");
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{5, 400}));
    return true;
  }, 30);
#ifndef __APPLE__
  add("context-menu-tab", [this] {
    A->command("view.tab.tree");  // the bottom log pane (the browser tab shows the log in its dock instead)
    return true;
  });
  add("context-menu", [this] {
    events.clear();
    auto& w = *A->window();
    // The tabs do not add their minimum heights to the window's: the log pane gets its full height.
    record(
        "log-pane-height", std::abs(w.get_log_height() - 150.0f) < 1.0f,
        "Tree tab, log shown: the log pane is " + std::to_string(int(w.get_log_height())) + " px high (150)");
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
           "right click on the log pane -> ContextMenuArea menu -> click 'Copy Log' -> copy-log callback");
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
    record("about", (*a)->window().is_visible(), "About iSolver with Slint's AboutSlint attribution");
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
    record("table-view", rows == want, "Keyboard Shortcuts table rows " + std::to_string(rows) + " (catalog " + std::to_string(want) + ", Pio column)");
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
    record("numbers-window", (*n)->window().is_visible() && (*n)->get_rows()->row_count() > 5, "Help ▸ What the Numbers Mean");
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
    C->command("solver.show_log");  // hide the log pane: restored too
    return true;
  });
  add("window-state-close", [this] {
    if (waited < 3) return false;
    c_frame = C->current_frame();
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
    const bool log_hidden = C->workspace() && !C->workspace()->panels().log;
    record("window-state", size_ok && browser && log_hidden,
           "close + reopen restores size " + std::to_string(now.width) + "x" + std::to_string(now.height) +
               " (was " + std::to_string(c_frame.width) + "x" + std::to_string(c_frame.height) + "), tab " +
               (browser ? "browser" : "tree") + ", log pane " + (log_hidden ? "hidden" : "shown") +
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
    // A bare gs.spot/1 .json: File ▸ Save must not rewrite it as gs.spotdoc/1 (it goes through Save As).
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
    record("json-save", asked && schema == "gs.spot/1" && J->file() == saved,
           "File ▸ Save on a gs.spot/1 .json -> save dialog with 'bare_spot.ispot'; the .json keeps schema '" +
               schema + "', the window now edits " + J->file().filename().string());
    J->command("file.close");
    // File ▸ Save Solution... through the app core's asynchronous save (JobModel::save_solution).
    scripted->answers.push_back(docs / "gate_solution");
    A->command("file.save_solution");
    accept_save_sheet(*A);  // S2 U4a: the Save Solution sheet comes first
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
  // S2 U3: Tab 1, "Tree building & calculation" (gate_tree.cpp).
  add_tree_tab_gate_steps({app, dir, add, [this](const std::string& f, bool p, const std::string& d) { record(f, p, d); },
                           [this](const std::string& f, const std::string& d) { info(f, d); },
                           [this](const slint::Window& w, const std::string& n) { return shot(w, n); },
                           [this] { return waited; }, &events});
  // ---- S2 U4a: browser navigation and the solution files (gate_nav.cpp), on the solved first window.
  GateHooks h;
  h.app = &app;
  h.doc = A;
  h.docs = docs;
  h.add = [add](std::string n, std::function<bool()> f, int t) { add(std::move(n), std::move(f), t); };
  h.record = [this](const std::string& f, bool p, const std::string& d) { record(f, p, d); };
  h.info = [this](const std::string& f, const std::string& d) { info(f, d); };
  h.shot = [this](const slint::Window& w, const std::string& n) { return shot(w, n); };
  h.saw = [this](const std::string& e) { return saw(e); };
  h.saw_prefix = [this](const std::string& e) { return saw_prefix(e); };
  h.clear_events = [this] { events.clear(); };
  h.waited = [this] { return waited; };
  h.chord = [](slint::Window& w, const gs::app::Shortcut& s) { chord(w, s); };
  h.answer_dialog = [this](fs::path p) {
    if (scripted) scripted->answers.push_back(std::move(p));
  };
  add_u4a_steps(h);
  // ---- end U4a
}

}  // namespace

fs::path prepare_gate(const std::string& dir) {
  const fs::path d(dir);
  std::error_code ec;
  fs::remove_all(d / "config", ec);
  fs::remove_all(d / "docs", ec);
  fs::remove_all(d / "library", ec);
  fs::create_directories(d / "docs");
  fs::create_directories(d / "config");
  const fs::path ex = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples";
  // Read + write, not fs::copy_file: that copies the source's mode, which a read-only checkout or a
  // container's host mount (Docker on macOS) refuses.
  for (const char* f : {"S3_QsJh2h.ispot", "S3_QsJh2d.ispot", "S4_QsJh2h.ispot"}) {
    const auto text = gs::app::read_file(ex / f);
    if (!text || !gs::app::write_file_atomic(d / "docs" / f, *text))
      throw std::runtime_error("gate: cannot copy " + (ex / f).string());
  }
  return d / "docs" / "S3_QsJh2h.ispot";
}

std::shared_ptr<int> run_gate(App& app, const std::string& dir) {
  auto g = std::make_shared<Gate>(app, dir);
  auto result = std::make_shared<int>(-1);
  app.on_event = [g](const std::string& e) { g->events.push_back(e); };
  // The library is inside the gate directory (LaunchOptions::library_root, main.cpp): dialogs start there and
  // nothing is created in the user's folders.
  app.start();
  if (app.documents().empty()) {
    std::fprintf(stderr, "isolver-gui: gate: the first document did not open\n");
    return result;
  }
  g->A = app.documents().front();
  g->build_steps();
  g->A->on_first_grid = [g, result] {
    g->timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(kTickMs), [g, result] {
      if (g->tick()) return;
      g->timer.stop();
      char buf[100];
      std::snprintf(buf, sizeof buf, "%d failure(s)", g->failures);
      g->info("summary", buf);
      if (!g->app.options().report.empty()) {
        std::ofstream out(g->app.options().report, std::ios::app);
        for (const auto& l : g->lines) out << l << "\n";
      }
      *result = g->failures;
      // Quit through the guard: the unsaved solve asks once more; answer Don't Save.
      g->app.request_quit();
      slint::Timer::single_shot(std::chrono::milliseconds(kTickMs * 2), [g] {
        g->app.answer_confirm(DialogChoice::kDestructive);
        slint::Timer::single_shot(std::chrono::milliseconds(kTickMs * 2), [g] {
          if (!g->app.quitting() || !g->app.documents().empty()) g->app.quit_now(0);
          g->app.on_event = nullptr;
        });
      });
    });
  };
  g->A->start_autostart();
  return result;
}

}  // namespace isolver
