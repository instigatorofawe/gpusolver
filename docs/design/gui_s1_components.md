# GUI S1: components (PokerUI port to Slint, 2026-12-06)

> **Corrections after the S1 integration** (gui_s1_integration.md). §4.2's wiring is done in the document
> window, except the weight bar and the range editor (U3) and the line's card picker (U4a). There is one
> `gs::app::LineBox` now, in `line_view.hpp` (`pk_line.hpp` keeps only the sparkline): `LineFeed::apply` takes
> `BrowserModel::line_boxes()`. §7's CI item is done: the `gui` job builds `isolver_components` and runs
> `ctest -R "gpusolver_app|isolver"`. The C10′ tables of §4.1 are in gui_contracts.md §3.2. The page-0 note
> (`iSolver --gallery` still uses the S0 adapters) stands.

Branch `s1/components`. This step ports the behaviour of the deleted SwiftUI PokerUI package
(`git show b845c16:apps/mac/Packages/SuiteKit/Sources/PokerUI/...`) and its tests (`PokerUITests.swift`)
to the C10′ Slint components in `apps/isolver/ui/components/`. The poker logic and the text formatting go
to new C3′ files in `src/app/pk_*`, with unit tests. Thin adapters (`apps/isolver/component_adapters.*`)
convert C3′ models to Slint models. A component gallery with offscreen PNG snapshots, plus input-path
tests for the components, live in a new executable, `isolver-components`.

Nothing in `main.cpp`, `controller.*`, `adapters.*`, the window `.slint` files, `types.slint`,
`theme.slint` or `ci.yml` changed. Every S0 property and callback is still there with its old meaning, and
SpotWindow and the S0 gate run unchanged (§6). Wiring the new inputs into SpotWindow is the integrator's
job, and §4 describes it.

## 1. What was built

