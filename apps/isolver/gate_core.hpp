// The S1 shell gate's own state and helpers (gate.cpp), shared by the files of its step sets (gate_s1.cpp,
// gate_l4.cpp, gate_u4b.cpp, gate_l2.cpp, gate_followup.cpp, gate_s1_windows.cpp). The packages' gate files do not
// include it: they get a GateHooks (gate_steps.hpp).
#pragma once

#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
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
#include "gate_nav.hpp"  // accept_save_sheet
#include "gate_steps.hpp"
#include "platform.hpp"
#include "shell_catalog.hpp"

namespace isolver::gate_core {

namespace fs = std::filesystem;
namespace kc = slint::platform::key_codes;
using gs::app::Tab;

constexpr int kTickMs = 150;

inline slint::SharedString u8(std::u8string_view s) { return slint::SharedString(s); }

// The text a key event carries for a Slint Key name ("Digit1" -> "1", "UpArrow" -> U+F700).
slint::SharedString key_text(std::string_view name);
void press(slint::Window& w, const slint::SharedString& k);
// A chord through the window's key path (Slint's menu-bar shortcut handling, then the focused item).
void chord(slint::Window& w, const gs::app::Shortcut& s);
void click(slint::Window& w, float x, float y, slint::PointerEventButton b = slint::PointerEventButton::Left);

struct Pixels {
  int width = 0, height = 0;
  std::vector<uint8_t> rgba;
};
std::optional<Pixels> grab(const slint::Window& w);
// Pixels that differ in a rectangle (physical pixels).
int differing(const Pixels& a, const Pixels& b, int x0, int y0, int x1, int y1);

// The bounding box of the pixels that differ below row y_min (physical pixels); empty (x1 <= x0) when none do.
struct PxBox {
  int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};
PxBox differing_box(const Pixels& a, const Pixels& b, int y_min = 0);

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

  // A step: run() until it returns true (at most max_ticks ticks).
  void add(std::string name, std::function<bool()> f, int max_ticks = 60) {
    steps.push_back({std::move(name), std::move(f), max_ticks});
  }
  GateHooks hooks();  // what the step sets get (gate_steps.hpp)
  void build_steps();  // every registered step set, in key order
  // The gate's own step sets, registered like the packages' sets: gate_s1.cpp, gate_l4.cpp, gate_u4b.cpp,
  // gate_l2.cpp, gate_followup.cpp, gate_s1_windows.cpp.
  void steps_s1();
  void steps_l4();
  void steps_u4b();
  void steps_l2();
  void steps_followup();
  void steps_s1_windows();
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

}  // namespace isolver::gate_core
