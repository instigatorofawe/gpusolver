# v0.2 UI Integration (`ui/int-v02`)

Branch `ui/int-v02` starts from Lane A's final branch tip (`ui/u8` at `c47dacc`), merges Lane B's final branch tip (`ui/u15` at `bdcb643`), and merges current `main` (`fd9cdd4`, carrying MC6, MC7 Preflop Setup & Browser, MC9, and MC15b). With this integration, every v0.2 engine, contract, layout, and UI work package is complete, verified together, and marked done in [gui.md](gui.md) §6.3.

## 1. Branch Topology and Commits

- **Lane A** (`ui/hide-unbuilt` → `ui/u5` → `ui/u9` → `ui/u10` → `ui/u8`, tip `c47dacc`): UIHIDE, Save Full / Library / Favorites / Deep Links / Parking (U5), Tree Editor (U9), Runouts / Hotness / Line Frequency Overlay / Runout Strip (U10), Double Grid / Adaptive Small Layout / Splitters (U8).
- **Lane B** (`ui/hide-unbuilt` → `ui/u11` → `ui/u6` → `ui/u15`, tip `bdcb643`): Node Locking & Compare Nodes (U11), Full Range Editor (U6), EQR / Compare EV / Strategy+React / Real Frequencies / Cell Fill Modes / Size Grouping / TSV & PNG Exports / Line Memory / `NodeCache` + Prefetch / In-run Value Refresh (U15).
- **`main`** (`fd9cdd4`): MC6 MCCFR preflop backend + CLI, MC7 Preflop Setup tab & `SpotSelector` browser strip, MC9 abstraction work, MC15b.

| Commit | Parents | Summary |
|---|---|---|
| `fb8abca` | `c47dacc` + `bdcb643` | Merge Lane B (`ui/u15`: U11, U6, U15) into `ui/int-v02` (31 conflicted files resolved) |
| `3f651f3` | `fb8abca` + `fd9cdd4` | Merge `main` (`fd9cdd4`: MC6, MC7, MC9, MC15b) into `ui/int-v02` (15 conflicted files resolved) |
| `41e5f5e` | `3f651f3` | Fix U6/MC7 `TreeState.control-probes` slot collision (`300..318` → `500..518`) and `gate_u5.cpp` leaked target cap |
| *(docs commit)* | `41e5f5e` | Add `docs/design/ui_v02_integration.md` and mark remaining L1–L4 / U7 rows done in `docs/design/gui.md` §6.3 |

---

## 2. Merge Conflicts and Resolutions

### 2.1 Merge 1: Lane B (`ui/u15`, `bdcb643`) into `ui/int-v02` (`fb8abca`)

31 files had merge conflicts across the app core, stub backend, GUI shell, Slint views, tests, and docs:

