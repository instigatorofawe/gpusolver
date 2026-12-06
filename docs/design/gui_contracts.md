# GUI contracts C3′ and C10′ (S0, 2026-12-06; S1 and S2 additions 2026-12-06)

This file is S0's contract deliverable for revision 3 of the GUI (gui.md R3.2–R3.4), updated with what S1
added. It covers C3′, the toolkit-free app core in `src/app/`, and C10′, the Slint component interfaces in
`apps/isolver/ui/`. The headers and `.slint` files are the source of truth. This page lists what they promise
and the rules that later waves build on. Measurements and the feature gate are in [gui_s0.md](gui_s0.md); the S1
packages are in gui_s1_core.md, gui_s1_shell.md, gui_s1_components.md and gui_s1_integration.md; the S2
packages in gui_s2_u3.md, gui_s2_u4a.md, gui_s2_u4b.md and gui_s2_integration.md (§2.3, §3.3).

## 1. Layering

```
gs::api (C1, include/gpusolver/api)    engine facade: Job, Solution, NodeView, navigate, chance
  ^
src/app  (C3', library gpusolver_app)  models + formatting; std + gs::api only; unit-tested without a UI
  ^
apps/isolver (isolver_gui)             shell: App, Document windows, menus, dialogs, adapters (app core -> slint::Model)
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
| `commands.hpp` | `MenuId`, `MenuRole`, `Shortcut{key, primary, shift, alt, control}`, `Command{id, menu, title, shortcut, bare_key, role, group, since}`; `commands()` (the v0.1 catalog, gui.md §2.12), `find_command`, `shortcut_parts` (Slint `Keys::from_parts` order), `shortcut_text` (⌃⌥⇧⌘ on macOS, `Ctrl+Alt+Shift+` elsewhere), `duplicate_shortcuts` | `primary` means ⌘ on macOS and Ctrl elsewhere, which is Slint's `Control`. S1: 75 commands, new fields `submenu`, `checkable`, `browser_key` (§2.2) |
| `undo.hpp` | `UndoStack` (header-only, not a template): `push(label, undo, redo)` with closures, `undo` / `redo`, `undo_title` / `redo_title`, `clear`, `revision`; a limit (200) | S1 added groups and a clean mark (§2.2) |

`NodeIdForm` (Pio / canonical) moved from `settings.hpp` to `node_path.hpp` in S1; `settings.hpp` includes it,
so code that used it through `settings.hpp` still compiles.

### 2.1 Invariants the tests pin (`tests/app/`; 36 tests in S0, 85 after S1)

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

### 2.2 S1 additions

All UI-thread only unless noted. Additive: every S0 declaration is still there (except `NodeIdForm`'s move
above).

| Header | Contents | Notes |
|---|---|---|
| `app_model.hpp` | `AppPaths` (`settings_file`, `recent_file`, `state_file`, `recovery_dir`, `templates_dir`; `defaults()`, `under(dir)`); `AppModel(paths, poster, engine_id)`: `load`, `load_errors`, `settings()`, `recent()`, `ui_state()`, `favorites()`, `library_root()`; windows `new_window`, `new_from_template`, `open` (`.ispot` / `.json` → spot window, `.isol` → browse window; an open file returns its window), `find`, `close_window`, `windows`, `edit_as_new`; `quit_review`, `save_state`, `documents_to_reopen`, `recoveries`, `restore_recovery`; `update_settings`; callbacks `on_settings_applied`, `on_recent_changed`, `customize_env`; `add_favorite`, `is_favorite` | The app: one `Workspace` per window. `AppPaths` is filled before construction. `open()` restores the document's last node, view and panels from `UiStateStore`. A new library root moves the favorites and every window's proposed paths (U1-8) |
| `workspace.hpp` | `Workspace`, the model of one document window: `document()`, `job()`, `browser()`, `loader()`; browse mode (`open_solution`, `browse_mode`, `solution_file`, `solution_id`, `spot_as_new`); `tab` / `set_tab`, `Panels{node, combo, dock, log}` (all on by default) with `set_panels`, `encode_panels`, `decode_panels`; `zoom`; `set_text_input_active` (U1-4); `window_title`; commands `can(id)`, `is_on(id)`, `perform(id)`, `take_action_key(n)`; `answer(Answer)`, `save_to(path)`, `cancel_pending`, `has_pending`, `awaiting_save`, `go_targets`; `close_prompt`, `request_close`; `edit_spot`; `apply_settings`; `tick(now)` → `Tick{job, loader_changed, autosaved, solution_autosaved, prompt, close, next}`; `status_message`; `remember_ui_state`, `favorite_title`. Free function `is_window_command(id)` | `perform` never blocks: it returns an `Outcome{kind, status, prompt, save_kind, proposed}` with kind `kDone`, `kUnhandled` (an app-level id: the shell's), `kDisabled`, `kPrompt` (show `Prompt{kind, title, message, buttons, discard_title}`, then `answer`), `kNeedsPath` (save dialog for `SaveKind::kSpot` / `kSolution`, then `save_to` or `cancel_pending`) or `kClose`. One action pends at a time. The close guard covers unsaved and running solves and unsaved edits (D25, U1-5) |
| `workspace.hpp`: `WorkspaceEnv` | `engine_id`, `post_to_ui`, `library_root`, `recovery_dir`, `on_file_used`; launch overrides `adjust_options`, `adjust_targets`, `force_engine_id` | Filled by `AppModel`; the shell's `--engine`, `--backend`, `--threads`, `--target`, `--max-iters`, `--measure` go through `customize_env` |
| `spot_document.hpp` | `SpotDocument` (gs.spotdoc/1 `.ispot`; a bare gs.spot/1 also loads; `SavedSolution` list), `load_spot_document`, `save_spot_document` (stable pretty JSON), `solution_file_ref` / `resolve_solution_file`, `default_spot_document`; crash recovery `RecoveryEntry`, `list_recoveries`, `discard_recovery`; `DocumentModel` (undoable edits, Edited from the undo clean mark, save / save as with relative solution references re-based, recovery copies, `add_solution`, `reset`) | Only an `.ispot` saves in place; a `.json` goes through Save As (`<stem>.ispot`) |
| `ui_state.hpp` | `WindowFrame`, `ScreenRect`, `fit_to_screens`, `cascade`; `DocumentUiState{last_path, view, at, panels}`; `UiStateStore` (`frame` / `set_frame` per window kind, `split` / `set_split`, `document` / `set_document` per path, capped at 200, `open_documents`, `load`, `save`) | One `state.json` in the settings directory. `panels` is `Workspace::encode_panels` ("" = never recorded). `fit_to_screens` is unused by the shell (Slint has no screens API) |
| `solution_loader.hpp` | `SolutionLoader`: `start(file)` (probe, then open on a helper thread), `poll`, `phase()` (`kIdle`, `kProbing`, `kNeedsConfirmation`, `kOpening`, `kOpen`, `kFailed`), `confirm_open`, `cancel`, `probe`, `solution`, `error`, `solution_id`, `spot_json`, `status_text` | Browse mode (D24, §3.7: a file that does not fit in RAM waits for confirmation). **The destructor never waits**: a running probe or open is abandoned and its thread releases what it opened |
| `line_view.hpp` | `action_label`, `action_help`, `seat_name`; `LineItem`, **`LineBox`** (`kind`: decision / chance / fold / showdown, `path`, `pio_id`, `title`, `help`, `description`, `current`, `items`, `card`, `card_index`, `solved_as`, `isomorphic()`), `LineOptions`, `build_line`, `rebranch_path`; `NodePanel` (the node panel) | **The one line model.** `BrowserModel::line_boxes()` builds it and the `LineView` feed draws it. s1/core and s1/components each defined a `gs::app::LineBox` with different layouts (an ODR violation); they were merged here. `gs_header_union` (`cmake/GpusolverGui.cmake`) compiles one TU with every `src/app` header into `gpusolver_app_tests` (and one with every `apps/isolver` header into `isolver_gui`), so a clash like this fails to compile |
| `node_path.hpp` | C4 paths: `PathStep`, `parse_path`, `is_valid_path`, `format_path`, `format_step`, `dealt_cards`, `path_depth`; Pio ids both ways (`pio_node_id`, `path_from_pio` with the root stacks); `parse_node_input` (either form), `display_node_id(path, NodeIdForm)`; `NodeIdForm` | All 4241 vectors of `tests/fixtures/path` both ways |
| `browser_model.hpp` (extended) | `go_to_input(text)` (node field, either form), `rebranch(box, action)`, history access, `set_mode` / `set_units` / `cycle_units` / `set_grid` / `cycle_grid`, `line_boxes()`, `node_panel(NodeIdForm)`, `node_id()`, `root_stacks()`, `number_format()`, `grid_options()` (public: the heat legend's scale) | |
| `job_model.hpp` (extended) | `save_solution(file, mode)` on a helper thread, result in `poll()` (`Update::saved` / `save_failed`, `last_save()`); `saving()`; `has_unsaved_solve`, `is_solving`, `close_needs_confirmation`; stats and trace for the sparkline; `solver_thread_class()`, `solver_below_ui()` | `can(kGo)` / `can(kBuild)` are false while saving; a save marks the solve saved only if no Build / Go came after it. Closing detaches a running save |
| `commands.hpp` (extended) | 75 commands (42 in S0); `submenu` (Grid Player, Units, Cell Fill, Panels, Performance, Backend), `checkable`, `browser_key` (Space for Units); `kOpenRecentId`, `kLoadRangeId`, `kTemplatesId` anchors for the shell's dynamic items | The shell merges its own items (v0.2 / v0.3, window items, Revert, Analysis, Favorites) in `apps/isolver/shell_catalog.cpp`; a core id is never shadowed (`isolver_shell_tests`) |
| `undo.hpp` (extended) | `begin_group` / `end_group` / `in_group` (one undo step for several edits), `mark_clean` / `is_clean` (a clean mark that survives undo / redo and is lost when it becomes unreachable), `size` | Still a non-template class with closures |
| `settings.hpp` (extended) | Schema `isolver.settings/2` with step-by-step migration (newer files flagged, their unknown keys kept on save); new keys (heat palette, four-colour deck, action numbers, default save mode, document autosave and interval, solution autosave on finish (off, D25), reopen documents, number keys 1–9 take actions); `SettingsStore` (`current`, `load`, `save`, `update`, `subscribe` / `unsubscribe`: listeners fire only on a change) | |
| `recent_files.hpp`, `library.hpp`, `errors.hpp`, `file_io.hpp` | `RecentFiles` (newest first, limit 10, deduplicated, `recent.json`); library folders, `list_ranges` / `load_range_file` / `save_range_file`, `list_templates`, proposed save paths, `Favorites` (`favorites.json`); status code names, titles, `describe`, `AppError`; `read_file`, `write_file_atomic`, `sanitize_file_name`, `unique_path` | |
| `pk_cards`, `pk_combo`, `pk_grid`, `pk_line`, `pk_range`, `pk_samples` (`.hpp` / `.cpp`) | The PokerUI port behind the C10′ components (§3.2): `GridInteraction`, `ActionFilter` / `toggled` / `filter_view`, `cell_descriptions`, `value_scale`, `heat_legend`; `paint_class`, `RangeStroke`, `brush_preset`, `range_cells`; `picker_cards`, `CardTyping`, `board_slots`, `suit_color`; `combo_table`, `sort_combo_table`, `sort_on_click`, `combo_table_tsv`; `sparkline_points`, `sparkline_path`; `sample_node` | Unit-tested in `tests/app/test_app_pk_*` |

**C1 addition: `include/gpusolver/api/threads.hpp`** (G-QoS; every function `noexcept`, covered by the API
header and noexcept checks): `ThreadClass` (`kInteractive`, `kUserInitiated`, `kDefault`, `kUtility`,
`kBackground`), `thread_class_name`, `solver_thread_class(Performance)` (the engine's own mapping: Max →
interactive, Balanced → user-initiated, Background → utility), `kUiThreadClass`, `kQueryThreadClass`
(user-initiated: the QueryWorker and the save / open helper threads set it), `set_current_thread_class`,
`current_thread_class`, and `schedules_below(lower, higher)`, which says whether the platform actually orders
two classes. S1: on Linux only utility and background were below the UI (gui_s1_core.md §3). Since S2 the
Linux classes are per-thread nice offsets in the same order as macOS's QoS, so `schedules_below` follows the
class order on both; a raise takes effect on fresh threads (§2.3).

### 2.3 S2 additions

Additive unless noted; UI-thread only unless noted.

| Header | Contents | Notes |
|---|---|---|
| `spot_setup.hpp` (U3) | the Tab 1 field table (37 text fields; the index is the Slint `fields[]` index), field ↔ gs.spot/1 mapping, validation, flags and choices, swap, copy sizes, `check_spot` pointer → field | |
| `tree_tab_model.hpp` (U3) | `TreeTabModel` over a `Workspace`: drafts and revisions, coalesced undo (one typing burst = one step), sync, calculation fields (threads ≤ 1024, iterations ≤ 2³²−1), Load / Save range (`save_range(…, replace, &exists)` asks before replacing), templates, config text (`paste_config(text, log)` reports every importer note), board picker, the sheet, the estimate | Invalid drafts survive unrelated edits and block Build |
| `range_sheet.hpp` (U3) | `RangeSheet`: the §2.4 v0.1 editor with its own `UndoStack`; `close_sheet(true)` refuses an empty range (`sheet_error()`) | |
| `spot_estimate.hpp` (U3; integration) | `present_estimate` → `EstimateView{state, headline, rows, warnings}`, `EstimateWorker` (estimate on a worker thread, debounced, latest wins), `estimate_engine_id` (stub ids estimate as `hu_postflop`) | Rows: decisions, boards, memory, available, then with hybrid **GPU buffer** (Metal) or **GPU memory** (CUDA) and **backend**, from the engine's `details_json` (below) |
| `spot_templates.hpp` (U3) | built-in setups (keep board and rake) and file templates (replace everything) | |
| `card_nav.hpp` (U4a) | pure functions over canonical paths: `card_move_for`, `vertical_path` (innermost or, with `outer`, the earlier dealt card; wraps, skips dead cards, keeps the line below), `deal_path`, `choose_card_target`, `cut_at_token` | |
| `solution_sheet.hpp` (U4a) | display data of the Save Solution sheet (Standard; Full v0.2 and No rivers / No turns v0.3 disabled) and of an opened `.isol` (probe facts, memory line, browse banner) | Header members of the wrong type read as missing, never throw |
| `views.hpp` (U4b) | `view_column`, `node_values` (the NODE panel and its values note), `grid_heading`, `cell_menu` / `menu_targets`, `class_range_text`, `combo_tables_tsv` (widest header, values under their own columns), `initial_weights` / `folded_classes` (Show Folded Hands), `dock_tabs` | The display models of the browser views (gui.md §2.5–§2.7, §2.12) |
| `browser_model.hpp` (extended, U4a) | card navigation `can_move_card` / `move_card`, `choose_card_target` / `can_choose_card`, `open_chance_pick`, `pick_card`, `deal_typed_card`, `at_chance_node`, `notice()` (the deepest-common-node note), `root_board`; `busy(now)` → `{progress, dim, recheck_ms}` (`kSlowMs` = 150, the progress-bar-and-dim rule); history snapshots (`history_snapshot(i)`, kept for the newest `kKeptSnapshots` = 64 entries); `set_test_hold_queries` (the gate's held engine) | |
| `browser_model.hpp`: `fields_for` (integration) | **Always includes `kValues`** (stale values allowed, no pass forced), so the NODE panel has EV in every view; `kEquity` only in the Equity and EQR views | |
| `workspace.hpp` (extended) | `can` / `perform` for the eight card commands and `nav.choose_card` (U4a); `build_options()`, public (U3) | |
| `undo.hpp`, `library.hpp` (extended, U3) | `UndoStack::drop_redo()`; `range_file_path(root, relative)` | |
| `palette.hpp`, `grid_model.*` (extended, U4b) | `ActionPalette::heat` carries Settings ▸ Appearance ▸ heat palette; `value_heat_scale` shared by `build_grid` and `value_scale`; value views fill the whole cell | |

**C4 / E3 seam (U4a):** `nav::ValueSource::fill(at, suit_perm, query, view)`. A source that returns true owns
every value field. `HuBackend` now answers `resolve`, `canonical_path`, `line`, `chance`, `node` and
`navigate` through its `nav::Navigator`, behind the unchanged `gs::api` facade.

**C1 / engine options (engine follow-ups, eng_followups.md §1–§2):**
* The HU engine options' `"backend"` may be omitted: the engine then picks `cpu` or `hybrid` itself
  (multiplatform.md §5.7). The app's `Settings::engine_options()` and `isolver` always send it today, so the
  automatic choice is not reachable from either (open UX decision, gui.md R3.5).
* `estimate()`'s `details_json` gains `gpu_device`, `gpu_resident`, `gpu_max_buffer`, `fits_gpu`, `gpu_used`
  and `gpu` = {`fraction`, `boards`, `device_bytes`, `host_pinned_bytes`, `memory_available`, `host_bytes`}
  (Metal: {`fraction`} only). New warnings: "hybrid unavailable: the free GPU memory (...) holds no river
  board", "GPU memory: N% of the river boards on the GPU (...)" (only when the free memory lowers the share),
  "hybrid: the GPU share rounds to no river board", and "automatic backend: cpu (...)".

## 3. C10′ Slint components (`apps/isolver/ui/`)

Shared structs live in `types.slint`, and C++ sees them as generated classes in `app.h`.

| Struct | Fields |
|---|---|
| `GridCellData` | `label`, `state` (0 in range, 1 not in range, 2 blocked), `fill` (height fraction), `background`, `text-color`, `corner` (small value overlay, e.g. EV) |
| `GridBandData` | `cell` (grid index), `x0`, `x1` (fractions of the width), `color` |
| `ActionChipData` | `action` (engine index), `label`, `color`, `text-color`, `freq`, `freq-text`, `combos-text`, `ev-text` |
| `CardData` | `card` (−1 empty), `label`, `state` (0 available, 1 isomorphic, 2 dead, 3 current), `representative` |
| `ComboRowData` | `combo`, `state`, `bands: [GridBandData]`, `values: [string]` |
| `MenuEntry` | `id` (command id), `title`, `shortcut: keys`, `enabled`; S1: `checkable`, `checked` |
| `InfoRow` (S1) | `label`, `value` (key-value blocks: the tree tab's spot summary and stats) |
| `PathEntry` (S1) | `name`, `is-dir`, `detail` (the in-app path dialog) |
| `SparkData` (S1) | `commands`, `view-width`, `last-x`, `last-y`, `target-y`, `description` (one `Sparkline`'s inputs, from `sparkline_path`) |

| Component | `in` properties (S0) | `out` / callbacks (S0) | S0 status (S1: §3.2) |
|---|---|---|---|
| `StrategyGrid` | `cells: [GridCellData]` (169), `bands: [GridBandData]` (flattened, grouped by cell, display order), `pinned-cell`, `dimmed`, `show-labels`, `empty-text` | `out hovered-cell`; `cell-hovered(int)` (−1 on leave), `cell-clicked(int)`, `cell-double-clicked(int)` | **Complete.** Draws in four layers: backgrounds, bands, labels with a value overlay, and hatch plus outlines |
| `StrategyCell` | `bands`, `fill`, `label`, `label-color`, `state` | none | Complete |
| `ActionSummary` | `actions: [ActionChipData]`, `mix-bands`, `selected: [int]` | `action-clicked(int engine_index, bool add)` | Complete (the filter logic is S1) |
| `RangeGrid` | `weights: [float]` (169), `labels`, `editable`, `brush-weight`, `fill-color` | `paint(int class, float weight)`, `paint-finished()` | Stub (no brushes, locks or suit sub-grid) |
| `CardPicker` | `cards: [CardData]` (52, card order), `title` | `picked(int card)`, `typed(string)` | Stub (no metric colouring) |
| `BoardSlots` | `slots: [CardData]` (5), `editable` | `slot-clicked(int)` | Stub |
| `HeatLegend` | `stops: [color]`, `low-label`, `mid-label`, `high-label` | none | Stub. The value grid is `StrategyGrid` with no bands |
| `ComboDetail` | `title`, `rows: [ComboRowData]`, `columns: [string]`, `frozen` | `copy-requested()` | Stub (no sorting or ⌥-freeze) |

Windows (`app.slint` exports them). S1 replaced S0's `SpotWindow` with `DocumentWindow`
(`document_window.slint`: toolbar, tree and browser tabs, log pane, status bar, the menu bar from the merged
catalog) and added `SettingsWindow`, `AboutWindow` (with `AboutSlint`), `NumbersWindow`, `PathDialog`,
`ConfirmDialog` and the `AppMenu` global; the app windows inherit `AppWindowBase`
(`ui/platform/{macos,other}/`), which on macOS carries their own menu bar (gui_s1_shell.md §3). The S0
`SpotWindow` description below is kept as the record of S0:

* **`SpotWindow`** (S0; retired in S1).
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
* **`Gallery`.** Every component with sample data, for previews and screenshots. S1: page 0 is the S0
  overview (unchanged properties), pages 1–7 show the S1 components; `ComponentTestbed` is the window of
  `isolver-components --test`.

Since S1 the five S0 stubs are full components, and `LineView`, `Sparkline` and `WeightBar` are new
(§3.2). The flat-band rule (§3.1 rule 1) still holds: the action filter is a colour alpha in the same
`[GridBandData]`, not a per-cell sub-model.

### 3.1 Rules for the Slint side

1. **Use one flat repeater for bands.** `StrategyGrid` draws all bands of all cells from one
   `[GridBandData]` list. Nested repeaters, a cell list with a band list inside each cell, would re-create
   169 sub-trees on every update. With one flat list, a 10 Hz update while solving is a
   `VectorModel::set_row_data` per changed row (S0: `GridAdapter::apply` in `apps/isolver/adapters.cpp`;
   S1: `StrategyGridFeed::apply` in `component_adapters.cpp`). The models are created once per window and
   never replaced.
2. **Commands are strings.** Menu items, buttons and shortcuts all call `command(id)` with the catalog id
   (`commands.hpp`). The menu bar is generated from the catalog, so the shortcut table, the menus and the
   shortcuts window cannot disagree.
3. **Bare keys live in a FocusScope, not in menus.** `1`–`9`, Backspace, Escape and Space are
   `KeyBinding`s in the browser's `FocusScope`, so they never fire while a text field has focus (U1-4).
   Their menu titles show the key as text, because a menu accelerator would fire everywhere.
4. **Value-initialise generated structs in C++.** Write `MenuEntry e{};`, not `MenuEntry e;`. Slint 1.19's
   `slint::Keys` has a defaulted constructor that leaves its inner flags indeterminate under
   default-initialisation. On macOS a garbage `Keys` crashed the app at launch (gui_s0.md §4.2).

### 3.2 S1 component additions (from gui_s1_components.md §4.1)

All S0 properties and callbacks are unchanged. "Feed" is the adapter in `apps/isolver/component_adapters.hpp`
that fills them; each feed creates its models once and updates rows in place.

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
| `LineView` (new) | `boxes: [LineBoxData]`, `box-width` | `action-clicked(int box, int engine_action)`, `chance-clicked(int box)`, `box-clicked(int box)` | `LineFeed{boxes}`; `apply(const std::vector<gs::app::LineBox>&, four_color)` with the boxes of `BrowserModel::line_boxes()` (`line_view.hpp`, §2.2) |
| `Sparkline` (new) | `commands`, `view-width`, `last-x`, `last-y`, `target-y`, `tint`, `description`, `empty-text` | none | `sparkline_path(xs, ys, log, &target, width / height)`; the window passes a `SparkData` |

The component-only structs live in `components/line_view.slint`. `LineEntryData`: `action`, `label`,
`freq-text`, `color`, `taken`. `LineBoxData`: `kind` (0 decision, 1 chance, 2 terminal), `title`,
`entries: [LineEntryData]`, `card`, `card-color`, `isomorphic`, `description`, `current`.
`ComboRowData.state` keeps the S0 meaning (0 in range, 1 not in range, 2 blocked).

Rules added by S1:

* **Keys a component does not use are rejected**, so 1–9, Backspace, Escape and Space reach the window's
  `FocusScope` (§3.1 rule 3). A chip click does not take focus; the summary takes it only from Tab or
  `focus-summary()`. `CardPicker` passes only printable text to `typed()`.
* **Esc in the window** (`browser.escape`): `GridInteraction::clear()` first (pin and focus cell, then the
  selection; one level per press), and only when it returns false, the action filter (gui.md §2.5).
* **`accessible-role` must be constant** in Slint 1.19: state-dependent cells use a fixed role with
  `accessible-enabled`.
* **Give sized children an explicit position**: Slint centres a child that sets a size but no `x` / `y`.
* **Checkable std-widgets `Button`s and `ComboBox` assign their own state** (`checked`, `current-index`) and
  break a one-way binding; the shell binds the highlight to state only, and the combo two-way.
* Bound in the document window since the S1 integration: the grid (selection, focus, freeze, descriptions),
  the filter chips, `ComboDetail` (suit matrix, sorting, TSV copy), `LineView` (re-branch, box navigation),
  `HeatLegend` (EV / Equity / EQR / Range modes) and `Sparkline`. Bound since S2: `WeightBar` and the range
  editor (U3's range sheet), the line's card picker (U4a's `NavCardPicker`).

### 3.3 S2 additions (shell and components)

* **Globals** (one per window, exported from `app.slint`):
  * `TreeState` (`ui/tree/tree_state.slint`, U3): Tab 1's fields, flags, choices, overlays and estimate.
  * `BrowserNav` (`ui/browser/nav_state.slint`, U4a): history, node field, progress bar (`busy`) and grid
    dimming (`dim`, the 150 ms rule), the card picker, the browse banner, the open panel and the Save
    Solution sheet. Written by `NavController` and `SolutionFilesController`.
  * `ViewsBridge` (`ui/browser/views.slint`, U4b): every property and callback of the browser views (grid,
    NODE panel, VIEW column, action summary, combo detail, cell menu, dock) and a `ViewsGeometry` for the
    gate. **It is the views' contract.** The grid's dimming and "loading…" note follow `BrowserNav.dim`;
    `ViewsBridge.loading` is still set but not drawn (open, gui_s2_integration.md).
* **Components:**
  * `StrategyGrid`: `in outlined-cells: [int]` (Show Folded Hands, a 1 px `PkStyle.folded` outline) and a
    bottom-aligned colour layer at height = `fill` (value views use `fill` 1: the whole cell).
  * `LineView`: `out shift: length` (the strip's scroll when the line is wider than the view; box i starts
    at 6px + i × pitch − shift). `NavBar.line-x` is box 0's origin with the shift applied, so the card
    picker and the gate's clicks find a scrolled box.
  * New: `BrowserViews` (the view column, NODE panel, summary, combo detail and dock under `NavBar`),
    `NavBar`, `NavCardPicker`, `SaveSolutionSheet`, `OpenSolutionPanel`, `BrowseBanner`, and Tab 1's
    `SetupField`, `FlagBox`, `ChoiceBox`, `LinkButton`, `RangeSheet`, `BoardPicker`, `LoadRanges`,
    `SaveRange` (in-window overlays, not native popups).
* **Windows:**
  * `DocumentWindow`: `out tree-probe` and `focus-tree-tab()` (U3); `TreeTab`: `out probe` and
    `focus-tab()`. The probes are Tab 1's geometry for the gate.
  * `DocumentWindow` and `BrowserTab` **no longer carry the S1 view properties** (`grid-*`, `heat-*`,
    `actions`, `mix-bands`, `chip-*`, `combo-*`, `node-info`, `view-mode`, `pinned-cell`, `action-rows`,
    `show-node-panel`, `show-combo-detail`, and the cell / filter / combo callbacks). `log-lines` /
    `log-scroll-tick` stay (they feed the dock's Log).
* **Shell (`apps/isolver`):**
  * `App::reload_library()` re-reads templates and ranges and refreshes the menus; Tab 1's Save Range calls
    it, so File ▸ Load Range lists the new file.
  * Window teardown (Slint 1.19.1 runs a timer that an earlier callback of the same pass removed):
    `App::document_closed` destroys a closed Document from the event loop's queue
    (`slint::invoke_from_event_loop`), not from a 0 ms timer. `~Document` points the window's callbacks at
    nothing and releases the window component from the queue, one turn later. `NavController`,
    `SolutionFilesController` and `~BrowserViews` unbind their globals' callbacks; `TreeTabController`
    checks a liveness flag. Rule: nothing may call into a destroyed Document.
  * `Document::load_range` (the S1 clipboard placeholder) is gone; Tab 1 handles `file.range:N`.
  * `shell_catalog.cpp`: `kOwners` is empty; every v0.1 core command is live.
