# U10: runouts (results)

Package U10 of `docs/design/gui.md` §6.3 (and `docs/design/ui_layout_plan.md` §2.2, §3.2, §3.5, §4), branch `ui/u10`, built on top of `ui/u9` and the completed v0.2 engine deliverables (`v02_e9.md`, `gui_contracts.md` §4.3).

User decisions applied:
- Flip only U10's feature switches (`Feature::kRunouts` and `Feature::kLineFreqOverlay`) in `src/app/features.hpp`; every unbuilt feature outside U5/U9/U10 stays hidden with zero user-visible version text.
- Replicate the established desktop solver's runout workflow (13 × 4 `2..A` × `♣ ♦ ♥ ♠` hotness matrix with per-suit and overall averages, sortable report table, card-picker metric colouring off by default, Browser top-right frequency boxes, Line Frequency Overlay, and optional Runout Strip) using generic wording with zero third-party product names, logos, or artwork.
- Design tokens only (`tools/isolver/lint_tokens.py --strict` passes with zero colour/font/color-scheme violations and `layout_px` lowered from `117` to `115`; light theme default; both light and dark themes verified).
- Scope bounded to the spec; polish ideas are collected in the tuning backlog below for the user's hands-on pass.

## 1. What was built

### 1.1 Feature switches and commands
- **Feature switches** (`src/app/features.hpp`): enabled `Feature::kRunouts` and `Feature::kLineFreqOverlay`.
- **Commands and menu wiring** (`apps/isolver/shell_catalog.cpp`, `apps/isolver/ui/document_window.slint`, `apps/isolver/document.{hpp,cpp}`):
  - **Analysis ▸ Runouts (Hotness)** (`⇧⌘H` on macOS, `Ctrl+Shift+H` on Linux/Windows): opens or raises the per-document `RunoutsWindow`; enabled whenever the active solution advertises `capabilities().runouts`.
  - **View ▸ Line Frequency Overlay** (checkable): toggles `ViewState::line_freq_overlay` (`&lfo=1`), requests `gs::api::kLineFreq` in `BrowserModel::query_fields()`, and displays cumulative line frequencies on `LineView` column headers plus per-action frequencies on chips.
  - **View ▸ Runout Strip** (checkable): toggles `ViewState::runout_strip` (`&rstrip=1`) to show or hide the compact horizontal Runout Strip between `NavBar` and `BrowserViews` (off by default).
- **Workspace capability helper** (`src/app/workspace.{hpp,cpp}`): added `Workspace::supports_runouts()`.

### 1.2 Toolkit-free runouts core (`src/app/runouts_model.{hpp,cpp}`, `src/app/line_view.{hpp,cpp}`, `src/app/view_state.{hpp,cpp}`, `src/app/browser_model.cpp`)
- **`runout_template_for(path, kind)`**: resolves a Browser node to its single-`D*` `RunoutTemplate` (at a chance node: `<path>/D*`; below one or more deals: replaces the last deal step with `D*`; before any deal: `std::nullopt`).
- **`format_line_freq(double)`**: formats `NodeHeader::line_freq` into compact cumulative percentages (`100%`, `47.4%`, `0.25%`, `<0.01%`, `0%`) for `LineBox::line_freq_text`.
- **Browser top-right boxes**:
  - `combo_vs_frequencies()`: computes the acting seat's card-removal-adjusted action frequencies against the hovered or pinned class (or exact combo), weighting live class combos by opponent reach (fallback uniform over live combos) and reporting deltas against the whole-range mix.
  - `runout_avg_frequencies()`: formats `RunoutReport::average` into the weighted average action frequencies across all available runouts.