| Area / Files | Conflict | Resolution |
|---|---|---|
| Feature availability (`src/app/features.hpp`, `apps/isolver/tests/test_shell.cpp`) | Both lanes flipped their own feature switches and updated visible-command counts in `test_shell.cpp`. | Kept all v0.2 UI switches enabled (`true`); kept all 8 v0.3+ switches `false` (`kSmallSaves`, `kBlockersView`, `kSubtreeSolve`, `kRoundStrategies`, `kConsole`, `kJobQueue`, `kTemplateChooser`, `kVerticalBrowsingCtrl`). Updated `test_shell.cpp` to assert all v0.2 features available and the 5 hidden commands (`file.new_from_template`, `analysis.solve_subtree`, `analysis.round_strategies`, `analysis.console`, `window.job_queue`) absent. |
| Settings schema (`src/app/settings.{hpp,cpp}`) | U8 bumped schema 5 → 6 for `appearance.browser_layout`; U15 bumped schema 5 → 6 for `appearance.cell_fill`, `normalize_weights`, `data.frequency_mode`, `line_memory`, `auto_refresh_values`, and `bucket_edges`. | Combined all U8 and U15 settings fields cleanly under `kSettingsSchemaVersion = 6`, preserving v5 migration and round-trip serialization for both lanes. |
| Commands & menu catalog (`src/app/commands.cpp`, `apps/isolver/shell_catalog.cpp`, `tests/app/test_app_commands.cpp`) | U8 replaced pre-U8 `view.grid_player` / `view.grid.*` menu items with `view.double_grid` (`⌥⌘G`) and layout radio items; U10 added checkable `view.line_freq_overlay` and `view.runout_strip`; U15 moved `view.mode.eqr`, `view.mode.compare_ev`, `view.freq.*`, `view.cell.opacity` into `commands.cpp` out of `kExtras`. | Kept U8's Double Grid and layout items, U10's checkable overlays, and U15's core commands in `commands.cpp`, removing the duplicate U15 entries from `shell_catalog.cpp`'s `kExtras` so `MenuAudit` and shortcut uniqueness stay at zero duplicates. |
| View state & grid rendering (`src/app/view_state.{hpp,cpp}`, `src/app/grid_model.{hpp,cpp}`, `src/app/browser_model.{hpp,cpp}`, `tests/app/test_app_views.cpp`) | U8 added Double Grid `seat_grids` and per-seat mode projection; U15 added `ViewMode::kCompareEv`, `ViewMode::kStrategyReact`, `CellFillMode`, `SizeGrouping`, `NodeCache` + stopped-only prefetch, and line memory; U11 added per-node/per-combo lock overlays. | Updated `double_grid_seat_mode()` so `ViewMode::kCompareEv` shows Compare EV on the acting seat and Range on the non-acting seat in Double Grid. Ensured `BrowserModel` populates `seat_grids` across every path (cache hit, worker thread result, `rederive_snapshot`, and `view_gen` re-derive). Kept U11 lock markers on both primary and secondary grids (`grid2-locked`). |
| Workspace & job lifecycle (`src/app/job_model.{hpp,cpp}`, `src/app/workspace.{hpp,cpp}`) | U5 added `continued_from` status and browse-mode parking/unparking; U8 added per-layout panel/tab state; U11 added lock restoration and reapply-after-rebuild offer; U15 added `sync_value_refresh()` (`Job::set_value_refresh`) and post-lock re-query. | Unified `set_panels` / `set_active_layout` with `sync_value_refresh()`. Combined U5's continued-from notice and U11's lock restoration / reapply offer inside `Workspace::tick()`. Ensured locks sync on both browse-mode open and unpark reload. |
| Line view & adapters (`src/app/line_view.{hpp,cpp}`, `apps/isolver/component_adapters.{hpp,cpp}`, `apps/isolver/ui/components/line_view.slint`) | U9 added cardless template `"D*"` support; U10 added cumulative line frequencies and per-action frequency badges; U11 added locked-node padlocks; U15 added dynamic column sizing to the widest chip (B7). | Kept all four additions together: `"D*"` placeholders, optional frequency overlays, locked/subtree-locked padlocks, and B7 dynamic column width measurement. |
| Browser Slint UI & probe slots (`apps/isolver/browser_views.{hpp,cpp}`, `apps/isolver/ui/browser/{nav_bar,views_state,views}.slint`, `apps/isolver/document.{hpp,cpp}`) | Both U8 (`197..206`) and U15 (`197..200`) allocated overlapping `views_slot` indices in `ViewsBridge.probes`. Both modified `LargeBrowser` / `SmallGridTab` / `ActionSummaryBox`. | Kept U8's `views_slot` range at `197..206` and shifted U15's `kCompareSwap` to `207` and `kSizeGroup0..2` to `208..210` (`views_slot::kCount = 211`). Placed U15's Compare bar inside `GridRegion` and `Sizes: All \| Bucket \| Simple` inside `ActionSummaryBox` (working in both Large and Small layouts), and wired `grid-col` into `ViewsGeometry` in both layouts. |
| Stub backend (`src/api/stub/stub_backend.cpp`) | U5 added `SaveMode::kFull` and `build_from_file`; U11 added minimal lock support for stub gates. | Preserved both U5's resumable Full saves and U11's stub lock state/checks. |
| Build & gates (`cmake/GpusolverGui.cmake`, `apps/isolver/gate.cpp`, `apps/isolver/gate_tree.cpp`, `apps/isolver/gate_e2e.cpp`) | Both lanes added new app-core/GUI sources, tests, and gate registrations; `gate_e2e.cpp` ran both U5 Full-save/continue and U11/U15 checks on the shared E2E documents. | Registered all sources, unit tests, and gate suites from both lanes. Ordered `gate_e2e.cpp` as `e2e-u15-*` (on reopened `D`) → `e2e-save-full-*` / `e2e-continue-*` (closes `D` and saves clean `A` as Full) → `e2e-u11-*` (locks and rebuilds `A`). |
| Docs (`docs/design/gui.md`) | Both lanes updated §2.12, §2.13, §2.14, and §6.3 for their packages. | Merged all menu/shortcut/deviation updates and marked all v0.2 UI rows done in §6.3 with doc links. |

