# U15: browser extras (results)

Package U15 of `docs/design/gui.md` §6.3, branch `ui/u15`, built on top of the completed v0.2 engine (`E2b`, `docs/design/v02_e2b.md`) and the L2 / U7 / U11 / U6 / UIHIDE Browser foundation.

All U15 features are enabled via the single-switch feature flags in `src/app/features.hpp` (`kEqrView`, `kCompareView`, `kStrategyReact`, `kRealFrequency`, `kWeightModes`, `kGridImageExport`, `kCopyNodeTable`). All features outside U15 (`U10`, `U8`, `U9`, `U5`, `v0.3+`) remain hidden behind their `false` switches.

## 1. What was built

### 1.1 App core (`src/app/`, toolkit-free, unit-tested)

- **EQR view (`ViewMode::kEqr`, `view.mode.eqr`, `⌥⌘5`)**:
  - `src/app/grid_model.{hpp,cpp}` renders per-class EQR heat maps (0–200%, centred at 100%) using the node's `eqr` / `seat_eqr` arrays and formats corner values as whole percentages (`101%`, `111%`).
  - Honours the E2b stale-value contract (`docs/design/v02_e2b.md` §3): when values are stale or not yet computed (`eqr` empty), in-range cells render `"–"`, the graph readout shows `"<Seat> EQR: –"`, and `Refresh (⇧⌘R)` computes fresh values.
  - `BrowserModel::fields_for(ViewMode::kEqr)` requests `kEquity | kEv` (and `kMatchups` when real frequency is active).