- **Metrics, filters, grid, table, picker & strip**:
  - `runout_metric_choices()`: dynamically lists `Strategy`, per-action frequency choices (ordered by `BandOrder`), and per-seat `Eq`, `EV`, and `Range` choices (never hardcoding 2 seats).
  - `runout_card_tags()` & `matches_runout_filter()`: board-relative quick tags (`Pairs board`, `Flush`, `Overcard`, `Broadway`, `Low`) plus free-text rank / suit / card / keyword filtering (`A K`, `h`, `8d`, `pair`, `flush`).
  - `build_runout_grid()`: 52 cells in `2..A` (columns `0..12`) × `♣ ♦ ♥ ♠` (rows `0..3`) orientation, 4 weighted per-suit averages, overall and filtered weighted average cells, `HeatScale` legend, and top-5 / bottom-5 scalar shortlists.
  - `build_runout_table()`: sortable report table with `Average` (or `Filtered avg (N)`) pinned at row 0 and `to_tsv()` tab-separated export.
  - `build_picker_metrics()`: 52-card heat fills, legible inks, compact value labels, and hover description suffixes (`· EV OOP: 45.20`) for `CardPicker`.
  - `build_runout_strip()`: available cards formatted for the horizontal strip, sortable by high-to-low rank or descending metric value.
- **Async `RunoutsModel`**: executes `Solution::runouts()` on `QueryWorker` + `UiPoster`, caches by `(source, template_path, cache_key, fields)` so vertical browsing within a template costs zero extra engine queries, passes `q.epoch = max(1, source->cancel_watermark())` without calling `cancel_before()` so Browser navigations always preempt long runout scans (with one automatic retry on preemption), and joins its worker cleanly on teardown.

