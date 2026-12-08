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
  - Diverging heat map of `EV(action A) − EV(action B)` across the acting seat's in-range classes, scaled symmetrically to `[-max_abs, +max_abs]` (minimum floor `1.0` chip or `1%` pot), centred at `0.00`, with signed corner deltas (`+1.24`, `-0.63`).
  - Defaults to comparing the top two actions in display order (e.g. largest bet vs Check); persists `compare_a` / `compare_b` in `ViewState` (`cmp=a,b`) and supports swapping (`A ↔ B`).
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
  - Thread-safe generation-tagged LRU cache (default 256 entries) keyed by canonical path, storing `NavResult`, fetched field bitmask, and Strategy+React children.
  - Serves cache hits synchronously on the UI thread with zero worker round trip (bypassed during explicit `Refresh` or `set_test_hold_queries`).
  - While the solver is stopped (never while running), prefetches up to 6 direct decision children (in display order) and ±1 rank / ±1 suit vertical neighbours on the background worker, aborting promptly when the cancellation watermark or cache generation advances.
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
  - **U7-b6** (`ui_u7.md` §5): `RangeExplorer` (`apps/isolver/ui/browser/range_explorer.slint`) widens bar tracks (`Space.s5` -> `Space.s7`) and enforces a `Stroke.thick` minimum width on non-zero bars so tiny combo shares remain visible.

## 2. Deviations from the reference

- **Compare swap button label**: uses plain ASCII `"Swap"` instead of a Unicode double-arrow glyph (`⇄`) because the system UI font on macOS fell back to a mismatched glyph; `"Swap"` is unambiguous on every OS and theme.
- **Size grouping placement**: placed as a compact `Sizes: All | Bucket | Simple` segmented strip directly above the action boxes in the right column so switching grouping immediately shows the merged action boxes and grid bands together without adding a toolbar or modal.
- **Cell Fill `Opacity` option**: kept in `View ▸ Cell Fill` and Settings ▸ Appearance alongside `Range Height`, `Full`, `Square size by weight`, and `Bar width by weight` as a non-default option (default remains `Range Height` for strategy views and full fill for value views).
- **Strategy+React child scope**: computes opponent responses for direct decision children of the current node (street-ending calls that transition to a chance node show the hero action without opponent sub-bands, since no opponent acts at the chance node).
- **Line memory fallback**: when a suffix step is illegal on the newly chosen branch, truncates cleanly at the first illegal step (keeping any valid prefix before it) and updates the node path without showing an error banner.
- **Grid Image export**: exports the grid column (heading, 13×13 grid, and heat legend when shown) as a crisp RGBA8 PNG at the window's native pixel resolution rather than opening a separate image-sizing dialog.

## 3. Tests & verification

### 3.1 Unit, shell, and CLI tests (`ctest`)

- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS**
  - `gpusolver_app_tests`: **204/204 PASS**, including 9 new U15 test suites in `tests/app/test_app_u15.cpp`:
    - `u15_eqr_view_and_stale`: EQR formatting, heat stops, and E2b stale `"–"` contract.
    - `u15_compare_view_and_swap`: `EV(A) − EV(B)` diverging heat, sign flip on swap, `ViewState` round trip.
    - `u15_strategy_react`: card-removal-weighted opponent responses and 2D sub-band layout.
    - `u15_real_frequency_and_filtered_u7b7`: matchup-weighted class mixes, action boxes, and filtered/weighted real frequencies.
    - `u15_weight_modes_and_cell_fills`: `kFull`, `kRangeHeight`, `kSquareSize` (with/without `normalize_weights`), `kBarWidth`, `kOpacity`.
    - `u15_size_grouping`: `All`, `Bucket`, and `Simple` action aggregation and filter expansion.
    - `u15_copy_node_table_tsv`: header columns, row count, units, and real-frequency formatting.
    - `u15_node_cache_and_prefetch`: LRU eviction, field-superset lookup, generation invalidation, stopped-only prefetch.
    - `u15_line_memory_and_auto_refresh`: D15 legal suffix retention vs illegal truncation, `set_value_refresh`, `values_iteration` refresh trigger, and Settings schema 6 migration.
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
- `u15_grid_export.png` — Exported `592×649` RGBA8 PNG from `File ▸ Export ▸ Grid Image…` (heading + full 13×13 grid).

## 5. Tuning backlog

Bounded-scope polish ideas for the user's hands-on pass (not implemented here):

1. **Custom size-bucket edges**: expose the `Bucket` grouping thresholds (`40% / 80% / 125%`) as editable fields in Settings ▸ Data presentation (matching the Range Explorer equity/EV bucket edge editors).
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
  - `src/app/settings.{hpp,cpp}`: bumped `kSettingsSchemaVersion` from `5` to `6`; if another package also adds settings fields, combine them under schema `6` (or bump to `7`) while keeping the v5 migration block intact.
  - `apps/isolver/ui/types.slint` & `apps/isolver/ui/components/strategy_grid.slint`: `GridCellData` (`fill-x/y/w/h/alpha`) and `GridBandData` (`y0/y1`) default to backwards-compatible full-cell / `fill`-height values when left zero-initialized, so `U8` (Double Grid) and `U10` (Runouts) can adopt them incrementally without breaking compilation.
