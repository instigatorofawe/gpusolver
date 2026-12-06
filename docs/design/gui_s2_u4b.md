# S2 U4b: browser content (views)

Branch `s2/u4b`, from main at e8410de (S1 integrated). The package covers gui.md §2.6, §2.7 and the U4b
row of §6.2. It adds everything the browser shows below the line view and the node field:

* the grid area: heading, StrategyGrid, the cell context menu, the Show Folded Hands outlines, and the heat
  legend in the value views;
* the NODE values panel, with "values @ it N" and Refresh;
* the VIEW column: view modes, grid player (Actor / OOP / IP), units, frequencies, Folded hands;
* the action summary with its click filter (cut-list item 1);
* the combo detail, with the suit matrix and the ⌥ freeze;
* the dock, with the Log tab.

Colours follow §2.13: the classic and Okabe-Ito presets, and the Pio heat preset in the app core. This file
records what was built, how it was checked, the deviations from the spec, and the edits needed in docs that
other packages own.

## What changed

| Commit | Change |
|---|---|
| 7957fbe | App core: `src/app/views.{hpp,cpp}` (the display models below); the heat palette rides along in `ActionPalette`; value views colour the whole cell; tests in `tests/app/test_app_views.cpp` |
| 0fdc10d | iSolver: `ui/browser/views.slint` (`BrowserViews` + the `ViewsBridge` global); `apps/isolver/browser_views.{hpp,cpp}`; hooks in Document / browser_tab; StrategyGrid additions; new gate and testbed checks |
| 8626d36 | Label eliding in the dock tabs and segmented controls; this file |
| 0ab6b77 | Linux teardown fixes (below); the cell-menu Pin check re-hovers AJs; Linux results |
| review fixes | The four review findings below; two new test cases in `app_views_*` |

### Review fixes

* **`combo_tables_tsv` mislabelled columns.** The header came from the first class with rows, but a class
  with no present combo (out of range, board-blocked) has no per-action EV columns. With {AA out of range,
  AJs in range} at a node with action values, AJs's EV·Bet sat under "Eq". The header is now the widest
  column set and each row's values go under their own names. `app_views_combo_tables_tsv` covers that
  mix: every row lines up with the header, and AJs's values match its own table column by column.
* **Folded-hands cache keyed by address.** It held the Solution's raw pointer, and a later Solution can be
  allocated at the same address (seen in a scratch run of six stub builds). It now holds a
  `std::weak_ptr<gs::api::Solution>`: a freed Solution never matches.
* **"values @ it 0 (stale)" before any value pass.** `node_values` counted equity as a value, so a node with
  equity but no pass (C5 allows that) skipped "no values yet". `values_iteration` 0 now means no values
  (§6), unless an estimated evaluator reports EVs. `app_views_node_values` has the case.
* **Results file vs code.** The `log_appended` hook never existed (the dock's log comes through BrowserTab's
  properties), and `BrowserViews::apply_settings()` was declared but never called. The bullet is gone and
  the unused method is deleted: settings changes reach the views through `Document::apply_settings` →
  `apply_browser` → `apply_snapshot`.

### App core (C3′, toolkit-free, unit-tested)

`src/app/views.hpp` holds the display models. The Slint side only draws them.

* **`view_column(ViewColumnInput)`** builds one `ViewOption` per control. Each option has the catalog
  command id, title, shortcut text for the platform, tooltip, enabled state and checked state.
  * **Modes:** Strategy, Strategy+EV, EV, Equity, EQR (v0.2, disabled), Range, Compare EV (v0.2,
    disabled), with ⌥⌘1-7.
  * **Grid player:** Actor / OOP (BB) / IP (BTN). "Both" is v0.2 and disabled. ⌥⌘G cycles.
  * **Units:** chips / % pot / bb. The cycle text is "⌃⌘U, Space" (D14).
  * **Frequencies:** combo / real, both v0.2.
  * **Show Folded Hands:** a checkable setting.
