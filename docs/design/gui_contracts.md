# GUI contracts C3′ and C10′ (S0, 2026-12-06)

This file is S0's contract deliverable for revision 3 of the GUI (gui.md R3.2–R3.4). It covers C3′, the
toolkit-free app core in `src/app/`, and C10′, the Slint component interfaces in `apps/isolver/ui/`.
The headers and `.slint` files are the source of truth. This page lists what they promise and the rules
that S1 builds on. Measurements and the feature gate are in [gui_s0.md](gui_s0.md).

## 1. Layering

```
gs::api (C1, include/gpusolver/api)    engine facade: Job, Solution, NodeView, navigate, chance
  ^
src/app  (C3', library gpusolver_app)  models + formatting; std + gs::api only; unit-tested without a UI
  ^
apps/isolver (isolver_gui)             adapters (app core -> slint::Model), controller, main
  ^
apps/isolver/ui/*.slint (C10')         components only draw and report input; no poker logic
```

Rules:

* **C3′ depends on `gs::api` and the standard library only.** The test `gpusolver_app_include_check`
  (`cmake/app_include_check.cmake`) enforces this. A header in `src/app` may include only
  `"gpusolver/api/*.hpp"`, `"app/*.hpp"` and standard headers. A `.cpp` may also include the vendored
  `<nlohmann/json.hpp>`. Slint, platform headers and other third-party headers are rejected.
* **C10′ components receive display-ready data.** They get colours, labels and fractions in `[0, 1]`, and
  never see an engine index or a float array they would have to interpret. The one exception is
  `ActionChipData.action`, which carries the engine index back in `action-clicked`. Poker logic lives in
  C3′, where it is tested, and not in `.slint` code.
* **Threads.** Every C3′ model is UI-thread only, with one exception: `BrowserModel` runs its queries on
  its own `QueryWorker` thread and posts results back through a `UiPoster`. In the app the poster is
  `slint::invoke_from_event_loop`. In tests it is a `ManualPoster` that the test drains.

## 2. C3′ app core (`src/app/`, target `gpusolver_app`)

