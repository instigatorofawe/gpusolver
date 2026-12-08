// U8 app-core unit tests: adaptive browser layout resolution, splitter clamping/drag/persistence,
// Double Grid view state and per-seat grid derivation, per-layout panel/tab persistence, and Settings v6.
#include <array>
#include <cmath>
#include <filesystem>

#include "app/app_model.hpp"
#include "app/browser_layout.hpp"
#include "app/browser_model.hpp"
#include "app/commands.hpp"
#include "app/features.hpp"
#include "app/grid_model.hpp"
#include "app/settings.hpp"
#include "app/ui_state.hpp"
#include "app/view_state.hpp"
#include "app/views.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

TEST(app_u8_layout_resolution) {
  // Explicit overrides ignore window dimensions.
  CHECK(resolve_browser_layout(BrowserLayoutMode::kLarge, 960, 640) == ActiveBrowserLayout::kLarge);
  CHECK(resolve_browser_layout(BrowserLayoutMode::kSmall, 1920, 1080) == ActiveBrowserLayout::kSmall);
  // Auto switches at 1280 x 800 logical px (gui.md §2.10).
  CHECK(resolve_browser_layout(BrowserLayoutMode::kAuto, 1280, 840) == ActiveBrowserLayout::kLarge);
  CHECK(resolve_browser_layout(BrowserLayoutMode::kAuto, 1280, 800) == ActiveBrowserLayout::kLarge);
  CHECK(resolve_browser_layout(BrowserLayoutMode::kAuto, 1920, 1080) == ActiveBrowserLayout::kLarge);
  CHECK(resolve_browser_layout(BrowserLayoutMode::kAuto, 1279, 840) == ActiveBrowserLayout::kSmall);
  CHECK(resolve_browser_layout(BrowserLayoutMode::kAuto, 1280, 799) == ActiveBrowserLayout::kSmall);
  CHECK(resolve_browser_layout(BrowserLayoutMode::kAuto, 1060, 720) == ActiveBrowserLayout::kSmall);
  // Non-positive dimensions (pre-layout) default Auto to Large.
  CHECK(resolve_browser_layout(BrowserLayoutMode::kAuto, 0, 0) == ActiveBrowserLayout::kLarge);
  // Compact labels for Small layout data strip.
  CHECK(compact_data_label("Strategy") == "Strat");
  CHECK(compact_data_label("Strategy+EV") == "S+EV");
  CHECK(compact_data_label("Range") == "Rng");
  CHECK(compact_data_label("Eq") == "Eq");
  CHECK(compact_data_label("EV") == "EV");
}

TEST(app_u8_splitters_clamp_drag_and_persist) {
  const gs::app::test::TempDir tmp("u8_splits");
  const auto state_file = tmp / "state.json";

  // Defaults match L2 proportions for single-grid Large.
  BrowserSplits def;
  CHECK_NEAR(def.large_split1, 0.47, 1e-9);
  CHECK_NEAR(def.large_split2, 0.74, 1e-9);
  CHECK_NEAR(def.large_double_split1, 0.56, 1e-9);
  CHECK_NEAR(def.large_double_split2, 0.78, 1e-9);

  // Dragging splitter 1 clamps between min_grid and s2 - min_mid.
  CHECK_NEAR(drag_large_split1(0.47, 0.74, -0.50, false), 0.25, 1e-9);
  CHECK_NEAR(drag_large_split1(0.47, 0.74, +0.50, false), 0.56, 1e-9);
  CHECK_NEAR(drag_large_split1(0.47, 0.74, +0.05, false), 0.52, 1e-9);
  // Double grid enforces a wider minimum grid width (0.36).
  CHECK_NEAR(drag_large_split1(0.56, 0.78, -0.50, true), 0.36, 1e-9);
  CHECK_NEAR(drag_large_split1(0.56, 0.78, +0.50, true), 0.60, 1e-9);
  // Dragging splitter 2 clamps between s1 + min_mid and 1 - min_right.
  CHECK_NEAR(drag_large_split2(0.47, 0.74, -0.50, false), 0.65, 1e-9);
  CHECK_NEAR(drag_large_split2(0.47, 0.74, +0.50, false), 0.82, 1e-9);
  CHECK_NEAR(drag_large_split2(0.47, 0.74, +0.04, false), 0.78, 1e-9);

  // Middle vertical and small layout clamps.
  CHECK_NEAR(clamp_mid_vsplit(0.01), 0.22, 1e-9);
  CHECK_NEAR(clamp_mid_vsplit(0.99), 0.78, 1e-9);
  CHECK_NEAR(clamp_small_grid_split(0.10, false), 0.35, 1e-9);
  CHECK_NEAR(clamp_small_grid_split(0.10, true), 0.44, 1e-9);
  CHECK_NEAR(clamp_small_grid_split(0.95, false), 0.78, 1e-9);
  CHECK_NEAR(clamp_small_explorer_split(0.05), 0.25, 1e-9);
  CHECK_NEAR(clamp_small_explorer_split(0.95), 0.75, 1e-9);

  // Round-trip through UiStateStore.
  BrowserSplits edited;
  edited.large_split1 = 0.52;
  edited.large_split2 = 0.79;
  edited.large_double_split1 = 0.60;
  edited.large_double_split2 = 0.80;
  edited.large_mid_vsplit = 0.55;
  edited.small_grid_split = 0.64;
  edited.small_double_grid_split = 0.68;
  edited.small_explorer_split = 0.40;
  {
    UiStateStore store(state_file);
    save_browser_splits(store, edited);
    CHECK(store.save());
  }
  {
    UiStateStore store(state_file);
    CHECK(store.load());
    const BrowserSplits loaded = load_browser_splits(store);
    CHECK(loaded == edited);
  }
}

