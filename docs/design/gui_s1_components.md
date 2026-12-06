# GUI S1: components (PokerUI port to Slint, 2026-12-06)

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
  * ⌥ held while the grid has focus freezes the detail (`freeze-changed`). Hover is still reported, but
    `GridInteraction` ignores it while frozen.
  * Keys the grid does not use are rejected, so they reach the window's FocusScope: 1–9, Backspace,
    Escape and Space (gui_contracts.md §3.1 rule 3).
  * Hover comes from move events (`PointerEventKind.move`). A TouchArea's `moved` fires only while a
    button is down.
* **Action filter.**
  * A click on a chip filters the grid to that action. ⌘/Ctrl-click adds or removes an action, and Esc
    clears the filter. An Esc with no filter is not consumed.
  * Filtered-out bands are drawn at 25% alpha, cells with nothing left at 25%, and the chips are marked
    selected or dimmed (`gs::app::filter_view`).
  * With more than four actions, a chip moves its frequency to the second line, so up to eight actions
    fit.
* **Value maps.** EV and equity are diverging scales (around the range EV or 50%). Range is sequential.
  The legend has 9 stops, the low, centre and high labels, and a description.
* **Range grid.**
  * Press and drag to paint at the brush weight. A press on a class that already has the brush weight
    clears it, as in Swift.
  * ⌥ erases. ⇧-drag paints a rectangle, which re-applies from the pre-stroke weights, so shrinking it
    restores the rest. Each stroke is one undo step.
  * Blocked classes are hatched and are never painted. Partial weights show as a partial fill with a
    weight text.
  * Keyboard: arrows move the focus, Space or Return paints, Delete or Backspace erases, and 0–4 pick the
    brush presets 0/25/50/75/100%.
  * `WeightBar` is the brush slider plus the presets.
* **Card picker.**
  * Rank columns run A…2 and suit rows ♠♥♦♣. The current card has an accent ring, isomorphic cards are
    marked "~", and dead cards are greyed and do not respond to clicks.
  * Hover shows the card's description ("2♦: solved as 2♣").
  * Arrow keys and Return pick a card. Typing two characters ("7", "h") picks through `CardTyping`.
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
  * Value columns shrink from 50 px to 36 px as needed.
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
* **Keyboard.** Each interactive component has a FocusScope that a click focuses. Each one also has a
  `focus-…()` function, so the host can move focus to it (§2).
* **Colour-blind palette.** The C3′ palette's Okabe–Ito preset is shown on gallery page 1, as an 8-action
  grid next to the classic palette. `test_app_pk_grid` checks that the 8 actions get distinct colours
  under both palettes. In the classic palette, 33% and 50% bets share a shade, as designed.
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
| `StrategyGrid` | `descriptions: [string]` (169), `selected-cells: [int]`, `in-out focus-cell: int`, `out has-keyboard-focus: bool`, `show-focus: bool` | `cell-toggled(int)`, `cell-activated(int)`, `focus-moved(int)`, `freeze-changed(bool)`; `focus-grid()` | `StrategyGridFeed{cells, bands, descriptions, selected}`; `apply(GridModel, FilterView)`, `set_selection` |
| `StrategyCell` | `dimmed: bool`, `description: string`, `empty-color: color` | none | none |
| `ActionSummary` | `chip-states: [int]` (0 normal, 1 selected, 2 dimmed; display order), `descriptions: [string]`, `empty-text`, `in-out focus-chip: int` | `filter-cleared()`; `focus-summary()` | `ActionSummaryFeed{actions, mix, selected, chip_states, descriptions}`; `apply(GridModel, FilterView, ActionFilter)` |
| `HeatLegend` | `description: string` | none | `HeatLegendFeed{stops, low, mid, high, description}` |
| `RangeGrid` | `blocked: [bool]`, `weight-texts: [string]`, `descriptions: [string]`, `fill-text-color: color`, `caption: string`, `in-out focus-cell: int`, `show-focus: bool`, `out hovered-cell: int` | `stroke-started(int class, bool erase, bool rect)`, `stroke-moved(int class)`, `key-painted(int class, bool erase)`, `brush-preset-requested(int 0..4)`; `focus-grid()`. S0's `paint(class, weight)` and `paint-finished()` still fire | `RangeEditor` (owns weights, brush and `RangeStroke`; `on_undo`, `on_brush_changed`), `RangeGridFeed`, `fill_text_color()` |
| `WeightBar` (new) | `weight: float`, `weight-text: string` | `weight-changed(float)` | `RangeEditor::set_brush`, `brush_text` |
| `CardPicker` | `descriptions: [string]` (52), `suit-colors: [color]` (c d h s), `header-suit-colors`, `suit-symbols`, `hint`, `in-out focus-card: int`, `show-focus: bool`, `out hovered-card: int` | `focus-picker()` | `CardPickerFeed{cards, descriptions, suit_colors, header_suit_colors}`; `CardTyping` for `typed` |
| `BoardSlots` | `highlighted: int`, `descriptions: [string]`, `suit-colors: [color]`, `card-width`, `card-height` | none | `BoardFeed{slots, descriptions, suit_colors, description}` |
| `ComboDetail` | `caption`, `matrix: [int]` (16, row index or −1), `matrix-rows: [string]`, `matrix-columns: [string]`, `class-row: ComboRowData`, `show-class-row`, `statuses: [string]`, `descriptions: [string]`, `sort-column: int` (0 = combo, i + 1 = `columns[i]`), `sort-descending: bool`, `empty-text` | `sort-requested(int column)` | `ComboDetailFeed{rows, columns, statuses, descriptions, matrix, matrix_rows, matrix_columns, class_row, title, caption, empty_text, sort_column}` |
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
     * `freeze-changed` → `frozen`
   * The combo detail shows `GridInteraction::detail_class()`.