| Header | Contents | Notes |
|---|---|---|
| `cards.hpp` | `card_name`, `parse_card`, `combo_index` (lo·(101−lo)/2 + hi − 1), `combo_table`, `combo_mask`, `board_mask`, `class_table` (169 `HandClassInfo`), `class_of_combo`, `class_at(row, col)` | Card = 4·rank + suit (c d h s). Grid order is row-major A..2, with suited classes above the diagonal |
| `palette.hpp` | `Rgb` (hex, luminance, contrast, `legible_text`, `mix`, `argb`), `PaletteKey`, `PalettePreset` (classic / colour-blind, gui.md §2.13), `SizeShading`, `BandOrder`, `band_permutation`, `ActionPalette` (colour per action, overrides such as `"bet:75%"`), `HeatScale` (seq / div / pio stops) | Contract C6 (gui_presentation.md) |
| `format.hpp` | `Units` (chips, % pot, bb), `NumberFormat` (`fixed`, `percent`, `thousands`, `bytes`, `seconds`, `fraction`, `amount`, `ev`; `big_blind` divides bb amounts), `spot_big_blind(spot_json, fallback)` (gs.spot/1 `game.bb`, also inside a gs.spotdoc/1) | The one number formatter (gui.md §1.2 principle 4) |
| `hand_math.hpp` | `hand_row`, `present_at`, `matchups`; `class_grid` → 169 `ClassAggregate`; `range_summary` → `RangeSummary`; `class_detail` → `ClassDetail` with `ComboRow`s | Port of `HandMath.swift` (b845c16). EV and equity are weighted by reach × matchups (D6) |
| `grid_model.hpp` | `ViewMode`, `CellState`, `GridOptions`, `build_grid(NodeView, GridOptions)` → `GridModel` {169 `GridCell`, flattened `GridBand`s, `ActionChip`s, seat, title} | The render model of the strategy grid and the action summary. Value modes fill `GridCell.background` from a `HeatScale` |
| `view_state.hpp` | `Tab`, `GridSelection` (actor / all / seat), `ViewState` with `encode()` / `decode()` (`tab=browser&mode=strategy&grid=actor&units=chips`) | Persisted per window (gui.md §5.1) |
| `job_model.hpp` | `JobModel(engine_id)`: `build`, `go`, `stop`, `set_performance`, `close`, `set_setup_edited`; `poll()` → `Update{state_changed, progressed, new_log_lines, rebuilt}`; `poll_interval_s()` (0.1 s while active, 1 s idle: D5); `can(JobCommand)`, `progress`, `log` (capped at 5,000 lines), `status_line`, `solution()` | `command_result` reproduces C8 (`tests/fixtures/jobstate/transitions.json`). Commands never block |
| `browser_model.hpp` | `BrowserModel(UiPoster)`: `set_source(SolutionRef, path)`, `go_to`, `refresh(with_values)`, `take_action(engine_index)`, `up`, `root`, `back` / `forward`; `set_view`, `set_appearance` (`GridAppearance{palette, band_order, fill_by_weight, big_blind}`); `snapshot()` → `BrowserSnapshot{nav, grid, fields, epoch, latency_ms}`; `loading`, `error`, `on_changed` | Latest-wins: every request takes a new epoch and calls `Solution::cancel_before` (D7). One `navigate` round trip per request (D35). The grid is built on the query thread. **The grid always matches `view()` and `appearance()`:** an answer that was in flight across a `set_view` / `set_appearance` gets its grid re-derived on the UI thread when it is applied, and a view change that needs fields the pending query lacks sends a new query. `set_source` sets `appearance().big_blind` from the solution's spot (`game.bb`) |
| `query_worker.hpp` | `UiTask`, `UiPoster`, `QueryWorker` (serial thread), `ManualPoster` (tests) | |
| `settings.hpp` | `Settings{appearance, data, solver, files, shortcuts}`, `to_json` / `from_json` (lenient: unknown keys are ignored, bad values fall back to defaults), `load_settings` / `save_settings` (atomic tmp + rename), `engine_options()`, `targets()`, `action_palette()` | |
| `paths.hpp` | `home_dir`, `settings_dir` (macOS `~/Library/Application Support/iSolver`, Linux `$XDG_CONFIG_HOME/isolver`, Windows `%APPDATA%\iSolver`), `settings_file`, `default_library_root` (`~/Documents/iSolver`), `library_folder` | No POSIX-only calls |
| `commands.hpp` | `MenuId`, `MenuRole`, `Shortcut{key, primary, shift, alt, control}`, `Command{id, menu, title, shortcut, bare_key, role, group, since}`; `commands()` (the v0.1 catalog, gui.md §2.12), `find_command`, `shortcut_parts` (Slint `Keys::from_parts` order), `shortcut_text` (⌃⌥⇧⌘ on macOS, `Ctrl+Alt+Shift+` elsewhere), `duplicate_shortcuts` | `primary` means ⌘ on macOS and Ctrl elsewhere, which is Slint's `Control` |
| `undo.hpp` | `UndoStack<T>` (header-only) | |

### 2.1 Invariants the tests pin (`tests/app/`, 36 tests)

* **Cards and classes.** Combo order matches C1, and the 169 classes match the facade's class table.
  `parse_card` accepts `"10d"`.
* **Hand math.** Range summaries reproduce the engine's own per-seat combos, EV, equity and action
  frequencies on the C7 fixtures. The class grid's combos add up to the range, and blockers are counted.
  Matchups agree with a brute-force inclusion–exclusion.