### 2.2 Merge 2: `main` (`fd9cdd4`: MC6, MC7, MC9, MC15b) into `ui/int-v02` (`3f651f3`)

15 files had merge conflicts between the v0.2 UI branch and MC7's Preflop Setup tab + N-seat browser updates:

| Area / Files | Conflict | Resolution |
|---|---|---|
| Build (`cmake/GpusolverGui.cmake`) | MC7 added `preflop_tab_model.*`, `preflop_tab.*`, `spot_selector.*`, `gate_mc7.*`, and MC7 unit tests. | Kept all v0.2 UI sources/tests plus all MC7 sources/tests. |
| N-seat browser & grid (`src/app/{browser_model,grid_model,views,workspace}.*`) | MC7 generalized `cycle_grid()` and `view.grid.seat:<N>` for 2–8 seats, added `primary_metric_display` (`Average positive regret` / `mbb/hand`), and gated postflop-only controls for preflop spots. | Preserved N-seat `cycle_grid()` and `view.grid.seat:<N>` alongside U8 Double Grid and U15 `Compare` / `S+R` / `NodeCache`, ensuring preflop documents display all seats cleanly without breaking 2-seat Double Grid. |
| Job model (`src/app/job_model.{hpp,cpp}`) | MC7 added `primary_metric_display` and preflop `max_iterations` rounds handling; U5/U11/U15 added `build_from_file`, `target_seat`, and `set_value_refresh`. | Kept all v0.2 and MC7 job-model extensions cleanly. |
| GUI shell & Browser Slint (`apps/isolver/{app,document}.*`, `apps/isolver/ui/{app,browser_tab,browser/nav_bar,browser/views}.slint`) | MC7 added `PreflopTab`, `SpotSelector` above `BrowserTab`, `ViewsBridge.postflop-controls` (hiding suit rows in `OptionsAndSuits` for preflop), and `ViewsBridge.runouts-shown` (hiding Box #2 for preflop). | Kept MC7's `PreflopTab` and `SpotSelector`, gated `OptionsAndSuits` suit rows on `ViewsBridge.postflop-controls`, and gated `nav_bar.slint`'s Box #2 (`Frequency across runouts`) on `ViewsBridge.runouts-shown`. |
| Gate registration (`apps/isolver/gate.cpp`) | Both branches appended gate registrations at the end of `gate.cpp`. | Kept all v0.2 gate suites (`U5`, `U6`, `U7`, `U8`, `U9`, `U10`, `U11`, `U15`, `UIHIDE`) followed by `add_mc7_steps(h)`. |

---

## 3. Integration Bugs Found and Fixed (`41e5f5e`)

The first full `--gate` run after both merges (213 PASS, 29 FAIL) exposed two cross-lane / cross-`main` integration bugs, both fixed in commit `41e5f5e`:

1. **`TreeState.control-probes` slot collision between U6 and MC7 (`apps/isolver/tree_tab.hpp`, `apps/isolver/ui/tree/tree_overlays.slint`)**:
   - *Symptom*: `u6-presets` failed (`More presets… dropdown did not open`), leaving the Range Editor open and cascading failures through `u6-*`, `l4-sheet-cancel`, `l4-overlay-themes`, `u3-*`, and `l3-*`.
   - *Root cause*: Both `TreeTab` and MC7's `PreflopTab` are instantiated inside `DocumentWindow` and share `TreeState.control-probes`. U6 had placed its Range Editor slots (`kSheetPresets..kSheetSuitsReset`) at indices `300..318`, which collided with MC7's `pf_slot::kBuild..kPreset0+8` (`300..318`).
   - *Fix*: Moved U6's range-editor slots to `500..518` and bumped `tree_slot::kCount` to `550`, keeping Postflop Tab 1 at `0..299`, MC7 `pf_slot` at `300..499`, and U6 Range Editor at `500..518`.

2. **Leaked 500,000-iteration target cap on document `A` in `apps/isolver/gate_u5.cpp`**:
   - *Symptom*: `u15-prep` timed out after 24 s with `A` still running; `u15-cache-and-line-memory` failed with `cache_hit=0` (10 Hz live ticks kept invalidating `NodeCache`); `mc7-go` timed out after 90 s because U5's one-solving-job confirmation blocked `P`'s Go while `A` was still solving; `mc7-chip` then failed.
   - *Root cause*: `u5-one-job-setup` modified document `A` with `"Long Cap"` (`target_metric = 0`, `max_iterations = +500000`) and never reverted it after verifying the one-solving-job prompt.
   - *Fix*: Called `A->workspace()->document().undo();` in `u5-one-job-verify` so `A`'s original target caps are restored before U15 and MC7 gate steps run.

---

## 4. Verification Results

All checks below were run on macOS (`build/v02int`, `-j4`, `CARGO_BUILD_JOBS=4`) on commit `41e5f5e` (and confirmed unchanged by docs-only edits):

| Check | Result | Notes |
|---|---|---|
| Build (`cmake --preset macos -G Ninja -B build/v02int -DGPUSOLVER_BUILD_GUI=ON`) | **PASS** (455/455 targets) | Local `FETCHCONTENT_SOURCE_DIR_*` cache used; zero new compiler warnings. |
| Token lint (`python3 -I tools/isolver/lint_tokens.py --root . --run-self-tests --strict`) | **PASS** | `60 .slint files; baseline totals: color=0, font=0, layout_px=115, color_scheme=0; escape hatches=0`. |
| Version-text audit (`git grep -n -i -E "v0\.2\|v0\.3\|coming in\|later version\|arrives in" -- apps src/app`) | **PASS** (0 user-visible hits) | Matches are exclusively source comments, internal `kFeatureSpecs` owner tags (`"v0.3"`), and negative gate/unit assertions. |
| `ctest -R "gpusolver_app\|isolver"` | **18/18 PASS** (12.22 s) | All app-core, shell, token, component input/gallery, and CLI tests pass. |
| Full `ctest -j4` | **97/99 PASS** (17 skipped) | The 2 sandbox failures (`gpusolver_tests` 31/466 Metal GPU subtests and `pcs_es_ab_smoke_gpcs`) are exclusively `No Metal device available` inside the macOS sandbox. Real Metal hybrid execution is verified by the unsandboxed real-engine `--e2e` run below. |
| Stub `--smoke` (`--engine hu_postflop_stub --smoke --auto-quit 60`) | **SMOKE PASS** | `document window, 1 grid update(s), state running`. |
| Stub `--gate` (`--engine hu_postflop_stub --gate ... --auto-quit 420`) | **237 PASS, 0 FAIL** (3m53s) | Every L1–L4, UIHIDE, U5, U6, U7, U8, U9, U10, U11, U15, and MC7 gate step passed; 210 screenshots written. |
| Stub `--e2e` (`--engine hu_postflop_stub --e2e ... --auto-quit 180`) | **26 PASS, 0 FAIL** (26 s) | Includes `e2e-iso-compare` (`max diff 0.000000`), `e2e-u15-*`, `e2e-save-full` / `e2e-reopen-full` / `e2e-continue-solving`, `e2e-u11-*`; 12 screenshots written. |
| Real-engine `--e2e` (`--e2e ... --auto-quit 180`, Metal hybrid) | **27 PASS, 0 FAIL** (18 s) | Real `hu_postflop` hybrid solver (439 → 451 iterations); `e2e-iso-compare` `0.000000`, Full save 107.06 MB in 0.91 s, browse-only reopen `max diff 0.000001`, real board-symmetry isomorphism conflict (`e2e-u11-board-sym-conflict`) PASS; 12 screenshots written. |
| Linux arm64 Docker verification | **Skipped** | Docker is blocked in this sandbox; to be run by the reviewer on Linux arm64. |

---

## 5. Screenshots (Scratchpad Only, Never Committed)

Generated under the session scratchpad directory `scratchpad/gem/v02/v02int/`:

- **`gate/` (210 PNGs, light and dark pairs across every screen)**:
  - Shell & layout (`s1_*`, `l1_*`, `l2_*`, `l3_*`, `l4_*`, `fu_*`, `u4a_*`, `u4b_*`).
  - **U5**: `u5_save_sheet_{light,dark}.png`, `u5_browse_full_{light,dark}.png`, `u5_library_{light,dark}.png`, `u5_library_legacy_{light,dark}.png`, `u5_favorites_{light,dark}.png`.
  - **U6**: `u6_range_editor_tiles_{light,dark}.png`, `u6_range_editor_fromto_{light,dark}.png`, `u6_range_presets_light.png`.
  - **U7**: `u7_browser_{light,dark}.png`, `u7_action_select.png`, `u7_customize.png`, `u7_layout.png`, `u7_row_filter.png`, `u7_row_hover.png`, `u7_three_seats.png`.
  - **U8**: `u8_double_grid_strategy_{light,dark}.png`, `u8_double_grid_ev_{light,dark}.png`, `u8_small_grid_{light,dark}.png`, `u8_small_explorer_{light,dark}.png`, `u8_small_double_grid_{light,dark}.png`, `u8_settings_appearance_{light,dark}.png`.
  - **U9**: `u9_tree_editor_provenance_{light,dark}.png`, `u9_tree_editor_edited_{light,dark}.png`, `u9_tree_editor_error_banner_{light,dark}.png`, `u9_tab1_extra_lines_{light,dark}.png`.
  - **U10**: `u10_runouts_grid_strategy_{light,dark}.png`, `u10_runouts_grid_ev_{light,dark}.png`, `u10_runouts_table_{light,dark}.png`, `u10_picker_metric_{light,dark}.png`, `u10_line_freq_{light,dark}.png`, `u10_runout_strip_{light,dark}.png`.
  - **U11**: `u11_nodelock_{light,dark}.png`, `u11_nodelock_readonly_{light,dark}.png`, `u11_compare_strategy_{light,dark}.png`, `u11_compare_ev_diff_{light,dark}.png`, plus conflict/ev-mistakes shots.
  - **U15**: `u15_eqr_{light,dark}.png`, `u15_compare_{light,dark}.png`, `u15_strategy_react_{light,dark}.png`, `u15_weights_{light,dark}.png`, `u15_grouped_{light,dark}.png`, `u15_settings_data_{light,dark}.png`, `u15_settings_appearance_{light,dark}.png`.
  - **MC7**: `mc7_setup.png`, `mc7_preset_pushfold.png`, `mc7_invalid_size.png`, `mc7_before_build.png`, `mc7_solved_setup.png`, `mc7_browser_root.png`, `mc7_chip_btn_range.png`, `mc7_spots.png`, `mc7_spot_btn_vs_co.png`.
- **`e2e_stub/` (12 PNGs)** and **`e2e_real/` (12 PNGs)**: `e2e_tree_tab.png`, `e2e_solved.png`, `e2e_root.png`, `e2e_chance.png`, `e2e_card_picker.png`, `e2e_iso_turn.png`, `e2e_ev.png`, `e2e_equity.png`, `e2e_combo.png`, `e2e_reopened.png`, `e2e_reopened_full.png`, `e2e_continued.png`.

Visual inspection of Light and Dark captures across U5, U6, U8, U9, U10, U11, U15, and MC7 confirmed clean alignment, legible contrast, proper theme propagation, and zero overlapping controls.

---

## 6. Collected Open Questions (Across All v0.2 UI Package Docs)

None of the items below block merging v0.2; they are collected here for the user's review and v0.3+ prioritization:

1. **Shortcuts — `vertical_browsing_ctrl` (`ui_hide_unbuilt.md`, `ui_browser_followup.md` B9)**: `Settings::shortcuts.vertical_browsing_ctrl` remains serialized in `settings.json` while its Settings UI row is hidden behind `Feature::kVerticalBrowsingCtrl`. Should we wire `MenuAdapter` / `commands.cpp` to honour it (or bind `Ctrl+↑/↓/←/→` and `Ctrl+H` as aliases on macOS)?
2. **Compare Nodes scope (`ui_u11.md`)**: Should `Analysis ▸ Compare Nodes…` eventually compare two arbitrary nodes or two separate saved solutions, in addition to before/after node locking and Node Locking's `Original` vs `Adjusted` preview?
3. **Preflop hand-order folder layout (`ui_u6.md`)**: `Library/PreflopOrders/` currently scans recursively for `.txt` rankings (matching `Library/Ranges/`). Confirm whether nested subfolders should stay supported or be flattened.
4. **U15 visual label & control placements (`ui_u15.md`)**: Confirm the `Swap` button label in Compare EV, the `Sizes: All | Bucket | Simple` bar placement above the action boxes, and the `Opacity` cell-fill option during hands-on testing.
5. **Combos tab Equity / EQR columns in Strategy view (`ui_l2_l4_integration.md` pre-existing 2)**: Strategy view does not request `kEquity` (to avoid ~1,000 river showdown sweeps on flop nodes), so `Eq` / `EQR` columns in the Combos tab stay blank until an equity view is visited. Product call: keep lazy, request on Combos tab open, or hide empty columns.
6. **About credit wording (`ui_browser_followup.md`)**: Still awaiting the user's call on the About window credit line.
7. **Large hand-space tiles for future PLO (`ui_l2_l4_integration.md`, `ui_browser_followup.md` B5, `ui_u7.md` U7-b2)**: `tile_grid`'s 3-column cap and `views_slot`'s 64-tile probe ceiling are tuned for hold'em classes; PLO will need scrolling or summarized tiles plus four-card filter grammar (`FilterTerm::kCombos`, `suits_pass`).
8. **Remaining raw `layout_px` ratchet (`ui_l2_l4_integration.md`)**: 115 raw `layout_px` literals remain (down from 117 at L2/L4 integration; 88 are in `gallery.slint`), held strictly by `lint_tokens.py --strict`.

---

## 7. Consolidated Tuning Backlog (For the User's Hands-On Pass)

Collected from `ui_browser_followup.md`, `ui_u5.md`, `ui_u6.md`, `ui_u7.md`, `ui_u8.md`, `ui_u9.md`, `ui_u10.md`, `ui_u11.md`, and `ui_u15.md`:

- **Browser & Grid (U7, U8, U15, Browser Follow-up)**:
  - Align Grid 0 and Grid 1 bottom edges in Double Grid Strategy mode when only Grid 1 shows a `HeatLegend`; scale down 3-character hand labels (`AKo`) slightly when cells narrow below ~30 px; add keyboard pane-switching between Grid 0 and Grid 1; optionally allow mismatched per-grid data modes in Double Grid (`ui_u8.md`).
  - Expose custom `Bucket` size-grouping thresholds (`40% / 80% / 125%`) in Settings ▸ Data presentation; add 2× supersampled / legend-included PNG grid export; add nested Strategy+React breakdown inside Combo Tiles; add optional fixed scale clamping in Compare EV; show a subtle auto-refresh cadence indicator in Node Info (`ui_u15.md`).
  - Grid highlight overlay and "hovered share" segment on Range Explorer row hover; explorer keyboard navigation; Range Explorer graph context menu; dashed stale EV curves; `--perf-idle` run with 10 Hz graph redraws; profile macOS `range_graph` (`ui_u7.md`).
  - Compact action boxes and abbreviated labels when narrow; graded bet-size colours by % pot with user thresholds (`ui_browser_followup.md`).
- **Runouts & Line View (U10)**:
  - Multi-window `RunoutsWindow` pinning (e.g. comparing two metrics or Turn alongside River); exact 2-card combo hover from Combo Tiles into top-right Box #1 (`Frequencies vs one combo`); persistent preference for Line Frequency Overlay and Runout Strip; interactive hover coupling between Runouts cells and the Browser grid; straight-completing filter chip (`ui_u10.md`).
- **Tree Editor (U9)**:
  - Keyboard shortcuts inside `TreeEditorWindow` (`1–9`, `Backspace`, `Delete`), right-click context menu on `LineView` chips, visual `+` badge on chips added by `Edit #N`, optional "Apply & Build Tree" action, and multi-street `streets` filtering for `replace_sizes` (`ui_u9.md`).
- **Node Locking (U11)**:
  - Inline custom `% pot` mixing threshold numeric field in `Settings ▾`, drag-to-paint across combo tiles and mini-grid cells, modifier-key 5% slider steps, and a multi-node lock manager list in `Util ▾` (`ui_u11.md`).
- **Range Editor (U6)**:
  - Drag-to-paint across combo tiles, interactive drag-to-reorder custom hand orders, multi-weight preset templates, and a subtle visual reminder badge when painting with a partial suit filter (`ui_u6.md`).
- **Library & Full Saves (U5)**:
  - Keyboard navigation (`Up/Down/Enter/Delete`) in `LibraryWindow` and `FavoritesWindow`, inline search-syntax help popover / quick-filter chips, exposing `scan_errors` directly from `gs::api::Store`, subtle unpark reload indicator on large files, and manual desktop LaunchServices `open isolver://open?...` check on an installed `.app` bundle (`ui_u5.md`).
