#include "gate.hpp"

#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "app/cards.hpp"
#include "app/commands.hpp"

namespace isolver {

namespace {

struct Gate {
  Gate(SpotController& ctl, std::string d, std::string r)
      : c(ctl), dir(std::move(d)), report_file(std::move(r)) {}
  SpotController& c;
  std::string dir, report_file;
  std::vector<std::string> events, lines;
  size_t step = 0;
  slint::Timer timer;
  int failures = 0;

  void record(const char* feature, bool pass, const std::string& detail) {
    char buf[600];
    std::snprintf(buf, sizeof buf, "GATE %-18s %s  %s", feature, pass ? "PASS" : "FAIL", detail.c_str());
    lines.emplace_back(buf);
    failures += !pass;
    std::printf("%s\n", buf);
    std::fflush(stdout);
  }
  void info(const char* feature, const std::string& detail) {
    char buf[600];
    std::snprintf(buf, sizeof buf, "GATE %-18s INFO  %s", feature, detail.c_str());
    lines.emplace_back(buf);
    std::printf("%s\n", buf);
    std::fflush(stdout);
  }
  bool saw(const std::string& e) const {
    for (const auto& x : events)
      if (x == e) return true;
    return false;
  }
  slint::Window& win() { return c.window()->window(); }
  void key(std::u8string_view k) {
    win().dispatch_key_press_event(slint::SharedString(k));
    win().dispatch_key_release_event(slint::SharedString(k));
  }
  void key(const char* text) { key(std::u8string_view(reinterpret_cast<const char8_t*>(text))); }

