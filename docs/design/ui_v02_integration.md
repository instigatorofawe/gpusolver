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
| `77cafb0` | `41e5f5e` | Add `docs/design/ui_v02_integration.md` and mark remaining L1–L4 / U7 rows done in `docs/design/gui.md` §6.3 |

---

## 2. Merge Conflicts and Resolutions

### 2.1 Merge 1: Lane B (`ui/u15`, `bdcb643`) into `ui/int-v02` (`fb8abca`)

31 files had merge conflicts across the app core, stub backend, GUI shell, Slint views, tests, and docs:

| Area / Files | Conflict | Resolution |
|---|---|---|
| Feature availability (`src/app/features.hpp`, `apps/isolver/tests/test_shell.cpp`) | Both lanes flipped their own feature switches and updated visible-command counts in `test_shell.cpp`. | Kept all v0.2 UI switches enabled (`true`); kept all 8 v0.3+ switches `false` (`kSmallSaves`, `kBlockersView`, `kSubtreeSolve`, `kRoundStrategies`, `kConsole`, `kJobQueue`, `kTemplateChooser`, `kVerticalBrowsingCtrl`). Updated `test_shell.cpp` to assert all v0.2 features available and the 5 hidden commands (`file.new_from_template`, `analysis.solve_subtree`, `analysis.round_strategies`, `analysis.console`, `window.job_queue`) absent. |
| Settings schema (`src/app/settings.{hpp,cpp}`) | U8 bumped schema 5 → 6 for `appearance.browser_layout`; U15 bumped schema 5 → 6 for `appearance.cell_fill`, `normalize_weights`, `data.frequency_mode`, `line_memory`, `auto_refresh_values`, and `bucket_edges`. | Combined all U8 and U15 settings fields cleanly under `kSettingsVersion = 6`, preserving v5 migration and round-trip serialization for both lanes. |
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
| N-seat browser & grid (`src/app/{browser_model,grid_model,views,workspace}.*`) | MC7 generalized `cycle_grid()` and `view.grid.seat:<N>` for 2–8 seats, added `primary_metric_display` (`Average positive regret` / `mbb/hand`), and gated postflop-only controls for preflop spots. | Kept N-seat `view.grid.seat:<N>` (the Grid Player cycle `cycle_grid()` had no caller left and was removed in the review round) alongside U8 Double Grid and U15 `Compare` / `S+R` / `NodeCache`, ensuring preflop documents display all seats cleanly without breaking 2-seat Double Grid. |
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
| Full `ctest -j4` | **97/99 PASS** (17 skipped) as run in the sandbox | The 2 failures (`gpusolver_tests` 31/466 Metal GPU subtests and `pcs_es_ab_smoke_gpcs`) were `No Metal device available` inside the macOS sandbox. Review D measured **99/99** outside the sandbox. |
| Stub `--smoke` (`--engine hu_postflop_stub --smoke --auto-quit 60`) | **SMOKE PASS** | `document window, 1 grid update(s), state running`. |
| Stub `--gate` (`--engine hu_postflop_stub --gate ... --auto-quit 420`) | **237 PASS, 0 FAIL** (3m53s) | Every L1–L4, UIHIDE, U5, U6, U7, U8, U9, U10, U11, U15, and MC7 gate step passed; 210 screenshots written. |
| Stub `--e2e` (`--engine hu_postflop_stub --e2e ... --auto-quit 180`) | **26 PASS, 0 FAIL** (26 s) | Includes `e2e-iso-compare` (`max diff 0.000000`), `e2e-u15-*`, `e2e-save-full` / `e2e-reopen-full` / `e2e-continue-solving`, `e2e-u11-*`; 12 screenshots written. |
| Real-engine `--e2e` (`--e2e ... --auto-quit 180`, Metal hybrid) | **27 PASS, 0 FAIL** (18 s) | Real `hu_postflop` hybrid solver (439 → 451 iterations); `e2e-iso-compare` `0.000000`, Full save 107.06 MB in 0.91 s, browse-only reopen `max diff 0.000001`, real board-symmetry isomorphism conflict (`e2e-u11-board-sym-conflict`) PASS; 12 screenshots written. |
| Linux arm64 Docker verification | Not run in this pass | Run by review D and by the review and fix round (§8). |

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
  - Add 2× supersampled / legend-included PNG grid export; add nested Strategy+React breakdown inside Combo Tiles; add optional fixed scale clamping in Compare EV; show a subtle auto-refresh cadence indicator in Node Info (`ui_u15.md`).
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

