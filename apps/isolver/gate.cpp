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
#include "app/views.hpp"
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

// The bounding box of the pixels that differ below row y_min (physical pixels); empty (x1 <= x0) when none do.
struct PxBox {
  int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};
[[maybe_unused]] PxBox differing_box(const Pixels& a, const Pixels& b, int y_min = 0) {
  PxBox r{a.width, a.height, 0, 0};
  if (a.width != b.width || a.height != b.height) return {};
  for (int y = std::max(0, y_min); y < a.height; ++y)
    for (int x = 0; x < a.width; ++x) {
      const size_t i = (size_t(y) * size_t(a.width) + size_t(x)) * 4;
      if (std::abs(a.rgba[i] - b.rgba[i]) + std::abs(a.rgba[i + 1] - b.rgba[i + 1]) +
              std::abs(a.rgba[i + 2] - b.rgba[i + 2]) >
          24) {
        r.x0 = std::min(r.x0, x);
        r.y0 = std::min(r.y0, y);
        r.x1 = std::max(r.x1, x + 1);
        r.y1 = std::max(r.y1, y + 1);
      }
    }
  return r.x1 > r.x0 ? r : PxBox{};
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
  // S2 U4b.
  const ViewsBridge& vb() const { return A->window()->global<ViewsBridge>(); }
  bool u4b_ok = false;
  float u4b_menu_x = 0, u4b_menu_y = 0;
  std::string u4b_folded_path = "X/B18";
  // L1: the tab strip's highlighted tab (its command id) and the checked Solver ▸ Performance item.
  std::string strip_active() const {
    const auto tabs = A->window()->get_tabs();
    for (size_t i = 0; i < tabs->row_count(); ++i)
      if (tabs->row_data(i)->active) return std::string(tabs->row_data(i)->id);
    return "";
  }
  std::string perf_checked() const {
    const auto items = A->window()->get_sub_perf();
    std::string out;
    for (size_t i = 0; i < items->row_count(); ++i)
      if (items->row_data(i)->checked) out += std::string(items->row_data(i)->title);
    return out;
  }
  std::optional<gs::app::UiTheme> theme_before;
  // L4: the app's dialogs in both themes (screens, shots written, failures).
  struct L4Screen {
    std::string name;
    std::function<bool(bool dark)> open;           // shows it in that theme; false = not there yet
    std::function<const slint::Window*()> window;
    std::function<void()> close;
  };
  std::vector<L4Screen> l4_screens;
  std::vector<std::string> l4_shots, l4_missing;
  bool path_dark = false;
  PxBox perf_popup;
  bool theme_ok = false;
  std::string theme_detail;
  // The tab strip's background right of the last tab against the theme's Surface.base: "#rrggbb (want
  // #rrggbb)", with "MISMATCH" when a channel is off by more than 4.
  std::string chrome_sample() {
    auto& w = *A->window();
    const auto px = grab(win(A));
    const float sc = win(A).scale_factor();
    const slint::Color want = w.get_chrome_base();
    if (!px) return "MISMATCH (no snapshot)";
    const int x = px->width - int(24 * sc), y = int((w.get_tab_strip_y() + w.get_tab_strip_height() / 2) * sc);
    if (x < 0 || y < 0 || y >= px->height) return "MISMATCH (outside)";
    const size_t i = (size_t(y) * size_t(px->width) + size_t(x)) * 4;
    auto hex = [](int r, int g, int b) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "#%02x%02x%02x", r, g, b);
      return std::string(buf);
    };
    const bool ok = std::abs(px->rgba[i] - want.red()) <= 4 && std::abs(px->rgba[i + 1] - want.green()) <= 4 &&
                    std::abs(px->rgba[i + 2] - want.blue()) <= 4;
    return hex(px->rgba[i], px->rgba[i + 1], px->rgba[i + 2]) + " (want " + hex(want.red(), want.green(), want.blue()) +
           ")" + (ok ? "" : " MISMATCH");
  }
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
      // L3 + L1: the log lives in the tab's right column; the window's bottom pane is not shown on this tab.
      const float width = float(win(A).size().width) / win(A).scale_factor();
      record("log-pane-place",
             w.get_bottom_log_height() < 0.5f && w.get_log_x() > 0.6f * width && w.get_log_height() >= 100.0f &&
                 w.get_log_y() + w.get_log_height() <= w.get_status_y() + 0.5f,
             "tab log at x " + std::to_string(int(w.get_log_x())) + " of " + std::to_string(int(width)) + ", " +
                 std::to_string(int(w.get_log_height())) + " px high, above the status bar; window's bottom pane " +
                 std::to_string(int(w.get_bottom_log_height())) + " px");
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
    {  // L1 (gui.md §2.12 "Menu order"): the familiar menu order, with macOS's Edit and Window.
      std::string order;
      const auto all = native_menu_titles();
      for (size_t i = 1; i < all.size(); ++i) order += (order.empty() ? "" : ", ") + all[i];
      record("menu-order", order == "File, Edit, Favorites, View, Navigate, Tree, Solver, Analysis, Window, Help",
             "native menu bar after the app menu: " + order);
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

  // ---- L4 (ui_layout_plan.md §3.7): the app windows and dialogs in both themes -----------------------------
  // Settings (each tab), About, Keyboard Shortcuts, What the Numbers Mean and the confirmation dialog, each
  // switched to Light and to Dark on its own window (globals are per window; the stored setting is not
  // touched), with a screenshot of each: l4_<screen>_{light,dark}.png. Then the new Settings controls.
  {
    auto theme_of = [](auto& handle, bool dark) {
      handle->template global<ThemeState>().set_id(dark ? ThemeId::Dark : ThemeId::Light);
    };
    const char* const tabs[] = {"appearance", "data", "solver", "files", "shortcuts"};
    for (int t = 0; t < 5; ++t)
      l4_screens.push_back({std::string("settings_") + tabs[t],
                            [this, t, theme_of](bool dark) {
                              app.show_settings(t);
                              auto* s = app.settings_window();
                              if (!s) return false;
                              (*s)->set_select_tab(t);
                              theme_of(*s, dark);
                              return true;
                            },
                            [this]() -> const slint::Window* {
                              auto* s = app.settings_window();
                              return s ? &(*s)->window() : nullptr;
                            },
                            [this] {
                              if (auto* s = app.settings_window()) (*s)->hide();
                            }});
    l4_screens.push_back({"about",
                          [this, theme_of](bool dark) {
                            app.show_about();
                            auto* a = app.about_window();
                            if (!a) return false;
                            theme_of(*a, dark);
                            return true;
                          },
                          [this]() -> const slint::Window* {
                            auto* a = app.about_window();
                            return a ? &(*a)->window() : nullptr;
                          },
                          [this] {
                            if (auto* a = app.about_window()) (*a)->hide();
                          }});
    l4_screens.push_back({"shortcuts",
                          [this, theme_of](bool dark) {
                            app.show_shortcuts();
                            auto* w = app.shortcuts_window();
                            if (!w) return false;
                            theme_of(*w, dark);
                            return true;
                          },
                          [this]() -> const slint::Window* {
                            auto* w = app.shortcuts_window();
                            return w ? &(*w)->window() : nullptr;
                          },
                          [this] {
                            if (auto* w = app.shortcuts_window()) (*w)->hide();
                          }});
    l4_screens.push_back({"numbers",
                          [this, theme_of](bool dark) {
                            app.show_numbers();
                            auto* w = app.numbers_window();
                            if (!w) return false;
                            theme_of(*w, dark);
                            return true;
                          },
                          [this]() -> const slint::Window* {
                            auto* w = app.numbers_window();
                            return w ? &(*w)->window() : nullptr;
                          },
                          [this] {
                            if (auto* w = app.numbers_window()) (*w)->hide();
                          }});
    l4_screens.push_back({"confirm",
                          [this, theme_of](bool dark) {
                            if (!app.confirm_dialog() || !(*app.confirm_dialog())->window().is_visible()) {
                              ConfirmSpec spec;
                              spec.message = "Do you want to save the changes to “gate”?";
                              spec.detail = "Your changes are lost if you don't save them.";
                              app.confirm(spec, [](DialogChoice) {});
                            }
                            auto* c = app.confirm_dialog();
                            if (!c) return false;
                            theme_of(*c, dark);
                            return true;
                          },
                          [this]() -> const slint::Window* {
                            auto* c = app.confirm_dialog();
                            return c ? &(*c)->window() : nullptr;
                          },
                          [this] { app.answer_confirm(DialogChoice::kCancel); }});
  }
  for (const bool dark : {false, true}) {
    for (size_t i = 0; i < l4_screens.size(); ++i) {
      const std::string stem = "l4_" + l4_screens[i].name + (dark ? "_dark" : "_light");
      add("l4-open-" + stem, [this, i, dark] { return l4_screens[i].open(dark); });
      add("l4-shot-" + stem, [this, i, stem] {
        if (waited < 2) return false;  // the std widgets' colour animations after the theme switch settle
        const slint::Window* w = l4_screens[i].window();
        if (w && w->is_visible() && shot(*w, stem + ".png"))
          l4_shots.push_back(stem);
        else
          l4_missing.push_back(stem);
        l4_screens[i].close();
        return true;
      });
    }
  }
  add("l4-dialog-themes", [this] {
    std::string shots;
    for (const auto& s : l4_shots) shots += (shots.empty() ? "" : ", ") + s;
    std::string missing;
    for (const auto& s : l4_missing) missing += (missing.empty() ? "" : ", ") + s;
    record("l4-dialog-themes", l4_missing.empty() && l4_shots.size() == 2 * l4_screens.size(),
           std::to_string(l4_shots.size()) + " screenshots in light and dark (" + shots + ")" +
               (missing.empty() ? std::string() : "; NOT taken: " + missing));
    app.set_settings(app.settings());  // every window back on the stored theme
    app.show_settings(0);
    return true;
  });
  // The new Settings controls (Appearance: EV, equity and range maps, Cards; Files: the save modes) reach the
  // stored settings; the browser layout row is the U8 placeholder (Large, disabled).
  add("l4-settings-controls", [this] {
    auto* s = app.settings_window();
    if (!s) return false;
    if (waited < 2) return false;
    const gs::app::Settings before = app.settings();
    auto& w = **s;
    const bool layout = w.get_layout_index() == 1;
    const auto names = w.get_save_mode_names();
    const bool modes = names->row_count() == 3 && std::string(*names->row_data(1)) == "Full (Pio: full save)";
    w.set_heat_index(1);
    w.set_deck_index(before.appearance.four_colour_deck ? 0 : 1);
    w.invoke_apply();
    const auto saved = gs::app::load_settings(app.model().paths().settings_file);
    const bool heat = app.settings().appearance.heat_palette == gs::app::HeatScale::Palette::kRedGreen &&
                      saved.appearance.heat_palette == gs::app::HeatScale::Palette::kRedGreen;
    const bool deck = app.settings().appearance.four_colour_deck != before.appearance.four_colour_deck &&
                      saved.appearance.four_colour_deck != before.appearance.four_colour_deck;
    record("l4-settings-controls", layout && modes && heat && deck,
           std::string("Appearance: browser layout ") + (layout ? "Large (U8 placeholder)" : "NOT Large") +
               "; EV, equity and range maps -> Red–green " + (heat ? "stored" : "NOT stored") + "; Cards -> " +
               (deck ? "the other deck, stored" : "NOT stored") + "; Files: default save mode lists " +
               std::to_string(names->row_count()) + " modes (" + (modes ? "Pio names in brackets" : "WRONG names") + ")");
    app.set_settings(before);
    w.hide();
    return true;
  });

  // ---- S2 U4b: the browser's content views (ui/browser/views.slint, browser_views.cpp) -------------------
  // Driven through pointer and key events on the window: the VIEW column (mode rows, grid player and units
  // segments, Show Folded Hands), the NODE panel's Refresh, the dock tabs, the cell context menu (a real
  // right click on Linux) and the Okabe-Ito preset through the Settings window.
  add("u4b-view-column", [this] {
    if (A->browser().loading()) return false;
    A->window()->invoke_focus_browser();
    const auto g = vb().get_geometry();
    events.clear();
    click(win(A), g.modes.x + 40, g.modes.y + 2.5f * g.row);  // the third row: EV
    return true;
  });
  add("u4b-view-column-check", [this] {
    if (A->browser().loading() || waited < 2) return false;
    const auto& v = vb();
    const auto ev = v.get_modes()->row_data(2);
    const bool mode = saw("command:view.mode.ev") && A->browser().view().mode == gs::app::ViewMode::kEv &&
                      ev && ev->checked && v.get_show_heat();
    // Value views colour the whole in-range cell with its heat colour (not the darkened backdrop).
    int checked = 0, wrong = 0;
    if (const auto px = grab(win(A))) {
      const float sc = win(A).scale_factor();
      const auto gr = v.get_geometry().grid;
      const float cw = gr.width / 13, ch = gr.height / 13;
      const auto cells = v.get_grid_cells();
      for (int k = 0; k < 169; ++k) {
        const auto c = cells->row_data(size_t(k));
        if (!c || c->state != 0) continue;
        const int x = int((gr.x + (k % 13 + 0.85f) * cw) * sc), y = int((gr.y + (k / 13 + 0.45f) * ch) * sc);
        if (x < 0 || y < 0 || x >= px->width || y >= px->height) continue;
        const size_t i = (size_t(y) * size_t(px->width) + size_t(x)) * 4;
        ++checked;
        wrong += std::abs(px->rgba[i] - c->background.red()) + std::abs(px->rgba[i + 1] - c->background.green()) +
                     std::abs(px->rgba[i + 2] - c->background.blue()) >
                 30;
      }
    }
    record("u4b-view-column", mode && checked > 20 && wrong == 0,
           "click on the VIEW column's EV row -> view.mode.ev, the row checked, the heat legend shown; " +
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
    const auto pct = v.get_units()->row_data(1);
    const bool space = saw("command:view.units") && A->browser().view().units == gs::app::Units::kPotPercent &&
                       pct && pct->checked && std::string(v.get_node_ev_header()) == "EV (% pot)";
    const auto g = v.get_geometry();
    events.clear();
    click(win(A), g.units.x + g.units.width * (0.5f / 3), g.units.y + g.units.height / 2);  // chips
    u4b_ok = space;
    return true;
  });
  add("u4b-units-check", [this] {
    if (A->browser().loading() || waited < 1) return false;
    const auto chips = vb().get_units()->row_data(0);
    record("u4b-units", u4b_ok && saw("command:view.units.chips") && chips && chips->checked &&
                            A->browser().view().units == gs::app::Units::kChips,
           "Space in the browser -> view.units (% pot, NODE header 'EV (% pot)'); click on the 'chips' segment -> "
           "view.units.chips");
    const auto g = vb().get_geometry();
    events.clear();
    click(win(A), g.players.x + g.players.width * (2.5f / 4), g.players.y + g.players.height / 2);  // IP
    return true;
  });
  add("u4b-grid-player", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || waited < 1) return false;
    const auto& v = vb();
    const auto ip = v.get_players()->row_data(2);
    const auto seat = v.get_node_seats()->row_data(1);
    record("u4b-grid-player", saw("command:view.grid.ip") && ip && ip->checked && s->grid.seat == 1 && seat &&
                                  seat->shown && std::string(v.get_heading()).find("IP") == 0,
           "click on the grid player's IP segment -> view.grid.ip, the grid shows seat 1 ('" +
               std::string(v.get_heading()).substr(0, 40) + "'), the NODE panel marks it");
    const auto g = v.get_geometry();
    click(win(A), g.players.x + g.players.width * (0.5f / 4), g.players.y + g.players.height / 2);  // Actor
    A->command("view.mode.strategy");
    events.clear();
    click(win(A), g.refresh.x + g.refresh.width / 2, g.refresh.y + g.refresh.height / 2);
    return true;
  });
  add("u4b-refresh", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || waited < 2) return false;
    const auto& v = vb();
    const std::string note(v.get_node_values_note());
    record("u4b-refresh", saw("command:nav.refresh") && note == "values @ it " + std::to_string(s->node().iteration) &&
                              v.get_node_values_state() == int(gs::app::ValuesState::kCurrent) && v.get_refresh_enabled(),
           "click on the NODE panel's Refresh -> nav.refresh -> '" + note + "'");
    A->browser().go_to(u4b_folded_path);
    return true;
  });
  add("u4b-folded", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || s->node().header.path != u4b_folded_path) return false;
    const auto g = vb().get_geometry();
    events.clear();
    click(win(A), g.folded.x + 30, g.folded.y + g.folded.height / 2);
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
    const bool on = saw("command:view.folded_hands") && app.settings().data.show_folded_hands && v.get_folded().checked;
    // The stub engine's strategies are never pure, so its lines fold no class completely: the outline count
    // is then 0 (the drawing of outlined cells is checked by the component testbed, --gallery).
    record("u4b-folded-hands", on && outlined == want.size() && A->views().folded() == want,
           "click on 'Folded hands' at " + u4b_folded_path + " -> the setting on, " + std::to_string(outlined) +
               " classes outlined = the app core's folded_classes of the grid's seat" +
               (want.empty() ? " (none: the stub engine never folds a class completely)" : ""));
    shot(win(A), "u4b_folded_hands.png");
    const auto g = v.get_geometry();
    click(win(A), g.folded.x + 30, g.folded.y + g.folded.height / 2);  // off again
    A->command("nav.root");
    return true;
  });
  add("u4b-dock", [this] {
    if (A->browser().loading() || waited < 1) return false;
    const auto& v = vb();
    const bool off = !app.settings().data.show_folded_hands && v.get_grid_outlined()->row_count() == 0;
    const auto g = v.get_geometry();
    events.clear();
    const float tw = g.dock_tabs.width / 4;
    click(win(A), g.dock_tabs.x + 1.5f * tw, g.dock_tabs.y + g.dock_tabs.height / 2);  // Runouts (v0.2)
    const bool disabled = !saw_prefix("dock-tab:") && v.get_dock_tab() == gs::app::kDockLogTab;
    click(win(A), g.dock_tabs.x + 3.5f * tw, g.dock_tabs.y + g.dock_tabs.height / 2);  // Log
    record("u4b-dock", off && disabled && saw("dock-tab:3") && v.get_dock_tab() == gs::app::kDockLogTab &&
                           g.log.height > 60 && A->window()->get_log_lines()->row_count() > 5,
           "Folded hands off again; dock: the v0.2 Runouts tab ignores the click, the Log tab shows " +
               std::to_string(A->window()->get_log_lines()->row_count()) + " lines in " + std::to_string(int(g.log.height)) + " px");
    // Cell context menu: hover AJs (the menu is for the cell under the pointer).
    const auto gr = g.grid;
    win(A).dispatch_pointer_move_event(
        slint::LogicalPosition(slint::Point<float>{gr.x + 3.5f * gr.width / 13, gr.y + 0.5f * gr.height / 13}));
    saved_clipboard = std::string(A->window()->invoke_paste_from_clipboard());
    return true;
  });
  add("u4b-cell-menu", [this] {
    if (waited < 1) return false;
    const auto& v = vb();
    const auto first = v.get_menu_copy()->row_data(0);
    u4b_ok = A->views().context_cell() == gs::app::class_at(0, 3) && first &&
             std::string(first->title) == "Copy Range of AJs (Pio)" && first->enabled;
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
    click(win(A), u4b_menu_x + 30, u4b_menu_y + 14);  // the first item: Copy Range of AJs (Pio)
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
           "hover AJs -> the menu reads 'Copy Range of AJs (Pio)'; its item -> clipboard '" + got.substr(0, 60) + "'");
#else
           "hover AJs, right click -> menu -> 'Copy Range of AJs (Pio)' -> clipboard '" + got.substr(0, 60) + "'");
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
      (*s)->set_palette_index(0);
      (*s)->invoke_apply();
      (*s)->hide();
    }
    return true;
  });
  // ---- end S2 U4b ----------------------------------------------------------------------------------------
#ifndef __APPLE__
  add("context-menu-tab", [this] {
    A->command("view.tab.tree");  // the tab's log (right column)
    return true;
  });
  add("context-menu", [this] {
    events.clear();
    auto& w = *A->window();
    record("log-pane-height", w.get_log_height() >= 100.0f && w.get_bottom_log_height() < 0.5f,
           "Tree tab: its log is " + std::to_string(int(w.get_log_height())) +
               " px high, the window's bottom pane " + std::to_string(int(w.get_bottom_log_height())) + " px");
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