* **`node_values(node, NumberFormat, shown_seat, can_refresh)`** gives the NODE panel:
  * board, pot, stacks and to-act;
  * one row per seat with combos, EV in the current units, equity and EQR, plus the seat being acted on and
    the seat the grid shows;
  * an EV header that follows the units ("EV (% pot)");
  * "strategy @ it N" and a values note, which is one of:
    * "values @ it N";
    * "values @ it N (stale)";
    * "≈ values @ it N (estimated)";
    * "no values yet: Refresh computes them" (`values_iteration` 0: no value pass yet, even when the node
      already shows equity, which needs no pass; only an estimated evaluator may show values without one);
    * "not solved yet".
  * A `ValuesState` for colouring. Stale and estimated values are drawn in amber.
  * Refresh's enabled state and its tooltip (⇧⌘R, `nav.refresh`).
* **`grid_heading`** builds the heading: "OOP (BB) to act   EV   372.0 combos   @ it 372   EV in chips".
* **`cell_menu` / `menu_targets`** build the cell context menu (§2.12). A right click on a cell inside the
  multi-selection applies to the whole selection. The items are:
  * Copy Range of AJs (Pio);
  * Copy Range of AJs Taking `<filtered actions>`, shown only while a filter is set and the grid shows the
    actor;
  * Copy Combos of AJs;
  * Pin / Unpin;
  * Add to / Remove from Selection;
  * Clear Selection;
  * Range Explorer (v0.2) and Lock Strategy (v0.3), both disabled.
* **`class_range_text`** returns Pio range text of the classes' reach, via `gs::api::format_range`. With
  actions, each weight is reach × the summed strategy of those actions. The tests round-trip it through
  `parse_range`, and check that the per-action parts add up to the whole.
* **`combo_tables_tsv`** returns the combo tables of several classes with one header row. A "class" column
  is added when there is more than one class. The classes' column sets differ (a class with no present
  combo has no per-action EV columns), so the header is the widest set and each row's values are placed
  under their own column names, empty where that class has none.
* **`initial_weights` and `folded_classes`** compute Show Folded Hands:
  * `initial_weights` reads the starting ranges from the spot (gs.spot/1, or the gs.spotdoc/1 "spot").
  * `folded_classes` returns the classes that started with a live combo and have zero reach at the node.
* **`dock_tabs()`** lists Range Explorer, Runouts and Combos (all v0.2, disabled) and Log.

Changes to existing app-core files:

* **Heat palettes** (`palette.hpp`, `grid_model.*`, `pk_grid.cpp`): `ActionPalette::heat` carries
  `Settings ▸ Appearance ▸ heat palette`.
  * `value_heat_scale` is shared by `build_grid` and `value_scale`, so the cells and the legend always
    agree.
  * The Pio heat preset is a red → yellow → green sequential scale over:
    * 0..pot for EV;
    * 0..100 % for Equity;
    * 0..2 for EQR, with its centre at 1.
  * The standard preset keeps the fitted diverging scales.
  * Range is always the sequential range scale.
* **Full-cell heat colours:** in the value views an in-range cell's `fill` is 1, so the heat colour covers
  the whole cell. The strategy views keep the fill-by-weight height (C6 §5).
* **`settings.cpp` / `workspace.cpp` (shared hooks, one line each):** the heat palette goes into the
  palette, and a heat palette change counts as an appearance change.

### Toolkit side

* **`ui/browser/views.slint`** contains:
  * `export global ViewsBridge`: every view property and callback, plus a `ViewsGeometry` that the gate uses
    to aim its pointer events;
  * `export component BrowserViews`, laid out per the §2.5 large layout:
    * grid area | NODE panel (250 px) | VIEW column (182 px);
    * the action summary;
    * combo detail | dock (tabs + LogPane).

  Controls never keep focus. After a click they call `return-focus`, and the frame refocuses its bare-key
  FocusScope, so Space, 1-9, ⌫ and Esc keep working. The cell context menu is a `ContextMenuArea` around
  the grid. Its target cell is the last hovered cell: the grid reports hovers, and `context-cell` rebuilds
  the menu models only when that cell changes.