  // One step per timer tick, so Slint renders and processes events in between.
  bool run_step() {
    using namespace slint::platform;
    switch (step++) {
      case 0: {  // Multiple windows: open the shortcuts window next to the Spot window.
        c.show_shortcuts();
        return true;
      }
      case 1: {
        auto* s = c.shortcuts();
        const bool both = c.window()->window().is_visible() && s && (*s)->window().is_visible();
        record("multi-window", both, "SpotWindow + ShortcutsWindow visible at once (two ComponentHandles)");
        std::string err;
        const bool snap = s && snapshot_window((*s)->window(), dir + "/gate_shortcuts.png", &err);
        record("table-view", snap && s && (*s)->get_rows()->row_count() == gs::app::commands().size(),
               "ShortcutsWindow StandardTableView rows = " +
                   std::to_string(s ? (*s)->get_rows()->row_count() : 0) + " (catalog " +
                   std::to_string(gs::app::commands().size()) + "); snapshot " + (snap ? "ok" : err));
        return true;
      }
      case 2: {  // Text input in the second window: type into its filter LineEdit.
        auto& s = **c.shortcuts();
        s.window().dispatch_key_press_event(key_codes::Tab);  // focus the first focusable item (the LineEdit)
        s.window().dispatch_key_release_event(key_codes::Tab);
        for (const char* ch : {"n", "a", "v"}) {
          s.window().dispatch_key_press_event(ch);
          s.window().dispatch_key_release_event(ch);
        }
        return true;
      }
      case 3: {
        auto& s = **c.shortcuts();
        const size_t rows = s.get_rows()->row_count();
        record("text-input",
               std::string(s.get_filter()) == "nav" && rows > 0 && rows < gs::app::commands().size(),
               "typed 'nav' into the filter LineEdit (dispatched key events): text='" +
                   std::string(s.get_filter()) + "', rows " + std::to_string(rows));
        s.invoke_sort(1, true);
        record("table-sort", saw("sort:1"), "sort-ascending callback reaches C++");
        return true;
      }
      case 4: {  // Close the second window.
        (*c.shortcuts())->hide();
        return true;
      }
      case 5: {
        record("multi-window-close", !(*c.shortcuts())->window().is_visible() && win().is_visible(),
               "hiding one window keeps the other and the event loop");
        // Bare-key bindings (FocusScope + KeyBinding) in the browser.
        c.window()->invoke_focus_browser();
        events.clear();
        key("2");
        return true;
      }
      case 6: {
        record("key-binding", saw("take-action:1"),
               "bare key '2' -> take-action(1) (KeyBinding @keys(Digit2))");
        key(key_codes::Backspace);
        key(key_codes::Escape);
        return true;
      }
      case 7: {
        record("key-binding-named", saw("command:nav.up") && saw("command:browser.escape"),
               "Backspace -> nav.up, Escape -> browser.escape");
        // A menu shortcut through the window's key path: Alt + Control + 3 (⌥⌘3 on macOS) = view.mode.ev.
        events.clear();
        win().dispatch_key_press_event(key_codes::Control);
        win().dispatch_key_press_event(key_codes::Alt);
        win().dispatch_key_press_event("3");
        win().dispatch_key_release_event("3");
        win().dispatch_key_release_event(key_codes::Alt);
        win().dispatch_key_release_event(key_codes::Control);
        return true;
      }
      case 8: {
        const bool fired = saw("command:view.mode.ev");
#ifdef __APPLE__
        record("menu-shortcut", fired,
               "Alt+Control+3 dispatched to the window -> MenuItem 'EV' (shown as ⌥⌘3 in the native NSMenu; "
               "a real key press goes through NSMenu's key equivalent: needs an interactive session)");
#else
        record("menu-shortcut", fired, "Alt+Control+3 -> MenuItem 'EV' (Slint-rendered menu bar)");
#endif
        c.command("view.mode.strategy");
        // Text input in the Spot window: the node field.
        c.window()->set_node_path("");
        c.window()->invoke_focus_node_field();
        events.clear();
        key("X");
        key(key_codes::Return);
        return true;
      }
      case 9: {
        record("text-input-node", saw("node-entered:X"),
               "typed 'X' + Return in the node LineEdit -> node-entered");
        info("menubar",
             std::string("MenuBar with 7 menus from the command catalog; ") +
#ifdef __APPLE__
                 "native NSMenu on macOS (outside the window, so not in gate_spot.png; built without errors)"
#else
                 "rendered by Slint inside the window on Linux (visible in gate_spot.png)"
#endif
        );
        return true;
      }
      case 10: {  // pin a cell: the combo detail fills in (StrategyGrid cell-clicked -> C++ -> ComboDetail)
        c.command("nav.root");
        return true;
      }
      case 11: {
        c.window()->invoke_cell_clicked(gs::app::class_at(0, 3));  // AJs
        record("cell-click",
               saw("cell-clicked:" + std::to_string(gs::app::class_at(0, 3))) &&
                   c.window()->get_combo_rows()->row_count() > 0,
               "cell-clicked(AJs) -> combo detail rows " +
                   std::to_string(c.window()->get_combo_rows()->row_count()));
        return true;
      }
      case 12: {
        std::string err;
        const bool snap = snapshot_window(win(), dir + "/gate_spot.png", &err);
        info("snapshot", std::string("gate_spot.png ") + (snap ? "written" : err));
        char buf[100];
        std::snprintf(buf, sizeof buf, "%d failure(s)", failures);
        info("summary", buf);
        if (!report_file.empty()) {
          std::ofstream out(report_file, std::ios::app);
          for (const auto& l : lines) out << l << "\n";
        }
        return false;
      }
    }
    return false;
  }
};

}  // namespace

std::shared_ptr<int> run_gate(SpotController& c, const std::string& dir, const std::string& report_file) {
  auto g = std::make_shared<Gate>(c, dir, report_file);
  auto result = std::make_shared<int>(-1);
  c.on_event = [g](std::string e) { g->events.push_back(std::move(e)); };
  c.on_first_grid = [g, result] {
    g->timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(400), [g, result] {
      if (!g->run_step()) {
        *result = g->failures;
        g->timer.stop();
        g->c.on_event = nullptr;
        g->c.quit();
      }
    });
  };
  return result;
}

}  // namespace isolver