* **Grid model** (`nav_root` fixture).
  * Each in-range cell's bands tile `[0, 1]` in display order, and the aggressive action comes first.
  * Cells that are out of range or blocked have no bands, and there are at most 8 bands per cell.
  * The chips' frequencies sum to 1.
  * Value modes give a value overlay and no bands. The non-acting seat gets a range only, with no chips.
* **JobModel.**
  * `command_result`, `state_name` and `solution_available` reproduce the C8 table.
  * On the stub engine, Build → Go → Finished produces one `rebuilt`, the same `Solution` for the life of
    the build, and a status line such as `it 30 … finished`.
  * The poll interval is 0.1 s while active and 1 s when idle.
  * A setup edit marks the job stale and blocks Go, and a failed build reports its error.
* **BrowserModel** (stub engine, `ManualPoster`).
  * Navigation covers take-action, back, forward, up and root; `up` adds a new history entry.
  * Latest-wins: after a burst of four `go_to` calls, only the last answer is applied.
  * An unknown path sets `error()` and keeps the previous grid.
  * A view change that needs no new fields sends no query. EV mode sends exactly one.
  * A view or appearance change while a query is in flight wins: after the late answer, the grid shows
    the new mode (Range: no bands), the new seat and the new band order. A switch to EV while a
    strategy-only refresh is pending sends a query, so the values arrive.
  * `set_source` takes the big blind from the spot (a stub spot with `game.bb` 5 gives 5).
  * Queries made while the solver runs are answered at batch boundaries.
  * Destroying the model with a query in flight returns promptly.
* **Format.** `spot_big_blind` reads gs.spot/1 and gs.spotdoc/1 and falls back on bad input.
* **Settings.** A round trip is lossless. Unknown keys and bad values fall back to the defaults. Save and
  load go through a temp file and a rename. Paths resolve per platform.
* **Commands.** Ids are unique, and no two commands share a shortcut. Glyph and text forms are pinned,
  for example ⌥⌘3 / Ctrl+Alt+3, ⌃⌘U, ⌥⌘↑ and a bare ⌫, along with the Slint key-part order
  (`Meta, Alt, Shift, Control, key`).

## 3. C10′ Slint components (`apps/isolver/ui/`)

Shared structs live in `types.slint`, and C++ sees them as generated classes in `app.h`.

| Struct | Fields |
|---|---|
| `GridCellData` | `label`, `state` (0 in range, 1 not in range, 2 blocked), `fill` (height fraction), `background`, `text-color`, `corner` (small value overlay, e.g. EV) |
| `GridBandData` | `cell` (grid index), `x0`, `x1` (fractions of the width), `color` |
| `ActionChipData` | `action` (engine index), `label`, `color`, `text-color`, `freq`, `freq-text`, `combos-text`, `ev-text` |
| `CardData` | `card` (−1 empty), `label`, `state` (0 available, 1 isomorphic, 2 dead, 3 current), `representative` |
| `ComboRowData` | `combo`, `state`, `bands: [GridBandData]`, `values: [string]` |
| `MenuEntry` | `id` (command id), `title`, `shortcut: keys`, `enabled` |

| Component | `in` properties | `out` / callbacks | S0 status |
|---|---|---|---|
| `StrategyGrid` | `cells: [GridCellData]` (169), `bands: [GridBandData]` (flattened, grouped by cell, display order), `pinned-cell`, `dimmed`, `show-labels`, `empty-text` | `out hovered-cell`; `cell-hovered(int)` (−1 on leave), `cell-clicked(int)`, `cell-double-clicked(int)` | **Complete.** Draws in four layers: backgrounds, bands, labels with a value overlay, and hatch plus outlines |
| `StrategyCell` | `bands`, `fill`, `label`, `label-color`, `state` | none | Complete |
| `ActionSummary` | `actions: [ActionChipData]`, `mix-bands`, `selected: [int]` | `action-clicked(int engine_index, bool add)` | Complete (the filter logic is S1) |
| `RangeGrid` | `weights: [float]` (169), `labels`, `editable`, `brush-weight`, `fill-color` | `paint(int class, float weight)`, `paint-finished()` | Stub (no brushes, locks or suit sub-grid) |
| `CardPicker` | `cards: [CardData]` (52, card order), `title` | `picked(int card)`, `typed(string)` | Stub (no metric colouring) |
| `BoardSlots` | `slots: [CardData]` (5), `editable` | `slot-clicked(int)` | Stub |
| `HeatLegend` | `stops: [color]`, `low-label`, `mid-label`, `high-label` | none | Stub. The value grid is `StrategyGrid` with no bands |
| `ComboDetail` | `title`, `rows: [ComboRowData]`, `columns: [string]`, `frozen` | `copy-requested()` | Stub (no sorting or ⌥-freeze) |