| Swift PokerUI (b845c16) | Here: logic (C3′, unit-tested) | Here: component (C10′) |
|---|---|---|
| `StrategyGrid.swift`: `GridInteraction`, hit-testing, keyboard, selection, freeze | `pk_grid.hpp`: `GridInteraction`, `grid_step`, `ActionFilter` / `toggled` / `filter_view`, `cell_descriptions` | `StrategyGrid` (S0 component, extended) |
| `GridRenderModel.swift`: the heat scale and legend | `pk_grid.hpp`: `value_scale` (equals `build_grid`'s scale), `heat_legend` | `HeatLegend` (extended) |
| `ActionSummary.swift`: chips, the filter, Esc | `pk_grid.hpp`: `toggled`, `filter_view` (chip states, dimmed bands) | `ActionSummary` (extended) |
| `RangeGrid.swift`: `RangeBrush`, painting, `classWeights`, `comboCount`, locks, drag strokes | `pk_range.hpp`: `paint_class` (with `locked`), `class_weights`, `live_combo_counts`, `RangeStroke` (drag, ⌥ erase, ⇧ rectangle, undo step), `brush_preset`, `range_cells`, `range_caption` | `RangeGrid` (extended), `WeightBar` (new) |
| `Cards.swift`: `CardPicker` (chance / dead / board), `BoardSlots`, typing, four-colour deck | `pk_cards.hpp`: `picker_cards` (from a `ChanceView` or a dead mask), `picker_step`, `CardTyping`, `board_slots`, `board_description`, `suit_color`, `card_face` | `CardPicker`, `BoardSlots` (extended) |
| `ComboDetail.swift` + `SuitMatrix` | `pk_combo.hpp`: `combo_table` (rows, statuses, 4 × 4 suit matrix, class row), `sort_combo_table`, `sort_for_column`, `sort_on_click`, `column_for_sort`, `combo_table_tsv`, `short_action` | `ComboDetail` (extended) |
| `LineView.swift`: `ValueDisplay.label`, line boxes | `pk_line.hpp`: `line_boxes`, `unit_action_label` | `LineView` (new) |
| `Charts.swift`: `HeatLegend`, `Sparkline`, `SparklineGeometry.points` | `pk_line.hpp`: `sparkline_points`, `sparkline_path` | `Sparkline` (new), `HeatLegend` |
| `Styling.swift`: `GridStyle`, `CardStyle` | `pk_cards.hpp` (suit colours); data colours stay in `palette.hpp` | `components/style.slint` (`PkStyle` global: focus, selection, hatch, card face) |
| `Previews.swift` | `pk_samples.hpp`: `sample_node` (a deterministic synthetic node: 1–8 actions, empty range, blocked classes) | `ui/gallery.slint` pages 1–7, `ComponentTestbed` |
| `GridBenchmark.swift` | not ported (S1 runs no benchmarks) | |

`StrategyCell` gained `dimmed`, `description` and `empty-color`. The S0 flat-repeater rule (gui_contracts.md
§3.1 rule 1) holds: `StrategyGrid` still draws every band of every cell from one `[GridBandData]`, and
the action filter is a colour alpha in that same list. No per-cell sub-model was added.

### 1.1 Files

* **C3′ (new):** `src/app/pk_cards.{hpp,cpp}`, `pk_combo.*`, `pk_grid.*`, `pk_line.*`, `pk_range.*`,
  `pk_samples.*`. They use only std, gs::api and other src/app headers, and the include check passes.
* **Tests (new):** `tests/app/test_app_pk_{cards,combo,grid,line,range}.cpp`, 23 tests in
  `gpusolver_app_tests`.
* **C10′:** `apps/isolver/ui/components/*.slint`. New: `line_view.slint`, `sparkline.slint`,
  `weight_bar.slint` and `style.slint`. Extended: the eight S0 components. The component-only structs
  `LineBoxData` and `LineEntryData` live in `line_view.slint`. `types.slint` is unchanged.
* **Gallery:** `apps/isolver/ui/gallery.slint`. Page 0 is the S0 overview, and its properties are
  unchanged. Pages 1–7 are new, along with the `ComponentTestbed` window.
* **Adapters (new):** `apps/isolver/component_adapters.{hpp,cpp}`.
* **Executable (new):** `apps/isolver/component_gallery.cpp`, built by `cmake/IsolverComponents.cmake`
  as `isolver-components`.
* **CMake:** `cmake/GpusolverGui.cmake` got three one-line additions: the pk sources, the pk tests, and
  `include(cmake/IsolverComponents.cmake)`.

## 2. Behaviour (what the user gets)

* **Strategy grid.**
  * The pointer hovers a cell (`cell-hovered`, outline). A click pins it. A ⇧-click or ⌘/Ctrl-click
    toggles the cell in a multi-selection (`cell-toggled`, an inset teal outline).
  * Arrow keys move a keyboard focus cell (an inset yellow ring), and Return activates it, which pins
    the cell.
  * ⌥ held freezes the detail (`freeze-changed`, `out freeze`). Hover is still reported, but
    `GridInteraction` ignores it while frozen. The freeze follows the Alt modifier of every pointer event
    over the grid, so it works without keyboard focus (Swift used `onModifierKeysChanged`), and Alt
    presses and releases while the grid has focus. It is released when the grid loses keyboard focus, so
    a release that goes elsewhere cannot leave it stuck. On release the grid reports the current hover
    again, because the hovers seen while frozen were ignored.
  * Keys the grid does not use are rejected, so they reach the window's FocusScope: 1–9, Backspace,
    Escape and Space (gui_contracts.md §3.1 rule 3).
  * Hover comes from move events (`PointerEventKind.move`). A TouchArea's `moved` fires only while a
    button is down.
* **Action filter.**
  * A click on a chip filters the grid to that action. ⌘/Ctrl-click adds or removes an action.
  * A click does not take keyboard focus (like a macOS button), so after a chip click Space (units) and
    Esc (unpin, then clear the filter, gui.md §2.12) still reach the window. Only Tab or
    `focus-summary()` focus the summary; then ← → move the focus chip, Space / Return toggle it, and Esc
    clears the filter (as Swift's `onKeyPress(.escape)`, which applied only while the view had focus).
    An Esc with no filter is not consumed.
  * Filtered-out bands are drawn at 25% alpha, cells with nothing left at 25%, and the chips are marked
    selected or dimmed (`gs::app::filter_view`).
  * With more than four actions, a chip moves its frequency to the second line, so up to eight actions
    fit.
* **Value maps.** EV and equity are diverging scales (around the range EV or 50%). Range is sequential.
  The legend has 9 stops, the low, centre and high labels, and a description.
* **Range grid.**
  * Press and drag to paint at the brush weight. A press on a class that already has the brush weight
    clears it, as in Swift. A drag that leaves the grid paints nothing outside it (the hit test returns
    no class there, as Swift's `GridGeometry.hit`); it continues when the pointer comes back.
  * ⌥ erases. ⇧-drag paints a rectangle, which re-applies from the pre-stroke weights, so shrinking it
    restores the rest. A rectangle's far corner is clamped to the grid when the pointer overshoots. Each
    stroke is one undo step.
  * Blocked classes are hatched and are never painted. Partial weights show as a partial fill with a
    weight text.
  * Keyboard: arrows move the focus, Space or Return paints, Delete or Backspace erases, and 0–4 pick the
    brush presets 0/25/50/75/100%.
  * `WeightBar` is the brush slider plus the presets. The slider follows `weight` also after the user
    dragged it (a `changed weight` handler re-assigns it; a plain binding is dropped by the first drag).
* **Card picker.**
  * Rank columns run A…2 and suit rows ♠♥♦♣. The current card has an accent ring, isomorphic cards are
    marked "~", and dead cards are greyed and do not respond to clicks.
  * Hover shows the card's description ("2♦: solved as 2♣").
  * Arrow keys and Return pick a card. Typing two characters ("7", "h") picks through `CardTyping`.
  * Only printable text goes to `typed()`. Slint's other key texts (Shift, Ctrl, Alt and Meta below
    U+0020, Delete, and arrows, F-keys and editing keys in U+F700…) and Space without a focus card are
    rejected, so they reach the window; "8" then Shift+"D" types 8♦. `CardTyping` also ignores such
    texts without resetting the pending rank.
  * Two-colour and four-colour decks are supported.
* **Board slots.** There is a gap before the turn and before the river, and a highlighted slot shows the
  one being chosen. Each slot has an accessible description ("Turn: empty").
* **Combo detail.**
  * A 4 × 4 suit matrix: rows are the high card's suit, columns the low card's suit, and each cell shows
    that combo's action mix. Blocked combos are hatched.
  * Rows show the strategy bar, per-action frequencies, EV, per-action EV (when the solver has it), Eq,
    EQR and Weight, then a bold class row.
  * Combos that are not in range or are blocked show a status ("blocked by J♥").
  * The rows scroll under a fixed header. Clicking a header sorts: a new value column sorts descending,
    the combo column ascending, and a second click flips the direction.
  * Copy produces TSV text with a header line.
  * Value columns shrink from 50 px to 36 px as needed. When the table would not fit beside the suit
    matrix, the matrix cells narrow from 38 to 28 px (a 620 px panel with 2 actions and per-action EVs,
    8 value columns, then fits). A table that still does not fit (8 actions: 20 value columns) scrolls
    horizontally (a `ScrollView`; the header stays on top and scrolls sideways with the rows).
* **Line view.**
  * Each decision box shows its actions with frequencies, and the action taken is marked.
  * Each chance box shows the dealt card, with "~" when the solver used an isomorphic card.
  * The current box is highlighted. A long line shifts left to keep the current box in view.
  * A click on an action reports `(box, engine action)`, and a click on a card reports the chance box.
* **Sparkline.** A log-scale trend with a target line and a dot on the last point.

## 3. Accessibility

* **Accessible roles and labels.**
  * Every interactive cell, chip, card, slot, line entry, sort header, Copy button, weight preset and
    gallery tab has an `accessible-role` (button / tab), an `accessible-label` from the C3′ description
    functions, and `accessible-action-default`.
  * Chips and weight presets are also `accessible-checkable` / `accessible-checked`.
  * Example descriptions:
    * "AKs: Bet 18 62.0%, Check 38.0%, 3.5 combos"
    * "QQ: not in range"
    * "AA: blocked by the board"
    * "AKs: weight 50.0%, 2.0 of 4 combos"
    * "8♦: current card, solved as 8♣"
    * "Turn 8♦, solved as 8♣"
* **Keyboard.** Each interactive component has a FocusScope and a `focus-…()` function, so the host can
  move focus to it (§2). A click focuses the grids and the card picker; the action summary takes focus
  only from Tab or `focus-summary()`.
* **Colour-blind palette.** The C3′ palette's Okabe–Ito preset is shown on gallery page 1, as an 8-action
  grid next to the classic palette. The 8 sample actions get 7 distinct colours under both presets
  (`test_app_pk_eight_actions_colour_blind` asserts 7): palette.hpp buckets bets by pot fraction (C6 §1),
  and the 33% and 50% bets both fall in `bet.le50`. So on the colour-blind page those two actions cannot
  be told apart by colour (only by position and the chip labels). That is the palette's design, not a
  component issue; it is flagged for the palette owner in §7.
* **Not colour alone.** Blocked cells are hatched, isomorphic cards carry "~", the taken line action
  carries "›", selection and focus differ in colour and inset, and filtered chips change their border as
  well as their opacity.

## 4. Contracts for integration (exact properties and callbacks)

All S0 properties and callbacks are unchanged (gui_contracts.md §3). The tables below list only the S1
additions. "Feed" means the adapter in `component_adapters.hpp` that fills them. Each feed creates its
models once and updates rows in place.

### 4.1 Component additions

| Component | S1 `in` / `in-out` / `out` | S1 callbacks / functions | Feed (C++) |
|---|---|---|---|
| `StrategyGrid` | `descriptions: [string]` (169), `selected-cells: [int]`, `in-out focus-cell: int`, `out has-keyboard-focus: bool`, `out freeze: bool` (⌥ freeze as last reported), `show-focus: bool` | `cell-toggled(int)`, `cell-activated(int)`, `focus-moved(int)`, `freeze-changed(bool)`; `focus-grid()` | `StrategyGridFeed{cells, bands, descriptions, selected}`; `apply(GridModel, FilterView)`, `set_selection` |
| `StrategyCell` | `dimmed: bool`, `description: string`, `empty-color: color` | none | none |
| `ActionSummary` | `chip-states: [int]` (0 normal, 1 selected, 2 dimmed; display order), `descriptions: [string]`, `empty-text`, `in-out focus-chip: int`, `out has-keyboard-focus: bool` | `filter-cleared()`; `focus-summary()` | `ActionSummaryFeed{actions, mix, selected, chip_states, descriptions}`; `apply(GridModel, FilterView, ActionFilter)` |
| `HeatLegend` | `description: string` | none | `HeatLegendFeed{stops, low, mid, high, description}` |
| `RangeGrid` | `blocked: [bool]`, `weight-texts: [string]`, `descriptions: [string]`, `fill-text-color: color`, `caption: string`, `in-out focus-cell: int`, `show-focus: bool`, `out hovered-cell: int` | `stroke-started(int class, bool erase, bool rect)`, `stroke-moved(int class)`, `key-painted(int class, bool erase)`, `brush-preset-requested(int 0..4)`; `focus-grid()`. S0's `paint(class, weight)` and `paint-finished()` still fire | `RangeEditor` (owns weights, brush and `RangeStroke`; `on_undo`, `on_brush_changed`), `RangeGridFeed`, `fill_text_color()` |
| `WeightBar` (new) | `weight: float`, `weight-text: string`, `out slider-percent: float` | `weight-changed(float)` | `RangeEditor::set_brush`, `brush_text` |
| `CardPicker` | `descriptions: [string]` (52), `suit-colors: [color]` (c d h s), `header-suit-colors`, `suit-symbols`, `hint`, `in-out focus-card: int`, `show-focus: bool`, `out hovered-card: int` | `focus-picker()` | `CardPickerFeed{cards, descriptions, suit_colors, header_suit_colors}`; `CardTyping` for `typed` |
| `BoardSlots` | `highlighted: int`, `descriptions: [string]`, `suit-colors: [color]`, `card-width`, `card-height` | none | `BoardFeed{slots, descriptions, suit_colors, description}` |
| `ComboDetail` | `caption`, `matrix: [int]` (16, row index or −1), `matrix-rows: [string]`, `matrix-columns: [string]`, `class-row: ComboRowData`, `show-class-row`, `statuses: [string]`, `descriptions: [string]`, `sort-column: int` (0 = combo, i + 1 = `columns[i]`), `sort-descending: bool`, `empty-text`, `out table-overflows: bool`, `out table-scroll-x: length` | `sort-requested(int column)` | `ComboDetailFeed{rows, columns, statuses, descriptions, matrix, matrix_rows, matrix_columns, class_row, title, caption, empty_text, sort_column}` |
| `LineView` (new) | `boxes: [LineBoxData]`, `box-width` | `action-clicked(int box, int engine_action)`, `chance-clicked(int box)`, `box-clicked(int box)` | `LineFeed{boxes}`; `apply(line_boxes(...), four_color)` |
| `Sparkline` (new) | `commands`, `view-width`, `last-x`, `last-y`, `target-y`, `tint`, `description`, `empty-text` | none | `sparkline_path(xs, ys, log, &target, width / height)` |

The new structs (`line_view.slint`) have these fields. `LineEntryData`: `action`, `label`, `freq-text`,
`color`, `taken`. `LineBoxData`: `kind` (0 decision, 1 chance, 2 terminal), `title`,
`entries: [LineEntryData]`, `card`, `card-color`, `isomorphic`, `description`, `current`.

`ComboRowData.state` keeps the S0 meaning: 0 in range, 1 not in range, 2 blocked.

### 4.2 Wiring into SpotWindow (for the integrator)

`component_adapters.hpp` includes `ISOLVER_UI_HEADER`, which defaults to `"app.h"`. It compiles against
`app.h` unchanged (checked). The generated `app.h` already carries `LineBoxData` and `LineEntryData`,
because the exported `Gallery` uses them. Suggested wiring, all in `controller.cpp` / `spot_window.slint`:

1. **Grid.**
   * Bind `descriptions`, `selected-cells` and `focus-cell` to new SpotWindow properties.
   * Replace `GridAdapter`'s cell and band conversion with `StrategyGridFeed::apply(grid, filter_view(grid,
     filter))`, or keep `GridAdapter` and add only the alpha from `FilterView::band_dimmed`.
   * Keep a `GridInteraction`:
     * `cell-hovered` → `hover`
     * `cell-clicked` → `click(c, false)`
     * `cell-toggled` → `click(c, true)`
     * `cell-activated` → `activate`
     * `focus-moved` → `focused`
     * `freeze-changed` → `frozen`. The grid re-sends `cell-hovered` right after `freeze-changed(false)`,
       so the plain `hover` handler catches up; no extra wiring is needed.
   * The freeze works without keyboard focus (pointer modifiers), so SpotWindow may keep moving focus to
     `keys` on `cell-clicked` as it does now. If the host wants key-driven freezing while the pointer
     rests, it must leave focus on the grid after a click.
   * The combo detail shows `GridInteraction::detail_class()`.
2. **Filter.**
   * `ActionSummary.action-clicked(a, add)` → `filter = toggled(filter, a, add)`.
   * `filter-cleared` → `filter.clear()` (only sent while the summary has keyboard focus).
   * The window's Esc (`browser.escape`) implements gui.md §2.12's order: `GridInteraction::clear()`
     first (unpin, focus cell, selection), and only when that returns false, `filter.clear()`. The
     summary no longer takes focus on a click, so this window handler sees Esc and Space after chip
     clicks.
   * Then re-apply the grid feed and `ActionSummaryFeed`, and bind `chip-states` and `descriptions`.
   * S0's `action-clicked` already reaches the controller, so only the new properties need binding.
3. **Combo detail.**
   * Build `combo_table(node, seat, detail_class, options)` and apply it with `ComboDetailFeed`.
   * On `sort-requested(col)`: `sort_on_click(table, col, feed.sort_column, feed.descending)`, then
     `sort_combo_table`, then `apply`.
   * `copy-requested` → `combo_table_tsv` to the clipboard.
4. **Line.** `LineFeed.apply(line_boxes(nav.line, node.seats, node.resolved_path, palette, band_order,
   format))`.
   * `action-clicked(box, action)` → navigate to `boxes[box].path` plus that action.
   * `chance-clicked(box)` → open the CardPicker with `picker_cards(chance_view, current)`.
5. **Ranges (S2's range editor).**
   * `RangeEditor` owns the 1326 weights and turns the RangeGrid's stroke and key callbacks into weights
     and undo steps (`on_undo`).
   * Bind `ed.feed.*` to the grid once.
   * `WeightBar.weight-changed` → `set_brush`.

## 5. Gallery and tests

* **`isolver-components --gallery DIR`** renders pages 0–7 offscreen into
  `DIR/gallery_p<N>_<name>_{light,dark}.png` (both themes since L4).
  * Rendering uses a custom `slint::platform::Platform` with the software renderer, so it needs no window
    system or display. It takes 0.3 s.
  * It moves the pointer over a grid cell, a range cell and a card on the pages that show hover.
  * Pages:
    1. Strategy grids: typical; hover + pin + selection + focus + filter; 8 actions in the classic and
       Okabe–Ito palettes; empty range; no node.
    2. EV, equity and range maps with legends; Strategy+EV in % pot; a blocked board; the seat not to act.
    3. Range grids: empty; hover; partial weights + focus; blocked, plus `WeightBar`.
    4. Two card pickers (chance with isomorphic and dead cards and hover; four-colour board picker with
       focus) and four board-slot states.
    5. Action summaries: typical, filtered, 8 actions with two selected, all zero. Strategy cells in all
       four states.
    6. Combo details: empty, suited with blockers, pair blocked and frozen, 8 actions offsuit sorted by
       weight.
    7. Line views (normal and scrolled) and sparklines (data and empty).
* **`isolver-components --window S [DIR]`** shows the same pages in a real window. It turns a page every
  S/8 seconds, snapshots each page with `take_snapshot` when DIR is given, then quits. On a Mac it takes
  4 s.
* **`isolver-components --test [DIR]`** runs 48 checks on `ComponentTestbed`.
  * It uses the real input path. Pointer and key events are dispatched to the window, so hit-testing,
    TouchArea and FocusScope all run. The callbacks go to the adapters and the C3′ logic, and the results
    come back to the models.
  * The checks cover:
    * The grid: hover, click and pin, ⇧ and Ctrl toggles, arrows and Return, Escape not consumed, the ⌥
      freeze, leave; the freeze released when focus moves away with ⌥ held, the freeze from pointer
      modifiers without focus, and the hover re-reported on release.
    * Pixels: 169 cells' band and not-in-range colours, and the 46 filtered Check bands dimmed.
    * The filter loop: click (no focus taken), Ctrl-add, Space and Esc not consumed after clicks, Esc
      after `focus-summary()`, and the keyboard.
    * The range paint loop: a drag of 3 classes as one undo step, a toggle click, ⌥ erase, a ⇧ rectangle
      that grows and shrinks, keys 2, Space and Delete; a drag out past the right and bottom edges paints
      only the pressed class; a ⇧ rectangle overshooting the corner clamps to 22.
    * The weight bar: drag the slider (weight-changed → brush), then keys 4 and 0 still move it.
    * The picker: a click, a dead card, hover, typing "7h", "8" + Shift+"D" → 8d with Shift not typed,
      Space (no focus card), Delete, F1 and Ctrl not typed, arrows plus Return.
    * Board slots, the combo sort and Copy, the combo table fitting at 780 px and scrolling horizontally
      at 330 px (a wheel event; the scroll is animated, so the check polls for up to 3 s), and line
      clicks.
  * With DIR, it also writes `testbed.png`. It takes 0.5 s and is headless.
  * The drag-out and slider checks were confirmed to fail with the pre-review components (3 other classes
    painted; the slider stuck at 86.7% after keys 4 and 0).
* **CTest:** `isolver_components_input` and `isolver_components_gallery` (60 s timeout each). Their names
  do not match `-R gpusolver_app`, so the current CI GUI job neither builds them nor runs them. See §7.

## 6. Results

After the review fixes (§8), on the final tree:

* **macOS arm64 (M-series), `build/gui` (`-DGPUSOLVER_BUILD_GUI=ON`).**
  * `gpusolver_app_tests`: 59/59 (23 pk tests; the CardTyping test gained the non-printable-key checks).
  * `ctest -R "gpusolver_app|isolver_components"`: 4/4.
  * `isolver-components --test`: 48/48 in 0.5 s.
  * `isolver-components --gallery`: 8 PNGs. `--window 4`: exit 0 after 4.1 s, 8 snapshots.
  * S0 gate with the stub engine (`iSolver --gate DIR --engine hu_postflop_stub`): 0 failures, 6.5 s, the
    same checks as S0, including `cell-click` on the extended StrategyGrid and `cell-unpin` (Esc).
  * `iSolver --gallery --auto-quit 2`: exit 0.
* **macOS `macos` preset (GUI off).**
  * Builds, and `gpusolver_app_tests` passes.
  * `ctest`: 15 passed, 1 skipped (schema), 2 failed: `gpusolver_api_header_check_engine` and `_poker`.
    These are false positives caused by the worktree's path. `cmake/api_header_check.cmake` rejects any
    include path that matches `omp/`, and `.worktrees/s1-comp/include/...` contains "s1-c**omp/**". No
    API header changed here. On a checkout whose path has no "omp/", the tests pass (Linux below).
* **Linux arm64 (Docker `gpusolver-gui:24.04`, clang 18, `linux-clang` preset, GUI on, `-j4`).**
  * The worktree was mounted read-only, copied and built in the container; the outputs were streamed back
    with tar (the Docker VM does not share the scratchpad directory). Full `ctest`: 19 passed, 1 skipped
    (schema), including `isolver_components_input`, `isolver_components_gallery`, `gpusolver_app_tests`
    and both API header checks. No Slint deprecation warnings.
  * `isolver-components --test`: 48/48, headless with no X server.
  * `--gallery`: 8 PNGs, headless.
  * Under Xvfb: the S0 gate on the stub engine had 0 failures and exit 0. `isolver-gui --gallery
    --auto-quit 2` and `isolver-components --window 4` both exited 0, the latter writing 8 window
    snapshots.
  * Linux's default font is wider: in the 620 px combo panels the value columns fit, but some 36 px
    header titles elide ("Wei…", "Bet …"). The values themselves are not clipped.
* **Snapshots:**
  * macOS: `/private/tmp/claude-501/s/590796259784/scratchpad/s1/components/mac/gallery/gallery_p{0..7}_*.png`
    (offscreen), `.../mac/window/gallery_window_p{0..7}_*.png` (real window, FemtoVG),
    `.../mac/test/testbed.png`, `.../mac/gate/gate_spot.png`.
  * Linux: the same layout under `.../s1/components/linux/` (plus `build.log`, `ctest.log`,
    `components_test.log`, `gate.txt`).

## 7. Deviations, doc issues and open items

* **CI does not run the new tests yet.** `ci.yml`'s GUI job builds only `gpusolver_app_tests` and
  `isolver_gui`, and runs `ctest -R gpusolver_app`. Suggested change (ci.yml was not edited): add
  `isolver_components` to the build targets, and add `ctest --test-dir build/gui -R isolver_components
  --output-on-failure`. Both tests are headless and need no Xvfb, so they also run on the macOS runner.
* **gui_contracts.md §3 is out of date after S1.** The component table still lists `RangeGrid`,
  `CardPicker`, `BoardSlots`, `HeatLegend` and `ComboDetail` as stubs, and lacks the S1 properties and
  callbacks (§4.1 here). `LineView`, `Sparkline` and `WeightBar` are missing. §2.1's test count (36) is
  stale. Not edited.
* **`types.slint` is unchanged.** The filter state is a colour alpha on the existing band and cell
  colours plus a parallel `chip-states` list, not a new struct field. The component-only structs live in
  `line_view.slint`, and gallery-only sample structs live in `gallery.slint`.
* **Accessible-role must be constant in Slint 1.19.** Cells whose role would depend on state (a board slot
  that can be read-only, for example) use a fixed `button` role with `accessible-enabled` instead.
* **Slint centres children that set a size but no position.** That broke the combo table's columns until
  each child got an explicit `x` / `y`. The input tests and the gallery would catch a regression of this.
* **The S0 Gallery overview page (page 0)** keeps its exact properties, so `isolver-gui --gallery` is
  unchanged. Its columns are now top-aligned.
* **Not ported (v0.1 scope):**
  * PokerUI's `GridBenchmark` (no benchmarks in S1).
  * The range grid's suit sub-grid and its lock overlay. C3′ `paint_class` honours a `locked` mask, but no
    component shows locks yet (S2, U4).
  * Card-picker metric colouring (`values: [Card: RGB]`). This waits for per-card values from the API.
* **Colour-blind palette (for the palette owner, C6 §1).** The 33% and 50% bets share the `bet.le50`
  bucket colour under both the classic and the Okabe–Ito preset, so an 8-action node shows 7 colours and
  the colour-blind gallery page cannot tell those two actions apart by colour. If that matters, the
  palette needs another bet shade (or size-exact overrides); the components draw whatever colours they get.

## 8. Review fixes (second commit set)

| Finding | Outcome |
|---|---|
| RangeGrid: a drag past the grid's edge painted the nearest edge classes | Fixed. `cell-at` returns −1 outside the grid unless a ⇧-rectangle stroke is active (its corner clamps). Tests: drag out right and below paints only the pressed class; a rectangle overshooting the corner reaches 22. |
| StrategyGrid: ⌥ freeze could stick on, and needed keyboard focus | Fixed. `set-freeze` follows `e.modifiers.alt` on every pointer event, Alt key presses / releases with focus, and releases on focus loss; after a release the grid re-sends `cell-hovered`. New `out freeze`. Tests: focus moves with ⌥ held → released; freeze from pointer modifiers without focus; hover caught up on release. |
| WeightBar: the slider stopped following `weight` after a drag | Fixed. A `changed weight` handler re-assigns the slider value. New `out slider-percent`. Test: drag the slider, then keys 4 and 0 move it to 100 and 0 (failed before the fix: stuck at 86.7). |
| CardPicker: modifier and special keys were sent to `typed()` | Fixed. Only printable text goes to `typed()` (control characters, Delete, U+E000–U+F8FF and Space without a focus card are rejected); `CardTyping::feed` also ignores those texts without resetting. Tests: "8" + Shift+"D" → 8d with Shift not typed; Space, Delete, F1, Ctrl not typed; unit test in `test_app_pk_cards`. |
| ActionSummary: a chip click took focus, so Space and Esc no longer reached the window | Fixed. `focus-on-click: false` and the chip no longer focuses on press; Esc / Space work only after Tab or `focus-summary()`. New `out has-keyboard-focus`. Tests: after clicks Space and Esc are not consumed; Esc after `focus-summary()` clears. §4.2 documents the window's Esc order. |
| ComboDetail: a typical 2-action table with action EVs clipped at 620 px | Fixed. The matrix narrows to 28 px cells when needed (the typical case now fits), and the table is a `ScrollView` with a sticky header that scrolls horizontally when it still does not fit (8 actions). New `out table-overflows`, `out table-scroll-x`. Test: fits at 780 px, scrolls at 330 px. |
| Doc: the colour-blind claim contradicted the test | Fixed in §3: 7 colours under both presets (33% and 50% bets share `bet.le50`); flagged for the palette owner in §7. |

