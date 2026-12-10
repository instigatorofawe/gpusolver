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
#include "app/features.hpp"
#include "app/file_io.hpp"
#include "app/line_view.hpp"
#include "app/pk_combo.hpp"
#include "app/settings.hpp"
#include "app/spot_document.hpp"
#include "app/views.hpp"
#include "document.hpp"
#include "file_dialog.hpp"
#include "gate_tree.hpp"  // S2 U3
#include "gate_nav.hpp"  // S2 U4a
#include "gate_u5.hpp"   // U5
#include "gate_u7.hpp"   // U7
#include "gate_u8.hpp"   // U8
#include "gate_u9.hpp"   // U9
#include "gate_u10.hpp"  // U10
#include "gate_u11.hpp"  // U11
#include "gate_u15.hpp"  // U15
#include "gate_mc7.hpp"  // MC7
#include "gate_ua4.hpp"  // UA4
#include "gate_mc18.hpp"  // MC18
#include "gate_ua6.hpp"  // UA6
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
  int u4b_row = 0, u4b_other = 1, u4b_palette_before = 0;
  ViewsProbeRect probe(int slot) const { return views_probe(vb(), slot); }
  // Moves the pointer to the centre of grid cell `cell` (the grid's columns from the model, rows from the
  // count).
  void hover_cell(int cell) {
    if (cell < 0) return;
    const auto& v = vb();
    const auto gr = v.get_geometry().grid;
    const int cols = std::max(1, int(v.get_grid_columns()));
    const int rows = std::max(1, (int(v.get_grid_cells()->row_count()) + cols - 1) / cols);
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(
        slint::Point<float>{gr.x + (float(cell % cols) + 0.5f) * gr.width / float(cols),
                            gr.y + (float(cell / cols) + 0.5f) * gr.height / float(rows)}));
  }
  // The first grid cell of a class of `kind` in the shown range (any of the kind when none is).
  int cell_of_kind(gs::app::ClassKind kind) const {
    const auto cells = vb().get_grid_cells();
    for (const bool in_range : {true, false})
      for (int k = 0; k < int(cells->row_count()); ++k)
        if (gs::app::class_table()[size_t(k)].kind == kind &&
            (!in_range || cells->row_data(size_t(k))->state == 0))
          return k;
    return -1;
  }
  // How the combo tiles' lines fit (ComboTile line-fit, views_tile_fit): lines with their label, the short
  // label, the swatch alone, the value elided (a failure), left for "+N", and shown lines never reported (a
  // failure).
  struct TileText {
    int tiles = 0, label = 0, short_label = 0, swatch = 0, elided = 0, more = 0, unreported = 0;
    bool ok() const { return elided == 0 && unreported == 0; }
    std::string str() const {
      return std::to_string(tiles) + " tiles: " + std::to_string(label) + " lines with the label, " +
             std::to_string(short_label) + " short, " + std::to_string(swatch) + " swatch only, " +
             std::to_string(elided) + " elided, " + std::to_string(more) + " in +N" +
             (unreported ? ", " + std::to_string(unreported) + " NOT reported" : "");
    }
  };
  TileText tile_text() const {
    TileText r;
    const auto tiles = vb().get_tiles();
    r.tiles = int(tiles->row_count());
    for (int i = 0; i < r.tiles && i < views_slot::kTileProbes; ++i) {
      const auto t = tiles->row_data(size_t(i));
      if (!t) continue;
      for (int k = 0; k < int(t->lines->row_count()) && k < views_slot::kTileLineProbes; ++k)
        switch (views_tile_fit(vb(), i, k)) {
          case 0:
            ++r.more;
            break;
          case 1:
            ++r.label;
            break;
          case 2:
            ++r.short_label;
            break;
          case 3:
            ++r.swatch;
            break;
          case 4:
            ++r.elided;
            break;
          default:
            ++r.unreported;
            break;
        }
    }
    return r;
  }
  // L2.
  int l2_cell = -1;
  std::map<std::string, std::string> l2_text;  // theme -> the scenes' tile text
  std::map<std::string, bool> l2_text_ok;
  bool l2_ok = false, l2_hover_before = true;
  std::string l2_detail, l2_turn_path = "X/X/D8d";
  std::optional<gs::app::UiTheme> l2_theme_before;
  // Browser follow-up (docs/design/ui_browser_followup.md).
  std::optional<gs::app::UiTheme> fu_theme_before;
  bool fu_ok = false, fu_node_ok = false;
  std::string fu_detail, fu_node_detail, fu_chance_path = "X/X";
  // The pixel at (x, y) in logical px of window A against `want` (per channel, `tol`): "#rrggbb" and a match.
  std::pair<std::string, bool> pixel_at(float x, float y, const slint::Color& want, int tol) {
    const auto px = grab(win(A));
    const float sc = win(A).scale_factor() > 0 ? win(A).scale_factor() : 1.0f;
    if (!px) return {"no snapshot", false};
    const int ix = int(x * sc), iy = int(y * sc);
    if (ix < 0 || iy < 0 || ix >= px->width || iy >= px->height) return {"outside", false};
    const size_t i = (size_t(iy) * size_t(px->width) + size_t(ix)) * 4;
    char buf[8];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", px->rgba[i], px->rgba[i + 1], px->rgba[i + 2]);
    return {buf, std::abs(px->rgba[i] - want.red()) <= tol && std::abs(px->rgba[i + 1] - want.green()) <= tol &&
                     std::abs(px->rgba[i + 2] - want.blue()) <= tol};
  }
  slint::PhysicalSize l2_size{}, l2_size0{};
  // The window has a size the gate did not ask for (a tiling window manager such as AeroSpace overrides
  // set_size): the requested logical size is l2_want.
  float l2_want_w = 1280, l2_want_h = 840;
  bool l2_wm_sized() {
    const float sf = win(A).scale_factor(), W = float(win(A).size().width) / sf,
                H = float(win(A).size().height) / sf;
    return std::abs(W - l2_want_w) > 2 || std::abs(H - l2_want_h) > 2;
  }
  // The Browser's proportions (ui_layout_plan.md §3.2): square cells, the top row about 120 px whatever the
  // window's height (the grid takes the rest). "" when they hold, else what is off.
  std::string l2_proportions(float* cw_out = nullptr, float* ch_out = nullptr, float* row_out = nullptr) {
    const auto& v = vb();
    const auto g = v.get_geometry();
    const int n = std::max(1, v.get_grid_columns());
    const float cw = g.grid.width / float(n),
                ch = g.grid.height / float(std::max(1, (int(v.get_grid_cells()->row_count()) + n - 1) / n));
    const auto info_box = probe(views_slot::kNodeInfo);
    if (cw_out) *cw_out = cw;
    if (ch_out) *ch_out = ch;
    if (row_out) *row_out = info_box.h;
    // Square cells need a landscape window like the gate's 1280 x 840 (a window manager may keep another
    // shape: the caller then reports the cells as INFO); the top row's height holds at any size.
    std::string bad;
    if (!(ch > 0 && cw / ch > 0.85f && cw / ch < 1.15f) && !l2_wm_sized()) bad += "square cells (0.85-1.15)";
    if (!info_box.valid() || info_box.h > 140.0f)
      bad += std::string(bad.empty() ? "" : ", ") + "top row <= 140 px";
    return bad;
  }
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
  Document* J = nullptr;  // bare_spot.json (gs.spot/2): File ▸ Save goes through Save As
  Document* L = nullptr;  // MC0b: old_solution.isol (gs.sol/1), its open fails in the window
  bool legacy_spot_refused = false;
  std::string legacy_spot_msg;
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
  // Settings controls (Appearance: Browser layout, EV/equity/range maps, Cards; unbuilt Vertical browsing hidden).
  add("l4-settings-controls", [this] {
    auto* s = app.settings_window();
    if (!s) return false;
    if (waited < 2) return false;
    const gs::app::Settings before = app.settings();
    auto& w = **s;
    const bool layout_shown = w.get_show_layout_setting();
    const bool vertical_hidden = !w.get_show_vertical_browsing_setting();
    const auto names = w.get_save_mode_names();
    const bool modes = names->row_count() == 2 && std::string(*names->row_data(0)) == "Standard" &&
                       std::string(*names->row_data(1)) == "Full";
    w.set_layout_index(2);  // Small
    w.set_heat_index(1);
    w.set_deck_index(before.appearance.four_colour_deck ? 0 : 1);
    w.set_save_mode_index(1);
    w.invoke_apply();
    const auto saved = gs::app::load_settings(app.model().paths().settings_file);
    const bool layout_saved =
        app.settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kSmall &&
        saved.appearance.browser_layout == gs::app::BrowserLayoutMode::kSmall;
    const bool heat = app.settings().appearance.heat_palette == gs::app::HeatScale::Palette::kRedGreen &&
                      saved.appearance.heat_palette == gs::app::HeatScale::Palette::kRedGreen;
    const bool deck = app.settings().appearance.four_colour_deck != before.appearance.four_colour_deck &&
                      saved.appearance.four_colour_deck != before.appearance.four_colour_deck;
    const bool save_mode = app.settings().files.default_save_mode == gs::api::SaveMode::kFull &&
                           saved.files.default_save_mode == gs::api::SaveMode::kFull;
    record("l4-settings-controls", layout_shown && layout_saved && vertical_hidden && modes && heat && deck && save_mode,
           std::string("Appearance: browser layout ") + (layout_shown ? "shown" : "HIDDEN") +
               (layout_saved ? " (Small stored)" : " (NOT stored)") +
               "; Shortcuts: vertical browsing " + (vertical_hidden ? "hidden" : "SHOWN") +
               "; EV, equity and range maps -> Red–green " + (heat ? "stored" : "NOT stored") + "; Cards -> " +
               (deck ? "the other deck, stored" : "NOT stored") + "; Files: " +
               std::to_string(names->row_count()) + " available save modes (" +
               (modes && save_mode ? "Standard, Full; default Full stored" : "WRONG modes") + ")");
    app.set_settings(before);
    w.hide();
    return true;
  });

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
  // ---- L2: the Browser layout (ui_layout_plan.md §3.2) ---------------------------------------------------
  // The three columns and the top row where Pio puts them, the node info box (heading, node id, Board, pot,
  // stacks, Refresh), the data buttons and options, the combo tiles (every combo at once), the board's card
  // chips, the node id's copies; then screenshots of each data view, the turn and the picker in both themes.
  // The proportions are checked at the gate's usual 1280 x 840 whatever size the window manager gave the
  // window (a tiling manager such as AeroSpace tiles it to half a screen); the size is restored after L2.
  add("l2-size", [this] {
    l2_size0 = win(A).size();
    l2_want_w = 1280;
    l2_want_h = 840;
    win(A).set_size(slint::LogicalSize({l2_want_w, l2_want_h}));
    return true;
  });
  add("l2-layout", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || A->browser().path() != "-" || waited < 2) return false;
    const auto& v = vb();
    const auto g = v.get_geometry();
    const float W = float(win(A).size().width) / win(A).scale_factor();
    float cw = 0, ch = 0, row = 0;
    const std::string proportions = l2_proportions(&cw, &ch, &row);
    const auto info_box = probe(views_slot::kNodeInfo), line = probe(views_slot::kLine),
               f1 = probe(views_slot::kFrameCombo), f2 = probe(views_slot::kFrameRunouts),
               graph = probe(views_slot::kGraph), strat = probe(views_slot::kStrategy0),
               board = probe(views_slot::kBoardButton), id = probe(views_slot::kNodeId),
               refresh = probe(views_slot::kRefresh);
    std::string bad;
    const auto need = [&bad](bool ok, const char* what) {
      if (!ok) bad += std::string(bad.empty() ? "" : ", ") + what;
    };
    need(g.grid.x < 0.03f * W && g.grid.x + g.grid.width > 0.40f * W && g.grid.x + g.grid.width < 0.50f * W, "grid x 0-47%");
    need(proportions.empty(), proportions.c_str());
    need(info_box.valid() && info_box.x < 0.05f * W && info_box.y + info_box.h <= g.grid.y, "node info top left");
    need(line.valid() && line.x > info_box.x + info_box.w - 1 && line.y < g.grid.y, "line right of the node info");
    if (gs::app::feature_available(gs::app::Feature::kRunouts))
      need(f1.valid() && f2.valid() && f1.x > line.x + line.w - 1 && f2.x > f1.x, "two frames right of the line");
    else
      need(!f1.valid() && !f2.valid(), "unbuilt U10 runout frames hidden");
    need(board.valid() && id.valid() && refresh.valid(), "Board, node id, Refresh");
    need(strat.valid() && strat.x > g.grid.x + g.grid.width && strat.x < 0.75f * W, "data buttons in the middle column");
    need(graph.valid() && graph.x > g.grid.x + g.grid.width && graph.x < 0.75f * W, "graph slot in the middle column");
    need(g.summary.x > 0.72f * W && g.combo.x > 0.72f * W, "action boxes and Combos in the right column");
    need(g.tiles.x > g.grid.x + g.grid.width && g.tiles.x < 0.75f * W && g.tiles.height > 100, "combo tiles in the middle");
    // Data buttons: Strategy, Strategy+EV, S+R, Compare (U15), then Range / Eq / EV per seat (Blockers hidden).
    const auto ds = v.get_data_strategy();
    need(ds->row_count() == 4 && ds->row_data(0)->enabled && ds->row_data(1)->enabled &&
             ds->row_data(2)->enabled && ds->row_data(3)->enabled &&
             std::string(ds->row_data(0)->title) == "Strategy" &&
             std::string(ds->row_data(1)->title) == "Strategy+EV" &&
             std::string(ds->row_data(2)->title) == "S+R" &&
             std::string(ds->row_data(3)->title) == "Compare",
         "Strategy, Strategy+EV, S+R, Compare on");
    bool rows = v.get_data_seats()->row_count() == s->node().seats.size();
    for (size_t r = 0; rows && r < v.get_data_seats()->row_count(); ++r) {
      const auto b = v.get_data_seats()->row_data(r)->buttons;
      rows = b->row_count() == 3 && std::string(b->row_data(0)->title) == "Range" &&
             std::string(b->row_data(1)->title) == "Eq" && std::string(b->row_data(2)->title) == "EV" &&
             !probe(views_slot::kSeat0 + views_slot::kSeatButtons * int(r) + 3).valid();
      for (int k = 0; rows && k < 3; ++k)
        rows = probe(views_slot::kSeat0 + views_slot::kSeatButtons * int(r) + k).valid();
    }
    need(rows, "a Range / Eq / EV row per seat (Blockers hidden)");
    const auto op = v.get_options();
    need(op->row_count() == 4 && op->row_data(0)->enabled && op->row_data(1)->enabled &&
             op->row_data(2)->enabled && op->row_data(3)->enabled,
         "refresh on click + U15 weight options shown");
    need(v.get_suit_rows()->row_count() == 2 && probe(views_slot::kSuit0).valid(), "suit rows");
    // Node info texts.
    need(std::string(v.get_node_heading()).find("Decision") != std::string::npos, "heading '... Decision'");
    need(std::string(v.get_node_pot_line()).starts_with("Pot ") && std::string(v.get_node_stacks_line()).starts_with("Stacks "),
         "pot and stacks lines");
    need(v.get_node_board_cards()->row_count() == s->node().header.board.size() &&
             probe(views_slot::kBoardCard0).valid(), "board cards");
    need(v.get_dock_tabs()->row_count() == 2 && v.get_dock_tab() == gs::app::kDockCombosTab, "tabs Range Explorer | Combos");
    if (l2_wm_sized())
      info("l2-proportions", "the window manager kept the window at " + std::to_string(int(W)) + " x " +
                                 std::to_string(int(float(win(A).size().height) / win(A).scale_factor())) +
                                 " instead of 1280 x 840: cells " + std::to_string(int(cw)) + "x" +
                                 std::to_string(int(ch)) + " not checked for squareness (top row " +
                                 std::to_string(int(row)) + " px still checked)");
    record("l2-layout", bad.empty(),
           bad.empty()
               ? "grid " + std::to_string(int(g.grid.x)) + "-" +
                     std::to_string(int(g.grid.x + g.grid.width)) + " of " + std::to_string(int(W)) +
                     " px, cells " + std::to_string(int(cw)) + "x" + std::to_string(int(ch)) + ", top row " +
                     std::to_string(int(row)) + " px; " +
                     std::string(gs::app::feature_available(gs::app::Feature::kRunouts)
                                     ? "node info, line, two frames on top"
                                     : "node info, line on top") +
                     "; data buttons, options, "
                     "graph, tiles in the middle; action boxes, tabs on the right; heading '" +
                     std::string(v.get_node_heading()) + "', '" + std::string(v.get_node_pot_line()) + "'"
               : "wrong: " + bad + " (grid " + std::to_string(int(g.grid.width)) + "x" +
                     std::to_string(int(g.grid.height)) + " at y " + std::to_string(int(g.grid.y)) +
                     ", cells " + std::to_string(int(cw)) + "x" + std::to_string(int(ch)) + ", top row " +
                     std::to_string(int(row)) + " px, window " + std::to_string(int(W)) + " wide)");
    // The node id: a click turns the text into a field.
    events.clear();
    click(win(A), id.cx(), id.cy());
    return true;
  });
  add("l2-node-id", [this] {
    if (waited < 1) return false;
    l2_ok = A->window()->get_node_field_focused();
    A->window()->invoke_focus_browser();
    saved_clipboard = std::string(A->window()->invoke_paste_from_clipboard());
    A->window()->invoke_copy_to_clipboard(slint::SharedString(""));
    events.clear();
#ifndef __APPLE__
    // Right click on the node id ▸ its first item, Copy Node ID (r:0 form), through the real menu.
    const auto id = probe(views_slot::kNodeId);
    u4b_menu_x = id.x + 16.0f;
    u4b_menu_y = id.cy();
    click(win(A), u4b_menu_x, u4b_menu_y, slint::PointerEventButton::Right);
#else
    // macOS: the menu is a native NSMenu popup (modal tracking loop); its item runs as a command here.
    A->command("browser.copy_node_id:pio");
#endif
    return true;
  });