TEST(app_u8_double_grid_view_state_and_modes) {
  // double_grid_seat_mode: value modes apply to every seat; Strategy / Strategy+EV apply to actor, Range to non-actor.
  CHECK(double_grid_seat_mode(ViewMode::kStrategy, 0, 0) == ViewMode::kStrategy);
  CHECK(double_grid_seat_mode(ViewMode::kStrategy, 1, 0) == ViewMode::kRange);
  CHECK(double_grid_seat_mode(ViewMode::kStrategyEv, 0, 1) == ViewMode::kRange);
  CHECK(double_grid_seat_mode(ViewMode::kStrategyEv, 1, 1) == ViewMode::kStrategyEv);
  CHECK(double_grid_seat_mode(ViewMode::kStrategy, 0, -1) == ViewMode::kRange);
  CHECK(double_grid_seat_mode(ViewMode::kEv, 0, 0) == ViewMode::kEv);
  CHECK(double_grid_seat_mode(ViewMode::kEv, 1, 0) == ViewMode::kEv);
  CHECK(double_grid_seat_mode(ViewMode::kEquity, 0, 1) == ViewMode::kEquity);
  CHECK(double_grid_seat_mode(ViewMode::kRange, 1, 0) == ViewMode::kRange);

  // ViewState encoding & backward-compatible grid=all decoding.
  ViewState v;
  v.tab = Tab::kBrowser;
  v.mode = ViewMode::kEv;
  v.grid = {GridSelection::Kind::kSeat, 1};
  v.double_grid = true;
  const std::string enc = v.encode();
  CHECK(enc.find("&dbl=1") != std::string::npos);
  const ViewState dec = ViewState::decode(enc);
  CHECK(dec == v);
  CHECK(dec.is_double_grid());
  const ViewState legacy = ViewState::decode("tab=browser&mode=ev&grid=all&units=chips");
  CHECK(legacy.is_double_grid());

  // data_button_on highlights both seats' buttons for the active mode in Double Grid; clicking preserves double_grid.
  CHECK(data_button_on(v, "view.data:ev:0", 0, 2));
  CHECK(data_button_on(v, "view.data:ev:1", 0, 2));
  CHECK(!data_button_on(v, "view.data:range:0", 0, 2));
  const auto to_strat = data_button_view(v, "view.data:strategy", 2);
  CHECK(to_strat && to_strat->mode == ViewMode::kStrategy && to_strat->double_grid);
  CHECK(data_button_on(*to_strat, "view.data:strategy", 0, 2));
  CHECK(!data_button_on(*to_strat, "view.data:ev:0", 0, 2));
}