---

## 8. Claude review and fix round

Four reviews were run on `77cafb0`:
- A: UIHIDE + U5 + U8;
- B: U11 + U6;
- C: U9 + U10 + U15;
- D: integration and runs on macOS and Linux arm64.

Every finding was checked against the code before it was changed. All blockers (none were found) and majors are fixed, along with every cheap minor and nit. The rest are deferred to a package backlog or listed as a question for the user (§8.3). The fixes are focused commits from `5ca6d56` to `0368c50`, plus two docs commits. The package docs each gained a review-round section.

### 8.1 Findings and what was done

| Finding | Disposition |
|---|---|
| A-M1 / D-M3: Double Grid hid the actor on 3+ seat spots | Fixed (`853a42c`): the pair is the actor and one opponent; unit test |
| A-M2: parking a Running/Stopped job lost it | Fixed (`3766d0f`): only Finished solves are parked |
| A-M3: Continue Solving skipped the memory preflight | Fixed (`10cfcbd`): Build's preflight (warn with Open Anyway, refuse above 95%); unit test |
| A-M4: Library worker joined after the members its tasks use | Fixed (`1534c91`): the worker is the last member |
| A-m1: Spots Without Solution matched on `spot_key` | Fixed (`ef074d4`): exact spot comparison; unit test |
| A-m2 / A-m5 / A-n1: link resolution on the UI thread, any `file=` path, duplicate function | Fixed (`3605ec8`): off-thread lookup; relative in-Library hints only (absolute only from Favorites); duplicate removed; unit tests and a gate step |
| A-m3: a parked save was silently Standard | Fixed (`3766d0f`): the status says so |
| A-m4: splitter drags in one window reverted another's | Fixed (`d0332c2`) |
| A-m6: links did not open on Linux | Fixed (`358b056`): desktop entry `x-scheme-handler/isolver`, `%U`, README `xdg-mime` line; `file://` arguments accepted |
| A-m7: folder counts, silent truncation, tag field overwritten | Fixed (`ef074d4`) |
| A-n2: app commands routed before the availability check | Fixed (`06d0399`) |
| A-n3: a full Library walk on every save/open/autosave | Deferred: `ui_u5.md` backlog (debounce) |
| A-n4: one shared data selection instead of per-grid modes | Recorded as a gui.md §2.14 deviation; question 1 |
| A-n5 / D-m4: Save sheet offered modes the engine cannot write | Fixed (`e78c80e`): `Capabilities::save_modes`; autosave falls back to Standard |
| B-M1: Rebuild Without Isomorphism discarded the solve unasked | Fixed (`5ceb260`): Build's prompts; the edit is undone if the build does not start; unit tests |
| B-M2 / B-M4: a "This card" save dropped all-runouts locks; dealt-card combos | Fixed (`6ddef4d`): all-runouts entries kept; blocked combos take the suit twin's strategy; Save refuses an unlock an all-runouts lock still holds; unit test |
| B-M3: closing the window during an apply left the Workspace out of sync | Fixed (`d80d85e`) |
| B-m1: opened during a solve, Save locked an outdated strategy | Fixed (`de292bd`): the window takes the current strategy on stop if unedited; otherwise a banner |
| B-m2 / B-m5 / D-m5: parked-reload locks; wrong read-only banner; Node Locking on preflop | Fixed (`de292bd`) |
| B-m3: Compare EV Diff all zeros | Fixed (`de292bd`): the actor's EVs are recomputed from the action EVs; unit test |
| B-m4: range locks ignored by typing, paste, Load Range, Swap | Fixed (`4afa06b`); unit test |
| B-m6: Compare Nodes kept a Before snapshot from an old tree | Fixed (`de292bd`) |
| B-m7: Paste Strategy ignored action tokens | Fixed (`de292bd`) |
| B-n1 / B-n2 / B-n3: slider text parse; Clear All confirm; Save without changes | Fixed (`de292bd`, `3ce1033`); unit test for `has_edits` |
| B-n4: mixing threshold not remembered | Deferred: `ui_u11.md` backlog |
| C-M1: runout reports stale after a lock change | Fixed (`344d765`): lock generation in the cache key |
| C-M2 / D-M1: in-run value refresh lost after the job was replaced | Fixed (`5ca6d56`); unit test |
| C-m3 / C-m7: tree edits discarded unasked; busy guard missed document changes | Fixed (`23a9dfb`) |
| C-m4: Box #2 and the strip frozen during a solve with no marker | Fixed (`af4002f`): " · @ it N" |
| C-m5: View ▸ Frequencies not remembered | Fixed (`7cd68a5`) |
| C-m6: size-bucket edges specified as editable, not built | Built (`a97aa6e`): Settings ▸ Data presentation ▸ Size buckets; gate check |
| C-n8: stale gui.md lines | Fixed (docs commit) |
| C-n9: runout views rebuilt on every live snapshot | Deferred: `ui_u10.md` backlog |
| D-M2: Linux gate parked gate windows and overran its time limit | Fixed (`bf92347`): the gate and e2e run with registry budget 0 outside the parking steps; the gate's default limit is 900 s; CI wraps it in `timeout 960`. See §8.2 for the Linux result |
| D-m6: Linux `u7-row-hover` | Fixed in the gate (`e88b8a6`, replacing `d2ff1b3`): it scrolls the explorer list to a draw row and back |
| D-m7: one unexplained `gpusolver_app_tests` failure in Linux full ctest | Reproduced and fixed (`0368c50`): two U15 tests had waits too short for a loaded VM; see §8.2 |
| D-m8: template chooser and ⌃ vertical browsing tagged v0.3 without a decision | Question 2 |
| D nits: dead `cycle_grid`, slot comment, test initializer | Fixed (`fd57fc2`) |
| D nits: this doc (commit hash, ctest count, Linux row, constant name) | Fixed (docs commit) |
| D nits: Library raw ISO date; Favorites "keyed by SolutionID"; range-editor padlock over AKs | Fixed (`501a3fe`) |
| D nit: node-lock selection highlight differs between themes | Not changed: it is the shared `GridColors.multi-select` token as `ux_tokens.md` specifies (yellow fill in light, teal outline in dark). Question 3 |
| D nit: merge commits keep "# Conflicts:" comment blocks | Not changed: they are not trailers, and removing them would rewrite the merge history |

