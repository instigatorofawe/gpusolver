# U8: layouts (results)

Package U8 of `docs/design/gui.md` §6.3 and §2.10 (and `docs/design/ui_layout_plan.md` §1.1 #4, §3.7, §4), branch `ui/u8`, built on top of `ui/u10` (`38da30b`).

User decisions applied:
- Flip only U8's feature switches (`Feature::kDoubleGrid` and `Feature::kAdaptiveLayout`) in `src/app/features.hpp`; every unbuilt feature outside U5/U7/U8/U9/U10 stays hidden with zero user-visible version text.
- Replicate the established desktop solver's adaptive layout workflow (Double Grid with one data selection applied per player under `View ▸ Double Grid ⌥⌘G`, compact Small layout with two main tabs `[Grid | Explorer]` below 1,280 × 800 logical px, Auto layout selection, persistent draggable splitters, per-layout panel toggles/tabs, and a real `Settings ▸ Appearance ▸ Browser layout` setting synced with `View ▸ Layout`) using generic wording with zero third-party product names, logos, or artwork.
- Design tokens only (`tools/isolver/lint_tokens.py --strict` passes with zero colour/font/color-scheme violations and `layout_px` held at baseline `115`; light theme default; both light and dark themes verified).
- Scope bounded to the spec; polish ideas are collected in the tuning backlog below for the user's hands-on pass.

## 1. What was built

### 1.1 Feature switches, settings, and commands
- **Feature switches** (`src/app/features.hpp`): enabled `Feature::kDoubleGrid` and `Feature::kAdaptiveLayout`.
- **Settings schema v6** (`src/app/settings.{hpp,cpp}`, `apps/isolver/app.cpp`):
  - Bumped `kSettingsVersion` from `5` to `6` with automatic migration from v1–v5.
  - Added `Settings::Appearance::browser_layout` (`BrowserLayoutMode::kAuto` / `kLarge` / `kSmall`, default `kAuto`, JSON `"auto" | "large" | "small"`).
  - Wired `SettingsWindow.layout-index` in `fill_settings_window()` and `apply_settings_window()` so `Settings ▸ Appearance ▸ Browser layout` (`Auto` / `Large` / `Small`) is visible, persisted, and applied immediately to every open document window.
- **Commands and menu wiring** (`src/app/commands.cpp`, `apps/isolver/shell_catalog.cpp`, `apps/isolver/menus.cpp`, `apps/isolver/ui/document_window.slint`, `apps/isolver/document.{hpp,cpp}`):
  - Dropped the obsolete pre-L2 `View ▸ Grid Player` submenu (`view.grid.{actor,oop,ip,both}`, `view.grid_player`) per D44 and assigned `⌥⌘G` (macOS) / `Ctrl+Alt+G` (Linux/Windows) to checkable **View ▸ Double Grid** (`view.double_grid`).
  - Revealed **View ▸ Layout ▸ Auto / Large / Small** (`view.layout.{auto,large,small}`) as checkable radio items backed by `Settings::Appearance::browser_layout`, staying synchronized with `Settings ▸ Appearance ▸ Browser layout`.

### 1.2 Toolkit-free layout, splitter, and Double Grid core
- **`src/app/browser_layout.{hpp,cpp}`**:
  - `BrowserLayoutMode` (`kAuto`, `kLarge`, `kSmall`), `ActiveBrowserLayout` (`kLarge`, `kSmall`), threshold `kAutoSmallWidth = 1280.0f` / `kAutoSmallHeight = 800.0f`, and `resolve_browser_layout()`.
  - `BrowserSplits`: persisted splitter fractions with safe clamping, drag helpers (`drag_large_split1`, `drag_large_split2`, `clamp_large_splits`, `clamp_mid_vsplit`, `clamp_small_grid_split`, `clamp_small_explorer_split`), and `UiStateStore` persistence under separate keys for single-grid vs double-grid Large columns (`browser.large.{split1,split2}`, `browser.large.double.{split1,split2}`), Large middle vertical split (`browser.large.mid_vsplit`), Small Grid tab (`browser.small.{grid_split,double.grid_split}`), and Small Explorer tab (`browser.small.explorer_split`).
  - `compact_data_label()` for Small layout's compact top data bar (`Strat`, `S+EV`, `Rng`, `Eq`, `EV`).
- **Double Grid state and model** (`src/app/view_state.{hpp,cpp}`, `src/app/grid_model.{hpp,cpp}`, `src/app/browser_model.{hpp,cpp}`, `src/app/views.cpp`):
  - Added `ViewState::double_grid` (`&dbl=1`, with backward-compatible decode of legacy `grid=all`).
  - Added `double_grid_seat_mode(mode, seat, actor)`: value modes (`EV`, `Equity`, `Range`, `EQR`) apply to every seat's grid; Strategy / Strategy+EV apply to the acting seat while non-acting seats display `ViewMode::kRange`.
  - Extended `BrowserSnapshot` with `seat_grids` (populated for every seat whenever `view.is_double_grid()`, dynamically from the node's seat list without hardcoding two seats) and added `BrowserModel::set_double_grid()` / `toggle_double_grid()`.
  - Updated `data_button_on()` so in Double Grid mode all seats' buttons for the active value mode highlight together.
- **Per-layout panel and tab persistence** (`src/app/ui_state.{hpp,cpp}`, `src/app/workspace.{hpp,cpp}`, `src/app/app_model.cpp`):
  - Extended `DocumentUiState` (`state.json`) with `small_panels`, `small_tab`, `large_dock_tab`, and `small_dock_tab`.
  - Updated `Workspace` so `panels()` and `view.panel.{node,combo,dock}` operate on the currently active layout (`active_layout_`), preserving Large and Small panel visibility and active dock/main tabs independently across layout switches and document reopen.

### 1.3 Slint UI and shell wiring
- **Token-only layout widgets** (`apps/isolver/ui/browser/browser_widgets.slint`):
  - Added `compact` sizing/labeling to `DataButton` (using `ViewOptionData.short-title` while keeping full name + shortcut in tooltips).
  - Added `VerticalSplitter`, `HorizontalSplitter` (absolute pointer drag tracking to avoid feedback drift, `MouseCursor.col-resize` / `row-resize`, double-click reset to default), and `CollapsibleHeader` for Small layout's collapsible Combo Tiles section.
- **Compact top bar** (`apps/isolver/ui/browser/node_info.slint`, `apps/isolver/ui/browser/nav_bar.slint`):
  - Added `compact` mode to `NodeInfoBox` combining Pot and Stacks onto one line and tightening `NavBar` height in Small layout; hid the two U10 top-right frequency boxes when `small-layout` is active so `LineView` keeps full breathing room at compact widths.
- **Large layout, Small layout, and Double Grid** (`apps/isolver/ui/browser/views_state.slint`, `apps/isolver/ui/browser/views.slint`, `apps/isolver/browser_views.{hpp,cpp}`, `apps/isolver/document.{hpp,cpp}`):
  - **`GridPane` / `GridRegion`**: renders one `StrategyGrid` + `HeatLegend`, or two side-by-side grids when `View ▸ Double Grid` is active, each with its own heading, `StrategyGridFeed`, `HeatLegend`, and `Show Folded Hands` outlines. Hovering, clicking, pinning, selecting, or right-clicking either grid switches `active_grid_` so `ComboTiles`, the `Combos` table, and the cell context menu inspect that player's range and mode. Action filtering applies strictly to the acting seat's grid.
  - **`LargeBrowser`**: preserves L2's exact 47% / 27% / 26% single-grid defaults (and 56% / 22% / 22% double-grid defaults) with two draggable `VerticalSplitter`s and a middle `HorizontalSplitter` between `DistributionGraph` and `ComboTiles`.
  - **`SmallBrowser`**: compact header bar with `[Grid | Explorer]` main tabs, compact data buttons, and a `2× Grid` toggle button (`View ▸ Double Grid`).
    - **Grid tab (`SmallGridTab`)**: Grid (or Double Grid) + `VerticalSplitter` + Action Summary, Options/Suits, and collapsible `Combo Tiles` (`CollapsibleHeader` wired to `view.panel.combo`).
    - **Explorer tab (`SmallExplorerTab`)**: Options/Suits + `DistributionGraph` + `VerticalSplitter` + `Range Explorer | Combos`. Running `Analysis ▸ Range Explorer` (`⇧⌘X`) in Small layout automatically switches to the `Explorer` tab.
  - **`Document::sync_window_layout()`**: tracks window resizes (`DocumentWindow.window-resized`, `show()`, `apply_settings()`, `command()`, `tick()`), resolving `Auto / Large / Small` into `Workspace::set_active_layout()` and `BrowserViews::apply_layout()`.

## 2. Deviations from the reference and spec (with reasons)
- **Compact text labels (`Strat`, `S+EV`, `Rng`, `Eq`, `EV`) instead of custom icons in Small layout's top bar**: `gui.md` §2.10 mentions view buttons as icons in Small layout; we use crisp token-styled compact text buttons with full labels and shortcuts in tooltips so no third-party icon artwork is replicated and every mode stays immediately readable without memorising pictograms.
- **Single-line Strategy / Strategy+EV in Double Grid**: when Double Grid is active in Strategy or Strategy+EV mode, the acting seat shows the strategy grid while the non-acting seat shows its `Range` heat grid (with its own `HeatLegend`), matching `double_grid_seat_mode()` since a non-acting seat has no decision strategy at that node. Value modes (`EV`, `Equity`, `Range`) apply identically to both seats with independent per-seat heat legends.
- **Separate splitter presets for single-grid vs double-grid**: Large and Small layouts store distinct horizontal splitter fractions for single-grid (`0.47 / 0.74` Large, `0.56` Small) vs double-grid (`0.56 / 0.78` Large, `0.62` Small) so toggling `⌥⌘G` immediately widens the grid pane for two side-by-side grids without disturbing the user's single-grid column proportions.
- **Top-right U10 frequency boxes hidden in Small layout**: at compact window widths (< 1,280 px), hiding the two U10 top-right frequency boxes keeps `NodeInfoBox` and `LineView` unclipped; `RunoutsWindow` (`⇧⌘H`) and `View ▸ Runout Strip` remain accessible from menus and shortcuts.

## 3. Gate steps and tests

### 3.1 Unit tests (`tests/app/test_app_u8.cpp`, `tests/app/test_app_{commands,settings,views,workspace}.cpp`, `apps/isolver/tests/test_shell.cpp`)
- `app_u8_layout_resolution`: verifies `Auto` threshold at `< 1280` or `< 800`, `Large`/`Small` overrides, and non-positive pre-layout dimensions resolving to `kLarge`.
- `app_u8_splitters_clamp_drag_and_persist`: verifies Large single/double horizontal split clamping and dragging, middle vertical split clamping, Small Grid/Double/Explorer split clamping, malformed value recovery, and `UiStateStore` round-trip.
- `app_u8_double_grid_view_state_and_modes`: verifies `ViewState` `&dbl=1` round-trip, legacy `grid=all` compatibility, `double_grid_seat_mode()`, `data_buttons()` both-seat highlighting in Double Grid, and `compact_data_label()`.
- `app_u8_double_grid_browser_model_and_workspace`: verifies `view.double_grid` (`⌥⌘G`) in the command catalog, `BrowserModel` populating `seat_grids` in Strategy (OOP Strategy + IP Range) and EV (both seats EV), and clean return to single grid.
- `app_u8_per_layout_panels_and_tabs_persist`: verifies independent Large vs Small panel toggles (`view.panel.*`), `small_main_tab`, and per-layout `dock_tab` persisting across `AppModel` save/reopen.
- `app_u8_settings_v6_browser_layout`: verifies Settings schema v6 round-trip for `auto`/`large`/`small`, invalid value fallback, and v5 → v6 migration.
- Updated `test_app_commands.cpp`, `test_app_workspace.cpp`, `test_app_views.cpp`, `test_app_settings.cpp`, and `test_shell.cpp` for U8's revealed commands (`view.double_grid`, `view.layout.*`) and dropped pre-L2 `view.grid.*` / `view.grid_player`.

### 3.2 Gate steps (`apps/isolver/gate_u8.{hpp,cpp}`, updates in `apps/isolver/gate.cpp`)
- `u8-double-grid`: verifies `View ▸ Double Grid` (`⌥⌘G`) starts off, toggles on to two side-by-side grids (`kGrid2` right of `grid`), checks OOP Strategy + IP Range (with IP heat legend only) at root, switches to EV checking both grids + heat legends, hovers Grid 2 verifying `active-grid == 1` and IP combo tiles, captures light and dark screenshots in Strategy and EV modes, and toggles cleanly back off.
- `u8-large-splitters`: drags `kSplitter1`, `kSplitter2`, and `kMidVSplitter` via pointer events, verifies fractions update and persist to `UiStateStore`, and verifies reset restores defaults (`0.47`, `0.74`, `0.45`).
- `u8-small-layout`: resizes to `1060 × 720` under `Auto`, verifies switch to Small layout (`[Grid | Explorer]` tabs, compact data bar, `Combo Tiles` toggle, `2× Grid` toggle), verifies per-layout panel independence (hiding Combo Tiles in Small, resizing to `1280 × 840` confirming Large keeps Combo Tiles visible, resizing back confirming Small keeps Combo Tiles hidden), drags and persists `kSmallGridSplitter` and `kSmallExplorerSplitter`, tests Double Grid inside Small layout and `Explorer` tab (`DistributionGraph` + `RangeExplorer`), capturing light and dark screenshots for Grid, Double Grid, and Explorer tabs.
- `u8-layout-menu-and-settings`: verifies `View ▸ Layout ▸ Large` forces Large at `1060 × 720`, `View ▸ Layout ▸ Small` forces Small at `1280 × 840`, and `View ▸ Layout ▸ Auto` returns to automatic selection, all synced with `Settings::Appearance::browser_layout`.
- Updated `uihide-hidden-inert` (`apps/isolver/gate.cpp`) to remove `"Layout"` from the absent-menu list (keeping `"Grid Player"` / `"Cycle Grid Player"` absent per D44) and adjust hidden-command count (`>= 13`); updated `l4-settings-controls` to verify `SettingsWindow.show-layout-setting == true` and persistence of `layout-index` to `settings.json`; moved `C->command("view.panel.combo")` in `window-state-close` after the `1010 × 690` resize settles so it hides Combo Tiles in the `1010 × 690` layout.

## 4. Verification results
- `python3 -I tools/isolver/lint_tokens.py --run-self-tests --strict`: **PASS** (`55 .slint files; baseline totals: color=0, font=0, layout_px=115, color_scheme=0; escape hatches=0`).
- Build (`CARGO_BUILD_JOBS=4 cmake --build build/u8 -j4`): **PASS** (0 warnings in U8 files).
- `ctest --test-dir build/u8 -R "gpusolver_app|isolver"`: **17/17 PASS** (`gpusolver_app_tests` 208/208 PASS, `gpusolver_app_include_check`, `isolver_token_lint`, `isolver_shell_tests`, `isolver_token_tests`, `isolver_components_input`, `isolver_components_gallery`, and all 10 `isolver` CLI tests).
- Full `ctest --test-dir build/u8`: **69/70 PASS** (7 skipped by environment/labels; only `gpusolver_tests` 417/442 fails its 25 Metal GPU subtests inside the sandbox with `No Metal device available`, identical to baseline).
- `iSolver.app --smoke` (via launcher): **PASS** (`SMOKE PASS  document window, 1 grid update(s), state running`).
- `iSolver.app --engine hu_postflop_stub --gate` (via launcher): **PASS** (`0 failure(s)`, all 4 U8 gate steps + all existing checks PASS).
- `iSolver.app --engine hu_postflop_stub --e2e` (via launcher): **PASS** (`0 failure(s)`).
- `iSolver.app --e2e` (real `hu_postflop` hybrid engine on Apple Silicon, via launcher): **PASS** (`0 failure(s)`).
- **Linux arm64**: skipped per environment constraints (Docker blocked in sandbox; left for the reviewer).

## 5. Screenshots (session scratchpad under `v02/u8/`)
All 12 light and dark screenshots were visually inspected (clean layout, readable typography, zero clipping or overlap in both themes; screenshots stay in the scratchpad and are never committed):
- `v02/u8/u8_double_grid_strategy_light.png`, `v02/u8/u8_double_grid_strategy_dark.png` — Large layout with `View ▸ Double Grid` (`⌥⌘G`) in Strategy mode (OOP Strategy left, IP Range + HeatLegend right).
- `v02/u8/u8_double_grid_ev_light.png`, `v02/u8/u8_double_grid_ev_dark.png` — Large layout with Double Grid in EV mode (both OOP and IP EV heat grids + dual HeatLegends, hovering AA on Grid 2 highlighting IP heading and driving AA combo tiles).
- `v02/u8/u8_small_grid_light.png`, `v02/u8/u8_small_grid_dark.png` — Small layout (`1060 × 720`, Auto) on the `Grid` tab with compact NodeInfo, `[Grid | Explorer]` tabs, compact data strip, `2× Grid` toggle, Action Summary, Options/Suits, and collapsible `Combo Tiles`.
- `v02/u8/u8_small_double_grid_light.png`, `v02/u8/u8_small_double_grid_dark.png` — Small layout (`1060 × 720`) with `2× Grid` enabled showing both players side by side.
- `v02/u8/u8_small_explorer_light.png`, `v02/u8/u8_small_explorer_dark.png` — Small layout (`1060 × 720`) on the `Explorer` tab showing Options/Suits + `DistributionGraph` left and `Range Explorer | Combos` right.
- `v02/u8/u8_settings_appearance_light.png`, `v02/u8/u8_settings_appearance_dark.png` — `Settings ▸ Appearance` with the now-active `Browser layout` dropdown (`Auto` / `Large` / `Small`).

## 6. Tuning backlog (for the user's hands-on pass)
- Align the bottom edge of Grid 0 and Grid 1 in Double Grid Strategy mode (reserve matching legend height below the Strategy grid when the second grid displays a `HeatLegend`) so both 13 × 13 matrices share identical row heights.
- Scale down 3-character hand labels (`AKo`, `AQo`) slightly in `StrategyGrid` when cell width drops below ~30 px (e.g., Double Grid at 1,280 px or Small layout Double Grid) for extra horizontal padding inside narrow cells.
- Add a visual keyboard-focus ring or toolbar shortcut hint for switching active grid panes in Double Grid via keyboard (e.g. Tab between Grid 0 and Grid 1) in addition to hover/click.
- Consider an optional independent per-grid data selector (e.g., OOP Strategy alongside IP EV) if users want mismatched modes in Double Grid beyond the reference's single shared data selection.
- Persist the Small layout's `[Grid | Explorer]` tab choice globally (or per window class) as well as per document, if desired after hands-on testing.

## 7. Open questions
- None blocking merge. Visual polish items (aligned Double Grid legend height, narrow-cell label scaling, independent per-grid mode overrides) are captured in the tuning backlog above.

## 8. Merge notes
- Branch `ui/u8` starts from `ui/u10` (`38da30b`) and stays within U8's ownership (`src/app/browser_layout.*`, `src/app/features.hpp`, `src/app/settings.*`, `src/app/view_state.*`, `src/app/grid_model.*`, `src/app/browser_model.*`, `src/app/commands.cpp`, `src/app/ui_state.*`, `src/app/workspace.*`, `src/app/app_model.cpp`, `src/app/views.cpp`, `apps/isolver/browser_views.*`, `apps/isolver/document.*`, `apps/isolver/shell_catalog.cpp`, `apps/isolver/menus.cpp`, `apps/isolver/app.{hpp,cpp}`, `apps/isolver/gate_u8.*`, `apps/isolver/gate.cpp`, `apps/isolver/ui/document_window.slint`, `apps/isolver/ui/browser/{browser_widgets,node_info,nav_bar,views_state,views}.slint`, `cmake/GpusolverGui.cmake`, U8 unit tests, and docs).
- One small 3-line race fix outside U8's direct files in `apps/isolver/gate_u5.cpp` (`u5-parking-trigger`): restored `registry().set_budget_bytes(st->orig_budget)` immediately after verifying both parking transitions (before `park1`'s async reload) so a delayed macOS `NSWindowDidBecomeKeyNotification` on `park2` cannot accidentally park document `A` and break `u5-one-job-trigger`.
- Zero edits to `src/mccfr_engine`, `src/api`, `src/abs`, `tools/isolver` CLI, or preflop setup files.
- Linux arm64 build and gate verification should be run by the reviewer in Docker.