TEST(app_u8_double_grid_browser_model_and_workspace) {
  const gs::app::test::TempDir tmp("u8_ws");
  ManualPoster ui;
  AppModel app(AppPaths::under(tmp / "cfg"), ui.poster(), "hu_postflop_stub");
  app.load();
  SpotDocument doc = default_spot_document();
  doc.spot_json = test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot"));
  Workspace* w = app.new_window(doc, tmp / "spot.ispot");
  CHECK(w != nullptr);

  // Command catalog: View ▸ Double Grid (⌥⌘G) is enabled & checkable.
  const Command* dbl_cmd = find_command("view.double_grid");
  CHECK(dbl_cmd && dbl_cmd->available() && dbl_cmd->checkable);
  CHECK(shortcut_text(dbl_cmd->shortcut, Platform::kMac) == "⌥⌘G");
  CHECK(w->can("view.double_grid") && !w->is_on("view.double_grid"));

  // Build on stub so we get a live snapshot with 2 seats.
  CHECK(w->perform("tree.build").ok());
  for (int i = 0; i < 200; ++i) {
    w->tick();
    ui.drain();
    if (w->browser().snapshot() && !w->browser().loading()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(w->browser().snapshot() != nullptr);
  CHECK(w->browser().snapshot()->seat_grids.empty());  // single grid by default

  // Toggle Double Grid ON: seat_grids has 2 grids (seat 0 acting Strategy, seat 1 non-acting Range).
  CHECK(w->perform("view.double_grid").ok());
  CHECK(w->is_on("view.double_grid"));
  const BrowserSnapshot* s = w->browser().snapshot();
  CHECK(s && s->seat_grids.size() == 2);
  CHECK(s->seat_grids[0].seat == 0 && s->seat_grids[0].actor_shown && !s->seat_grids[0].bands.empty());
  CHECK(s->seat_grids[1].seat == 1 && !s->seat_grids[1].actor_shown && s->seat_grids[1].bands.empty());
  CHECK(s->seat_grids[1].title.find("Range") != std::string::npos);

  // Switch to EV: both grids show EV (no bands).
  CHECK(w->perform("view.data:ev:0").ok());
  for (int i = 0; i < 100 && w->browser().loading(); ++i) {
    ui.drain();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  s = w->browser().snapshot();
  CHECK(s && s->seat_grids.size() == 2);
  CHECK(s->seat_grids[0].title.find("EV") != std::string::npos);
  CHECK(s->seat_grids[1].title.find("EV") != std::string::npos);

  // Navigate to an IP-to-act node ("X") in Strategy mode: seat 0 shows Range, seat 1 shows Strategy,
  // and an action filter applies strictly to seat 1 (acting seat).
  CHECK(w->perform("view.mode.strategy").ok());
  w->browser().go_to("X");
  for (int i = 0; i < 100 && (w->browser().loading() || w->browser().path() != "X" ||
                              !w->browser().snapshot() || w->browser().snapshot()->node().header.path != "X");
       ++i) {
    ui.drain();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  s = w->browser().snapshot();
  CHECK(s && s->node().header.path == "X" && s->node().header.actor == 1);
  CHECK(s->seat_grids.size() == 2);
  CHECK(s->seat_grids[0].seat == 0 && !s->seat_grids[0].actor_shown && s->seat_grids[0].bands.empty());
  CHECK(s->seat_grids[0].title.find("Range") != std::string::npos);
  CHECK(s->seat_grids[1].seat == 1 && s->seat_grids[1].actor_shown && !s->seat_grids[1].bands.empty());
  CHECK(s->seat_grids[1].title.find("Strategy") != std::string::npos);
  if (!s->seat_grids[1].actions.empty()) {
    const ActionFilter act_filter = {s->seat_grids[1].actions[0].action};
    const FilterView fv_non_actor = filter_view(s->seat_grids[0], ActionFilter{});
    const FilterView fv_actor = filter_view(s->seat_grids[1], act_filter);
    CHECK(!fv_non_actor.active);
    CHECK(fv_actor.active);
  }

  // Toggle Double Grid OFF: returns to single grid.
  CHECK(w->perform("view.double_grid").ok());
  CHECK(!w->is_on("view.double_grid"));
  CHECK(w->browser().snapshot()->seat_grids.empty());
}

TEST(app_u8_per_layout_panels_and_tabs_persist) {
  const gs::app::test::TempDir tmp("u8_panels");
  const auto spot_file = tmp / "layout_spot.ispot";
  CHECK(save_spot_document(default_spot_document(), spot_file).ok());

  {
    ManualPoster ui;
    AppModel app(AppPaths::under(tmp / "cfg"), ui.poster(), "hu_postflop_stub");
    app.load();
    Settings s = app.settings().current();
    s.files.library_root = (tmp / "lib").string();
    app.update_settings(s);
    Workspace* w = app.open(spot_file);
    CHECK(w != nullptr);

    // Large layout: hide Graph (node), select Combos tab (1).
    w->set_active_layout(ActiveBrowserLayout::kLarge);
    CHECK(w->is_on("view.panel.node") && w->is_on("view.panel.combo") && w->is_on("view.panel.dock"));
    CHECK(w->perform("view.panel.node").ok());
    CHECK(!w->is_on("view.panel.node"));
    w->set_dock_tab_for(ActiveBrowserLayout::kLarge, 1);

    // Small layout: hide Combo Tiles (combo), keep Graph on, select Explorer main tab (1), keep dock tab 0.
    w->set_active_layout(ActiveBrowserLayout::kSmall);
    CHECK(w->is_on("view.panel.node") && w->is_on("view.panel.combo") && w->is_on("view.panel.dock"));
    CHECK(w->perform("view.panel.combo").ok());
    CHECK(!w->is_on("view.panel.combo") && w->is_on("view.panel.node"));
    w->set_small_main_tab(1);
    w->set_dock_tab_for(ActiveBrowserLayout::kSmall, 0);

    // Switching back to Large keeps Large's own panel states untouched.
    w->set_active_layout(ActiveBrowserLayout::kLarge);
    CHECK(!w->is_on("view.panel.node") && w->is_on("view.panel.combo"));
    CHECK(app.save_state());
  }

  // Reopen in a fresh AppModel and verify both layouts' panels and tabs survived.
  {
    ManualPoster ui;
    AppModel app(AppPaths::under(tmp / "cfg"), ui.poster(), "hu_postflop_stub");
    app.load();
    Settings s = app.settings().current();
    s.files.library_root = (tmp / "lib").string();
    app.update_settings(s);
    Workspace* w = app.open(spot_file);
    CHECK(w != nullptr);
    const auto lp = w->panels_for(ActiveBrowserLayout::kLarge);
    const auto sp = w->panels_for(ActiveBrowserLayout::kSmall);
    CHECK(!lp.node && lp.combo && lp.dock);
    CHECK(sp.node && !sp.combo && sp.dock);
    CHECK_EQ(w->small_main_tab(), 1);
    CHECK_EQ(w->dock_tab_for(ActiveBrowserLayout::kLarge), 1);
    CHECK_EQ(w->dock_tab_for(ActiveBrowserLayout::kSmall), 0);
  }
}

TEST(app_u8_settings_v6_browser_layout) {
  Settings def;
  CHECK(def.appearance.browser_layout == BrowserLayoutMode::kAuto);
  CHECK(def.to_json().find("\"browser_layout\": \"auto\"") != std::string::npos);

  Settings small;
  small.appearance.browser_layout = BrowserLayoutMode::kSmall;
  CHECK(Settings::from_json(small.to_json()) == small);

  Settings large;
  large.appearance.browser_layout = BrowserLayoutMode::kLarge;
  CHECK(Settings::from_json(large.to_json()) == large);

  // v5 -> v6 migration defaults browser_layout to Auto and bumps schema to /6.
  const std::string v5 = R"({"schema":"isolver.settings/5","data":{"units":"bb"}})";
  CHECK(migrate_settings_json(v5).find("isolver.settings/6") != std::string::npos);
  const Settings migrated = Settings::from_json(v5);
  CHECK(migrated.appearance.browser_layout == BrowserLayoutMode::kAuto);
  CHECK(migrated.data.units == Units::kBigBlinds);

  // Malformed browser_layout falls back to Auto.
  const Settings bad = Settings::from_json(R"({"schema":"isolver.settings/6","appearance":{"browser_layout":"tiny"}})");
  CHECK(bad.appearance.browser_layout == BrowserLayoutMode::kAuto);
}

TEST(app_u8_double_grid_multiway_pairs_actor_with_one_opponent) {
  // Review fix (U8 x MC7): with more than two seats Double Grid shows the acting seat and one opponent, never
  // seats 0 and 1 regardless of who acts.
  api::NodeView n;
  for (int i = 0; i < 6; ++i) {
    api::Seat s;
    s.index = i;
    n.seats.push_back(s);
  }
  n.seat_combos = {0, 0, 120, 0, 300, 400};  // seats 0, 1, 3 folded
  n.header.actor = 2;
  CHECK((double_grid_seats(n, -1) == std::array<int, 2>{2, 4}));  // the next seat in the hand
  CHECK((double_grid_seats(n, 5) == std::array<int, 2>{2, 5}));   // the seat chosen with View ▸ Grid ▸ Seat
  CHECK((double_grid_seats(n, 2) == std::array<int, 2>{2, 4}));   // the actor chosen: next in the hand
  n.header.actor = 5;
  CHECK((double_grid_seats(n, -1) == std::array<int, 2>{5, 2}));  // wraps around past the folded seats
  n.header.actor = -1;                                            // chance / terminal
  CHECK((double_grid_seats(n, 4) == std::array<int, 2>{4, 5}));
  // Heads-up keeps seats 0 and 1 in seat order.
  n.seats.resize(2);
  n.seat_combos = {100, 100};
  n.header.actor = 1;
  CHECK((double_grid_seats(n, -1) == std::array<int, 2>{0, 1}));
}