Known limitation (documented in `ui_u5.md`): a Finished solve that was saved Full and later parked reloads browse-only, so it cannot Continue; Build solves again.

### 8.2 Verification

Run on the branch tip of the fix round. macOS: `build/v02int`, `-j4`, `CARGO_BUILD_JOBS=4`. Linux arm64: Docker image `gpusolver-gui:24.04` (7 GB VM), clean Release build with clang, GUI runs under `xvfb-run`.

| Check | macOS | Linux arm64 (Docker) |
|---|---|---|
| Build | OK (incremental); no new warnings | OK in 545 s; no new warnings (the `small_panels` warning is gone) |
| Full ctest `-j4` | **99/99** (17 skipped) | **93/93** |
| `gpusolver_app_tests` | 250/250 | 250/250 three times in a row standalone, and inside full ctest |
| `isolver_shell_tests` | 11/11 | in ctest |
| Token lint `--strict` | OK (60 files, layout_px 115) | OK |
| `--smoke` | PASS | PASS |
| Stub gate | **237 PASS / 0 FAIL** (232 s, `--auto-quit 900`) | **235 PASS / 0 FAIL** (221 s, default time limit as in CI). The step sets differ only by platform: macOS-only native menu, Apple-event and menu-order steps; Linux-only context-menu, log-pane and perf-popup steps |
| e2e stub | 26 / 0 | 26 / 0 |
| e2e real engine | 27 / 0 (Metal hybrid) | 27 / 0 |