* **`browser_tab.slint`** now holds a single `views := BrowserViews { return-focus => { keys.focus(); } }`
  in place of the S1 inline grid, buttons, table, summary, combo detail and dock. The `!has-source`
  placeholder stays, and covers only the grid row (`views.upper-height`). The `grid-x/y/width/height` and
  `summary-x/y` outputs now come from `views`.
* **`apps/isolver/browser_views.{hpp,cpp}`** (`isolver::BrowserViews`) owns:
  * the feeds (grid, summary, combo, heat, menus, seats, view options, dock tabs, outlines);
  * `GridInteraction`, `ActionFilter`, the combo sort, and the folded-hands cache (starting ranges per
    source). The cache holds a `std::weak_ptr` to its Solution, not its address, so a later Solution
    allocated at a freed one's address does not reuse stale ranges.

  `bind()` wires the bridge's callbacks. Clicks on catalog commands (`view.*`, `nav.refresh`) go back
  through `Host::command`, which is `Document::command`, so menus, shortcuts and these controls share one
  path.
* **Document (shared hooks):** S1 kept the feeds, interaction, filter and sort here; they now live in
  `BrowserViews`, and Document calls it from these points:
  * `bind_window` → `views_.bind`;
  * `apply_view` / `apply_browser` / `tick` (source changes) → `apply_state`;
  * a new snapshot → `apply_snapshot`;
  * Esc → `escape`;
  * close → `detach`.

  `interaction()` and `filter()` delegate to it. `views()` is new, for the gate. There is no separate
  settings hook: `Document::apply_settings` clears the applied snapshot, so a settings change (palette,
  Show Folded Hands) reaches the views through `apply_browser` → `apply_snapshot`. The dock's log does not
  go through `BrowserViews` either (next item).
* **The dock's Log** shows the window's log model through BrowserTab's `log-lines` / `log-scroll-tick`, not
  through the bridge.
  * The dock's LogPane does not use `scroll-tick`. A `changed` handler in `Dock` calls
    `scroll-to-end()` instead, which works because the rows have fixed heights.
  * The reason: in Docker Linux runs, the LogPane's 30 ms scroll `Timer` fired into freed memory when a
    window closed. The crash is in `slint_callback_call`, reached from `LogPane_root_1::update_timers`'s
    timer. It happened in about half the gate runs, at B's close or at quit, and in none after this change
    (4/4 + 2 full runs).
  * `~BrowserViews` also replaces the bridge's handlers with no-ops, because the window, an earlier member
    of Document, outlives it.
* **StrategyGrid (additive):**
  * a bottom-aligned layer at the full cell colour, with height = fill. It is a plain child, not an `if`,
    to keep the repeater flat. The heat maps are no longer shown at `darker(0.55)`;
  * `outlined-cells` for Show Folded Hands (a 1 px `PkStyle.folded` outline);
  * not-in-range #4A4A4A (`PkStyle.not-in-range`, C6 §5). It was `Theme.not-in-range` #3a3a3a. The testbed
    expectation is updated.

## Checks