2. **Filter.**
   * `ActionSummary.action-clicked(a, add)` → `filter = toggled(filter, a, add)`.
   * `filter-cleared` → `filter.clear()`.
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
  `DIR/gallery_p<N>_<name>.png`.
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
* **`isolver-components --test [DIR]`** runs 37 checks on `ComponentTestbed`.
  * It uses the real input path. Pointer and key events are dispatched to the window, so hit-testing,
    TouchArea and FocusScope all run. The callbacks go to the adapters and the C3′ logic, and the results
    come back to the models.
  * The checks cover:
    * The grid: hover, click and pin, ⇧ and Ctrl toggles, arrows and Return, Escape not consumed, the ⌥
      freeze, leave.
    * Pixels: 169 cells' band and not-in-range colours, and the 46 filtered Check bands dimmed.
    * The filter loop: click, Ctrl-add, Esc, and the keyboard.
    * The range paint loop: a drag of 3 classes as one undo step, a toggle click, ⌥ erase, a ⇧ rectangle
      that grows and shrinks, keys 2, Space and Delete.
    * The picker: a click, a dead card, hover, typing "7h", arrows plus Return.
    * Board slots, the combo sort and Copy, and line clicks.
  * With DIR, it also writes `testbed.png`. It takes 0.5 s and is headless.
* **CTest:** `isolver_components_input` and `isolver_components_gallery` (60 s timeout each). Their names
  do not match `-R gpusolver_app`, so the current CI GUI job neither builds them nor runs them. See §7.

## 6. Results

* **macOS arm64 (M-series), `build/gui` (`-DGPUSOLVER_BUILD_GUI=ON`).**
  * `gpusolver_app_tests`: 59/59 (23 new pk tests).
  * `ctest -R "gpusolver_app|isolver_components"`: 4/4.
  * `isolver-components --test`: 37/37.
  * S0 gate with the stub engine (`iSolver --gate DIR --engine hu_postflop_stub`): 0 failures, 6.8 s, the
    same checks as S0, including `cell-click` on the extended StrategyGrid.
  * `iSolver --gallery --auto-quit 2`: exit 0.
* **macOS `macos` preset (GUI off).**
  * Builds, and `gpusolver_app_tests` passes.
  * `ctest`: 15 passed, 1 skipped (schema), 2 failed: `gpusolver_api_header_check_engine` and `_poker`.
    These are false positives caused by the worktree's path. `cmake/api_header_check.cmake` rejects any
    include path that matches `omp/`, and `.worktrees/s1-comp/include/...` contains "s1-c**omp/**". No
    API header changed here. On a checkout whose path has no "omp/", the tests pass.
* **Linux arm64 (Docker `gpusolver-gui:24.04`, clang 18, `linux-clang` preset, GUI on, `-j4`).**
  * The worktree was mounted read-only and built in the container. Full `ctest`: 19 passed, 1 skipped
    (schema), including `isolver_components_input`, `isolver_components_gallery`, `gpusolver_app_tests`
    and both API header checks.
  * `isolver-components --test`: 37/37, headless with no X server.
  * `--gallery`: 8 PNGs, headless.
  * Under Xvfb: the S0 gate on the stub engine had 0 failures and exit 0. `isolver-gui --gallery
    --auto-quit 2` and `isolver-components --window 4` both exited 0, the latter writing 8 window
    snapshots.
  * That run's only Slint warning was `viewport-height` being deprecated. The fix, `content-height` in
    `combo_detail.slint`, was made afterwards and re-checked on macOS only.
* **Snapshots:**
  * macOS: `/private/tmp/claude-501/s/590796259784/scratchpad/s1/components/mac/gallery/gallery_p{0..7}_*.png`
    (offscreen), `.../mac/window/gallery_window_p{0..7}_*.png` (real window, FemtoVG),
    `.../mac/test/testbed.png`, `.../mac/gate/gate_spot.png`.
  * Linux: the same layout under `.../s1/components/linux/`.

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
* **Combo detail with 8 actions** has 9 value columns plus Weight. In a 620 px panel the last column is
  clipped even at the 36 px minimum width, and the table does not scroll horizontally.