D-M2 is confirmed fixed: with the registry budget at 0, no gate window is parked, the Linux gate finishes inside the default limit, and `vertical-browsing`, `save-sheet`, `u5-*`, `u10-*`, `u11-*` and `u15-*` all pass.

The two later Linux-only failures were also fixed:
- **D-m6 (`u7-row-hover`):** the first rerun showed that under the filter only the picked row and the draw rows keep hands, and with Linux fonts the draw rows sit below the field. The gate now scrolls the list to a draw row (`e88b8a6`).
- **D-m7, the flaky app test, reproduced once** under full ctest `-j4` in the VM:
  - `app_u15_node_cache_and_prefetch`: the 0.5 s prefetch wait ran out.
  - `app_u15_lock_requery_and_manual_refresh_no_double_query`: the 2 s solve wait ran out, so the job was still solving and the lock apply was refused.

  The waits now end on their condition, with longer limits (`0368c50`). The next full ctest passed.

Screenshots and logs are in the session scratchpad under `v02rev/fix/` (`mac/gate2/`, `mac/e2es/`, `mac/e2er/`, `linux/results2/`) and are never committed.

### 8.3 Questions for the user

Collected from the eight package docs (`ui_hide_unbuilt.md`, `ui_u5.md`, `ui_u6.md`, `ui_u8.md`, `ui_u9.md`, `ui_u10.md`, `ui_u11.md`, `ui_u15.md`), §6, and this round. Duplicates are merged. None blocks the merge.

1. **Double Grid** shows one shared data selection for both grids. On 3+ seat spots the pair is the actor and one opponent. The layout plan listed per-grid view modes. *Recommendation:* keep the shared selection for v0.2 and leave per-grid modes in the U8 backlog.
2. **⇧⌘N template chooser and the ⌃ vertical-browsing option** are hidden and tagged v0.3, but gui.md lists them as not built in S2. *Recommendation:* build the ⌃ option as a small v0.2 follow-up (the setting exists; it only adds key aliases) and move the template chooser to v0.3.
3. **Node Locking selection highlight:** the shared multi-select token is a yellow fill in light and a teal outline in dark. In light, the fill tints the strategy colours being edited (Bet reads orange, not salmon). *Recommendation:* use the outline in both themes inside Node Locking, and keep the Browser as it is.
4. **Parking and Full saves:** parked solves are cached Standard, so a reloaded parked solve cannot Continue. *Recommendation:* park as Full when the engine supports it and disk allows, as a follow-up.
5. **Compare Nodes scope:** it compares before/after locking and Node Locking's Original vs Adjusted. *Recommendation:* keep this for v0.2; comparing two arbitrary nodes or two saved solutions goes to v0.3.
6. **Combos tab Eq / EQR in Strategy view** stay blank until an equity view is visited. *Recommendation:* request equity once per node when the Combos tab is opened.
7. **U15 placements:** the `Swap` label in Compare EV, the `Sizes` strip above the action boxes, and the Opacity cell fill. *Recommendation:* keep them and judge in the hands-on pass.
8. **Linux links** start a new process each time. *Recommendation:* accept for v0.2; forwarding to a running instance goes in the backlog.
9. **Preflop hand orders** scan `Library/PreflopOrders/` recursively. *Recommendation:* keep recursive, as `Library/Ranges/` does.
10. **About window credit line** is still waiting for the user's wording. *Recommendation:* a plain credit with no product names.

Not questions, kept for the record: PLO will need larger hand-space tiles and four-card filter grammar; 115 raw `layout_px` literals remain under the ratchet.

### 8.4 Merge readiness

Ready to merge into `main`:
- no open blockers or majors;
- macOS and Linux arm64 are green on every check above;
- the remaining items are backlog or the user questions in §8.3.

The merge itself is the user's call; this round did not push or merge.