### 1.3 Slint UI & `RunoutsController` (`apps/isolver/runouts_controller.{hpp,cpp}`, `apps/isolver/ui/runouts_window.slint`, `apps/isolver/ui/browser/runout_strip.slint`, `apps/isolver/ui/browser/nav_bar.slint`, `apps/isolver/ui/browser/nav_card_picker.slint`, `apps/isolver/ui/components/card_picker.slint`, `apps/isolver/ui/components/line_view.slint`)
- **`RunoutsController`**: owns three `RunoutsModel` instances per document (`browser_runouts_` for Box #2 and Runout Strip; `window_runouts_` for `RunoutsWindow`; `picker_runouts_` for `NavCardPicker` so opening the Turn picker while viewing a River node colours Turn cards independently). Throttles passive 10 Hz solve ticks while `JobState::kRunning`, refreshes automatically when a solve stops or finishes, follows Browser navigation when `Follow Browser` is checked, and unbinds all callbacks with deferred `ComponentHandle` teardown on window close.
- **`RunoutsWindow`**: token-only window (`Grid` | `Table` tabs) with header, iteration/stale stamp, `Follow Browser`, `Refresh`, horizontal metric tab bar, filter chips + text box + live count/average summary, 13 × 4 grid + right-hand per-suit `Avg` column + compact top-right overall `Avg` corner cell, `HeatLegend`, `Highest` / `Lowest` shortlists, full hover detail bar, and sortable `Table` tab with pinned `Average` row, `CardColors.face` card badges, click-to-jump rows, and `Copy Table (TSV)`.
- **Browser top-right boxes (`nav_bar.slint`)**: `TopFreqBox` in `ViewsProbe` slots 70 (`kFrameCombo`) and 71 (`kFrameRunouts`), constrained to `row-h` so the Browser top row stays compact (`126 px`). Clicking Box #2 opens `RunoutsWindow`.
- **Card-picker colouring (`card_picker.slint`, `nav_card_picker.slint`, `browser_nav.{hpp,cpp}`)**: `"Colour by:"` dropdown below `CardPicker` (off by default on open; preserves `CardPicker`'s own geometry for `gate_nav.cpp` hit coordinates), updating card heat fills, compact values, and hover description suffixes while replacing the two legacy `px` literals in `nav_card_picker.slint` with design tokens.
- **Line Frequency Overlay (`line_view.slint`, `component_adapters.cpp`)**: optional `show-frequencies` mode showing cumulative `line-freq-text` on column headers and per-action `freq-text` on chips.
- **Runout Strip (`runout_strip.slint`, `browser_tab.slint`)**: compact horizontal strip with metric selector, `By rank` / `By value` toggle, `Hotness…` button, and scrollable click-to-jump cards.
- **Multi-line clipboard isolation (`document_window.slint`)**: switched the hidden `clip` `TextInput` to `single-line: false`, isolated it in a `0×0` clipped hidden box, and cleared `clip.text` after copy/paste so multi-line TSV copies preserve newlines without inflating `DocumentWindow` layout height.

## 2. Deviations from the reference and spec (with reasons)
- **Dedicated `RunoutsWindow` with `Grid` | `Table` tabs**: `docs/design/gui.md` §2.8 originally described Runouts as a dock panel, while `docs/design/ui_layout_plan.md` §3.5 / §4 and §6.3 U10 specify a dedicated runout window with the 13 × 4 `2..A` × `♣ ♦ ♥ ♠` hotness grid and the sortable table as a tab. Building `RunoutsWindow` keeps the full 13 × 4 matrix + `Avg` column readable alongside the Browser without crowding the right-hand Range Explorer column.
- **Card-picker colouring uses scalar metrics**: the `"Colour by:"` dropdown lists `"Off"` plus all scalar runout metrics (per-action frequencies, per-seat EV, Equity, and Range) rather than full multi-band strategy stripes, keeping card rank/suit labels and values legible at compact picker cell dimensions. Multi-band strategy comparison lives in `RunoutsWindow` and `RunoutStrip`.
- **Solve-time runout throttling**: while a solve is `Running`, `RunoutsController` skips passive 10 Hz `Solution::runouts()` re-queries for the same template path (re-querying on template change, explicit `Refresh`, opening `RunoutsWindow`, changing picker/strip metrics, or solve stop/finish) so live solving never spends worker budget scanning 49 runouts ten times per second.
- **Top-right `Frequencies vs one combo` box on class hover**: hovering a class in the 13 × 13 grid averages the acting seat's card-removal-adjusted frequencies across live combos of that class (weighted by opponent reach), so the box populates immediately on hover without requiring an extra combo click.

## 3. Gate steps and tests

### 3.1 Unit tests (`tests/app/test_app_runouts.cpp`, `tests/app/test_app_commands.cpp`, `tests/app/test_app_views.cpp`, `apps/isolver/tests/test_shell.cpp`)
- `app_runouts_template_and_line_freq_format`: verifies `runout_template_for()` on flop/chance/turn/river paths and `format_line_freq()` across edge values.
- `app_runouts_combo_vs_frequencies_exact`: verifies exact card-removal calculation for `combo_vs_frequencies()` against an exact combo and a hand class.
- `app_runouts_grid_table_filters_picker_and_strip`: verifies 13 × 4 grid coordinates (`2..A` × `♣ ♦ ♥ ♠`), dead/isomorphic/current flags, suit and overall averages, tag/text filters, sortable table with pinned Average row and TSV export, `build_picker_metrics()`, and `build_runout_strip()` rank vs value sorting.
- `app_runouts_async_model_caching_and_line_freq_browser`: verifies `RunoutsModel` async fetch, cache hits within the same template, `ViewState` round-trip (`&lfo=1&rstrip=1`), and `BrowserModel` requesting `kLineFreq` only when `line_freq_overlay` is enabled.
- `app_runouts_destroy_while_busy`: stress-tests destroying `RunoutsModel` while async queries are in flight.
- Updated `app_features_switch` (`test_app_commands.cpp`) and `test_shell.cpp` for `Feature::kRunouts`, `Feature::kLineFreqOverlay`, `analysis.runouts` (`⇧⌘H`), `view.line_freq_overlay`, and `view.runout_strip`.

### 3.2 Gate steps (`apps/isolver/gate_u10.{hpp,cpp}`, called from `apps/isolver/gate.cpp`)
- `u10-line-freq-overlay`: verifies `view.line_freq_overlay` starts off, toggles on, requests `kLineFreq`, populates `100%` on Root and frequencies across line boxes, captures light and dark screenshots, and toggles cleanly back off.
- `u10-top-right-boxes`: hovers two classes (`AA`, `AKs`) at turn `X/B18/C/D8d`, verifies Box #1 updates card-removal frequencies, verifies Box #2 shows `Turn avg (49)`, and clicks Box #2 via `ViewsProbe` slot `kFrameRunouts` (71) to open `RunoutsWindow`.
- `u10-runout-window-grid`: opens `RunoutsWindow` via `analysis.runouts` (`⇧⌘H`), verifies 52 cells in `2..A` × `♣ ♦ ♥ ♠` order (49 available, 3 dead), 4 suit averages, 9 metrics, switches to `EV OOP` (verifies `HeatLegend` and 5-item highest/lowest shortlists), tests `Flush` (`11/11` hearts on `Qs Jh 2h`) and text `"A K"` (`8/8`) filters and clear (`49/49`), capturing light and dark screenshots in both Strategy and EV modes.
- `u10-runout-window-table`: switches to `Table` tab, verifies 10 columns, 49 rows, pinned `Average` row, column header sorting, `Copy Table (TSV)` clipboard round-trip (`Card\t` + `\nAverage\t`), and clicking a card row jumps the Browser to that card's path; captures light and dark screenshots.
- `u10-card-picker-colouring`: opens the turn card picker via `nav.choose_card`, verifies `"Colour by:"` defaults to `"Off"` (`pick-show-metric == false`), selects `EV OOP`, verifies 49 coloured cards and 49 hover description suffixes, captures light and dark screenshots, and closes with `Escape`.
- `u10-runout-strip`: verifies `view.runout_strip` starts off, enables it, verifies 49 cards, switches metric to `EV OOP`, toggles value sort, captures light and dark screenshots, clicks a card chip to jump the Browser there, and toggles back off.
- Updated `uihide-hidden-inert` (`apps/isolver/gate.cpp`) to remove `"Runouts (Hotness)"` from the absent native-menu list and adjust the hidden-command count threshold (`>= 17`). `l2-layout` automatically verified both top-right frames (`f1` and `f2`) right of the line view with top row `126 px <= 140 px`.

## 4. Verification results
- `python3 -I tools/isolver/lint_tokens.py --run-self-tests --strict`: **PASS** (`55 .slint files; baseline totals: color=0, font=0, layout_px=115, color_scheme=0; escape hatches=0`; `nav_card_picker.slint` dropped from 2 to 0).
- Build (`CARGO_BUILD_JOBS=4 cmake --build build/u10 -j4`): **PASS** (0 new warnings).
- `ctest --test-dir build/u10 -R "gpusolver_app|isolver"`: **17/17 PASS** (`gpusolver_app_tests` 201/201 PASS, `gpusolver_app_include_check`, `isolver_token_lint`, `isolver_shell_tests`, `isolver_token_tests`, `isolver_components_input`, `isolver_components_gallery`, and all 10 `isolver` CLI tests).
- Full `ctest --test-dir build/u10`: **69/70 PASS** (7 skipped by environment/labels; only `gpusolver_tests` 417/442 fails its 25 Metal GPU subtests inside the sandbox with `No Metal device available`, identical to baseline).
- `iSolver.app --smoke` (via launcher): **PASS** (`SMOKE PASS  document window, 1 grid update(s), state running`).
- `iSolver.app --engine hu_postflop_stub --gate` (via launcher): **PASS** (`0 failure(s)`, all 6 U10 gate steps + all existing checks PASS).
- `iSolver.app --engine hu_postflop_stub --e2e` (via launcher): **PASS** (`0 failure(s)`).
- `iSolver.app --e2e` (real `hu_postflop` hybrid engine on Apple Silicon, via launcher): **PASS** (`0 failure(s)`).
- **Linux arm64**: skipped per environment constraints (Docker blocked in sandbox; left for the reviewer).

## 5. Screenshots (session scratchpad under `v02/u10/`)
All 12 light and dark screenshots were visually inspected (fixing clipping in the `Avg` corner cell, the `RunoutStrip` left control column width, and multi-line clipboard `TextInput` height inflation on `DocumentWindow`; screenshots stay in the scratchpad and are never committed):
- `v02/u10/u10_line_freq_light.png`, `v02/u10/u10_line_freq_dark.png` — Browser at turn `X/B18/C/D8d` with `View ▸ Line Frequency Overlay` enabled (cumulative line frequencies on column headers and per-action frequencies on chips) and the two top-right frequency boxes.
- `v02/u10/u10_runouts_grid_strategy_light.png`, `v02/u10/u10_runouts_grid_strategy_dark.png` — `RunoutsWindow` (`Grid` tab, `Strategy` mode) showing 13 × 4 `2..A` × `♣ ♦ ♥ ♠` action-band cells, dead board cards, isomorphic `~` markers, active `8♦` ring, per-suit `Avg` column, and compact `Avg 49%` corner cell.
- `v02/u10/u10_runouts_grid_ev_light.png`, `v02/u10/u10_runouts_grid_ev_dark.png` — `RunoutsWindow` (`Grid` tab, `EV OOP` mode) with heat-scaled cells, `HeatLegend`, `Highest` / `Lowest` 5-card shortlists, and full bottom detail bar.
- `v02/u10/u10_runouts_table_light.png`, `v02/u10/u10_runouts_table_dark.png` — `RunoutsWindow` (`Table` tab) with pinned `Average` row, sortable columns (`Card ▼` in light, `Bet 68 ▼` in dark), card badges, and `Copy Table (TSV)`.
- `v02/u10/u10_picker_metric_light.png`, `v02/u10/u10_picker_metric_dark.png` — `NavCardPicker` with `"Colour by: EV OOP"` selected, colouring all 49 available cards with compact values and showing both populated top-right boxes behind it.
- `v02/u10/u10_runout_strip_light.png`, `v02/u10/u10_runout_strip_dark.png` — Browser with `View ▸ Runout Strip` enabled (`EV OOP`, sorted `By value`, `Hotness…` button) fitting cleanly above the 13 × 13 grid and status bar.

## 6. Tuning backlog (for the user's hands-on pass)
- Allow pinning multiple independent `RunoutsWindow` instances (e.g. comparing OOP EV and IP Bet freq side by side, or pinning a Turn window while browsing River) instead of one `RunoutsWindow` per document.
- Add hover on individual combo tiles (in `ComboTiles` / `Combos` tab) to drive top-right Box #1 (`Frequencies vs one combo`) with that exact 2-card combo (`vs A♠K♠`) in addition to the 13 × 13 class-level hover.
- Add a keyboard shortcut (e.g. `⇧⌘S` is taken; an optional menu toggle or click on a LineView header badge) or persistent user preference for `View ▸ Line Frequency Overlay` and `View ▸ Runout Strip` across new documents.
- Add interactive hover-highlight coupling between `RunoutsWindow` / `RunoutStrip` cells and the Browser's StrategyGrid (or preview tooltip of the target node's EV/strategy delta).
- Add a straight-completing quick filter chip alongside `Pairs board` / `Flush` / `Overcard` / `Broadway` / `Low` in `RunoutsWindow`.

## 7. Open questions
- None blocking merge. Multi-window runout comparison and per-tile exact-combo hover for Box #1 are listed in the tuning backlog for the user's hands-on pass.

## 8. Merge notes
- Branch `ui/u10` starts from `ui/u9` (`cc81978`) and stays strictly inside U10's ownership (`src/app/runouts_model.*`, `src/app/features.hpp`, `src/app/view_state.*`, `src/app/line_view.*`, `src/app/browser_model.cpp`, `src/app/workspace.*`, `apps/isolver/runouts_controller.*`, `apps/isolver/ui/runouts_window.slint`, `apps/isolver/ui/browser/runout_strip.slint`, `apps/isolver/gate_u10.*`, and small additive wiring in `apps/isolver/{app,document,browser_nav,browser_views,component_adapters,shell_catalog,gate}.*`, `apps/isolver/ui/{app,document_window,browser_tab,browser/nav_*,browser/views_state,components/card_picker,components/line_view}.slint`, `cmake/GpusolverGui.cmake`, `tools/isolver/token_lint_baseline.json`, and docs).
- Zero edits to `src/mccfr_engine`, `src/api`, `src/abs`, `tools/isolver` CLI, or preflop setup files.
- Linux arm64 build and gate verification should be run by the reviewer in Docker.

## 9. Fix round

Addressed every finding from the adversarial review (1 blocker, 3 majors, 6 minors, 2 nits; zero findings rejected):

### 9.1 Per-finding resolution
- **B1 (`RunoutsModel` async cache vs in-flight state):** Separated cached report metadata (`cached_source_`, `cached_template_path_`, `cached_key_`, `report_`, `report_fields_`) from in-flight request metadata (`in_flight_source_`, `in_flight_template_`, `in_flight_key_`, `in_flight_fields_`, `in_flight_allow_stale_`) in `src/app/runouts_model.{hpp,cpp}`. Switching `source` or `template_path` clears any stale-street `report_` immediately; `same_cache` checks strictly against the cached report's template/key/source/fields; matching in-flight requests are deduplicated without resetting `loading_`, while field/freshness upgrades merge only within the same target; preemption retry budget raised to 3 and `in_flight_*` is always cleared on completion/cancellation so subsequent requests are never blocked. Guarded `request_picker()`, `apply_picker()`, `apply_browser_box()`, `apply_strip()`, and `apply_window()` in `apps/isolver/runouts_controller.cpp` with `rep->template_path == ctx.tpl->template_path`.
- **M1 (`RunoutsWindow` `Refresh` button `allow_stale_values`):** Updated `request_window(bool force)`, `request_browser(bool force)`, and `request_picker(bool force)` in `apps/isolver/runouts_controller.cpp` to pass `allow_stale_values = !force`, so clicking `Refresh` forces fresh engine value computation instead of returning cached stale values.
- **M2 (`picker_context()` pot lookup for outer-street pickers):** Updated `RunoutsController::picker_context()` (`apps/isolver/runouts_controller.cpp`) to look up the chance node's `NodeHeader::pot` in `snap->nav->line` matching `chance_path` (falling back to `snap->node().header.pot` only if absent), fixing `% pot` EV formatting on Turn card pickers opened from River nodes.
- **M3 (`RunoutTableModel` filtered average weight):** Updated `make_row()` in `src/app/runouts_model.cpp` to format `r.weight` as `(is_avg && r.weight >= 0.9999) ? "100%" : NumberFormat::percent(r.weight, 2)` so `Filtered avg (N)` displays the matched subset's true probability (e.g. `22.41%` for 11 flush cards on `Qs Jh 2h`) rather than `"100%"`.
- **m1 (Contrast in `RunoutStrip` Strategy mode & `RunoutsWindow` isomorphic `~` badge):** Moved `~` inside the `CardColors.face` card badge in `MatrixCell` Strategy mode (`apps/isolver/ui/runouts_window.slint`, matching `RunoutStrip`), and omitted unlabeled `c.value-text` in `RunoutStrip` Strategy mode (`apps/isolver/ui/browser/runout_strip.slint`) so text never sits directly on dark action bands.
- **m2 (Unlabeled single-action percentage in Strategy mode):** Omitted `value_text` / `has_value` in Strategy mode for both card cells and average cells in `build_runout_grid()` (`src/app/runouts_model.cpp`), keeping Strategy cells and summaries (`"49 cards"`, `"Turn · Strategy"`) unambiguous and disabling `RunoutStrip`'s `"By value"` sort toggle while in Strategy mode (`apps/isolver/ui/browser/runout_strip.slint`).
- **m3 (`RunoutsController` state-synchronization edge cases):**
  1. Unconditionally cleared `window_ctx_`, `window_runouts_`, `picker_ctx_`, and `picker_runouts_` on `source_changed` in `sync_from_browser()` regardless of `visible_` or `follow_browser_`.
  2. Tracked `last_strip_on_` in `RunoutsController` so enabling `View ▸ Runout Strip` during `JobState::kRunning` always triggers a field-upgrading query.
  3. Called `apply_picker()` at the end of `sync_from_browser()` whenever `!picker_chance_path_.empty()` so unit switches immediately refresh open card-picker labels and hover suffixes.
  4. Handled `!s` in `Document::apply_browser_now()` (`apps/isolver/document.cpp`) by resetting `applied_` and calling `runouts_->sync_from_browser(false)` before returning so parked/cleared browse windows clear runout UI cleanly.
- **m4 (Lazy `kValues` / `kEquity` requests):** Added `metric_fields()` in `apps/isolver/runouts_controller.cpp` so `request_browser()`, `request_window()`, and `request_picker()` request only `kStrategy` for strategy/action-frequency/range metrics, upgrading to `kValues` / `kEquity` lazily when an EV/Equity metric or the `Table` tab is selected (and re-requesting on metric/tab switch).
- **m5 (`TopFreqBox` `delta_text` / `tip` & `view.line_freq_overlay` enablement):** Rendered `r.delta-text` (in `Tone.muted`) and row `Tooltip` (when `!root.clickable && r.tip != ""`) in `TopFreqBox` (`apps/isolver/ui/browser/nav_bar.slint`), and aligned `BrowserViews::apply_state()` (`apps/isolver/browser_views.cpp`) to gate `show_line_freq` on `bm.source() != nullptr` matching `Document::menu_state("view.line_freq_overlay")`.
- **m6 (Regression unit & gate tests):** Added `app_runouts_template_switch_cancel_error_and_fresh_values` plus filtered-table weight, zero-match legend, and strategy-mode assertions to `tests/app/test_app_runouts.cpp`; expanded `apps/isolver/gate_u10.cpp` with filtered table weight verification (`filt_w='22.41%'`), lazy-load waits, and `u10-follow-and-outer-picker` (Flop empty state, `Follow Browser` unpin/re-pin across Turn → River, and outer-street Turn card picker from River in `% pot` units verifying `49/49` cards and `8d_pct='49.6%'`).
- **n1 (Third-party name in 4 comments):** Reworded the 4 orientation comments in `src/app/runouts_model.hpp`, `src/app/runouts_model.cpp`, `apps/isolver/ui/runouts_window.slint`, and `tests/app/test_app_runouts.cpp` to generic wording.
- **n2 (UX polish):** Hid the metric tab bar on the `Table` tab and reset `hovered-detail` on tab/metric/filter/refresh actions in `apps/isolver/ui/runouts_window.slint`; set `"Runout report unavailable."` on error in `apply_window()`; moved full strip card hover detail to per-chip `Tooltip` in `apps/isolver/ui/browser/runout_strip.slint` so `strip-summary` no longer elides; kept `HeatLegend` visible when a scalar filter matches 0 cards in `build_runout_grid()`.

### 9.2 Final verification
- `python3 -I tools/isolver/lint_tokens.py --run-self-tests --strict`: **PASS** (`55 .slint files; color=0, font=0, layout_px=115, color_scheme=0; escape hatches=0`).
- Build (`CARGO_BUILD_JOBS=4 cmake --build build/u10 -j4`): **PASS** (0 new warnings).
- `ctest --test-dir build/u10 -R "gpusolver_app|isolver"`: **17/17 PASS** (11.82 s; `gpusolver_app_tests` includes the new template-switch/cancellation/error/fresh-values regression suite).
- Full `ctest --test-dir build/u10`: **69/70 PASS** (7 skipped by environment/labels; only `gpusolver_tests` 417/442 fails its 25 Metal GPU subtests inside the sandbox, identical to baseline).
- `iSolver.app --smoke` (via launcher): **PASS** (`SMOKE PASS  document window, 1 grid update(s), state running`).
- `iSolver.app --engine hu_postflop_stub --gate` (via launcher): **PASS** (`0 failure(s)`, all 7 U10 gate steps including `u10-follow-and-outer-picker` + all existing checks PASS).
- `iSolver.app --engine hu_postflop_stub --e2e` (via launcher): **PASS** (`0 failure(s)`).
- `iSolver.app --e2e` (real `hu_postflop` hybrid engine on Apple Silicon, via launcher): **PASS** (`0 failure(s)`).
- Visually re-inspected updated light and dark screenshots under `v02/u10/` (`u10_runouts_grid_strategy_{light,dark}.png`, `u10_runouts_grid_ev_dark.png`, `u10_runouts_table_{light,dark}.png`, `u10_picker_metric_light.png`, `u10_runout_strip_{light,dark}.png`).

## 8. Review and fix round (Claude, on `ui/int-v02`)

- **After a node lock:** `Workspace::locks_generation()` is bumped when locks are applied or cleared, and it is part of the runout cache key. Box #2, the Runout Strip, the Runouts window and the card picker therefore re-query after a lock change.
- **During a solve:** Box #2 and the strip still re-query only when the template changes, but they add " · @ it N" once the solve has moved past the iteration they show.

Backlog added:
- Skip rebuilding the strip (49 cards), the window grid (52 cells), the table and the TSV on live snapshots when the report, metric, filter, sort and current card are unchanged (review C nit 9).