- **Compare view (`ViewMode::kCompareEv`, `view.mode.compare`, `⌥⌘7`, Browser `Compare` button)**:
  - Diverging heat map of `EV(action A) − EV(action B)` across the acting seat's in-range classes, scaled symmetrically to `[-max_abs, +max_abs]` (minimum floor `1%` of pot, or `1.0` chip when pot is zero), centred at `0.00`, with signed corner deltas (`+1.24`, `-0.63`).
  - Defaults to comparing the top two actions by frequency (ties broken by display order) on each node; `compare_a` / `compare_b` are held per-node on `BrowserModel` and support swapping (`Swap` button or picking the other slot's action).
  - `BrowserModel::fields_for(ViewMode::kCompareEv)` requests `kEv | kActionEv`.
- **Strategy+React (`ViewMode::kStrategyReact`, Browser `S+R` button, `src/app/strategy_react.{hpp,cpp}`)**:
  - Fetches each legal direct child decision node's strategy and reach (`kStrategy | kReach`) on the worker thread alongside the current node (respecting D7 cancellation watermarks).
  - Computes card-removal-weighted opponent response mixes (`compute_strategy_react`) for every `(class, hero action)` pair: for each live hero combo and each non-overlapping opponent combo, weights the opponent's response strategy at child node `path/action` by hero combo reach × hero action frequency × opponent reach at the child.
  - Emits 2D `GridBand` sub-rectangles (`x0..x1` horizontal hero action share × `y0..y1` vertical opponent response sub-bands) in `GridModel`, with hero action labels and opponent response summaries in cell tooltips and combo tiles.
- **Real frequency (`docs/design/v02_e2b.md`, `View ▸ Frequencies ▸ Combo / Real`, `FrequencyMode`)**:
  - `src/app/hand_math.{hpp,cpp}` adds `weighted_real_frequencies()` and matchup-weighted aggregation (`kMatchups`).
  - Switches class strategy mixes, action summary box percentages, and the range strategy bar between combo-weighted (`reach`) and real (`reach × matchups`, card-removal adjusted) frequencies.
  - Labels the grid heading (`real freq`) and action boxes (`real`) whenever Real frequency mode is active.
  - **Backlog U7-b7**: computes exact matchup-weighted real frequencies for filtered and action-weighted ranges so the action box hover line (`real XX.XX%`) and Real frequency mode remain populated under Range Explorer filters, suit filters, and action-box selection.
- **Weight checkboxes & cell fills (`CellFill` + `normalize_weights`)**:
  - Extends `CellFill` with `kRangeHeight`, `kFull`, `kSquareSize`, `kBarWidth`, and `kOpacity`.
  - Adds Browser middle-column checkboxes (`Square size by weight`, `Normalize squares`, `Bar width by weight`), `View ▸ Cell Fill ▸ Range Height / Full / Opacity`, and Settings ▸ Appearance controls.
  - `GridCell` carries explicit fill geometry (`fill_x`, `fill_y`, `fill_w`, `fill_h`, `fill_alpha`) so StrategyGrid renders centered proportional squares (`sqrt(w)` per side, optionally normalized by the maximum class weight at the node), proportional bar widths (`w`), bottom-anchored range height (`w`), full fills, or proportional opacity (`0.15 + 0.85 * w`) cleanly in both Light and Dark themes.
- **Size grouping (`All / Bucket / Simple`, moved from U7, `src/app/size_group.{hpp,cpp}`)**:
  - Groups bet/raise actions into `All` (every size separately), `Bucket` (Small `< 40%`, Medium `40–80%`, Large `80–125%`, Overbet `> 125%`, All-in), or `Simple` (all bets/raises combined into a single aggressive action `Bet` / `Raise`).
  - Persists `SizeGrouping` in `ViewState` (`group=all|bucket|simple`) and aggregates `GridModel` bands, `ActionSummary` boxes, and `RangeExplorer` action segments consistently; clicking a grouped action box filters all constituent engine actions.
- **Copy Node Table (`Edit ▸ Copy Node Table`, `src/app/node_export.{hpp,cpp}`)**:
  - `format_node_table_tsv()` exports the current node's 169-class table as tab-separated values (`hand`, `combos`, `weight`, per-action frequencies, `EV`, `Eq`, `EQR`) respecting current units, frequency mode, and active filter.
- **Line memory (D15, `src/app/browser_model.{hpp,cpp}`)**:
  - When re-branching to another action in an earlier column of the Line View, attempts to preserve the remaining downstream line suffix when still legal at the new branch (`rebranch_with_memory`), falling back to truncating at the branch point when the suffix is illegal or when the setting is turned off.
  - Controlled by `Settings.data.line_memory` (schema 6, **on by default**).
- **`NodeCache` + stopped-only prefetch (D8, `src/app/node_cache.{hpp,cpp}`, `src/app/browser_model.{hpp,cpp}`)**:
  - Thread-safe generation-tagged LRU cache (default 128 entries) keyed by canonical path, storing `NavResult`, fetched field bitmask, and Strategy+React children; cache misses union `cached_fields(path)` so incomparable field sets (`kEquity` vs `kActionValues`) converge monotonically.
  - Serves cache hits synchronously on the UI thread with zero worker round trip (bypassed during explicit `Refresh` or `set_test_hold_queries`).
  - While the solver is stopped (never while running), prefetches up to 6 direct decision children (in display order) and ±1 rank / ±1 suit vertical neighbours on the background worker (stripping `kEquity` on flop-street prefetch to avoid ~100 ms stalls on the single `QueryWorker`), aborting promptly when the cancellation watermark or cache generation advances.
  - Invalidated on rebuild, reset, new solve progress / value pass, and applied/cleared node locks.
- **Auto-refresh while solving (`Job::set_value_refresh`, `src/app/job_model.{hpp,cpp}`, `src/app/workspace.{hpp,cpp}`)**:
  - Propagates `Settings.data.auto_refresh_values` (schema 6, **on by default**) to `Job::set_value_refresh(on)` at job creation and live on settings change.
  - Tracks `Progress::values_iteration` in `JobModel`: whenever a running solve completes a new automatic value pass, invalidates `NodeCache` and triggers a Browser re-query when the Browser is displaying a value-dependent view or panel.
- **Re-query after applied/cleared lock (`src/app/workspace.cpp`)**:
  - Invalidates `NodeCache` and re-queries the Browser immediately after `apply_locks` or `clear_locks` succeeds so grids, action boxes, EVs, and lock marks update without manual refresh.
- **Settings schema 6 (`src/app/settings.{hpp,cpp}`)**:
  - Adds `appearance.cell_fill`, `appearance.normalize_weights`, `data.frequency_mode`, `data.line_memory`, and `data.auto_refresh_values` with lossless migration from schema 5 (`appearance.fill_by_weight` maps onto `kRangeHeight` / `kFull`).

### 1.2 GUI (`apps/isolver/`, Slint + C++ adapters)

- **Browser views (`apps/isolver/ui/browser/views.slint`, `views_state.slint`, `apps/isolver/browser_views.{hpp,cpp}`)**:
  - Exposes `S+R` and `Compare` data buttons in the middle column, the `Compare: [Action A ▾] − [Action B ▾] [Swap]` bar above the grid when Compare mode is active, the `Sizes: [All] [Bucket] [Simple]` selector above the action boxes, and the three weight checkboxes (`Square size by weight`, `Normalize squares`, `Bar width by weight`).
  - Renders 2D Strategy+React sub-bands and proportional fill rectangles (`fill-x`, `fill-y`, `fill-w`, `fill-h`, `fill-alpha`) in `apps/isolver/ui/components/strategy_grid.slint` with backwards-compatible defaults for existing callers (`NodeLock`, `CompareNodes`, `Gallery`).
- **Grid Image PNG export (`File ▸ Export ▸ Grid Image…`, `apps/isolver/document.cpp`)**:
  - Captures the window snapshot before opening the native Save dialog, crops to the grid column (`heading + StrategyGrid + HeatLegend`, handling display scale factors), and writes an RGBA8 PNG via `write_png_rgba`.
  - Clears the hidden clipboard `TextInput` buffer after `copy()` in `document_window.slint` so multi-line clipboard copies (such as `Copy Node Table`) never inflate subsequent layout snapshots.
- **Menus & Settings (`apps/isolver/shell_catalog.cpp`, `ui/settings_window.slint`, `app.cpp`)**:
  - Enables `View ▸ EQR` (`⌥⌘5`), `View ▸ Compare` (`⌥⌘7`), `View ▸ Frequencies ▸ Combo / Real`, `View ▸ Cell Fill ▸ Range Height / Full / Opacity`, `Edit ▸ Copy Node Table`, and `File ▸ Export ▸ Grid Image…`.
  - Adds `Frequencies` combo, `Line memory` checkbox, and `Auto-refresh values while solving` checkbox to Settings ▸ Data presentation, and `Cell fill` / `Normalize squares` controls to Settings ▸ Appearance.
- **Cheap browser backlog items folded in**:
  - **U7-b7** (`ui_u7.md` §5): real frequency computed for filtered and action-weighted ranges.
  - **B7** (`ui_browser_followup.md`): `LineView` (`apps/isolver/ui/components/line_view.slint`) sizes each action column dynamically to its widest label (preventing chip truncation on long labels), and `ActionSummary` (`apps/isolver/ui/components/action_summary.slint`) wraps its hover frequency line (`wrap: word-wrap`) so narrow right columns never clip `"real XX.XX%"`.
  - **U7-b6** (`ui_u7.md` §5): `RangeExplorer` (`apps/isolver/ui/browser/range_explorer.slint`) narrows its fixed columns (`amount-w: Size.control-h * 1.5`, `label-w: Size.control-h * 5.9`) to widen bar tracks while keeping `"Backdoor flush (2 cards)"` clear of adjacent counts in DejaVu Sans, and enforces a `Stroke.thick` minimum width on non-zero bars so tiny combo shares remain visible.

## 2. Deviations from the reference

- **Compare swap button label**: uses plain ASCII `"Swap"` instead of a Unicode double-arrow glyph (`⇄`) because the system UI font on macOS fell back to a mismatched glyph; `"Swap"` is unambiguous on every OS and theme.
- **Size grouping placement**: placed as a compact `Sizes: All | Bucket | Simple` segmented strip directly above the action boxes in the right column so switching grouping immediately shows the merged action boxes and grid bands together without adding a toolbar or modal.
- **Size grouping with Strategy+React and Strategy+EV**: when `Bucket` or `Simple` merges multiple bet/raise actions into a single group (`grp.actions.size() > 1`), Strategy+React renders solid hero action bands (skipping opponent response sub-bands and `react_note` for the merged group) and Strategy+EV combo tiles omit per-action EV lines for the merged group; ungrouped actions (`All` or single-member groups such as `Check`, `Call`, `Fold`) retain full Strategy+React sub-bands and per-action EVs.
- **Cell Fill `Opacity` option**: kept in `View ▸ Cell Fill` and Settings ▸ Appearance alongside `Range Height`, `Full`, `Square size by weight`, and `Bar width by weight` as a non-default option (default remains `Range Height` for strategy views and full fill for value views).
- **Strategy+React child scope**: computes opponent responses for direct decision children of the current node (street-ending calls that transition to a chance node show the hero action without opponent sub-bands, since no opponent acts at the chance node).
- **Line memory fallback**: when a suffix step is illegal on the newly chosen branch, truncates cleanly at the first illegal step (keeping any valid prefix before it) and updates the node path without showing an error banner.
- **Grid Image export**: exports the grid column (heading, 13×13 grid, and heat legend when shown) as a crisp RGBA8 PNG at the window's native pixel resolution rather than opening a separate image-sizing dialog.

## 3. Tests & verification

### 3.1 Unit, shell, and CLI tests (`ctest`)

- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS**
  - `gpusolver_app_tests`: **206/206 PASS**, including 10 U15 test suites in `tests/app/test_app_u15.cpp`:
    - `app_u15_eqr_and_stale`: EQR formatting, heat stops, and E2b stale `"–"` contract.
    - `app_u15_compare_ev`: `EV(A) − EV(B)` diverging heat, minimum scale floor, sign flip on swap, and combo tiles.
    - `app_u15_strategy_react`: card-removal-weighted opponent responses, board-blocked `opp_reach` masking, 2D sub-band layout, and `cell_descriptions()` deduplication.
    - `app_u15_real_frequency_and_fills`: matchup-weighted class mixes, filtered + weighted U7-b7 real frequency math verification, and all 5 `CellFill` modes including the `kOpacity` `0.15 + 0.85 * w` floor.
    - `app_u15_size_grouping_and_node_table`: `All`, `Bucket`, and `Simple` action aggregation, `ViewState` codec round trip, and Copy Node Table TSV formatting.
    - `app_u15_node_cache_and_prefetch`: LRU eviction, incomparable field union (`kEquity` + `kActionValues`), generation invalidation, stopped-only prefetch, and flop-street `kEquity` stripping.
    - `app_u15_strategy_react_cancel_not_cached`: verifies cancelled Strategy+React queries never cache corrupt `has_react` entries.
    - `app_u15_line_memory`: D15 legal downstream suffix preservation (two-bet flop tree) and illegal suffix truncation.
    - `app_u15_settings_v6_and_workspace_auto_refresh`: Settings schema 6 migration, `set_value_refresh`, `set_panels()` value-refresh sync, and `view_options()` cell-fill sync.
    - `app_u15_lock_requery_and_manual_refresh_no_double_query`: `apply_locks()` / `clear_locks()` cache invalidation and re-query, and manual `Refresh` avoiding redundant `tick()` cache invalidation.
  - Updated existing tests: `test_app_commands.cpp`, `test_app_views.cpp`, `test_app_settings.cpp`, `test_app_browser_model.cpp`, `test_app_browser_nav.cpp`, `test_app_grid.cpp`, `test_app_range_explorer.cpp`, and `apps/isolver/tests/test_shell.cpp`.
- Full `ctest`: **69/70 PASS** (7 expected skipped: `schema_validate`, `equity_full`, 3-way pushfold); the single failure inside the sandbox is `#23 gpusolver_tests` (417/442 subtests passed; all 25 failing subtests are Metal GPU tests failing with `No Metal device available` due to sandbox GPU isolation; no engine or Metal code was modified by U15).
- Strict token lint (`python3 -I tools/isolver/lint_tokens.py --strict`): **PASS** (`52 .slint files; color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0` — layout px ratchet unchanged at 117).

### 3.2 GUI verification (`iSolver.app` on macOS)

- `--engine hu_postflop_stub --smoke --auto-quit 60`: **PASS** (`SMOKE PASS document window, 1 grid update(s), state running`).
- `--engine hu_postflop_stub --gate`: **0 failures** across all S1, S2, L1–L4, U7, UIHIDE, U6, U11, and U15 gate steps. New U15 steps in `apps/isolver/gate_u15.cpp`:
  - `u15-eqr`: switches to `view.mode.eqr`, verifies heat legend, cell percentages, and `OOP EQR: 100%` readout (Light + Dark).
  - `u15-compare` / `u15-compare-swap`: switches to `Compare`, verifies Compare bar, diverging heat map, and `Swap` button flipping `A ↔ B` (Light + Dark).
  - `u15-strategy-react`: switches to `S+R`, verifies child response fetch and vertical 2D sub-bands (Light + Dark).
  - `u15-real-freq`: enables `view.freq.real`, verifies `real freq` heading, action box real labels, and filtered-range real frequency (`U7-b7`).
  - `u15-weight-modes`: navigates to turn `X/B18/C/D8d`, enables `Square size by weight` + `Normalize squares`, checks proportional square geometry, plus `Bar width by weight` and `Opacity` modes (Light + Dark).
  - `u15-size-grouping` / `u15-size-grouping-cycle`: clicks `Simple`, `Bucket`, and `All` buttons via real pointer clicks (Light + Dark).
  - `u15-exports`: runs `Edit ▸ Copy Node Table` (3,235 B TSV) and `File ▸ Export ▸ Grid Image…` (1,540,260 B `592×649` RGBA8 PNG).
  - `u15-cache-and-line-memory`: verifies D15 line-memory suffix preservation on re-branch, D8 `NodeCache` hit on revisit, and stopped-only prefetching (`135` prefetched nodes).
  - `u15-settings`: opens Settings ▸ Data presentation and verifies `Frequencies`, `Line memory`, and `Auto-refresh values while solving` controls (Light + Dark).
- `--engine hu_postflop_stub --e2e`: **0 failures** (`e2e-u15-views`, `e2e-u15-compare`, `e2e-u15-strategy-react` PASS).
- Real-engine `hu_postflop --e2e`: **0 failures** in 15 s (439 iterations, `0.100% pot`, `hybrid`; `e2e-u15-views`, `e2e-u15-compare`, `e2e-u15-strategy-react` PASS).

## 4. Screenshots (session scratchpad `v02/u15/`)

Light and Dark captures visually inspected for layout, contrast, legibility, and zero clipping:

- `u15_eqr_light.png` / `u15_eqr_dark.png` — EQR view with heat map, `0%–200%` legend, and `OOP EQR: 100%` readout.
- `u15_compare_light.png` / `u15_compare_dark.png` — Compare view (`EV(A) − EV(B)`) with action selectors, `Swap` button, and diverging heat legend.
- `u15_strategy_react_light.png` / `u15_strategy_react_dark.png` — Strategy+React view with horizontal hero columns and vertical opponent response sub-bands.
- `u15_weights_light.png` / `u15_weights_dark.png` — Turn node `X/B18/C/D8d` with `Square size by weight` + `Normalize squares` showing proportional cell squares.
- `u15_grouped_light.png` / `u15_grouped_dark.png` — Size grouping (`Simple` active) merging bets into one aggressive action box and band.
- `u15_settings_data_light.png` / `u15_settings_data_dark.png` — Settings ▸ Data presentation with `Frequencies`, `Line memory`, and `Auto-refresh values while solving`.
- `u15_settings_appearance_light.png` / `u15_settings_appearance_dark.png` — Settings ▸ Appearance with `Cell fill` and `Normalize weights`.
- `u15_grid_export.png` — Exported `592×649` RGBA8 PNG from `File ▸ Export ▸ Grid Image…` (heading + full 13×13 grid).

## 5. Tuning backlog

Bounded-scope polish ideas for the user's hands-on pass (not implemented here):

1. ~~**Custom size-bucket edges**~~: built in the review round (§7).
2. **Grid Image export options**: optional 2× supersampled export or inclusion of the action summary legend below the grid when exporting PNGs for sharing.
3. **Strategy+React hover breakdown**: render an explicit nested breakdown matrix inside the Combo Tiles when hovering a class in `S+R` mode (currently shown in tile/cell summaries and 2D sub-bands).
4. **Compare view custom threshold**: optional fixed scale clamping (e.g. `±5% pot`) so small EV differences across multiple nodes share a consistent visual scale.
5. **Auto-refresh cadence indicator**: optional subtle badge in the Node Info stamp showing when automatic value refreshes are active during a long solve.

## 6. Open questions & merge notes

- **Open questions**: none blocking; the `Swap` label, `Sizes` strip position, and `Opacity` cell-fill option are documented in §2 for the user's review.
- **Files touched outside U15's new modules**:
  - `src/app/features.hpp` (flipped the 7 U15 feature switches to `true`; all other unbuilt switches untouched).
  - `apps/isolver/shell_catalog.cpp` (removed 5 U15 commands from `kExtras` once moved into `src/app/commands.cpp` so shortcuts stay unique).
  - `apps/isolver/ui/document_window.slint` (cleared `clip.text = ""` after `clip.copy()` to prevent multi-line TSV copies from inflating layout height).
  - `apps/isolver/gate_nav.cpp` (updated `vertical-burst` assertion from `n == 4` to `n <= 4` because D8 `NodeCache` + prefetch serves vertical neighbours from cache).
  - `apps/isolver/gate.cpp`, `apps/isolver/gate_e2e.cpp`, `cmake/GpusolverGui.cmake` (wired `gate_u15`, e2e U15 checks, and new app source/test files).
- **Merge notes for parallel packages (`U10`, `U8`, `U9`, `U5`, `MC7`)**:
  - `src/app/features.hpp`: independent single-line boolean flags; merges cleanly.
  - `src/app/settings.{hpp,cpp}`: bumped `kSettingsVersion` from `5` to `6`; if another package also adds settings fields, combine them under schema `6` (or bump to `7`) while keeping the v5 migration block intact.
  - `apps/isolver/ui/types.slint` & `apps/isolver/ui/components/strategy_grid.slint`: `GridCellData` (`custom-fill`, `fill-x/y/w/alpha`) and `GridBandData` (`y0/y1`) default to backwards-compatible full-cell / `fill`-height values when left zero-initialized (`custom-fill: false`), so `U8` (Double Grid) and `U10` (Runouts) can adopt them incrementally without breaking compilation.

## 7. Fix round

Addressed every Major (`M1`–`M5`), Minor (`m1`–`m8`), and Nit (`n1`–`n4`) finding from the adversarial review:

### Per-finding resolution

- **M1 (`NodeCache::put` bitmask comparison)**: Added `NodeCache::cached_fields(const std::string& path)` in `src/app/node_cache.{hpp,cpp}`, replaced the broken `>=` bitmask check in `NodeCache::put()` so entries carrying any field absent from the cached entry are kept (only strict subsets are skipped), and unioned `cache_->cached_fields(path)` on non-bypassed cache misses in `BrowserModel::request()` so incomparable field sets (`kEquity` vs `kActionValues`) converge monotonically. Covered in `app_u15_node_cache_and_prefetch`.
- **M2 (Strategy+React child-fetch cancellation race)**: Checked `cn->status.code == Code::kCancelled || q.epoch < sh->watermark.load()` immediately after each `src->node(cq)` call in `src/app/browser_model.cpp`, and guarded `cache->put(...)` with `q.epoch >= sh->watermark.load()` so cancelled queries never populate `NodeCache` with `has_react = true`. Covered in `app_u15_strategy_react_cancel_not_cached`.
- **M3 (`View ▸ Cell Fill` vs Browser weight checkboxes desync)**: Intercepted `view.cell.range_height`, `view.cell.full`, and `view.cell.opacity` in `Document::shell_command()` (`apps/isolver/document.cpp`) so menu items, Browser weight checkboxes, and Settings ▸ Appearance all update `app_.settings()` consistently; also extended `view_options()` (`src/app/views.{hpp,cpp}`) with optional per-window `CellFill` / `normalize_weights` overrides passed from `BrowserViews::apply_data()`. Covered in `app_u15_settings_v6_and_workspace_auto_refresh` and gate step `u15-weight-modes`.
- **M4 (Compare Action B dropdown stuck on duplicate)**: Switched Compare A/B `ComboBox` bindings in `apps/isolver/ui/browser/views.slint` to two-way (`<=>`), updated `BrowserViews::on_compare_changed()` (`apps/isolver/browser_views.cpp`) to swap `(old_b, old_a)` from the snapshot when `ea == eb`, and forced `apply_state()` resync so both dropdowns always stay distinct. Covered in gate step `u15-compare-swap`.
- **M5 (Dark `Square size` label contrast, missing `kOpacity` floor, `0.0f` fallback trap)**: Applied `0.15f + 0.85f * float(w)` in `apply_cell_fill()` (`src/app/grid_model.cpp`), added an explicit `custom-fill: bool` field to `GridCellData` (`apps/isolver/ui/types.slint`, set `true` by `StrategyGridFeed` / `GridAdapter`) so `0.0f` fills never fall back to 100%, and switched uncovered top-left labels / bottom-right corners in `StrategyGrid` (`apps/isolver/ui/components/strategy_grid.slint`) to `Ink.primary` (`#e6e6e6` in Dark, `#000000` in Light) for high contrast over `GridColors.nir`. Verified visually in `u15_weights_dark.png` and tested in `app_u15_real_frequency_and_fills`.
- **m1 (`docs/design/ui_u15.md` factual inaccuracies)**: Added the Compare EV minimum diverging scale floor (`1%` pot, or `1.0` chip when `pot == 0`) in `value_heat_scale()` (`src/app/grid_model.cpp`) and corrected `docs/design/ui_u15.md` to match the code (per-node `compare_a`/`compare_b`, 128-entry `NodeCache` default, exact `RangeExplorer` column widths, and exact unit test names).
- **m2 (`RangeExplorerPanel` Linux label clearance)**: Widened `label-w` from `Size.control-h * 5.0` to `Size.control-h * 5.9` in `apps/isolver/ui/browser/range_explorer.slint` (keeping `amount-w: Size.control-h * 1.5` and `Stroke.thick` min bar width) so `"Backdoor flush (2 cards)"` stays clear on both macOS SF Pro and Linux DejaVu Sans. Verified visually in `u15_eqr_light.png`.
- **m3 (Missing regression tests)**: Added unit tests in `tests/app/test_app_u15.cpp` for D15 line memory positive suffix preservation across two flop bet sizes (`app_u15_line_memory`), `Workspace::apply_locks()` / `clear_locks()` cache invalidation and re-query (`app_u15_lock_requery_and_manual_refresh_no_double_query`), and U7-b7 filtered + action-weighted real frequency math verified against direct brute-force summation (`app_u15_real_frequency_and_fills`).
- **m4 (`Document::export_grid_image()` clamp UB)**: Clamped `x0` to `[0, fw - 1]` and `y0` to `[0, fh - 1]` in `apps/isolver/document.cpp`.
- **m5 (`compute_strategy_react()` `opp_reach` masking)**: Built a single `present_opp` vector masked by `present_at(child, opp, d) && !(combo_mask(d) & board)` in `src/app/strategy_react.cpp` for both `combo_mass` and `weighted_opp`. Covered in `app_u15_strategy_react`.
- **m6 (`cell_descriptions()` Strategy+React duplicates)**: Aggregated `(x1 - x0) * (y1 - y0)` per `(cell, action)` in `src/app/pk_grid.cpp` so hero actions are listed once per cell. Covered in `app_u15_strategy_react`.
- **m7 (Flop-street prefetch `kEquity` stall)**: Stripped `gs::api::kEquity` from flop-street prefetch in `BrowserModel::schedule_prefetch()` (`src/app/browser_model.cpp`). Covered in `app_u15_node_cache_and_prefetch`.
- **m8 (`Workspace::tick()` double-query after manual `Refresh`)**: Synced `shown_values_iteration_` without wiping `NodeCache` or re-querying in `src/app/workspace.cpp` when `prog.iteration == shown_iteration_` and the snapshot already carries non-stale values at `>= prog.values_iteration`. Covered in `app_u15_lock_requery_and_manual_refresh_no_double_query`.
- **n1 (`Document::is_value_mode` duplicate)**: Removed `is_value_mode` in `apps/isolver/document.cpp` and called `gs::app::shows_heat_map(v.mode)`.
- **n2 (`Workspace::set_panels()` value-refresh sync)**: Moved `Workspace::set_panels()` out-of-line in `src/app/workspace.cpp` to call `sync_value_refresh()`. Covered in `app_u15_settings_v6_and_workspace_auto_refresh`.
- **n3 (Grouped Strategy+React / Strategy+EV behaviour)**: Documented single-action behaviour under multi-action `Bucket` / `Simple` grouping in §2 above.
- **n4 (Gate screenshot hygiene)**: Cleared leftover `u11` node locks in `u15-prep`, parked the pointer after clicks to eliminate lingering tooltips in dark captures, and added `u15_settings_appearance_{light,dark}.png` in `apps/isolver/gate_u15.cpp`.

### Final verification

- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`52 .slint files; color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0`)
- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS** (`gpusolver_app_tests` **206/206 PASS**)
- Full `ctest` (sandboxed): **69/70 PASS** (7 expected skipped; `#23 gpusolver_tests` 417/442 — all 25 failures are `No Metal device available` from sandbox GPU isolation)
- `iSolver.app --engine hu_postflop_stub --smoke --auto-quit 60`: **PASS** (`SMOKE PASS document window, 1 grid update(s), state running`)
- `iSolver.app --engine hu_postflop_stub --gate`: **0 failure(s)** (all S1/S2/L1–L4/U7/UIHIDE/U6/U11/U15 steps PASS; rerun once under load < 4 after a transient `u3-undo` timing hiccup at 1-min load 4.79)
- `iSolver.app --engine hu_postflop_stub --e2e`: **0 failure(s)**
- `iSolver.app --e2e` (real `hu_postflop` engine): **0 failure(s)** (15 s, 439 iterations, `0.100% pot`, `hybrid`)

## 7. Review and fix round (Claude, on `ui/int-v02`)

- **In-run value refresh** survives a new job (engine switch, park/unpark, Continue from file): `sync_value_refresh()` compares against the job's own state, and `build_from_file` passes the setting on. Unit test: `app_u15_value_refresh_survives_a_new_job`.
- **View ▸ Frequencies** sets `data.frequency_mode`, as Cell Fill does, so every window follows it and it is remembered.
- **Size buckets** are editable in Settings ▸ Data presentation ("Size buckets (% of pot)": three increasing numbers). This was spec (gui.md §2.12 / gui_presentation.md §2), not tuning, and is removed from the backlog below. Gate: `u15-settings`.