#ifndef __APPLE__
  add("l2-node-id-menu", [this] {
    if (waited < 1) return false;
    shot(win(A), "l2_node_id_menu.png");
    click(win(A), u4b_menu_x + 30, u4b_menu_y + 14);  // the first item
    return true;
  });
#endif
  add("l2-node-id-check", [this] {
    if (waited < 1) return false;
    const bool focused = l2_ok;
    const std::string pio(A->window()->invoke_paste_from_clipboard());
    const bool via_menu = saw("command:browser.copy_node_id:pio");
    A->command("browser.copy_node_id:canonical");
    const std::string canon(A->window()->invoke_paste_from_clipboard());
    A->command("browser.copy_node_link");
    const std::string link(A->window()->invoke_paste_from_clipboard());
    const bool linked = link.starts_with("isolver://open?sol=");
    record("l2-node-id",
           focused && via_menu && pio == A->browser().node_id(gs::app::NodeIdForm::kPio) &&
               canon == A->browser().node_id(gs::app::NodeIdForm::kCanonical),
           std::string("click on the node id -> the field ") + (focused ? "focused" : "NOT focused") +
#ifndef __APPLE__
               "; right click ▸ Copy Node ID (r:0 form) '" +
#else
               "; Copy Node ID (r:0 form; macOS: the native menu's item as a command) '" +
#endif
               pio + "', (canonical) '" + canon + "'");
    info("l2-node-link", linked ? "Copy Link to Node '" + link + "'"
                                : "Copy Link to Node: no saved solution in the gate's job (status message instead)");
    A->window()->invoke_copy_to_clipboard(slint::SharedString(saved_clipboard));
    return true;
  });
  // Combo tiles: every combo of the hovered class in one grid (user decision at the L2 + L4 integration), in
  // the app core's shape (gs::app::tile_grid: suited 2 x 2, pair 3 x 2, offsuit 3 x 4). Hover a class of each
  // kind in the acting range; each tile (ViewsProbe kTile0 + i, as laid out) must lie inside the tiles panel
  // and not overlap another. Then ⌥: the tiles stay on the class while the pointer moves to another one.
  for (const gs::app::ClassKind kind :
       {gs::app::ClassKind::kSuited, gs::app::ClassKind::kPair, gs::app::ClassKind::kOffsuit}) {
    const std::string kn = kind == gs::app::ClassKind::kSuited ? "suited"
                           : kind == gs::app::ClassKind::kPair ? "pair"
                                                               : "offsuit";
    add("l2-tiles-hover-" + kn, [this, kind] {
      l2_cell = cell_of_kind(kind);
      hover_cell(l2_cell);
      return true;
    });
    add("l2-tiles-" + kn, [this, kn] {
      if (waited < 2) return false;
      const auto& v = vb();
      const std::string name = l2_cell >= 0 ? gs::app::class_table()[size_t(l2_cell)].name : "-";
      const int n = int(v.get_tiles()->row_count());
      const int want = l2_cell >= 0 ? gs::app::class_table()[size_t(l2_cell)].count : -1;
      const gs::app::TileGrid g = gs::app::tile_grid(want);
      const auto panel = v.get_geometry().tiles;
      int inside = 0, overlaps = 0;
      float tw = 0, th = 0;
      std::vector<ViewsProbeRect> rects;
      for (int i = 0; i < n && i < views_slot::kTileProbes; ++i) {
        const ViewsProbeRect r = probe(views_slot::kTile0 + i);
        rects.push_back(r);
        tw = r.w, th = r.h;
        inside += r.valid() && r.x >= panel.x - 0.5f && r.y >= panel.y - 0.5f &&
                  r.x + r.w <= panel.x + panel.width + 0.5f && r.y + r.h <= panel.y + panel.height + 0.5f;
      }
      for (size_t a = 0; a < rects.size(); ++a)
        for (size_t b = a + 1; b < rects.size(); ++b)
          overlaps +=
              rects[a].x + rects[a].w > rects[b].x + 0.5f && rects[b].x + rects[b].w > rects[a].x + 0.5f &&
              rects[a].y + rects[a].h > rects[b].y + 0.5f && rects[b].y + rects[b].h > rects[a].y + 0.5f;
      // The reference product's order, read off the tiles' cards: offsuit one row per suit of the high card
      // (A♠K♥ A♠K♦ A♠K♣ / A♥K♠ …), pairs by the second suit (Q♠Q♥ Q♠Q♦ Q♥Q♦ / Q♠Q♣ …), suited ♠ ♥ / ♦ ♣.
      auto card = [&](int i, int k) {
        const auto t = v.get_tiles()->row_data(size_t(i));
        const auto c = t && size_t(k) < t->cards->row_count() ? t->cards->row_data(size_t(k)) : std::nullopt;
        return c ? std::string(c->text) : std::string("?");
      };
      std::string first_row;
      for (int i = 0; i < n && i < g.columns; ++i) first_row += (i ? " " : "") + card(i, 0) + card(i, 1);
      bool order = n == want && n >= 4;
      if (order && kn == "offsuit")
        for (int i = 0; i < n; ++i) order = order && card(i, 0) == card((i / g.columns) * g.columns, 0) &&
                                            (i % g.columns != 0 || i == 0 || card(i, 0) != card(i - 1, 0));
      if (order && kn == "pair")  // Q♠Q♥ Q♠Q♦ Q♥Q♦: the second card's suit rises along the first row
        order = card(0, 0) == card(1, 0) && card(2, 0) == card(0, 1) && card(1, 1) == card(2, 1);
      if (order && kn == "suited") order = card(0, 0) != card(1, 0) && card(1, 0) != card(2, 0);
      const bool ok = l2_cell >= 0 && std::string(v.get_tiles_title()) == name && n == want &&
                      v.get_tiles_columns() == g.columns && v.get_tiles_rows() == g.rows && inside == n &&
                      overlaps == 0 && order;
      record("l2-tiles-" + kn, ok,
             "hover " + name + " -> first row " + first_row + (order ? "" : " (WRONG order)") + ", " +
                 std::to_string(n) + " tiles of " + std::to_string(want) + " in " +
                 std::to_string(v.get_tiles_columns()) + " x " + std::to_string(v.get_tiles_rows()) +
                 " (core " + std::to_string(g.columns) + " x " + std::to_string(g.rows) + "), " +
                 std::to_string(inside) + " inside the panel " + std::to_string(int(panel.width)) + " x " +
                 std::to_string(int(panel.height)) + ", " + std::to_string(overlaps) + " overlapping; tile " +
                 std::to_string(int(tw)) + " x " + std::to_string(int(th)));
      shot(win(A), "l2_tiles_" + kn + ".png");
      if (kn == "offsuit") l2_ok = true;
      return true;
    });
  }
  // ⌥ freeze: with Alt held the pointer moves to another class and the tiles stay; let go, they follow.
  add("l2-tiles-freeze", [this] {
    l2_detail = gs::app::class_table()[size_t(std::max(l2_cell, 0))].name;
    events.clear();
    win(A).dispatch_key_press_event(u8(kc::Alt));
    hover_cell(l2_cell == 0 ? 1 : 0);  // AA (or AKs)
    return true;
  });
  add("l2-tiles-frozen", [this] {
    if (waited < 2) return false;
    const auto& v = vb();
    const std::string held(v.get_tiles_title());
    const bool marked = v.get_combo_frozen();  // the tiles' "frozen (⌥)" note
    const bool frozen = marked && held == l2_detail && v.get_tiles()->row_count() > 0;
    win(A).dispatch_key_release_event(u8(kc::Alt));
    hover_cell(l2_cell == 0 ? 1 : 0);
    l2_ok = frozen;
    l2_detail = "⌥ held, pointer on " + gs::app::class_table()[size_t(l2_cell == 0 ? 1 : 0)].name +
                " -> tiles '" + held + "' (" + (marked ? "frozen" : "NOT frozen") + ")";
    return true;
  });
  add("l2-tiles-unfrozen", [this] {
    if (waited < 2) return false;
    const auto& v = vb();
    const std::string want = gs::app::class_table()[size_t(l2_cell == 0 ? 1 : 0)].name;
    const bool follows = !v.get_combo_frozen() && std::string(v.get_tiles_title()) == want;
    record("l2-tiles-freeze", l2_ok && follows,
           l2_detail + "; ⌥ let go -> tiles '" + std::string(v.get_tiles_title()) + "' (" +
               std::to_string(v.get_tiles()->row_count()) + " tiles, " +
               std::to_string(v.get_tiles_columns()) + " x " + std::to_string(v.get_tiles_rows()) + ")");
    // Options: "Update the tiles on click only" is the refresh-on-hover setting, inverted.
    l2_hover_before = app.settings().data.refresh_on_hover;
    events.clear();
    const auto o = probe(views_slot::kOption0);
    click(win(A), o.cx(), o.cy());
    return true;
  });
  add("l2-option", [this] {
    if (waited < 1) return false;
    const auto o = vb().get_options()->row_data(0);
    const bool on = saw("command:browser.option:refresh_on_click") &&
                    app.settings().data.refresh_on_hover == !l2_hover_before && o && o->checked == l2_hover_before;
    record("l2-option", on, std::string("click on 'Update the tiles on click only' -> refresh on hover ") +
                                (app.settings().data.refresh_on_hover ? "on" : "off") + ", the box " +
                                (o && o->checked ? "checked" : "clear"));
    auto s = app.settings();
    s.data.refresh_on_hover = l2_hover_before;
    app.set_settings(s);
    A->browser().go_to(l2_turn_path);
    return true;
  });
  // The turn: the board's fourth card was dealt on this line; its chip opens the picker at that chance node.
  add("l2-turn", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || A->browser().path() != l2_turn_path || waited < 2) return false;
    const auto& v = vb();
    const auto cards = v.get_node_board_cards();
    l2_ok = cards->row_count() == 4 && cards->row_data(3)->box >= 0 && cards->row_data(0)->box < 0;
    l2_detail = std::to_string(cards->row_count()) + " board cards, the turn's chip -> line box " +
                std::to_string(cards->row_count() == 4 ? cards->row_data(3)->box : -1);
    shot(win(A), "l2_turn.png");
    const auto c = probe(views_slot::kBoardCard0 + 3);
    events.clear();
    click(win(A), c.cx(), c.cy());
    return true;
  });
  add("l2-turn-picker", [this] {
    const auto* p = A->browser().chance_pick();
    if (!p || p->loading || waited < 2) return false;
    l2_ok = l2_ok && A->window()->global<BrowserNav>().get_pick_open();
    shot(win(A), "l2_picker.png");
    A->window()->global<BrowserNav>().invoke_close_pick();
    events.clear();
    const auto b = probe(views_slot::kBoardButton);
    click(win(A), b.cx(), b.cy());
    return true;
  });
  add("l2-board-button", [this] {
    const auto* p = A->browser().chance_pick();
    if (!p || p->loading || waited < 1) return false;
    l2_ok = l2_ok && saw("command:nav.choose_card") && A->window()->global<BrowserNav>().get_pick_open();
    A->window()->global<BrowserNav>().invoke_close_pick();
    events.clear();
    const auto c = probe(views_slot::kBoardCard0);  // a card of the spot's own board
    click(win(A), c.cx(), c.cy());
    return true;
  });
  add("l2-board", [this] {
    if (waited < 1) return false;
    record("l2-board", l2_ok && saw("board-card:0") && !A->browser().chance_pick(),
           l2_detail + " (picker open); Board button -> nav.choose_card -> picker; a flop card -> a status note");
    l2_theme_before = app.settings().appearance.theme;
    return true;
  });
  // Screens in both themes: each data view at the root (with the tiles of a hovered class), the turn, the
  // tiles of a suited class, a pair and an offsuit class (Strategy at the root), and the picker.
  {
    struct Scene {
      const char* name;
      const char* command;  // "" = none; "@ev" = the actor's EV, "@range" = the other seat's Range
      const char* path;
      int hover = -1;  // -1: the class of the tiles steps (l2_cell); else a gs::app::ClassKind
    };
    static const Scene kScenes[] = {
        {"root", "view.data:strategy", "-"},
        {"strategy_ev", "view.data:strategy_ev", "-"},
        {"ev", "@ev", "-"},
        {"equity", "@equity", "-"},
        {"range", "@range", "-"},
        {"tiles_suited", "view.data:strategy", "-", int(gs::app::ClassKind::kSuited)},
        {"tiles_pair", "view.data:strategy", "-", int(gs::app::ClassKind::kPair)},
        {"tiles_offsuit", "view.data:strategy", "-", int(gs::app::ClassKind::kOffsuit)},
        // The smallest tiles (offsuit, 3 x 4) with the longest lines: each action's frequency and EV, and a
        // node facing a bet (Fold, Call), where the EV line goes to "+N".
        {"tiles_strategy_ev", "view.data:strategy_ev", "-", int(gs::app::ClassKind::kOffsuit)},
        {"tiles_facing", "view.data:strategy_ev", "X/B18", int(gs::app::ClassKind::kOffsuit)},
        {"tiles_ev", "@ev", "-", int(gs::app::ClassKind::kOffsuit)},
        {"turn", "view.data:strategy", "X/X/D8d"},  // last: the picker below opens at the turn
    };
    for (const gs::app::UiTheme theme : {gs::app::UiTheme::kLight, gs::app::UiTheme::kDark}) {
      const std::string tn = theme == gs::app::UiTheme::kDark ? "dark" : "light";
      add("l2-theme-" + tn, [this, theme] {
        auto s = app.settings();
        s.appearance.theme = theme;
        app.set_settings(s);
        return true;
      });
      for (const Scene& sc : kScenes) {
        add("l2-scene-" + tn + "-" + sc.name, [this, sc] {
          if (A->browser().loading() || waited < 1) return false;
          if (A->browser().path() != sc.path) {
            A->browser().go_to(sc.path);
            return false;
          }
          const auto* s = A->browser().snapshot();
          if (!s) return false;
          std::string cmd = sc.command;
          int actor = std::max(0, s->node().header.actor), other = actor;
          for (const auto& seat : s->node().seats)
            if (seat.index != actor) other = seat.index;
          if (cmd == "@ev") cmd = "view.data:ev:" + std::to_string(actor);
          if (cmd == "@equity") cmd = "view.data:equity:" + std::to_string(actor);
          if (cmd == "@range") cmd = "view.data:range:" + std::to_string(other);
          A->command(cmd);
          hover_cell(sc.hover < 0 ? std::max(0, l2_cell) : cell_of_kind(gs::app::ClassKind(sc.hover)));
          return true;
        });
        add("l2-shot-" + tn + "-" + sc.name, [this, sc, tn] {
          if (A->browser().loading() || waited < 2) return false;
          shot(win(A), "l2_" + std::string(sc.name) + "_" + tn + ".png");
          // Every tile line shows its label, its short label or (an action's) the swatch alone; no value is
          // elided (no bare "…").
          const TileText t = tile_text();
          const std::string name = sc.name;
          if (t.tiles > 0) {
            l2_text[tn] += (l2_text[tn].empty() ? "" : "; ") + name + " " +
                           std::string(vb().get_tiles_title()) + " " + t.str();
            if (!l2_text_ok.contains(tn)) l2_text_ok[tn] = true;
            l2_text_ok[tn] = l2_text_ok[tn] && t.ok();
          }
          if (name == "tiles_strategy_ev")
            record("l2-tiles-strategy-ev-" + tn,
                   t.ok() && t.tiles == 12 && t.label + t.short_label + t.swatch > 0,
                   "Strategy+EV, hover " + std::string(vb().get_tiles_title()) + " (" +
                       std::to_string(t.tiles) + " tiles " + std::to_string(vb().get_tiles_columns()) +
                       " x " + std::to_string(vb().get_tiles_rows()) + "): " + t.str());
          if (name == "tiles_facing")
            info("l2-tiles-more-" + tn, "facing a bet (" + A->browser().path() + "), Strategy+EV, hover " +
                                            std::string(vb().get_tiles_title()) + ": " + t.str());
          return true;
        });
      }
      add("l2-picker-" + tn, [this, tn] {
        record("l2-tiles-text-" + tn, l2_text_ok.contains(tn) && l2_text_ok[tn], l2_text[tn]);
        A->command("nav.choose_card");
        return true;
      });
      add("l2-picker-shot-" + tn, [this, tn] {
        const auto* p = A->browser().chance_pick();
        if (!p || p->loading || waited < 2) return false;
        shot(win(A), "l2_picker_" + tn + ".png");
        A->window()->global<BrowserNav>().invoke_close_pick();
        return true;
      });
    }
    add("l2-themes-done", [this] {
      if (waited < 1) return false;
      record("l2-screens", A->window()->global<ThemeState>().get_id() == ThemeId::Dark,
             "l2_{root,strategy_ev,ev,equity,range,tiles_suited,tiles_pair,tiles_offsuit,tiles_strategy_ev,"
             "tiles_facing,tiles_ev,turn,picker}_{light,dark}.png");
      auto s = app.settings();
      s.appearance.theme = l2_theme_before;
      app.set_settings(s);
      A->command("view.data:strategy");
      A->browser().go_to("-");
      return true;
    });
    add("l2-back-to-root", [this] {
      return !A->browser().loading() && A->browser().path() == "-" && waited >= 1;
    });
    // A 1920 x 1080 window: the top row keeps its height, the grid takes the rest with square cells, and the
    // per-action numbers fit the cells (the grid measures their widest lines; Strategy at the root). Then the
    // same window in the dark theme.
    add("l2-big", [this] {
      l2_size = win(A).size();
      l2_want_w = 1920;
      l2_want_h = 1080;
      win(A).set_size(slint::LogicalSize({l2_want_w, l2_want_h}));
      return true;
    });
    add("l2-big-check", [this] {
      if (A->browser().loading() || waited < 2) return false;
      const auto& v = vb();
      const float sf = win(A).scale_factor(), W = float(win(A).size().width) / sf,
                  H = float(win(A).size().height) / sf;
      float cw = 0, ch = 0, row = 0;
      const std::string bad = l2_proportions(&cw, &ch, &row);
      const auto cells = v.get_grid_cells();
      int with_numbers = 0;
      for (size_t k = 0; k < cells->row_count(); ++k)
        with_numbers += !std::string(cells->row_data(k)->numbers).empty();
      const std::string detail =
          std::to_string(int(W)) + " x " + std::to_string(int(H)) + ": cells " + std::to_string(int(cw)) +
          "x" + std::to_string(int(ch)) + ", top row " + std::to_string(int(row)) + " px, grid from y " +
          std::to_string(int(v.get_geometry().grid.y)) + "; per-action numbers " +
          (v.get_geometry().numbers ? "fit, shown" : "do NOT fit") + " at " +
          std::to_string(int(v.get_geometry().numbers_font)) + " px (" + std::to_string(with_numbers) +
          " cells carry them); tiles " + tile_text().str();
      shot(win(A), "l2_big.png");
      if (W < 1900 || H < 1060)
        info("l2-big", "the window did not take 1920 x 1080 (" + detail +
                           "); proportions checked at the default size only");
      else
        record(
            "l2-big",
            bad.empty() && v.get_geometry().numbers && with_numbers > 0 && row <= 140.0f && tile_text().ok(),
            bad.empty() ? detail : "wrong: " + bad + "; " + detail);
      l2_theme_before = app.settings().appearance.theme;
      auto s = app.settings();
      s.appearance.theme = gs::app::UiTheme::kDark;
      app.set_settings(s);
      return true;
    });
    add("l2-big-dark", [this] {
      if (waited < 2) return false;
      shot(win(A), "l2_big_dark.png");
      auto s = app.settings();
      s.appearance.theme = l2_theme_before;
      app.set_settings(s);
      win(A).set_size(l2_size);
      return true;
    });
    add("l2-big-restored", [this] {
      if (waited < 2) return false;
      // The Board button on the flop's root: no deal above, so a note instead of the picker.
      events.clear();
      const auto b = probe(views_slot::kBoardButton);
      click(win(A), b.cx(), b.cy());
      return true;
    });
    add("l2-board-root", [this] {
      if (waited < 1) return false;
      record("l2-board-root",
             A->browser().path() == "-" && !vb().get_can_choose_card() && saw("board-card:-1") &&
                 !saw("command:nav.choose_card") && !A->browser().chance_pick(),
             "Board button at the root (no deal above) -> the note that the board is the spot's, no picker; "
             "tooltip '" +
                 std::string(vb().get_board_tip()).substr(0, 60) + "'");
      win(A).set_size(l2_size0);
      return true;
    });
  }
  // ---- end L2 ---------------------------------------------------------------------------------------------
  // ---- Browser follow-up (docs/design/ui_browser_followup.md): the reference product's 3.8 deltas ----------
  // At the root in Strategy and chips: the bet's size in % of the pot on its line chip and its action box; the
  // pointer on a box shows the box's hover line in the mix bar's place; a click selects the box and draws a
  // ring outside it in Accent.selection (pixel-checked in both themes, the unselected box has none); the
  // data buttons' short labels with the long names in the tooltips, Blockers disabled.
  add("fu-start", [this] {
    if (A->browser().loading() || waited < 1) return false;
    A->command("view.data:strategy");
    A->command("view.units.chips");
    return true;
  });
  add("fu-bet-size", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || A->browser().path() != "-" || waited < 2) return false;
    const auto& acts = s->node().header.actions;
    const auto boxes = vb().get_actions();
    const auto line = A->window()->get_line_boxes();
    std::vector<std::string> chips;
    for (size_t b = 0; b < line->row_count(); ++b) {
      const auto box = line->row_data(b);
      if (!box || !box->current) continue;
      for (size_t e = 0; e < box->entries->row_count(); ++e)
        chips.push_back(std::string(box->entries->row_data(e)->label));
    }
    int sized = 0, on_box = 0, on_chip = 0;
    std::string seen;
    for (const auto& a : acts) {
      const std::string pct = gs::app::pot_share_text(a);
      if (pct.empty()) continue;
      ++sized;
      const std::string want = "(" + pct + ")";
      for (size_t i = 0; i < boxes->row_count(); ++i)
        if (const std::string l(boxes->row_data(i)->label); l.find(want) != std::string::npos) {
          ++on_box;
          seen += (seen.empty() ? "box '" : "', box '") + l;
        }
      for (const auto& c : chips)
        if (c.find(want) != std::string::npos) {
          ++on_chip;
          seen += "', chip '" + c;
        }
    }
    record("fu-bet-size", sized > 0 && on_box == sized && on_chip == sized,
           std::to_string(sized) + " sized actions at the root, " + std::to_string(on_box) + " boxes and " +
               std::to_string(on_chip) + " line chips carry the size in % of the pot (" + seen + "')");
    const auto b = probe(views_slot::kBox0);
    events.clear();
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{b.cx(), b.cy()}));
    return true;
  });
  add("fu-box-hover", [this] {
    if (waited < 2) return false;
    const auto& v = vb();
    const auto a = v.get_actions()->row_data(0);
    const std::string hover = a ? std::string(a->hover_text) : "";
    fu_ok = a && v.get_hovered_box() == 0 && hover.starts_with(std::string(a->label)) &&
            hover.find(" combos (") != std::string::npos && hover.find("real ") != std::string::npos;
    fu_detail =
        "pointer on box 0 -> hovered box " + std::to_string(v.get_hovered_box()) + ", line '" + hover + "'";
    shot(win(A), "fu_box_hover_light.png");
    fu_theme_before = app.settings().appearance.theme;
    auto st = app.settings();
    st.appearance.theme = gs::app::UiTheme::kDark;
    app.set_settings(st);
    return true;
  });
  add("fu-box-hover-dark", [this] {
    if (waited < 2) return false;
    shot(win(A), "fu_box_hover_dark.png");
    // A node change removes the hovered box without an exit event: the turn's deal has no boxes.
    A->browser().go_to(fu_chance_path);
    return true;
  });
  add("fu-box-hover-chance", [this] {
    if (A->browser().loading() || A->browser().path() != fu_chance_path || waited < 2) return false;
    fu_node_ok = vb().get_hovered_box() == -1;
    fu_node_detail = "pointer on box 0, then " + fu_chance_path + " (" +
                     std::to_string(vb().get_actions()->row_count()) + " boxes) -> hovered box " +
                     std::to_string(vb().get_hovered_box());
    // The pointer moves off the summary, then back to the root: its boxes come back, the hover must not.
    const auto n = probe(views_slot::kNodeInfo);
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{n.cx(), n.cy()}));
    A->browser().go_to("-");
    return true;
  });
  add("fu-box-hover-back", [this] {
    if (A->browser().loading() || A->browser().path() != "-" || waited < 2) return false;
    const int h = vb().get_hovered_box();
    record("fu-box-hover-node", fu_node_ok && h == -1 && vb().get_actions()->row_count() > 0,
           fu_node_detail + "; pointer elsewhere, back to the root -> hovered box " + std::to_string(h) +
               " (no stale hover line)");
    win(A).dispatch_pointer_exit_event();
    return true;
  });
  add("fu-box-hover-left", [this] {
    if (waited < 2) return false;
    record("fu-box-hover", fu_ok && vb().get_hovered_box() == -1,
           fu_detail + "; pointer gone -> hovered box " + std::to_string(vb().get_hovered_box()) +
               " (the bar again)");
    const auto b = probe(views_slot::kBox0);
    events.clear();
    click(win(A), b.cx(), b.cy());
    return true;
  });
  add("fu-box-select-dark", [this] {
    if (waited < 2) return false;
    const auto b0 = probe(views_slot::kBox0), b1 = probe(views_slot::kBox0 + 1);
    const slint::Color want = vb().get_selection_color();
    const auto st = vb().get_chip_states();
    const bool selected = st->row_count() >= 2 && *st->row_data(0) == 1 && *st->row_data(1) != 1;
    // The ring is a hairline outside the box and two px wide: its middle is two px left of the box.
    const auto [on, on_ok] = pixel_at(b0.x - 2, b0.cy(), want, 24);
    const auto [off, off_ok] = pixel_at(b1.x - 2, b1.cy(), want, 24);
    fu_ok = selected && on_ok && !off_ok && b1.valid();
    fu_detail = std::string("click box 0 -> selected ") + (selected ? "yes" : "NO") + "; dark: ring " + on +
                (on_ok ? "" : " (WRONG)") + ", box 1's edge " + off + (off_ok ? " (WRONG: ring)" : "");
    shot(win(A), "fu_box_selected_dark.png");
    auto s = app.settings();
    s.appearance.theme = gs::app::UiTheme::kLight;
    app.set_settings(s);
    return true;
  });
  add("fu-box-select", [this] {
    if (waited < 2) return false;
    const auto b0 = probe(views_slot::kBox0), b1 = probe(views_slot::kBox0 + 1);
    const slint::Color want = vb().get_selection_color();
    const auto [on, on_ok] = pixel_at(b0.x - 2, b0.cy(), want, 24);
    const auto [off, off_ok] = pixel_at(b1.x - 2, b1.cy(), want, 24);
    shot(win(A), "fu_box_selected_light.png");
    record("fu-box-select", fu_ok && on_ok && !off_ok,
           fu_detail + "; light: ring " + on + (on_ok ? "" : " (WRONG)") + ", box 1's edge " + off +
               (off_ok ? " (WRONG: ring)" : ""));
    auto s = app.settings();
    s.appearance.theme = fu_theme_before;
    app.set_settings(s);
    A->window()->global<ViewsBridge>().invoke_filter_cleared();
    win(A).dispatch_pointer_exit_event();
    return true;
  });
  add("fu-data-buttons", [this] {
    if (waited < 2) return false;
    const auto& v = vb();
    const auto st = v.get_chip_states();
    bool cleared = true;
    for (size_t i = 0; i < st->row_count(); ++i) cleared = cleared && *st->row_data(i) != 1;
    const auto top = v.get_data_strategy();
    const bool top_ok = top->row_count() == 4 && std::string(top->row_data(0)->title) == "Strategy" &&
                        std::string(top->row_data(1)->title) == "Strategy+EV" &&
                        std::string(top->row_data(2)->title) == "S+R" &&
                        std::string(top->row_data(3)->title) == "Compare";
    bool seats = v.get_data_seats()->row_count() > 0;
    std::string labels;
    for (size_t r = 0; seats && r < v.get_data_seats()->row_count(); ++r) {
      const auto b = v.get_data_seats()->row_data(r)->buttons;
      seats = b->row_count() == 3 && std::string(b->row_data(0)->title) == "Range" &&
              std::string(b->row_data(1)->title) == "Eq" &&
              std::string(b->row_data(1)->tip).starts_with("Equity of ") &&
              std::string(b->row_data(2)->title) == "EV";
      if (r == 0)
        for (size_t k = 0; k < b->row_count(); ++k) labels += (k ? " " : "") + std::string(b->row_data(k)->title);
    }
    record("fu-data-buttons", top_ok && seats && cleared,
           "strategy row has Strategy / Strategy+EV (S+R, Compare hidden), seat rows '" + labels +
               "' (Eq tooltip 'Equity of …', Blockers hidden); box selection " +
               (cleared ? "cleared" : "NOT cleared"));
    return true;
  });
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
  auto snaps = std::make_shared<std::map<int, Pixels>>();
  h.grab = [snaps](const slint::Window& w, int slot) {
    if (auto p = grab(w)) (*snaps)[slot] = std::move(*p);
  };
  h.differ = [snaps](const slint::Window& w, int a, int b, float x0, float y0, float x1, float y1) {
    if (!snaps->contains(a) || !snaps->contains(b)) return -1;
    const float sc = w.scale_factor();
    return differing(snaps->at(a), snaps->at(b), int(x0 * sc), int(y0 * sc), int(x1 * sc), int(y1 * sc));
  };
  add_u7_steps(h);  // U7: the graph and the Range Explorer (gate_u7.cpp)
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
  // S2 U3: Tab 1, "Tree building & calculation" (gate_tree.cpp).
  add_tree_tab_gate_steps({app, dir, add, [this](const std::string& f, bool p, const std::string& d) { record(f, p, d); },
                           [this](const std::string& f, const std::string& d) { info(f, d); },
                           [this](const slint::Window& w, const std::string& n) { return shot(w, n); },
                           [this] { return waited; }, &events});
  // ---- S2 U4a: browser navigation and the solution files (gate_nav.cpp), on the solved first window.
  add_u4a_steps(h);
  // ---- end U4a
  // ---- U5: Save Full, Continue Solving, Library, Favorites, deep links, parking (gate_u5.cpp).
  add_u5_steps(h);
  // ---- U9: Tree Editor (gate_u9.cpp).
  add_u9_steps(h);
  // ---- U10: Runouts (Hotness), card-picker metric colouring, top-right boxes, Line Frequency Overlay, Runout Strip.
  add_u10_steps(h);
  // ---- U8: Double Grid, persistent splitters, Small compact layout, Auto layout switching & Settings sync.
  add_u8_steps(h);
  // ---- U11: Node Locking, Compare Nodes, Browser lock marks, Tree stop-on-gain (gate_u11.cpp).
  add_u11_steps(h);
  // ---- U15: browser extras (EQR, Compare, Strategy+React, real freq, fills, grouping, exports, cache, line memory).
  add_u15_steps(h);
  // MC7: the preflop setup tab and spot selector (gate_mc7.cpp), last: its window takes and gives back the
  // key window, which the macOS app-window menu steps above depend on.
  add_mc7_steps(h);
  add_mc7b_steps(h);
  add_ua1_steps(h);
  add_ua2_steps(h);  // UA2: Solve This Flop Exactly (gate_ua2.cpp)
  add_ua3_steps(h);  // UA3: File ▸ New by game, the launch window, the Postflop section (gate_ua3.cpp)
  add_ua5_steps(h);  // UA5: custom rake structures (gate_ua5.cpp)
  add_ua4_steps(h);  // UA4: 3-way postflop: a blueprint's 3-way flop, File ▸ New ▸ 3-way, a solve (gate_ua4.cpp)
  add_mc18_steps(h);  // MC18: preflop node locking on a live nlhe_mccfr job (gate_mc18.cpp)
  add_ua6_steps(h);  // UA6: stable layout while solving (gate_ua6.cpp)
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
  // No automatic parking: the default budget (60% of available memory) parks the gate's windows on a small
  // machine (a 7 GB CI VM holds two 1.8 GB stub arenas). u5-parking lowers the budget for its own steps.
  app.model().registry().set_budget_bytes(0);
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