Windows (`app.slint` exports them):

* **`SpotWindow`.**
  * Menu bar: `menu-file`, `menu-edit`, `menu-view`, `menu-navigate`, `menu-tree`, `menu-solver` and
    `menu-help`, each of type `[[MenuEntry]]`, one inner list per separator-delimited section.
  * Grid, action and detail inputs: `grid-cells`, `grid-bands`, `grid-title`, `grid-dimmed`, `actions`,
    `mix-bands`, `action-rows` (table rows), `combo-title`, `combo-rows`, `combo-columns`.
  * Node and job state: `node-info`, `line-text`, `node-path`, `status-text`, `log-tail`, `error-text`,
    `can-build`, `can-go`, `can-stop`, `view-mode`, `frame-probe`, `pinned-cell` (bound to the grid's
    `pinned-cell`; the controller sets it on `cell-clicked` and clears it on `browser.escape`).
  * Out (for the feature gate's pointer events): `grid-x`, `grid-y`, `grid-width`, `grid-height`, the
    grid's rectangle in window coordinates.
  * Callbacks: `command(string id)` (every menu item and button), `node-entered(string)`,
    `cell-hovered(int)`, `cell-clicked(int)`, `action-clicked(int, bool)`, `take-action(int display_index)`.
  * Functions: `focus-node-field()`, `focus-browser()`.
* **`ShortcutsWindow`.** A filter `LineEdit` and a `StandardTableView` with the columns Menu, Command and
  Shortcut. It takes `rows` and reports `filter-edited(string)` and `sort(int column, bool ascending)`
  (from the table's `sort-ascending` / `sort-descending`, i.e. header clicks). Out: `table-x`, `table-y`,
  `table-width` for the gate.
* **`Gallery`.** Every component with sample data, for previews and screenshots.

### 3.1 Rules for the Slint side

1. **Use one flat repeater for bands.** `StrategyGrid` draws all bands of all cells from one
   `[GridBandData]` list. Nested repeaters, a cell list with a band list inside each cell, would re-create
   169 sub-trees on every update. With one flat list, a 10 Hz update while solving is a
   `VectorModel::set_row_data` per changed row (`GridAdapter::apply` in `apps/isolver/adapters.cpp`). The
   models are created once per window and never replaced.
2. **Commands are strings.** Menu items, buttons and shortcuts all call `command(id)` with the catalog id
   (`commands.hpp`). The menu bar is generated from the catalog, so the shortcut table, the menus and the
   shortcuts window cannot disagree.
3. **Bare keys live in a FocusScope, not in menus.** `1`–`9`, Backspace, Escape and Space are
   `KeyBinding`s in the browser's `FocusScope`, so they never fire while a text field has focus (U1-4).
   Their menu titles show the key as text, because a menu accelerator would fire everywhere.
4. **Value-initialise generated structs in C++.** Write `MenuEntry e{};`, not `MenuEntry e;`. Slint 1.19's
   `slint::Keys` has a defaulted constructor that leaves its inner flags indeterminate under
   default-initialisation. On macOS a garbage `Keys` crashed the app at launch (gui_s0.md §4.2).