| Where | Result |
|---|---|
| macOS, default preset (`cmake --preset macos -G Ninja && cmake --build --preset macos && ctest --preset macos`) | 22/22 passed (schema validate skipped, as on main) |
| macOS, build/gui `ctest --test-dir build/gui` | 25/25 passed; `gpusolver_app_tests` 95/95 (10 new `app_views_*`); `isolver-components --test` 49/49 (1 new) |
| macOS, gate (`--engine hu_postflop_stub --gate <scratch> --auto-quit 45`) | 0 failures; all S1 checks still pass on the bridge; new `u4b-*` checks pass (the cell menu's right click is INFO on macOS) |
| macOS, `--smoke` | PASS |
| Docker Linux arm64 (gpusolver-gui:24.04, `-DGPUSOLVER_BUILD_GUI=ON`, xvfb-run) | `ctest --test-dir build/gui` 25/25; smoke PASS; gallery exit 0; gate 0 failures (57 PASS lines), the cell menu through a real right click and an item click |

On macOS, two S1 checks failed once each while other GUI runs (Docker builds, another package's gate) loaded
the machine: `tooltip` (no pixels changed under Go) and `text-input` (Shortcuts filter). Both passed on the
rerun, and the final macOS gate run has 0 failures. One run never started its first step within the 150 s
timeout (empty log), and the rerun was clean.

**After the review fixes:**

* macOS: the default preset is 22/22 (schema validate skipped). build/gui ctest is 25/25, with
  `gpusolver_app_tests` 95/95 (new cases inside `app_views_node_values` and `app_views_combo_tables_tsv`;
  both fail on the pre-fix code). The gate has 0 failures and 59 PASS lines. Smoke passes, and no iSolver
  process is left running.
* Docker Linux arm64: build/gui ctest is 25/25; smoke and gallery exit 0. Every gate run that finished had
  0 failures and 57 PASS lines.
* **Linux teardown crash, still there.** Some Linux gate runs still end in SIGSEGV when a window is
  destroyed. The crashes come either right after `close-guard-save` closes its window, or at the final
  quit. Under gdb, the faulting frame is `slint_callback_call` called from a Slint timer (one trace shows
  `i_slint_core::input::TextCursorBlinker::start::{closure}`), and the target address is freed.
  * The pre-fix branch head a2e7094 crashes at the same rate. In an A/B run of 8 gate runs each in one
    container, head and fixed each crashed once, both at the same step.
  * In total, 7 of 27 Linux gate runs crashed today. So the dock LogPane change (0ab6b77) removed one
    timer that fired into a freed window, but not the cause. The cause is that a destroyed window's timers
    can still fire: `App::document_closed` destroys the window on a 0 ms timer, inside Slint's timer
    dispatch. The earlier "6/6 clean" result was luck. See Open issues.

New gate checks. Each drives the window through pointer or key events, using the bridge's geometry:

* **u4b-view-column:** a click on the EV row of the VIEW column runs `view.mode.ev`; the row is checked and
  the legend is shown. 72 in-range cells are sampled from the window snapshot, each in its full heat colour.
* **u4b-units:** a bare Space after that click (focus came back) runs `view.units`; the units become % pot
  and the NODE header reads "EV (% pot)". A click on the chips segment runs `view.units.chips`.
* **u4b-grid-player:** a click on the IP segment runs `view.grid.ip`; the grid shows seat 1 and the NODE row
  is marked.
* **u4b-refresh:** a click on Refresh runs `nav.refresh`; the note reads "values @ it N" at the current
  iteration.
* **u4b-folded-hands:** a click on Folded hands at X/B18 turns the setting on. The outlines equal the app
  core's `folded_classes`.
  * The stub engine's strategies are never pure, so it folds no class completely and the count there is 0.
  * The component testbed checks that the outlines are drawn.
* **u4b-dock:** a click on the disabled Runouts tab is ignored; a click on the Log tab shows the log.
* **u4b-cell-menu:** a hover over AJs makes the menu read "Copy Range of AJs (Pio)".
  * On Linux, a real right click opens the menu and a click on its first item copies the range; the
    clipboard must equal `class_range_text`.
  * On macOS, `ContextMenuArea` is a native NSMenu with a modal tracking loop, so the item runs through the
    bridge (INFO line).
  * **u4b-cell-menu-pin** pins AJs from the menu, then unpins it.
* **u4b-palette:** Settings ▸ Appearance ▸ Colour-blind (Okabe-Ito), through the Settings window's Apply,
  makes the Check chip #009E73 and changes the grid bands to match. The palette is then restored.

Screenshots (gate output) are in `/private/tmp/claude-501/s/590796259784/scratchpad/s2/u4b/mac/` and
`.../linux/`:

* `u4b_ev_view.png`
* `u4b_folded_hands.png`
* `u4b_okabe_ito.png`
* `u4b_cell_menu.png` (Linux only)
* `s1_browser_pinned.png`

## Deviations

* **Heat palette carried in `ActionPalette`.** The grid already receives the palette through
  `GridAppearance`, and `GridOptions` passes it on. Adding `heat` there needed no change to
  `browser_model.*`, which belongs to U4a. A separate `GridAppearance::heat_palette` would be cleaner.
* **Value views fill the whole cell.** C6 §5's fill-by-weight still applies to the strategy views. A heat
  map at weight height was unreadable for small weights. Pio also colours EV and Equity cells fully.
* **The S1 action table is gone.** The action summary chips carry the same numbers (frequency, combos,
  EV). The old `action-rows` / `node-info` window properties are still set but no longer drawn.
* **A global bridge, not properties on BrowserTab.** The frame and DocumentWindow do not grow by about 60
  forwarded properties, and U4a's browser_tab edits barely overlap with this package. The old S1 view
  properties on DocumentWindow and BrowserTab are still declared but unused (see open issues).
* **Folded hands means exactly zero reach.** The grid shows a class with any positive reach as in range, so
  the outline marks exactly the classes the grid leaves empty.
* **No heat-palette control in the Settings window.** `settings_window.slint` is not in this package. The
  setting is read from the settings file (`appearance.heat_palette`).

## Edits needed in docs owned elsewhere

* **gui.md §2.5:** the VIEW column now has Frequencies (v0.2) and Folded hands rows. The dock tab order is
  Range Explorer, Runouts, Combos, Log.
* **gui.md §2.6 / C6 §5:** value views colour full cells. Not in range is #4A4A4A.
* **gui.md §2.12:** list the cell context menu's items (above), including "Copy Range … Taking
  `<filter>`", and note that a right click inside the multi-selection applies to all of it.
* **gui_contracts.md §3 (C10′):** add `outlined-cells` to StrategyGrid's interface, and the full-height
  colour layer. Add `ViewsBridge` as the browser views' contract.
* **docs/PLAN.md:** U4b done. The heat-palette control in Settings and the v0.2 rows (EQR, Compare EV,
  Both, frequencies, dock panels) remain.

## Open issues

* U4a / integration: remove the now-unused S1 view properties and callbacks from `DocumentWindow` and
  `BrowserTab`:
  * `grid-*`, `actions`, `mix-bands`, `chip-*`, `combo-*`, `heat-*`, `node-info`, `action-rows`,
    `pinned-cell` and `show-heat` on the tab (`log-lines` / `log-scroll-tick` stay: they feed the dock);
  * the unused imports in `browser_tab.slint`.

  Document still sets some of them (`node_info`, `action_rows`, `show_heat`).
* U4a (`browser_model.*`): give `GridAppearance` its own heat palette, and expose the starting ranges (the
  root reach) so the views need not parse the spot. Today `BrowserViews` caches `initial_weights(spot_json)`
  per source.
* The Settings window needs a heat-palette control (Standard / Pio).
* v0.2's "Both" grid player needs a second StrategyGrid, and with it a second set of grid properties on the
  bridge.
* A real-engine gate run, to see non-empty folded-hands outlines. The stub engine never folds a class
  completely.
* **Shell (app.cpp), Linux:** a window's Slint timers can fire into the window after it is destroyed. The
  gate crashes about 1 run in 4 on Docker Linux arm64, after `close-guard-save` or at quit (see Checks).
  This happens on the pre-fix branch head too, and the window's own LogPane timer is not the only source:
  the text cursor blinker is another. Suggested fix: keep `closing_` documents alive until the next
  event-loop turn has passed (for example, hide them first, then destroy them from a later timer or with
  `slint::invoke_from_event_loop` after the hide), instead of destroying them on a 0 ms timer inside timer
  dispatch. Worth reporting to Slint with a reduced repro. It is not in this package's files.
* Shell (log_pane.slint / app.cpp): the window's own LogPane keeps the 30 ms scroll Timer. A window
  destroyed while that timer is due can crash on Linux, as the dock's LogPane did. The suspected cause is
  `App::document_closed`'s 0 ms destroy timer and the LogPane's timer expiring in the same Slint timer
  batch. Suggested fixes:
  * drop the Timer and scroll in the `changed` handler, as the dock does now; or
  * delay the destroy past 30 ms.

  The race may also be worth reporting to Slint.
