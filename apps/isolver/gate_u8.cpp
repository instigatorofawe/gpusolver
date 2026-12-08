#include "gate_u8.hpp"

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
    const bool on = vb.get_double_grid() && doc->menu_state("view.double_grid").checked.value_or(false);
    const bool side_by_side = geo.grid.width > 120 && g2.valid() && g2.w > 120 && g2.x >= geo.grid.x + geo.grid.width;
    const std::string h1(vb.get_heading());
    const std::string h2(vb.get_grid2_heading());
    const bool heads = h1.find("Strategy") != std::string::npos && h2.find("Range") != std::string::npos;
    const bool heats = !vb.get_show_heat() && vb.get_grid2_show_heat();
    st->ok = st->ok && on && side_by_side && heads && heats;
    st->detail += ", strat_on=" + std::to_string(on) + ", side_by_side=" + std::to_string(side_by_side) +
                  ", h1='" + h1 + "', h2='" + h2 + "', heats=" + std::to_string(heats);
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
    const bool both_ev = h1.find("EV") != std::string::npos && h2.find("EV") != std::string::npos &&
                         vb.get_show_heat() && vb.get_grid2_show_heat();
    const bool hovered_g2 = vb.get_active_grid() == 1 && !std::string(vb.get_tiles_title()).empty();
    st->ok = st->ok && both_ev && hovered_g2;
    st->detail += ", both_ev=" + std::to_string(both_ev) + ", active_grid=" + std::to_string(vb.get_active_grid()) +
                  ", tiles='" + std::string(vb.get_tiles_title()) + "'";
    shot(doc->window()->window(), "u8_double_grid_ev_light.png");
    set_theme(true);
    return true;
  }, 25);

  add("u8-double-grid-ev-dark", [=] {
    if (!doc || waited() < 2) return false;
    shot(doc->window()->window(), "u8_double_grid_ev_dark.png");
    set_theme(false);
    doc->window()->window().dispatch_pointer_exit_event();
    doc->command("view.mode.strategy");
    doc->command("view.double_grid");
    return true;
  }, 20);

  add("u8-double-grid-off", [=] {
    if (!doc || doc->browser().loading()) return false;
    if (waited() < 2) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const bool off = !vb.get_double_grid() && !doc->menu_state("view.double_grid").checked.value_or(true);
    record("u8-double-grid", st->ok && off,
           "View ▸ Double Grid (⌥⌘G): " + st->detail + ", off=" + std::to_string(off));
    return true;
  }, 20);

  // ---- 2. Persistent draggable splitters in Large layout.
  add("u8-large-splitters-drag", [=] {
    if (!doc || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const ViewsProbeRect sp1 = views_probe(vb, views_slot::kSplitter1);
    const ViewsProbeRect sp2 = views_probe(vb, views_slot::kSplitter2);
    const ViewsProbeRect mv = views_probe(vb, views_slot::kMidVSplitter);
    if (!sp1.valid() || !sp2.valid() || !mv.valid()) return false;
    st->s1_before = vb.get_large_split1();
    st->s2_before = vb.get_large_split2();
    st->mv_before = vb.get_large_mid_vsplit();
    drag(doc->window()->window(), sp1.cx(), sp1.cy(), sp1.cx() + 45.0f, sp1.cy());
    drag(doc->window()->window(), sp2.cx(), sp2.cy(), sp2.cx() - 35.0f, sp2.cy());
    drag(doc->window()->window(), mv.cx(), mv.cy(), mv.cx(), mv.cy() + 30.0f);
    return true;
  }, 25);

  add("u8-large-splitters-check", [=] {
    if (!doc || !app || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const float s1 = vb.get_large_split1();
    const float s2 = vb.get_large_split2();
    const float mv = vb.get_large_mid_vsplit();
    const auto persisted = gs::app::load_browser_splits(app->model().ui_state());
    const bool moved = s1 > st->s1_before + 0.01f && s2 < st->s2_before - 0.01f && mv > st->mv_before + 0.01f;
    const bool stored = std::abs(persisted.large_split1 - s1) < 1e-3 &&
                        std::abs(persisted.large_split2 - s2) < 1e-3 &&
                        std::abs(persisted.large_mid_vsplit - mv) < 1e-3;
    vb.invoke_splitter_reset("large.split1");
    vb.invoke_splitter_reset("large.split2");
    vb.invoke_splitter_reset("large.mid_v");
    const bool reset_ok = std::abs(vb.get_large_split1() - 0.47f) < 0.01f &&
                          std::abs(vb.get_large_split2() - 0.74f) < 0.01f &&
                          std::abs(vb.get_large_mid_vsplit() - 0.45f) < 0.01f;
    record("u8-large-splitters", moved && stored && reset_ok,
           "Large splitters drag + persist + reset: s1 " + std::to_string(st->s1_before) + "->" +
               std::to_string(s1) + ", s2 " + std::to_string(st->s2_before) + "->" + std::to_string(s2) +
               ", mid_v " + std::to_string(st->mv_before) + "->" + std::to_string(mv) +
               ", stored=" + std::to_string(stored) + ", reset=" + std::to_string(reset_ok));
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
    const bool tab_ok = vb.get_small_tab() == 1 && gr.valid() && ex.valid() && sp.valid();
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
    const ViewsProbeRect t0 = views_probe(vb, views_slot::kSmallTab0);
    click(doc->window()->window(), t0.cx(), t0.cy());
    record("u8-small-layout", st->ok && se_ok,
           "Small layout (Auto < 1280x800, [Grid | Explorer], per-layout panels, splitters): " + st->detail +
               ", explorer_split_ok=" + std::to_string(se_ok));
    return true;
  }, 25);

  // ---- 4. View ▸ Layout ▸ Auto / Large / Small overrides & Settings sync.
  add("u8-layout-override-large", [=] {
    if (!doc || !app || waited() < 3) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    // Still at 1060 x 720: force Large via View ▸ Layout ▸ Large.
    doc->command("view.layout.large");
    const bool forced_large = !vb.get_small_layout() &&
                              app->settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kLarge &&
                              doc->menu_state("view.layout.large").checked.value_or(false) &&
                              !doc->menu_state("view.layout.auto").checked.value_or(true);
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
    doc->command("view.layout.small");
    const bool forced_small = vb.get_small_layout() &&
                              app->settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kSmall &&
                              doc->menu_state("view.layout.small").checked.value_or(false);
    // Return to Auto at 1280 x 840 -> resolves back to Large.
    doc->command("view.layout.auto");
    const bool back_auto = !vb.get_small_layout() &&
                           app->settings().appearance.browser_layout == gs::app::BrowserLayoutMode::kAuto &&
                           doc->menu_state("view.layout.auto").checked.value_or(false);
    record("u8-layout-menu-and-settings", st->ok && forced_small && back_auto,
           "View ▸ Layout overrides synced with Settings: " + st->detail +
               ", forced_small=" + std::to_string(forced_small) + ", back_auto=" + std::to_string(back_auto));
    set_theme(st->was_dark);
    if (st->orig_frame.width >= 960 && st->orig_frame.height >= 640) {
      doc->window()->window().set_size(
          slint::LogicalSize({float(st->orig_frame.width), float(st->orig_frame.height)}));
    }
    return true;
  }, 30);
}

}  // namespace isolver
