// U8 gate steps: Double Grid (View ▸ Double Grid ⌥⌘G, two side-by-side grids with one data selection per
// player), persistent draggable splitters (Large & Small layouts), Small compact layout ([Grid | Explorer],
// compact data strip, collapsible Combo Tiles, per-layout panel persistence), Auto layout switching, and
// View ▸ Layout ▸ Auto / Large / Small synced with Settings, plus light & dark screenshots.
#include "gate_steps.hpp"

#include <cmath>
#include <memory>
#include <string>

#include "app.hpp"
#include "app/browser_layout.hpp"
#include "browser_views.hpp"
#include "document.hpp"

namespace isolver {

namespace {

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

void double_click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

void drag(slint::Window& w, float x0, float y0, float x1, float y1) {
  const slint::LogicalPosition p0(slint::Point<float>{x0, y0});
  const slint::LogicalPosition pm(slint::Point<float>{(x0 + x1) * 0.5f, (y0 + y1) * 0.5f});
  const slint::LogicalPosition p1(slint::Point<float>{x1, y1});
  w.dispatch_pointer_move_event(p0);
  w.dispatch_pointer_press_event(p0, slint::PointerEventButton::Left);
  w.dispatch_pointer_move_event(pm);
  w.dispatch_pointer_move_event(p1);
  w.dispatch_pointer_release_event(p1, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

void hover(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
}

struct U8State {
  bool was_dark = false;
  gs::app::WindowFrame orig_frame{};
  bool ok = false;
  std::string detail;
  float s1_before = 0, s2_before = 0, mv_before = 0;
  float s1_after = 0, s2_after = 0, mv_after = 0;
  bool splits_moved = false, splits_stored = false;
  float sg_before = 0, se_before = 0;
};

}  // namespace

void add_u8_steps(const GateHooks& h) {
  auto st = std::make_shared<U8State>();
  App* app = h.app;
  Document* doc = h.doc;
  auto add = [fn = h.add](std::string name, std::function<bool()> step, int max_ticks = 25) {
    fn(std::move(name), std::move(step), max_ticks);
  };
  auto record = h.record;
  auto shot = h.shot;
  auto waited = h.waited;

  auto set_theme = [doc](bool dark) {
    if (doc) doc->window()->global<ThemeState>().set_id(dark ? ThemeId::Dark : ThemeId::Light);
  };

  // ---- 1. Prepare Browser at root (1280 x 840, Large layout, Light theme) and verify Double Grid.
  add("u8-prep", [=] {
    if (!doc || !doc->workspace()) return true;
    st->was_dark = doc->window()->global<ThemeState>().get_id() == ThemeId::Dark;
    st->orig_frame = doc->current_frame();
    set_theme(false);
    doc->window()->window().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    doc->command("view.tab.browser");
    doc->command("view.layout.auto");
    doc->command("view.mode.strategy");
    doc->browser().go_to("-");
    return true;
  }, 15);

  add("u8-double-grid-enable", [=] {
    if (!doc || doc->browser().loading() || doc->browser().path() != "-") return false;
    if (waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const bool init_off = !vb.get_double_grid() && !doc->menu_state("view.double_grid").checked.value_or(false);
    const bool menu_ok = !doc->menus().title("view.double_grid").empty() &&
                         doc->menus().has_shortcut("view.double_grid");
    st->ok = init_off && menu_ok;
    st->detail = "init_off=" + std::to_string(init_off) + ", menu_ok=" + std::to_string(menu_ok);
    doc->command("view.double_grid");
    return true;
  }, 30);

  add("u8-double-grid-strategy-light", [=] {
    if (!doc || doc->browser().loading()) return false;
    if (waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const auto geo = vb.get_geometry();
    const ViewsProbeRect g2 = views_probe(vb, views_slot::kGrid2);
    if (!g2.valid()) return false;
    const bool on = vb.get_double_grid() && doc->menu_state("view.double_grid").checked.value_or(false);
    const bool side_by_side = geo.grid.width > 120 && g2.valid() && g2.w > 120 && g2.x >= geo.grid.x + geo.grid.width;
    const bool equal_widths = std::abs(geo.grid.width - g2.w) <= 3.0f;
    const std::string h1(vb.get_heading());
    const std::string h2(vb.get_grid2_heading());
    const bool heads = h1.find("Strategy") != std::string::npos && h2.find("Range") != std::string::npos;
    const bool heats = !vb.get_show_heat() && vb.get_grid2_show_heat();
    st->ok = st->ok && on && side_by_side && equal_widths && heads && heats;
    st->detail += ", strat_on=" + std::to_string(on) + ", side_by_side=" + std::to_string(side_by_side) +
                  ", equal_w=" + std::to_string(equal_widths) + " (" + std::to_string(int(geo.grid.width)) + " vs " +
                  std::to_string(int(g2.w)) + "), h1='" + h1 + "', h2='" + h2 + "', heats=" + std::to_string(heats);
    shot(doc->window()->window(), "u8_double_grid_strategy_light.png");
    set_theme(true);
    return true;
  }, 25);

  add("u8-double-grid-strategy-dark", [=] {
    if (!doc || waited() < 2) return false;
    shot(doc->window()->window(), "u8_double_grid_strategy_dark.png");
    set_theme(false);
    doc->command("view.mode.ev");
    return true;
  }, 20);

  add("u8-double-grid-ev-hover", [=] {
    if (!doc || doc->browser().loading()) return false;
    if (waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect g2 = views_probe(vb, views_slot::kGrid2);
    if (!g2.valid()) return false;
    // Hover cell (0,0) = AA inside Grid 2 (IP) to switch active_grid -> 1 and show IP combo tiles.
    hover(doc->window()->window(), g2.x + g2.w * 0.04f, g2.y + g2.h * 0.04f);
    return true;
  }, 25);

  add("u8-double-grid-ev-light", [=] {
    if (!doc || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const std::string h1(vb.get_heading());
    const std::string h2(vb.get_grid2_heading());
    const std::string readout(vb.get_graph_readout());
    const bool both_ev = h1.find("EV") != std::string::npos && h2.find("EV") != std::string::npos &&
                         vb.get_show_heat() && vb.get_grid2_show_heat();
    const bool hovered_g2 = vb.get_active_grid() == 1 && !std::string(vb.get_tiles_title()).empty();
    const bool readout_ip = readout.find("IP EV") != std::string::npos;
    st->ok = st->ok && both_ev && hovered_g2 && readout_ip;
    st->detail += ", both_ev=" + std::to_string(both_ev) + ", active_grid=" + std::to_string(vb.get_active_grid()) +
                  ", readout='" + readout + "', tiles='" + std::string(vb.get_tiles_title()) + "'";
    shot(doc->window()->window(), "u8_double_grid_ev_light.png");
    set_theme(true);
    return true;
  }, 25);

  add("u8-double-grid-ev-dark", [=] {
    if (!doc || waited() < 2) return false;
    shot(doc->window()->window(), "u8_double_grid_ev_dark.png");
    set_theme(false);
    // M2 regression: pin AA on Grid 0, hover KK on Grid 1 (must NOT hijack active_grid),
    // then click AA on Grid 1 (must switch to Grid 1 and pin AA there rather than unpinning).
    const auto& vb = doc->window()->global<ViewsBridge>();
    const auto geo = vb.get_geometry();
    const ViewsProbeRect g2 = views_probe(vb, views_slot::kGrid2);
    if (geo.grid.width > 120 && g2.valid()) {
      click(doc->window()->window(), geo.grid.x + geo.grid.width * 0.04f, geo.grid.y + geo.grid.height * 0.04f);
      const bool pin_g0 = vb.get_active_grid() == 0 && vb.get_pinned_cell() == 0;
      hover(doc->window()->window(), g2.x + g2.w * 0.11f, g2.y + g2.h * 0.11f);
      const bool kept_g0 = vb.get_active_grid() == 0 && vb.get_pinned_cell() == 0;
      click(doc->window()->window(), g2.x + g2.w * 0.04f, g2.y + g2.h * 0.04f);
      const bool pin_g1 = vb.get_active_grid() == 1 && vb.get_grid2_pinned_cell() == 0 && vb.get_pinned_cell() == -1;
      const bool pin_iso = pin_g0 && kept_g0 && pin_g1;
      st->ok = st->ok && pin_iso;
      st->detail += ", pin_iso=" + std::to_string(pin_iso);
    }
    doc->views().escape();
    doc->window()->window().dispatch_pointer_exit_event();
    doc->command("view.mode.strategy");
    doc->browser().go_to("X");  // n2: verify IP-to-act node in Double Grid
    return true;
  }, 25);

  add("u8-double-grid-ip-actor", [=] {
    if (!doc || doc->browser().loading() || doc->browser().path() != "X") return false;
    if (waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const std::string h1(vb.get_heading());
    const std::string h2(vb.get_grid2_heading());
    const bool ip_actor = h1.find("Range") != std::string::npos && h2.find("Strategy") != std::string::npos &&
                          vb.get_show_heat() && !vb.get_grid2_show_heat();
    st->ok = st->ok && ip_actor;
    st->detail += ", ip_actor=" + std::to_string(ip_actor);
    doc->browser().go_to("-");
    doc->command("view.double_grid");
    return true;
  }, 30);

  add("u8-double-grid-off", [=] {
    if (!doc || doc->browser().loading() || doc->browser().path() != "-") return false;
    if (waited() < 2) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const bool off = !vb.get_double_grid() && !doc->menu_state("view.double_grid").checked.value_or(true);
    record("u8-double-grid", st->ok && off,
           "View ▸ Double Grid (⌥⌘G): " + st->detail + ", off=" + std::to_string(off));
    return true;
  }, 25);

  // ---- 2. Persistent draggable splitters in Large layout (drag cols, settle + drag mid_v, persist, double-click reset).
  add("u8-large-splitters-drag-cols", [=] {
    if (!doc || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect sp1 = views_probe(vb, views_slot::kSplitter1);
    const ViewsProbeRect sp2 = views_probe(vb, views_slot::kSplitter2);
    if (!sp1.valid() || !sp2.valid()) return false;
    st->s1_before = vb.get_large_split1();
    st->s2_before = vb.get_large_split2();
    st->mv_before = vb.get_large_mid_vsplit();
    drag(doc->window()->window(), sp1.cx(), sp1.cy(), sp1.cx() + 45.0f, sp1.cy());
    drag(doc->window()->window(), sp2.cx(), sp2.cy(), sp2.cx() - 35.0f, sp2.cy());
    return true;
  }, 25);

  add("u8-large-splitters-drag-midv", [=] {
    if (!doc || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect mv = views_probe(vb, views_slot::kMidVSplitter);
    if (!mv.valid()) return false;
    drag(doc->window()->window(), mv.cx(), mv.cy(), mv.cx(), mv.cy() + 30.0f);
    return true;
  }, 25);

  add("u8-large-splitters-check", [=] {
    if (!doc || !app || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    st->s1_after = vb.get_large_split1();
    st->s2_after = vb.get_large_split2();
    st->mv_after = vb.get_large_mid_vsplit();
    const auto persisted = gs::app::load_browser_splits(app->model().ui_state());
    st->splits_moved = st->s1_after > st->s1_before + 0.01f && st->s2_after < st->s2_before - 0.01f &&
                       st->mv_after > st->mv_before + 0.01f;
    st->splits_stored = std::abs(persisted.large_split1 - st->s1_after) < 1e-3 &&
                        std::abs(persisted.large_split2 - st->s2_after) < 1e-3 &&
                        std::abs(persisted.large_mid_vsplit - st->mv_after) < 1e-3;
    // n2: reset splitter 1 via real pointer double-click on its handle (re-probed after drag).
    const ViewsProbeRect sp1 = views_probe(vb, views_slot::kSplitter1);
    if (sp1.valid()) double_click(doc->window()->window(), sp1.cx(), sp1.cy());
    vb.invoke_splitter_reset("large.split2");
    vb.invoke_splitter_reset("large.mid_v");
    return true;
  }, 25);

  add("u8-large-splitters-reset-check", [=] {
    if (!doc || waited() < 2) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const bool reset_ok = std::abs(vb.get_large_split1() - 0.47f) < 0.01f &&
                          std::abs(vb.get_large_split2() - 0.74f) < 0.01f &&
                          std::abs(vb.get_large_mid_vsplit() - 0.45f) < 0.01f;
    record("u8-large-splitters", st->splits_moved && st->splits_stored && reset_ok,
           "Large splitters drag + persist + dblclick reset: s1 " + std::to_string(st->s1_before) + "->" +
               std::to_string(st->s1_after) + ", s2 " + std::to_string(st->s2_before) + "->" +
               std::to_string(st->s2_after) + ", mid_v " + std::to_string(st->mv_before) + "->" +
               std::to_string(st->mv_after) + ", stored=" + std::to_string(st->splits_stored) +
               ", reset=" + std::to_string(reset_ok));
    return true;
  }, 25);

  // ---- 3. Auto switching to Small layout (< 1280 x 800), tabs, collapsible Combo Tiles, per-layout panels, splitters.
  add("u8-small-resize", [=] {
    if (!doc) return true;
    doc->window()->window().set_size(slint::LogicalSize({1060.0f, 720.0f}));
    return true;
  }, 10);

  add("u8-small-grid-light", [=] {
    if (!doc || waited() < 4) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    if (!vb.get_small_layout()) return false;
    const ViewsProbeRect t0 = views_probe(vb, views_slot::kSmallTab0);
    const ViewsProbeRect t1 = views_probe(vb, views_slot::kSmallTab1);
    const ViewsProbeRect tog = views_probe(vb, views_slot::kSmallDetailToggle);
    const ViewsProbeRect dbl = views_probe(vb, views_slot::kSmallDoubleToggle);
    st->ok = vb.get_small_layout() && vb.get_small_tab() == 0 && t0.valid() && t1.valid() && tog.valid() &&
             dbl.valid() && vb.get_show_combo();
    st->detail = "auto_small=" + std::to_string(vb.get_small_layout()) +
                 ", tabs=" + std::to_string(t0.valid() && t1.valid()) +
                 ", detail_toggle=" + std::to_string(tog.valid()) +
                 ", double_toggle=" + std::to_string(dbl.valid());
    shot(doc->window()->window(), "u8_small_grid_light.png");
    set_theme(true);
    return true;
  }, 30);

  add("u8-small-grid-dark", [=] {
    if (!doc || waited() < 2) return false;
    shot(doc->window()->window(), "u8_small_grid_dark.png");
    set_theme(false);
    // Hide Combo Tiles in Small layout via the collapsible header toggle.
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect tog = views_probe(vb, views_slot::kSmallDetailToggle);
    click(doc->window()->window(), tog.cx(), tog.cy());
    return true;
  }, 20);

  add("u8-small-panel-check-large", [=] {
    if (!doc || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const bool hidden_in_small = !vb.get_show_combo();
    st->ok = st->ok && hidden_in_small;
    st->detail += ", small_combo_hidden=" + std::to_string(hidden_in_small);
    // Resize up to Large: Large must keep its own show-combo == true.
    doc->window()->window().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    return true;
  }, 20);

  add("u8-small-panel-verify-large", [=] {
    if (!doc || waited() < 4) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    if (vb.get_small_layout()) return false;
    const bool large_still_shown = !vb.get_small_layout() && vb.get_show_combo();
    st->ok = st->ok && large_still_shown;
    st->detail += ", large_combo_kept=" + std::to_string(large_still_shown);
    // Resize back to Small: Small must still remember show-combo == false.
    doc->window()->window().set_size(slint::LogicalSize({1060.0f, 720.0f}));
    return true;
  }, 30);

  add("u8-small-panel-verify-small", [=] {
    if (!doc || waited() < 4) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    if (!vb.get_small_layout()) return false;
    const bool small_kept_hidden = vb.get_small_layout() && !vb.get_show_combo();
    st->ok = st->ok && small_kept_hidden;
    st->detail += ", small_combo_restored=" + std::to_string(small_kept_hidden);
    // Re-expand Combo Tiles, drag Small Grid splitter, and open Double Grid in Small layout.
    const ViewsProbeRect tog = views_probe(vb, views_slot::kSmallDetailToggle);
    click(doc->window()->window(), tog.cx(), tog.cy());
    const ViewsProbeRect sp = views_probe(vb, views_slot::kSmallGridSplitter);
    st->sg_before = vb.get_small_grid_split();
    if (sp.valid()) drag(doc->window()->window(), sp.cx(), sp.cy(), sp.cx() + 40.0f, sp.cy());
    return true;
  }, 30);

  add("u8-small-double-start", [=] {
    if (!doc || !app || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const float sg = vb.get_small_grid_split();
    const auto persisted = gs::app::load_browser_splits(app->model().ui_state());
    const bool sg_ok = sg > st->sg_before + 0.01f && std::abs(persisted.small_grid_split - sg) < 1e-3;
    vb.invoke_splitter_reset("small.grid");
    st->ok = st->ok && sg_ok && vb.get_show_combo();
    st->detail += ", small_grid_split_ok=" + std::to_string(sg_ok);
    const ViewsProbeRect dbl = views_probe(vb, views_slot::kSmallDoubleToggle);
    click(doc->window()->window(), dbl.cx(), dbl.cy());
    return true;
  }, 25);

  add("u8-small-double-light", [=] {
    if (!doc || doc->browser().loading()) return false;
    if (waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect g2 = views_probe(vb, views_slot::kGrid2);
    const bool dbl_ok = vb.get_double_grid() && g2.valid() && g2.w > 80;
    st->ok = st->ok && dbl_ok;
    st->detail += ", small_double_grid=" + std::to_string(dbl_ok);
    shot(doc->window()->window(), "u8_small_double_grid_light.png");
    set_theme(true);
    return true;
  }, 25);

  add("u8-small-double-dark", [=] {
    if (!doc || waited() < 2) return false;
    shot(doc->window()->window(), "u8_small_double_grid_dark.png");
    set_theme(false);
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect dbl = views_probe(vb, views_slot::kSmallDoubleToggle);
    click(doc->window()->window(), dbl.cx(), dbl.cy());
    const ViewsProbeRect t1 = views_probe(vb, views_slot::kSmallTab1);
    click(doc->window()->window(), t1.cx(), t1.cy());
    return true;
  }, 20);

  add("u8-small-explorer-light", [=] {
    if (!doc || doc->browser().loading()) return false;
    if (waited() < 4) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect gr = views_probe(vb, views_slot::kGraph);
    const ViewsProbeRect ex = views_probe(vb, views_slot::kExplorer);
    const ViewsProbeRect sp = views_probe(vb, views_slot::kSmallExplorerSplitter);
    const auto geo = vb.get_geometry();
    const bool tab_ok = vb.get_small_tab() == 1 && gr.valid() && ex.valid() && sp.valid() && geo.grid.width == 0;
    st->ok = st->ok && tab_ok;
    st->detail += ", explorer_tab=" + std::to_string(tab_ok);
    shot(doc->window()->window(), "u8_small_explorer_light.png");
    set_theme(true);
    return true;
  }, 25);

  add("u8-small-explorer-dark", [=] {
    if (!doc || waited() < 2) return false;
    shot(doc->window()->window(), "u8_small_explorer_dark.png");
    set_theme(false);
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect sp = views_probe(vb, views_slot::kSmallExplorerSplitter);
    st->se_before = vb.get_small_explorer_split();
    if (sp.valid()) drag(doc->window()->window(), sp.cx(), sp.cy(), sp.cx() + 35.0f, sp.cy());
    return true;
  }, 20);

  add("u8-small-finish", [=] {
    if (!doc || !app || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const float se = vb.get_small_explorer_split();
    const auto persisted = gs::app::load_browser_splits(app->model().ui_state());
    const bool se_ok = se > st->se_before + 0.01f && std::abs(persisted.small_explorer_split - se) < 1e-3;
    vb.invoke_splitter_reset("small.explorer");
    // m2: clicking 2× Grid while on Explorer tab switches back to Grid tab and enables Double Grid.
    const ViewsProbeRect dbl = views_probe(vb, views_slot::kSmallDoubleToggle);
    bool dbl_from_explorer = false;
    if (dbl.valid()) {
      click(doc->window()->window(), dbl.cx(), dbl.cy());
      dbl_from_explorer = vb.get_small_tab() == 0 && vb.get_double_grid();
      click(doc->window()->window(), dbl.cx(), dbl.cy());
    } else {
      const ViewsProbeRect t0 = views_probe(vb, views_slot::kSmallTab0);
      click(doc->window()->window(), t0.cx(), t0.cy());
    }
    record("u8-small-layout", st->ok && se_ok && dbl_from_explorer,
           "Small layout (Auto < 1280x800, [Grid | Explorer], per-layout panels, splitters): " + st->detail +
               ", explorer_split_ok=" + std::to_string(se_ok) +
               ", dbl_from_explorer=" + std::to_string(dbl_from_explorer));
    return true;
  }, 25);

  // ---- 4. View ▸ Layout ▸ Auto / Large / Small overrides, live SettingsWindow sync (M3), and Settings screenshots (m3).
  add("u8-layout-open-settings", [=] {
    if (!doc || !app || waited() < 3) return false;
    app->app_command("app.theme.light", nullptr);
    app->show_settings(0);  // Appearance tab
    return true;
  }, 20);

  add("u8-layout-override-large", [=] {
    if (!doc || !app || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    auto* sw = app->settings_window();
    if (!sw) return false;
    // Still at 1060 x 720: force Large via View ▸ Layout ▸ Large and verify open Settings syncs immediately (M3).
    doc->command("view.layout.large");
    const bool forced_large = !vb.get_small_layout() &&
                              app->settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kLarge &&
                              doc->menu_state("view.layout.large").checked.value_or(false) &&
                              !doc->menu_state("view.layout.auto").checked.value_or(true) &&
                              (*sw)->get_layout_index() == 1;
    st->ok = forced_large;
    st->detail = "forced_large=" + std::to_string(forced_large);
    doc->window()->window().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    return true;
  }, 25);

  add("u8-layout-override-small-auto", [=] {
    if (!doc || !app || waited() < 4) return false;
    const auto f = doc->current_frame();
    if (f.width < 1270 || f.height < 830) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    auto* sw = app->settings_window();
    if (!sw) return false;
    // Force Small via View ▸ Layout ▸ Small -> Settings dropdown must sync to 2 (Small).
    doc->command("view.layout.small");
    const bool forced_small = vb.get_small_layout() &&
                              app->settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kSmall &&
                              doc->menu_state("view.layout.small").checked.value_or(false) &&
                              (*sw)->get_layout_index() == 2;
    // Now drive layout live FROM SettingsWindow (Small -> Large -> Auto) to verify bidirectional sync (M3).
    (*sw)->set_layout_index(1);
    (*sw)->invoke_apply();
    const bool sw_to_large = !vb.get_small_layout() &&
                             app->settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kLarge;
    (*sw)->set_layout_index(0);
    (*sw)->invoke_apply();
    const bool back_auto = !vb.get_small_layout() &&
                           app->settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kAuto &&
                           doc->menu_state("view.layout.auto").checked.value_or(false) &&
                           (*sw)->get_layout_index() == 0;
    st->ok = st->ok && forced_small && sw_to_large && back_auto;
    st->detail += ", forced_small=" + std::to_string(forced_small) +
                  ", sw_to_large=" + std::to_string(sw_to_large) + ", back_auto=" + std::to_string(back_auto);
    shot((*sw)->window(), "u8_settings_appearance_light.png");
    app->app_command("app.theme.dark", nullptr);
    return true;
  }, 30);

  add("u8-layout-settings-dark-and-finish", [=] {
    if (!doc || !app || waited() < 3) return false;
    auto* sw = app->settings_window();
    if (!sw) return false;
    const bool dark_theme_synced = (*sw)->get_theme_index() == 1;
    shot((*sw)->window(), "u8_settings_appearance_dark.png");
    (*sw)->hide();
    app->app_command(st->was_dark ? "app.theme.dark" : "app.theme.light", nullptr);
    record("u8-layout-menu-and-settings", st->ok && dark_theme_synced,
           "View ▸ Layout <-> Settings live sync: " + st->detail +
               ", dark_theme_synced=" + std::to_string(dark_theme_synced));
    if (st->orig_frame.width >= 960 && st->orig_frame.height >= 640) {
      doc->window()->window().set_size(
          slint::LogicalSize({float(st->orig_frame.width), float(st->orig_frame.height)}));
    }
    return true;
  }, 25);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1400, "u8", add_u8_steps);

}  // namespace isolver
