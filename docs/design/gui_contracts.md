# GUI contracts C3′ and C10′ (S0–S3a, 2026-12-06; UX-2a tokens, 2026-12-07); v0.2 contracts (W1; status after wave A, wave B, E10 and E8b / E10b, 2026-12-07)

This file is S0's contract deliverable for revision 3 of the GUI (gui.md R3.2–R3.4), updated with what S1,
S2 and S3a added. It covers C3′, the toolkit-free app core in `src/app/`, and C10′, the Slint component
interfaces in `apps/isolver/ui/`. The headers and `.slint` files are the source of truth. This page lists
what they promise and the rules that later waves build on. Measurements and the feature gate are in
[gui_s0.md](gui_s0.md); the S1 packages are in gui_s1_core.md, gui_s1_shell.md, gui_s1_components.md and
gui_s1_integration.md; the S2 packages in gui_s2_u3.md, gui_s2_u4a.md, gui_s2_u4b.md and
gui_s2_integration.md (§2.3, §3.3); S3a in [gui_s3a.md](gui_s3a.md); the UX-2a design tokens in
[ux_tokens.md](ux_tokens.md) (§2.4, §3.4). The layout packages L1–L4 ([ui_layout_plan.md](ui_layout_plan.md))
will change the window and browser structure of §3.3 and record it in their results files.

§4 holds the **v0.2 engine contracts** written by W1 (gui.md §6.3): the C1 additions for hand categories,
runouts, line frequency, the tree outline, the browse-only open mode and the `Store`; C2's reserved
`tree.edits`; the C7 additions; and C11, the library index. E6, E7b and E9 are implemented and integrated in
v0.2 wave A ([v02_wave_a.md](v02_wave_a.md)); E7c, E8 and E2b in wave B ([v02_wave_b.md](v02_wave_b.md),
§4.10–§4.12); E10 node locking ([v02_e10_integration.md](v02_e10_integration.md), §4.13); E8b and E10b
([v02_e8b_e10b.md](v02_e8b_e10b.md), §4.11.1, §4.13). The v0.2 engine contracts are all implemented. U5, U7,
U9, U10, U11 and U15 consume them. W1's results are in [v02_w1.md](v02_w1.md).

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
| `palette.hpp` | `Rgb` (hex, luminance, contrast, `legible_text`, `mix`, `argb`), `PaletteKey`, `PalettePreset` (classic / colour-blind, gui.md §2.13; UX-2a adds `kWarm`), `SizeShading`, `BandOrder`, `band_permutation`, `ActionPalette` (colour per action, overrides such as `"bet:75%"`), `HeatScale` (seq / div stops; palettes `kStandard`, UX-2a `kRedGreen` (was the S2 "pio" ramp) and `kYellowRange`) | Contract C6 (gui_presentation.md); the UX-2a additions in §2.4 and ux_tokens.md §2.5 supersede C6's colours |
| `format.hpp` | `Units` (chips, % pot, bb), `NumberFormat` (`fixed`, `percent`, `thousands`, `bytes`, `seconds`, `fraction`, `amount`, `ev`; `big_blind` divides bb amounts), `spot_big_blind(spot_json, fallback)` (gs.spot/2 `game.bb`, also inside a gs.spotdoc/2) | The one number formatter (gui.md §1.2 principle 4) |
| `hand_math.hpp` | `hand_row`, `present_at`, `matchups`; `class_grid` → 169 `ClassAggregate`; `range_summary` → `RangeSummary`; `class_detail` → `ClassDetail` with `ComboRow`s | Port of `HandMath.swift` (b845c16). EV and equity are weighted by reach × matchups (D6) |
| `grid_model.hpp` | `ViewMode`, `CellState`, `GridOptions`, `build_grid(NodeView, GridOptions)` → `GridModel` {169 `GridCell`, flattened `GridBand`s, `ActionChip`s, seat, title} | The render model of the strategy grid and the action summary. Value modes fill `GridCell.background` from a `HeatScale` |
| `view_state.hpp` | `Tab`, `GridSelection` (actor / all / seat), `ViewState` with `encode()` / `decode()` (`tab=browser&mode=strategy&grid=actor&units=chips`) | Persisted per window (gui.md §5.1) |
| `job_model.hpp` | `JobModel(engine_id)`: `build`, `go`, `stop`, `set_performance`, `close`, `set_setup_edited`; `poll()` → `Update{state_changed, progressed, new_log_lines, rebuilt}`; `poll_interval_s()` (0.1 s while active, 1 s idle: D5); `can(JobCommand)`, `progress`, `log` (capped at 5,000 lines), `status_line`, `solution()` | `command_result` reproduces C8 (`tests/fixtures/jobstate/transitions.json`). Commands never block |
| `browser_model.hpp` | `BrowserModel(UiPoster)`: `set_source(SolutionRef, path)`, `go_to`, `refresh(with_values)`, `take_action(engine_index)`, `up`, `root`, `back` / `forward`; `set_view`, `set_appearance` (`GridAppearance{palette, band_order, fill_by_weight, big_blind}`); `snapshot()` → `BrowserSnapshot{nav, grid, fields, epoch, latency_ms}`; `loading`, `error`, `on_changed` | Latest-wins: every request takes a new epoch and calls `Solution::cancel_before` (D7). One `navigate` round trip per request (D35). The grid is built on the query thread. **The grid always matches `view()` and `appearance()`:** an answer that was in flight across a `set_view` / `set_appearance` gets its grid re-derived on the UI thread when it is applied, and a view change that needs fields the pending query lacks sends a new query. `set_source` sets `appearance().big_blind` from the solution's spot (`game.bb`) |
| `query_worker.hpp` | `UiTask`, `UiPoster`, `QueryWorker` (serial thread), `ManualPoster` (tests) | |
| `settings.hpp` | `Settings{appearance, data, solver, files, shortcuts}`, `to_json` / `from_json` (lenient: unknown keys are ignored, bad values fall back to defaults), `load_settings` / `save_settings` (atomic tmp + rename), `engine_options()`, `targets()`, `action_palette()` | UX-2a: `appearance.theme` (§2.4) |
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
* **Format.** `spot_big_blind` reads gs.spot/2 and gs.spotdoc/2 and falls back on bad input.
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
| `workspace.hpp` | `Workspace`, the model of one document window: `document()`, `job()`, `browser()`, `loader()`; browse mode (`open_solution`, `browse_mode`, `solution_file`, `solution_id`, `spot_as_new`); `tab` / `set_tab`, `Panels{node, combo, dock, log}` (all on by default) with `set_panels`, `encode_panels`, `decode_panels`; `zoom`; `set_text_input_active` (U1-4); `window_title`; commands `can(id)`, `is_on(id)`, `perform(id)`, `take_action_key(n)`; `answer(Answer)`, `save_to(path)`, `cancel_pending`, `has_pending`, `awaiting_save`, `go_targets`; `close_prompt`, `request_close`; `edit_spot`; `apply_settings`; `tick(now)` → `Tick{job, loader_changed, autosaved, solution_autosaved, prompt, close, next}`; `status_message`; `remember_ui_state`, `favorite_title`. Free function `is_window_command(id)`. S3a (`gui_s3a.md`): `Prompt::Kind::kBuildLargeMemory` / `Answer::kBuildAnyway` (Build memory preflight `> memory_warning` and `<= 95%` of available RAM) | `perform` never blocks: it returns an `Outcome{kind, status, prompt, save_kind, proposed}` with kind `kDone`, `kUnhandled` (an app-level id: the shell's), `kDisabled`, `kPrompt` (show `Prompt{kind, title, message, buttons, discard_title}`, then `answer`), `kNeedsPath` (save dialog for `SaveKind::kSpot` / `kSolution`, then `save_to` or `cancel_pending`) or `kClose`. One action pends at a time. The close guard covers unsaved and running solves and unsaved edits (D25, U1-5); Build preflight chains `kRebuildUnsaved` before `kBuildLargeMemory` and refuses `> 95%` with `kOutOfMemory` |
| `workspace.hpp`: `WorkspaceEnv` | `engine_id`, `post_to_ui`, `library_root`, `recovery_dir`, `on_file_used`; launch overrides `adjust_options`, `adjust_targets`, `force_engine_id`; S3a: optional `preflight_estimate` hook (overrides `gs::api::estimate()` for Build's memory preflight in tests) | Filled by `AppModel`; the shell's `--engine`, `--backend`, `--threads`, `--target`, `--max-iters`, `--measure` go through `customize_env` |
| `spot_document.hpp` | `SpotDocument` (gs.spotdoc/2 `.ispot`; a bare gs.spot/2 also loads; a gs.spot/1 or gs.spotdoc/1 fails with kFormat and "made by an older version of iSolver (gs.spot/1)", MC0b; `SavedSolution` list), `load_spot_document`, `save_spot_document` (stable pretty JSON), `solution_file_ref` / `resolve_solution_file`, `default_spot_document`; crash recovery `RecoveryEntry`, `list_recoveries`, `discard_recovery`; `DocumentModel` (undoable edits, Edited from the undo clean mark, save / save as with relative solution references re-based, recovery copies, `add_solution`, `reset`) | Only an `.ispot` saves in place; a `.json` goes through Save As (`<stem>.ispot`) |
| `ui_state.hpp` | `WindowFrame`, `ScreenRect`, `fit_to_screens`, `cascade`; `DocumentUiState{last_path, view, at, panels}`; `UiStateStore` (`frame` / `set_frame` per window kind, `split` / `set_split`, `document` / `set_document` per path, capped at 200, `open_documents`, `load`, `save`) | One `state.json` in the settings directory. `panels` is `Workspace::encode_panels` ("" = never recorded). `fit_to_screens` is unused by the shell (Slint has no screens API) |
| `solution_loader.hpp` | `SolutionLoader`: `start(file)` (probe, then open on a helper thread), `poll`, `phase()` (`kIdle`, `kProbing`, `kNeedsConfirmation`, `kOpening`, `kOpen`, `kFailed`), `confirm_open`, `cancel`, `probe`, `solution`, `error`, `solution_id`, `spot_json`, `status_text` | Browse mode (D24, §3.7: a file that does not fit in RAM waits for confirmation). **The destructor never waits**: a running probe or open is abandoned and its thread releases what it opened |
| `line_view.hpp` | `action_label`, `action_help`, `seat_name`; `LineItem`, **`LineBox`** (`kind`: decision / chance / fold / showdown, `path`, `pio_id`, `title`, `help`, `description`, `current`, `items`, `card`, `card_index`, `solved_as`, `isomorphic()`), `LineOptions`, `build_line`, `rebranch_path`; `NodePanel` (the node panel) | **The one line model.** `BrowserModel::line_boxes()` builds it and the `LineView` feed draws it. s1/core and s1/components each defined a `gs::app::LineBox` with different layouts (an ODR violation); they were merged here. `gs_header_union` (`cmake/GpusolverGui.cmake`) compiles one TU with every `src/app` header into `gpusolver_app_tests` (and one with every `apps/isolver` header into `isolver_gui`), so a clash like this fails to compile |
| `node_path.hpp` | C4 paths: `PathStep`, `parse_path`, `is_valid_path`, `format_path`, `format_step`, `dealt_cards`, `path_depth`; Pio ids both ways (`pio_node_id`, `path_from_pio` with the root stacks); `parse_node_input` (either form), `display_node_id(path, NodeIdForm)`; `NodeIdForm` | All 4241 vectors of `tests/fixtures/path` both ways |
| `browser_model.hpp` (extended) | `go_to_input(text)` (node field, either form), `rebranch(box, action)`, history access, `set_mode` / `set_units` / `cycle_units` / `set_grid`, `line_boxes()`, `node_panel(NodeIdForm)`, `node_id()`, `root_stacks()`, `number_format()`, `grid_options()` (public: the heat legend's scale) | |
| `job_model.hpp` (extended) | `save_solution(file, mode)` on a helper thread, result in `poll()` (`Update::saved` / `save_failed`, `last_save()`); `saving()`; `has_unsaved_solve`, `is_solving`, `close_needs_confirmation`; stats and trace for the sparkline; `solver_thread_class()`, `solver_below_ui()` | `can(kGo)` / `can(kBuild)` are false while saving; a save marks the solve saved only if no Build / Go came after it. Closing detaches a running save |
| `commands.hpp` (extended) | 75 commands (42 in S0); `submenu` (Grid Player, Units, Cell Fill, Panels, Performance, Backend), `checkable`, `browser_key` (Space for Units); `kOpenRecentId`, `kLoadRangeId`, `kTemplatesId` anchors for the shell's dynamic items | The shell merges its own items (v0.2 / v0.3, window items, Revert, Analysis, Favorites) in `apps/isolver/shell_catalog.cpp`; a core id is never shadowed (`isolver_shell_tests`) |
| `undo.hpp` (extended) | `begin_group` / `end_group` / `in_group` (one undo step for several edits), `mark_clean` / `is_clean` (a clean mark that survives undo / redo and is lost when it becomes unreachable), `size` | Still a non-template class with closures |
| `settings.hpp` (extended) | Schema `isolver.settings/2` (L1: `/3`, the theme stored only once picked) with step-by-step migration (newer files flagged, their unknown keys kept on save); new keys (heat palette, four-colour deck, action numbers, default save mode, document autosave and interval, solution autosave on finish (off, D25), reopen documents, number keys 1–9 take actions); `SettingsStore` (`current`, `load`, `save`, `update`, `subscribe` / `unsubscribe`: listeners fire only on a change) | |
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
| `spot_setup.hpp` (U3) | the Tab 1 field table (37 text fields; the index is the Slint `fields[]` index), field ↔ gs.spot/2 mapping (`seats[0]` OOP, `seats[1]` IP), validation, flags and choices, swap, copy sizes, `check_spot` pointer → field | |
| `tree_tab_model.hpp` (U3) | `TreeTabModel` over a `Workspace`: drafts and revisions, coalesced undo (one typing burst = one step), sync, calculation fields (threads ≤ 1024, iterations ≤ 2³²−1), Load / Save range (`save_range(…, replace, &exists)` asks before replacing), templates, config text (`paste_config(text, log)` reports every importer note), board picker, the sheet, the estimate | Invalid drafts survive unrelated edits and block Build |
| `range_sheet.hpp` (U3) | `RangeSheet`: the §2.4 v0.1 editor with its own `UndoStack`; `close_sheet(true)` refuses an empty range (`sheet_error()`) | |
| `spot_estimate.hpp` (U3; integration; S3a) | `present_estimate` → `EstimateView{state, headline, rows, warnings}`, `EstimateWorker` (estimate on a worker thread, debounced, latest wins, carries request key to drop stale answers), `estimate_engine_id` (stub ids estimate as `hu_postflop`); S3a: `MemoryCheck { kOk, kWarn, kExceeds }`, `kMemoryRefuseFraction = 0.95`, `check_memory`, `estimate_host_bytes` (accounts for arena + `gpu.host_bytes`/`host_pinned_bytes`, `tree_bytes`, `value_bytes`) | Rows: decisions, boards, memory, available, then with hybrid **GPU buffer** (Metal) or **GPU memory** (CUDA) and **backend**, from the engine's `details_json` (below) |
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

### 2.4 UX-2a additions (design tokens; ux_tokens.md)

Additive; the defaults keep the S2 look until the layout packages migrate the screens (ux_tokens.md, "Defaults
until the layout packages").

| Header | Contents | Notes |
|---|---|---|
| `palette.hpp` | `UiTheme {kLight, kDark}`; `PalettePreset::kWarm` (the approved action colours, ux_tokens.md §2.5); `HeatScale::Palette::kRedGreen` (9 stops) and `kYellowRange` (Range view); `default_palette_preset(theme)`, `default_heat_palette(theme)`; the warm bet ramp and relative shading rule (`s0..s(max(3, n−1))`, capped at `s5`); `not_in_range_color(theme)`, `not_in_range_pair_color(theme)`, `yellow_range_in_color`, `deck_suit_colors(four_colour)`; `ActionSwatch`, `ActionPalette::for_theme`, `label_ink(key)` / `label_inks(actions)` (black unless white has the higher WCAG contrast, recomputed whenever the preset or an override changes), `swatch` / `swatches` | `src/app/palette.cpp` is the single source of data colours; tested in `test_app_palette.cpp` |
| `settings.hpp` | `appearance.theme` (`"light"` default / `"dark"`; drives only the token layer until the screens are migrated); palette value `"warm"`; heat value `"red-green"` (S2's `"pio"` is read as an alias and rewritten) | `palette` stays `classic`, `heat_palette` `standard` and the deck two-colour until the layout packages flip them (ux_tokens.md decisions 1, 5, 12) |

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
(`document_window.slint`: tree and browser tabs, log pane, status bar, the menu bar from the merged
catalog; since L1 a tab strip and no toolbar, `ui/chrome/`) and added `SettingsWindow`, `AboutWindow` (with `AboutSlint`), `NumbersWindow`, `PathDialog`,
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
    gate. **It is the views' contract.** The grid's dimming and "loading…" note follow `BrowserNav.dim`.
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

### 3.4 UX-2a additions: the token layer (ux_tokens.md §2)

* **Files** (`apps/isolver/ui/tokens/`, re-exported by `tokens.slint`): `primitives.slint` (layer 1, the only
  literals: neutrals, status colours, data-colour placeholders, type sizes, weights, line heights, spacing,
  radii, strokes, sizes, opacities); `theme.slint` (layer 2: `ThemeId`, `ThemeState`, the semantic globals
  `Surface`, `Ink`, `Border`, `Accent`, `Status`, `GridColors`, `CardColors`, `Type`, `Space`, `Radius`,
  `Stroke`, `Size`, `Opacity`, the `ActionColor {fill, ink}` struct, the `DataColors` global and the
  `ThemeSync` component); `text.slint` (layer 3a: `Tone`, `Caption`, `Body`, `Emphasis`, `PanelHeader`,
  `Title`, `Display`, `Numeric`); `controls.slint` (layer 3b: `Panel`, `ButtonVariant`, `PkButton`, `PkField`,
  `PkTab`, `TableRow`, `ActionChip`, `LegendBar`, `TreeChip`). `app.slint` exports `ThemeId`, `ThemeState`,
  `ActionColor` and `DataColors`.
* **C++ pushes the data.** Globals are per window, so the app pushes `ThemeState.id` and `DataColors` (one
  `ActionColor` per action key from the active preset with its overrides; `ev-ramp` (9 samples) and
  `range-ramp` (5) of the current heat palette; `suits` of the deck setting) to every window on creation and on
  every settings change (`apps/isolver/app.cpp`).
* **One `ThemeSync {}` per window** that uses the tokens: it sets the std widgets' `Palette.color-scheme` from
  `ThemeState` at creation and on every theme switch, and is the only token-side writer of it.
* **Widget style pinned:** `SLINT_STYLE` is `fluent` on every OS (`cmake/GpusolverGui.cmake`).
* **Lint (`isolver_token_lint`, `tools/isolver/lint_tokens.py`).** Outside `ui/tokens/`: raw colours (T1), raw
  `font-size` (T2) and numeric weights or string families (T3) are errors (files present before UX-2a carry
  per-file baseline counts for these too, which may only go down and reach zero in L1–L4); raw layout `px`
  (T4) and `Palette.color-scheme` assignments (T5) are ratcheted per file against
  `tools/isolver/token_lint_baseline.json` (a count above or below its baseline fails; `--update-baseline`
  only lowers counts). Escape hatch: `// token-lint: allow(<reason>)`, counted per file. Rule for every later
  package: new or rewritten `.slint` code uses tokens, and the baseline only goes down. The existing screens
  (`Theme`, `PkStyle`) are migrated by the layout packages L1–L4: the colour / font / weight counts (T1–T3) and
  the T5 entries reach zero with L4; layout `px` (T4) stays a per-file ratchet, lowered by each package
  (ux_tokens.md decision 15, §3 step 4).
* **Test:** `isolver_token_tests` (headless window `apps/isolver/tests/token_check.slint` instantiating every
  layer 2 / 3 token).

### 3.5 Adding a package: sources, gate steps, preflop choices (health1, 2026-12-10)

Rules for every later package, so that two packages in flight do not edit the same lines (health1.md
"Conflict hotspots"):

* **Sources.** `src/app`, `tests/app`, `apps/isolver`, `src/mccfr_engine`, `tests/mccfr_engine`, `tests/` and
  `tests/api` are globbed (`gs_glob_sources`, cmake/GsSources.cmake): a new `.cpp` there is built by the next
  `cmake --build`, no list to edit. Only a file that belongs to another target or platform is named, in that
  directory's `EXCLUDE` list (a stale entry fails the configure step).
* **Gate steps.** A package's GUI gate steps live in their own `apps/isolver/gate_<pkg>.cpp`, which registers
  them at namespace scope: `const GateStepRegistration kGateSteps(<key>, "<pkg>", add_<pkg>_steps);`
  (gate_steps.hpp; `add_<pkg>_steps(const GateHooks&)` needs no header). The gate runs the sets in ascending key
  order; keys in use: `grep -n GateStepRegistration apps/isolver/*.cpp` (S1 100 ... UA6 2300). A set that must
  run last takes the next free hundred; one that must run between two others takes a key between theirs. Two
  sets with one key abort the gate at start, so a merge that collides shows at once. gate.cpp and
  gate_core.hpp are the S1 gate's own (its state, helpers and the registry), not for packages.
* **Preflop tab choices.** A choice or flag of the preflop setup tab is one entry in
  `PreflopTabModel::find_choice` / `find_flag` (src/app/preflop_tab_model.cpp): id, items, chosen item, enabled,
  edit.

## 4. v0.2 engine contracts (W1, 2026-12-06; status after wave A, wave B, E10 and E8b / E10b, 2026-12-07)

W1 (gui.md §6.3) freezes what the v0.2 engine packages implement and the v0.2 UI packages consume. Wave A
(`v02_wave_a.md`, 2026-12-06) implemented E6, E9 and E7b; wave B (`v02_wave_b.md`, 2026-12-07) E7c, E8 and
E2b (§4.10–§4.12); then E10 (§4.13) and E8b / E10b (§4.11.1, §4.13). All of them are implemented. The headers in `include/gpusolver/api/`
are the source of truth for names and types; this section gives the semantics. Every addition is additive
(new fields at the end of a struct, new functions), `noexcept`, and covered by `gpusolver_api_header_check_*`
and `gpusolver_api_noexcept_check`. A change to anything here goes first as a small PR to this section and its
tests, as for C1–C9 (gui.md §6).

### 4.1 Summary

| Addition | Where | State (2026-12-07) | Implements | Consumes |
|---|---|---|---|---|
| `CategoryDefs`, `CategoryDef`, `CategoryKind`, `MadeCategory`, `DrawFlag`, `DrawClass`, `kNoCategory`; `category_defs()`, `draw_class_of()` | types.hpp, poker.hpp | **implemented (W1)** (a fixed table, `src/api/categories.cpp`) | – | U7, E7b (`summary/categories`) |
| `Categories::draw_class`; `classify_board`; `kCategories` in `NodeView` (`made_category`, `draw_flags`) | poker.hpp, types.hpp | **implemented (E6)** (`v02_e6.md`) | E6 | U7 |
| `RunoutQuery`; `RunoutRow` / `RunoutReport` fields; `Solution::runouts(const RunoutQuery&)` | types.hpp, engine.hpp | **implemented (E9)** (`v02_e9.md`) | E9 | U10 |
| `Fields::kLineFreq`, `NodeHeader::line_freq` | types.hpp | **implemented (E9)** (`v02_e9.md`; filled by `navigate()` and `node()`) | E9 | U10 |
| `OutlineNode` / `TreeOutline` fields, `kOutlineMaxNodes`; `spot_outline()` | types.hpp, engine.hpp | **implemented (E9, E8)** (`v02_e9.md`; E8 applies `tree.edits` first, §4.11; E8b adds `action_provenance`, §4.11.1) | E9, E8, E8b | U9 |
| `kLoadDefault`, `kLoadBrowseOnly`; `SolutionProbe` fields; `Job::build_from_file()` | engine.hpp | **implemented (E7b, E7c)** (`v02_e7b.md`; hybrid continuation and errors through `Progress::error` since E7c, §4.10) | E7b, E7c | U4a's open sheet, U5 |
| `Store::get_json`, `scan`, `tags_json`, `library_root`; `StoreScan`, `ScanIssue`; JSON documents | engine.hpp, types.hpp, `schemas/gs.store.v1.json` | **implemented (E7b)** (`v02_e7b.md`) | E7b | U5, Study |
| C11 index schema | `schemas/gs.index.v1.sql` | **implemented (E7b)** (DDL frozen in W1, checked by `gpusolver_index_schema`, built in `src/store/`) | E7b | U5 (through `Store`), Study |
| C2 `tree.edits` ops; `describe_tree` | `schemas/gs.spot.v1.json`, engine.hpp, types.hpp | **implemented (E8)** (`v02_e8.md`, §4.11) | E8 | U9 |
| `Solution::save` (Save As); typed build errors | engine.hpp | **implemented (E7c)** (`v02_e7c.md`, §4.10) | E7c | U5, the Save Solution sheet |
| `Fields::kMatchups`, `action_freq_real`, EQR fields; `ValueRefreshOptions`, `Job::set_value_refresh`, `Progress::auto_value_pass*` | types.hpp, engine.hpp | **implemented (E2b)** (`v02_e2b.md`, §4.12) | E2b | U15 |
| Node locking: `check_locks` / `apply_locks` / `clear_locks` / `get_locks`, `LockResult`, `LockError`, `adjust_lock_strategy`, `Targets::target_seat`, gs.sol `locks` | engine.hpp, types.hpp, `schemas/gs.locks.v1.json` | **implemented (E10, E10b)** (`v02_e10_integration.md`, `v02_e8b_e10b.md`, §4.13) | E10, E10b | U11 |
| Bet-size provenance: `SizeSource`, `SizeSourceKind`, `ActionProvenance`, `OutlineNode::action_provenance`, gs.sol `tree_provenance` | types.hpp, `schemas/gs.tree_provenance.v1.json` | **implemented (E8b)** (`v02_e8b_e10b.md`, §4.11.1) | E8b | U9 |
| Preflop `describe_tree` / `spot_outline` (rules trees with `tree.edits`): `OutlineNode::selector`, `rule`, `edits`, `base_actions`, `pot_type`; `SizeSource::rule_index`, `clamped_max`; `SizeSourceKind::kPreflopRule`, `kPreflopCap`, `kEditSetMenu`, `kEditPattern`; `PreflopEditStatus`, `TreeDescription::preflop`, `edits`, `flop_roots_by_pot_type`, `allin_by_players` | types.hpp, engine.hpp | **implemented (MC21a, 2026-12-12)** (`mc21.md` §7.2, §4.11.2) | MC21a | MC21b (the Preflop Tree Editor) |
| Preflop outline subtree counts and the decisions edits apply at: `OutlineNode::subtree_decisions`, `subtree_flop_roots`; `PreflopEditedNode`, `TreeDescription::edited` | types.hpp | **implemented (MC21b, 2026-12-12)** (§4.11.2) | MC21b | the Preflop Tree Editor, the preflop setup tab |
| `NodeFlags`, `PostflopState`, `NodeView::flags` / `live_seats`, `ChanceView::postflop*`; `live_seat_view()` | types.hpp, poker.hpp | **implemented (UA1 stage 1, 2026-12-09)** (`ua1.md`, §4.15) | UA1 | UA1 stage 2 |
| `OpenOptions`, `solution_open(file, OpenOptions, out)` | engine.hpp | **implemented (UA1 stage 2, 2026-12-09)** (`ua1.md` §2, §4.15) | UA1 | File ▸ Find Abstraction File… |
| `NodeView::ev_se`, `NodeView::action_ev_se` | types.hpp | **implemented (MC19, 2026-12-09)** (`mc19.md`, §4.17) | MC19 | the app's ± and uncertain EVs |
| `LbrQuery`, `LbrReport`, `Solution::lbr`; the `gs.lbr/1` report | types.hpp, engine.hpp | **implemented (MC12a, 2026-12-09)** (`mc12a.md`, §4.19) | MC12a | V7 (`mc12a_lbr`); a future exploitability panel |
| `LbrQuery::samples`, `boards`; `Solution::lbr` on 3+ seats (multiway `gs.lbr/1`); `H2hQuery`, `H2hReport`, `Solution::head_to_head`; the `gs.h2h/1` report | types.hpp, engine.hpp | **implemented (MC12b, 2026-12-10)** (`mc12b.md`, §4.19b) | MC12b | V8 / MC17 (`mc12a_lbr`) |
| `AbstractionPreset`, `abstraction_presets()`, `AbstractionFileState`, `abstraction_cache_entry()` | engine.hpp | **implemented (UA3, 2026-12-09)** (`ua3.md`, §4.20) | UA3 | the preflop setup tab's Postflop section |
| C7 additions | `tests/fixtures/{api,categories,store}` | **updated (E6, E9)**: `v02_nav_categories_X_B18_C_D8d.json` (real) and `dump_fixtures` calling E9's queries (§4.8) | E6, E9 | UI tests, previews |

`Capabilities.runouts` is **true** for heads-up postflop solutions (since E9) and MC10 blueprints (since UA1; other
preflop solutions report false, mccfr.md §7, mc7.md §8 merge note 10; per node see `NodeFlags::runouts`, §4.15), `tree_editing` **true** (since E8) and `node_locking` **true**
for solves (since E10; false on opened files, which refuse lock changes). The UI enables
Analysis ▸ Runouts, View ▸ Line Frequency Overlay and Tree ▸ Tree Editor… by capability, never by engine id
(gui.md §5.3).

### 4.2 Hand categories (C1, for E6 and U7)

Every combo at a node gets **one made category** (exclusive, `MadeCategory`, a `uint8_t`) and **any number of
draw flags** (`DrawFlag` bits, a `uint16_t`). The Range Explorer's Draws tab needs one row per combo, so the
flags map to one **draw class** by a fixed precedence (`draw_class_of`). `category_defs()` returns the three
tables with stable ids, machine keys, English labels, a group and a display order. The values are stored
(`summary/categories`, the index, `FilterSet` links), so an id is never renumbered or reused: a later scheme
(`"nlhe/2"`) only appends entries, and `order` lets it insert one in between for display. Keys are the
stable names for anything textual (FilterSet, CSV headers, UPI); a filter names its kind too, because
`flush_draw`, `4out_straight_draw`, `8out_straight_draw`, `nut_flush_draw` and `overcards` are both flag and
class keys. Keys marked Pio are PioSOLVER's published category names (gui_presentation.md §7 item 13); the
others are ours, in the same style, because Pio's full list is not public.

**Definitions** (board = the node's board, 3 to 5 cards, display suits; "hole" = the combo's two cards;
`b1 > b2 > …` = the **distinct** board ranks, high to low).

*Board-plays rule.* A made category counts only what the hole cards add: a pair, two pair, trips, a straight,
flush, full house or quads that the board makes by itself does not count, and the combo is classified by what
its hole cards add on top (on 8s9hTcJdQs, AA is an overpair; on QsQhQd, AK is ace high). A category of
straight or better needs a five-card hand that uses at least one hole card and beats the board's own best
hand. Categories are checked from the strongest down; the first that holds is the combo's.

| id | key | Label | Group | Holds when |
|---|---|---|---|---|
| 19 | `straight_flush` (Pio) | Straight flush | straight_flush | a straight flush with a hole card |
| 18 | `quads` (Pio) | Quads | quads | four of a kind with a hole card |
| 17 | `top_fullhouse` (Pio) | Top full house | full_house | a full house with a hole card whose three of a kind is `b1` |
| 16 | `fullhouse` | Full house | full_house | any other full house with a hole card |
| 15 | `flush` | Flush | flush | a flush with a hole card |
| 14 | `straight` | Straight | straight | a straight with a hole card |
| 13 | `set` | Set | three_of_a_kind | a pocket pair whose rank is on the board once |
| 12 | `trips` | Trips | three_of_a_kind | one hole card matches a rank the board has twice |
| 11 | `two_pair` | Two pair | two_pair | both hole cards (different ranks) pair board ranks |
| 10 | `overpair` | Overpair | pair | a pocket pair above `b1` |
| 9 | `top_pair_top_kicker` | Top pair, top kicker | pair | a hole card pairs `b1` and the other is the highest rank not on the board |
| 8 | `top_pair` | Top pair | pair | a hole card pairs `b1` (any other kicker) |
| 7 | `pp_below_top_pair` | Pocket pair below top pair | pair | a pocket pair between `b2` and `b1` (below `b1` when the board has one rank) |
| 6 | `second_pair` | Second pair | pair | a hole card pairs `b2` |
| 5 | `third_pair` | Third pair | pair | a hole card pairs `b3` |
| 4 | `underpair` | Underpair | pair | a pocket pair below `b2` |
| 3 | `low_pair` | Low pair | pair | a hole card pairs `b4` or lower (turn and river boards) |
| 2 | `ace_high` (Pio) | Ace high | high_card | none of the above; a hole card is an ace |
| 1 | `king_high` (Pio) | King high | high_card | none of the above; the highest hole card is a king |
| 0 | `nothing` (Pio) | Nothing | high_card | none of the above; the highest hole card is a queen or lower |

A combo that conflicts with the board has `kNoCategory` (255) and no flags; its draw class is `kNoCategory`
too.

**Draw flags** (flop and turn only: on the river every flag is 0). An **out rank** is a rank `r`, with at
least one unseen card, such that adding one card of rank `r` gives a straight (A-2-3-4-5 counts) that the
board plus that card alone does not contain. Straight flags need a made category below `straight`; flush
flags a made category below `flush`.

| bit | key | Label | Holds when |
|---|---|---|---|
| 0 | `flush_draw` (Pio) | Flush draw | a suit has exactly four cards among board and hole, at least one of them a hole card |
| 1 | `nut_flush_draw` | Nut flush draw | `flush_draw`, and the combo's highest hole card of that suit is the highest rank of the suit not on the board (bit 0 is set too) |
| 2 | `backdoor_flush_draw` | Backdoor flush draw | flop only, no `flush_draw`: a suit has exactly three cards among board and hole, at least one a hole card |
| 3 | `8out_straight_draw` (Pio) | Open-ended (8 outs) | two or more out ranks (open-ended, or a double gutshot) |
| 4 | `4out_straight_draw` (Pio) | Gutshot (4 outs) | exactly one out rank |
| 5 | `backdoor_straight_draw` | Backdoor straight draw | flop only, neither bit 3 nor 4: two more cards of two ranks give a straight that the board plus those two cards does not contain |
| 6 | `overcards` | Two overcards | made category `nothing`, `king_high` or `ace_high`, and both hole ranks are above `b1` |

**Draw classes** (`draw_class_of(flags)`: the first that holds, top to bottom):

| id | key | Label | Holds when |
|---|---|---|---|
| 7 | `combo_draw` (Pio) | Combo draw | `flush_draw` and (`8out_straight_draw` or `4out_straight_draw`) |
| 6 | `nut_flush_draw` | Nut flush draw | `flush_draw` and `nut_flush_draw` |
| 5 | `flush_draw` (Pio) | Flush draw | `flush_draw` |
| 4 | `8out_straight_draw` (Pio) | Open-ended (8 outs) | `8out_straight_draw` |
| 3 | `4out_straight_draw` (Pio) | Gutshot (4 outs) | `4out_straight_draw` |
| 2 | `backdoor_draw` | Backdoor draw | `backdoor_flush_draw` or `backdoor_straight_draw` |
| 1 | `overcards` | Overcards | `overcards` |
| 0 | `no_draw` (Pio) | No draw | otherwise |

**Where they appear (implemented in E6, `include/gpusolver/hand_categories.hpp` / `src/core/hand_categories.cpp`).**
* `NodeView::made_category` and `draw_flags` (query `kCategories`): 1326 each, combo order, display suits, the
  node's board (a chance node uses the board before its deal; tested in `api_e6_nodeview_categories_hu`). They
  do not depend on the seat, so there is one row, not `seats × 1326`. The Range Explorer's per-category rows
  (share of range, frequency and EV per action) are aggregated in the app core from these and the 1326 arrays
  it already has (D6), not by the engine.
* `classify_board(board)` (any thread, no job): the same three per-combo vectors, `made_names` /
  `draw_names` = the keys by id / bit, and `draw_class` = `draw_class_of(draws)` per combo. A board of another
  length, a repeated card or a card outside 0–51 gives `kInvalidArgument`.
* `summary/categories` (gs.sol, hook in E7b; contract still open, `v02_wave_a.md §3.7`) will store ids of
  scheme `nlhe/1`.

**Verification.** `tests/fixtures/categories/vectors.json` is the hand-written board suite of gui.md §6.3's
acceptance (38 vectors; every made category, every flag and class, the board-plays rule, the river rule,
blocked combos). E6's classifier must reproduce every vector; `api_v02_category_vectors_consistent` already
checks that the vectors use only table keys and that their draw classes follow `draw_class_of`. If E6 finds a
vector or a definition wrong, the vector, this table and the test change together in one PR.

### 4.3 Runouts and line frequency (C1, for E9 and U10)

**Templates** (node_paths.md §4): a canonical path with exactly one `D*` step, for example `X/B18/C/D*/X`
(the node after OOP checks on every turn card) or `X/X/D8d/X/X/D*` (every river after 8d). The part before
`D*` is the **chance path**; the whole template with a card in place of `*` is a row's **target**. The steps
after `D*` must exist under every available card (actions do not depend on the card); the target may be any
node kind.

`Solution::runouts(const RunoutQuery&)` answers in **one worker round trip** (live and running: at the next
batch boundary, like `navigate`) and honours the cancellation watermark: `epoch` below it gives `kCancelled`.
The two-argument form is the same query with epoch 0. `fields`: `kStrategy` → `action_freq`; `kValues` →
`seat_ev`, `action_ev_avg` (internally includes `kActionValues` so `action_ev_avg` is filled; stale values
allowed unless `allow_stale_values = false`, as `NodeQuery`); `kEquity` → `seat_equity`. Opened `.isol` files
also carry per-node values and equity since E7b (`v02_wave_a.md §3.3`). Errors: no `D*` or more than one →
`kInvalidArgument` (location = the template); a step that does not exist → `kNotFound` (location = the
token); the chance path is not a chance node → `kInvalidArgument`.

`RunoutReport`: `rows` has **52 rows in card-index order**. A dead card (on the board or dealt earlier on the
path) has `available = false`, `state = kDead`, an empty `path` and empty vectors. An available card has
`state` and `representative` as `ChanceView` at the chance node; **each card's numbers are its own
`navigate()`** (an isomorphic card's equal its representative's only within the solve's suit symmetry, i.e.
float drift of separately solved suit-swapped hands, `v02_e9.md §2 item 3`). `actions`, `target_kind`, `actor`,
`seats`, `iteration`, `values_iteration`, `values_stale`, `values_estimated` describe the targets (the same
for every card). Per row:

* `path`: the target in display suits; the UI navigates there on a click.
* `action_freq`, `seat_ev`, `seat_equity`, `action_ev_avg`, `seat_combos`: exactly the `NodeView` fields of
  the same names at `path` (nodeview.md §4–§5), as a `navigate(path)` would return them.
* `weight`: the probability of this card given that both seats reach the chance node,
  `weight_c = M(chance path + D<c>) / Σ_c' M(chance path + D<c'>)`, where for a node `x`
  **`M(x)` = Σ over card-disjoint combo pairs (h0, h1), both present at x, of reach0(h0) × reach1(h1)** (the joint
  reach mass; reach as nodeview.md §3, which has no chance factors). The available rows' weights sum to 1.
* `target_freq`: the probability of reaching the target from the chance node given the card,
  `M(target) / M(chance path + D<c>) = Π action_freq_real` along the steps after `D*` (`v02_e9.md §2 item 5`; 1
  when the target is the node right after the deal).

`average` has `card = -1`, `available = true`, `state = kDealt`, `representative = -1`, `path` = the template,
`weight = 1`, `target_freq = Σ weight × target_freq`, `seat_combos = Σ weight × seat_combos`, and for
`action_freq`, `seat_ev`, `seat_equity` and `action_ev_avg` the mean over the available rows weighted by
`weight × target_freq` (∝ `M(target)`). For `seat_ev` and `seat_equity` that is exactly the matchup-weighted
range value over all cards given that the target is reached; for a template ending at `D*` with fresh values
(`values_iteration == iteration`), `average.seat_ev[s] = seat_ev[s]` and
`average.seat_equity[s] = seat_equity[s]` at the chance node, and `average.target_freq = 1` (`v02_e9.md §2 item 4`).
For frequencies `average.action_freq` is the joint-reach-weighted mean of the per-card combo frequencies.

**Line frequency.** With `kLineFreq` in `NodeQuery::fields`, `navigate()` and `node()` fill
`NodeHeader::line_freq` on every header of the answer (the line and the node's own header; filling `node()`
is additive, `v02_e9.md §2 item 7`): the probability that the hand reaches the node from the spot root, under both
seats' average strategies and the deal,

> `line_freq(x) = M(x) / M(root) × Π over the deals on the path to x of 1 / (52 − cards on the board before the deal − 4)`
> `= Π action_freq_real(taken) × Π weight(card)` along the path (`v02_e9.md §2 item 7`)

(the root is 1; a chance node itself carries no factor for its own deal; children carry it). `-1` means not
computed: every header without `kLineFreq` and `line()` (which has no fields). U10's overlay shows it on the
line boxes.

**Reference.** `tools/dump_fixtures/compose_v02.{hpp,cpp}` builds both answers from v0.1 queries (one
`navigate` per card, per line node) and writes the C7 seeds (§4.8). It is E9's oracle: E9's `runouts()` and
`kLineFreq` must agree with it on the stub and on the real engine (structure exactly, numbers within float
tolerance), which is gui.md §6.3's acceptance "runouts panel equals per-card node queries".

### 4.4 Tree outline (C1, for E9, E8 and U9)

**Template paths**: canonical paths in which every chance step is `D*` (the template tree has one child per
chance node; amounts do not depend on cards). They are also the keys of `tree.edits` (§4.7).

`Solution::outline(from_path, depth)` and `spot_outline(spot_json, from_path, depth)` return the subtree
under `from_path` in **pre-order, children in action order**, down to `depth` levels below it (`depth < 0`:
all), at most `kOutlineMaxNodes` (200,000) nodes (`truncated = true` when cut). `from_path` may be a template
or a concrete path (its cards read as `D*`); `TreeOutline::from_path` is its template form, `total_nodes` the
template node count of the whole tree. `spot_outline` needs no Build: it compiles the spot (with `tree.edits`
applied once E8 exists) into the template tree only, for the tree editor before and after edits; spot errors
come back as `check_spot` reports them (`kInvalidArgument`, `location` = the first error's JSON pointer).

`OutlineNode`: `path` (template), `kind`, `street`, `actor`, `pot`, `stacks`, `committed` (NodeHeader
semantics, nodeview.md §1), `actions` (decisions only, the C1 `Action` with tokens and pot fractions),
`depth` (0 = `from_path`), `parent` (index into `nodes`, -1 for the first), `index_in_parent` (the parent's
action index; 0 below a chance node; -1 for the first node, `v02_e9.md §2 item 8`) and `child_count` (children in
the full tree: decisions their actions, chance nodes 1, terminals 0; more than are listed when `depth` cut
them, so the editor can show an expander).

### 4.5 Browse-only open mode and continuing Full saves (C1, implemented in E7b; gui.md §3.7)

* `solution_open(file, kLoadBrowseOnly, out)`: open for browsing only, aliasing the regret region to the
  cumulative strategy (`LayoutOptions::alias_regrets`), so a Standard file needs less accounted / committed
  memory. **It is a hint:** an engine that cannot shrink the arena, or a file kind it cannot shrink, opens as
  `kLoadDefault`, so callers can always pass it for browsing. Every query answers identically to
  `kLoadDefault`; a browse-only `Solution` refuses `iterate` and `current_strategy` and is never continued.
  Any other `load_mode` is `kUnsupported`.
* `SolutionProbe` gains `browse_bytes` / `browse_fits_ram` (the memory for `kLoadBrowseOnly`; differs from
  `open_bytes` / `fits_ram` since E7b: S3 QsJh2h 1,022 MB vs 2,007 MB, −49%), and from the header
  `solution_id`, `save_mode` and `resumable` (a Full save). The open sheet shows `browse_bytes` when it opens
  browse-only.
* `Job::build_from_file(file, options)`: continue a Full save. It is a Build (same states, phases and
  `JobModel` table, C8): the worker rebuilds the solver from the file's spot and stored tree, restores the
  regrets and cumulative strategies, and reaches `kReady` with `Progress::iteration` equal to the saved
  iteration (fixed in wave A integration `6114d2f`, `v02_wave_a.md §3.2`); Go continues, and the new solve's
  provenance records `parent_solution_id` = the file's `solution_id`.
  * **Since E7c (§4.10):** continuations run on `cpu` or `hybrid` with the same backend options as a fresh
    solve, and refusals arrive on the worker through `Progress::error` with a typed code instead of
    synchronously. (E7b returned header-level refusals synchronously and continued on `cpu` only.) Locks saved
    in the file are restored (§4.13).
  * `Capabilities.resumable` of an opened `Solution` says whether its file can be continued this way.
* **Measured saving (`v02_e7b.md §3`, accepted 2026-12-06/07, gui.md decision 9 / D38):** on S3 QsJh2h,
  browse-only cuts `Solution::memory_bytes` by **48%** (969 MB vs 1,864 MB) and would cut commit charge on
  Windows (not measured), while resident memory (RSS) is unchanged (991 vs 992 MB on macOS; Linux behaves the
  same by the same mmap argument, not measured) because a default open never faults the regret pages. Accepted
  as meeting the v0.2 memory criterion.

### 4.6 C11: the library index and the `Store` (for E7b, U5, Study)

**Files and what is the truth.** Under the library root (Settings ▸ Files; default `~/Documents/iSolver`):
`Solutions/**.isol` and anything saved or opened elsewhere (gs.sol/2, the truth for solutions; gs.sol/1 files are skipped as errors since MC0b);
`Trees/**.ispot` (spot documents); `tags.json` (**gs.tags/1**, the truth for tags, written atomically by
`Store::set_tags`); `favorites.json` (the app core's `Favorites`, unchanged); and `.index/index.sqlite`, the
index, a **cache**: deleting it loses nothing, the next `rescan()` rebuilds it. Its schema is
`schemas/gs.index.v1.sql` (`PRAGMA user_version = 2` since the MC0b fix round, `meta.schema = 'gs.index/1'`).
It evolves by version, never by migration: a store that finds another version (or rows of another spot key
version, `meta.spot_key_v`) deletes the file and rescans.

**SolutionID.** The gs.sol/2 header's `solution_id` (UUIDv7, lowercase). `Job::save` draws a new one for every
save (src/session/job_core.cpp), so saving one solve twice gives two IDs, and a file copied in the Finder
keeps its ID: the index maps one SolutionID to **one or more files** (table `files`). Favorites and links hold
a SolutionID plus a file hint and a canonical path (D36); they open the hint if it still holds that ID, else
any indexed file of the ID (`get_json`), so they survive moving or renaming the Library. A re-save or
continuation of an opened solution may record the original as provenance `parent_solution_id`
(`solutions.parent_id`).

**spot_key.** `"<v>:<hex>"` from `check_spot` / the header (schemas/README.md §4); `spot_key_v` is its
version column. Spot key version 3 (MC0b) is suit-canonical (E14), so suit-isomorphic spots share it: a
`spots` row is the exact spot (`spot_id` = SHA-256 of the normalized spot; `solutions.spot_id` → `spots`) and
keeps its own board and spot, and `spot_key` is an indexed grouping column (`spot:<key>` lists the group).
Nothing outside the index stores a spot key, so a new key version is a rescan.

**Tables** (DDL comments are normative): `meta`; `spots` (one per exact spot, grouped by spot key: board, ranks for search, pot,
effective stack, bb, seat ids, the normalized spot); `solutions` (one per SolutionID: save mode, engine,
backend, created, iterations, wall time, primary metric and exploitability, tree fingerprint and size,
generated title, the header without the spot); `files` (path, path relative to the root, size, mtime,
missing); `solution_seats` (root EV, equity, MES per seat index, from `summary/root`); `nodes` (node summaries
from `summary/root`, `summary/nodes`, `summary/turns`: path, kind, actor, pot, `line_freq`, and per-action /
per-seat JSON arrays; returned root first, then ordered by source and path, `v02_e7b.md §5`); `tags` (copy of tags.json; case-insensitive; kept when the solution's files are gone);
`documents` (`.ispot` under Trees: the Library's "Spots without solution"); `scan_errors` (files that failed,
with the status code, so an unchanged broken file is not read again). Seats are rows or arrays, never
"OOP"/"IP" columns. Titles are generated as `"<seat ids joined by ' vs '> · <board> · <effective stack / bb>bb"`
(`BB vs BTN · QsJh2h · 97.5bb`); the Library shows the file name next to it.

**Store API** (engine.hpp; every method blocks on disk, so call it off the UI thread; thread-safe).
* `store_open(root)`: opens or creates `.index/index.sqlite` (WAL, `foreign_keys`, a busy timeout), rebuilding
  it on a version mismatch. It does not scan.
* `scan(path)` → `StoreScan`: index one `.isol` / `.ispot`, or a folder recursively; `""` = the root, which also
  removes rows of files inside the root that have gone (files outside it are kept and flagged `missing`) and
  re-reads `tags.json`. Unchanged files (path, size, mtime) are skipped. Reading a solution touches its header
  and its small summary sections only (milliseconds), never the strategy sections. Per-file failures are
  `issues` (also stored in `scan_errors`); `status` fails only when the scan as a whole cannot run.
  `add_file(path)` = `scan(path).status`; `rescan()` = `scan("").status`. The app calls `add_file` after every
  Save Solution and every open of a `.isol` (gui.md §3.8).
* `list_json(query)`: **gs.store.query/1** → **gs.store.list/1** (`schemas/gs.store.v1.json`): AND-combined
  filters (search text, SolutionID, spot key, tags, folder, maximum exploitability, missing), `order_by`,
  `offset` / `limit`, and `include` for heavy members (spot, provenance, nodes). The **search text** grammar
  is the Library's search field and is parsed by the Store, so the GUI and a future CLI agree: `board:K72`
  (ranks, any suits) or `board:Ks7d2c` (exact), `tag:srp`, `spot:<key>`, `engine:<id>`, `mode:full`,
  `explo<0.5` / `explo<=0.5`, `is:missing`, and bare words matching the title or a file name. A bad query or
  token answers a list with status `invalid_argument` and `location` = the token (list answers with an error
  status omit `offset`, `v02_e7b.md §5`). Records carry identity,
  provenance summary, spot facts, seats, tags and files (existing first).
* `get_json(solution_id)`: a gs.store.list/1 with 0 or 1 record (status `not_found` when absent), always with
  `spot` and `provenance`.
* `set_tags(id, tags)`: replaces the solution's tags (trimmed, no commas, at most 64 characters, unique ignoring
  case) in tags.json and the index; an id without a solution is allowed (its tags wait for it). `tags_json()`:
  **gs.store.tags/1**, every tag with its solution count.
* `remove(id, delete_file)`: forgets the solution; with `delete_file`, deletes every indexed file of it first.
  A file inside the library folders that is forgotten but not deleted comes back at the next root scan.
* `library_root()`.

All JSON out of the Store is canonical (schemas/README.md §3). **SQLite** 3.54.1 comes as the amalgamation
through CMake `FetchContent` (`cmake/GpusolverSqlite.cmake`, SHA-256 pinned, statically linked, public domain;
no system library, so Windows builds too); implemented in E7b (`v02_e7b.md`).

### 4.7 C2: `tree.edits` (W1 contract; implemented by E8, §4.11; for U9)

`tree.edits` in gs.spot/2 (`sizes` trees) is a list of ops applied **in order**, each keyed by a **template
path** (§4.4; the schema's `template_path` pattern: canonical steps with `D*` for chance steps). Each edit is
resolved on the tree with the earlier edits applied. Ops (`schemas/gs.spot.v1.json` `$defs/tree_edit`; every
op may carry a free-text `note`):

| op | Members | Meaning |
|---|---|---|
| `add_size` | `at`, `size` | add one bet (no bet faced) or raise (facing a bet) size to the actor's options at the decision node `at`; `size` is one size expression in `tree.syntax` (Pio: `75`, `120c`, `3x`, `a`) |
| `remove_action` | `at`, `action` | remove the bet / raise / all-in `action` (canonical token: `B18`, `R54`, `A975`) and its subtree at `at` |
| `replace_sizes` | `at`, `bet` and / or `raise`, optional `seat`, `streets`, `scope` (`subtree` default, or `node`) | replace the size lists used at `at` (`node`) or at every decision node at and below it, for one seat or both, on the listed streets |
| `raise_cap` | `at`, `cap` (≥ 0) | raises still allowed on `at`'s street below it; `tree.cap_mode` decides what the last bet becomes |

Rules for E8: an empty list reproduces today's trees bit for bit (gui.md §6.3); an `at` or `action` that does
not exist is a `check_spot` error at `/tree/edits/<i>/at` or `/tree/edits/<i>/action`; an edit is an engine
rule, so the normalized spot (and therefore the spot key) keeps the list in its canonical form. E8 implements
these rules (§4.11; `note` is excluded from the normalized spot and the key). The Pio config importer still
reports Pio's per-line edits (`RemovedLines`, `ExtraLines`) as not imported (`src/spot/pio_config.cpp`); mapping
them to these ops is a follow-up (ui_layout_plan.md §6).

### 4.8 C7 additions

| File | Type | Content | Made by |
|---|---|---|---|
| `tests/fixtures/api/category_defs.json` | `CategoryDefs` | the table of §4.2 | `dump_fixtures` (real) |
| `tests/fixtures/api/v02_nav_categories_X_B18_C_D8d.json` | `NavResult` | `kCategories` at a turn node reached through an isomorphic card | `dump_fixtures` (real, E6) |
| `tests/fixtures/api/v02_runouts_X_B18_C_Dstar_X.json` | `RunoutReport` | every turn after X/B18/C, OOP's check (fields strategy, values, equity) | `dump_fixtures` via `Solution::runouts` (E9; byte-identical to W1's `--composed` seed) |
| `tests/fixtures/api/v02_outline_root_d3.json` | `TreeOutline` | the stub tree's template outline, 3 levels | `dump_fixtures` via `Solution::outline` (E9; byte-identical to `--composed`) |
| `tests/fixtures/api/v02_nav_line_freq_X_B18_C_D8d_X.json` | `NavResult` | a turn decision with `line_freq` on every header | `dump_fixtures` via `Solution::navigate(kLineFreq)` (E9; byte-identical to `--composed`) |
| every `nav_*.json`, `line_*.json` | | gain `"line_freq": -1` in each header | `dump_fixtures` |
| `tests/fixtures/categories/vectors.json` | gs.categoryvectors/1 | E6's board suite (§4.2) | hand-written |
| `tests/fixtures/store/*.json` | gs.store.* / gs.tags/1 | query examples, a list with two records (one missing file, a parent), a tags answer, a tags.json, and `unsupported_list.json` (kept only as a schema example for an error status now that the Store is real) | hand-written; validated against `schemas/gs.store.v1.json` |

The dump stays byte-reproducible (CI's fixture check covers the new files). Since E9 landed, `dump_fixtures`
calls `Solution::runouts`, `outline` and `kLineFreq` directly (with `--composed` kept for W1's oracle) and
the three `v02_*` seeds stayed byte-identical; E6 added `v02_nav_categories_X_B18_C_D8d.json`.

### 4.9 Verification (W1)

| Test | Checks |
|---|---|
| `gpusolver_api_header_check_*`, `gpusolver_api_noexcept_check` | the extended headers compile alone with std includes only; every function is `noexcept` |
| `api_v02_category_defs`, `api_v02_draw_class_of` | ids, keys, kinds and enum values of the table; the precedence |
| `api_v02_category_vectors_consistent` | E6's vectors use table keys, cover every made category, and agree with `draw_class_of` |
| `api_v02_stubs`, `api_v02_store_stub`, `api_v02_browse_only_open` | every new function links and answers as §4.1 says until its package lands; the stub's list equals `tests/fixtures/store/unsupported_list.json` |
| `api_v02_seed_shapes` | the seeds' structure (52 rows, weights sum to 1, outline parents and depths, line_freq monotone) |
| `gpusolver_schema_validate` | `tree.edits` ops accept the examples and reject 11 malformed edits; the Store examples validate and 9 broken ones are rejected |
| `gpusolver_index_schema` | the DDL loads; tables and columns; a file needs its solution; deleting a solution cascades to files, seats and nodes but keeps tags; several files per solution; tags unique ignoring case |

### 4.10 E7c additions: `Solution::save`, continuing on hybrid, build errors (C1, C8; 2026-12-07)

E7c (`v02_e7c.md`) closes E7b's follow-ups. Additive and `noexcept` like the rest of §4.

* **`Solution::save(file, mode)`** (engine.hpp; Save As). A solution opened from a file re-saves as `kStandard`
  (the required sections equal the file's byte for byte, plus the v0.2 optional sections), or as `kFull` when
  the opened file is a Full save: the header's `state` and the `state/<street>` sections are copied unchanged,
  so the new file continues exactly like the old one. Browse-only opens save the same way. Any other mode, or
  `kFull` from a Standard file, is `kUnsupported`. The new file has a new `solution_id` and
  `provenance.parent_solution_id` = the opened file's (W1's lineage rule, §4.6). `capabilities().save_modes`
  of an opened solution lists Standard, plus Full for a Full file. A live view (`Job::solution()`) saves like
  `Job::save` of its job (Stopped / Finished, else the C8 code, e.g. `kBusy` while running) and answers
  `kStale` once the job was rebuilt or closed. Blocking (seconds for large files); call it off the main
  thread. Saving over the opened file itself works (atomic replace); later saves of that `Solution` then
  name the new file as their parent, and its `capabilities()` follow the mode just written (a Full file saved
  over itself as Standard is Standard from then on: not resumable, `kFull` is `kUnsupported`). A `kFull`
  Save As copies the state from the opened path, so it fails with `kIo` ("changed on disk") and writes
  nothing when that file was replaced after it was opened (e.g. its job continued and saved over it): reopen
  the file to save its new state.
* **`Job::build_from_file` is a Build in every respect.** The call returns only the C8 command code (`ok`
  when the Build was accepted); the file is read on the worker, so every refusal arrives as `kFailed` with
  `Progress::error`: `kIo` (cannot read), `kFormat` (not a gs.sol/2 file, a gs.sol/1 file ("made by an older version"), no spot, damaged state, tree /
  hands / boards differ from the stored spot), `kUnsupported` (not a Full save), `kInvalidArgument` (engine
  options). This replaces E7b's synchronous refusals (§4.5, "E7b behaviour"). Like any Build it releases the
  job's previous solution first.
* **Build error codes (C8).** `Progress::error.code` of a failed build is typed: `kOutOfMemory`,
  `kInvalidArgument` (a wrong spot or option), the codes above for files, `kNotFound` (unknown engine), and
  `kInternal` for anything else (was `kInvalidArgument` for every exception).
* **Continuing runs on the backend the options name** (`hybrid` or `cpu`; E7b ran every continuation on
  cpu). The state is backend-neutral. On the same backend and board split (`gpu_fraction`, and on CUDA the
  device memory budget) a continuation equals the run that never stopped bit for bit (cpu, Metal, CUDA); a
  cpu save continued on hybrid, or the reverse, is not bitwise but stays close to the run that made the state.
  The first batch of every build shows phase "warming GPU" on hybrid, a continuation included.
* **Query latency while solving (C8, jobcore.md §3).** The worker answers queries that arrived during a batch
  before that batch's exploitability check, so a query waits at most for the rest of one batch (plus its own
  work), not for the batch plus a best response. Results are unchanged.

| Test | Checks |
|---|---|
| `api_e7c_continue_hybrid_bitwise` | hybrid Full save at 5 continued to 11 on hybrid = the same job going on = never stopped (`state/<street>` bytes); warm-up once on the continuation; cpu ⇄ hybrid continuations |
| `api_e7c_build_from_file_errors` | the six refusals above through `Progress::error`, then a good file; a plain build's spot error; the stub engine |
| `api_e7c_solution_save` | Standard and Full files (default and browse-only opens): sections, `state` copy, parent id, refusals, continuing the copy = continuing the original; saving over the opened file; live view (`kBusy`, `kStale`); the stub |
| `api_e7c_queries_during_solve_change_nothing`, `api_e7c_job_core_query_answered_before_check` | a query posted during a batch is answered before the check; a solve hammered by queries saves the same state |
| `api_e7c_job_core_typed_build_errors`, `api_e7c_job_core_warmup_on_first_batch_of_a_build` | the code mapping, `BuildRequest::prepare`; warm-up on a build's first batch at any iteration |
| `*_hybrid_continuation_is_bitwise`, `*_hybrid_continuation_across_backends`, `hybrid_host_state_import_syncs_once` | `HybridSolver::state_arena` / `set_iterations` on Metal, CUDA and the host device models |

### 4.11 Tree edits and `describe_tree` (E8)

Implemented by E8 (`v02_e8.md`):

* **Capabilities.** `engines()` (`hu_postflop`) and HU `Solution::capabilities()` set `tree_editing = true`.
* **`check_spot` and `spot_key`.** `tree.edits` is validated and applied sequentially on the compiled template tree:
  * Empty `tree.edits` takes the unmodified builder path bit for bit and keeps `spot_key` unchanged (spot key version 3 since MC0b; versions 1 and 2 are gone).
  * Invalid edits produce `check_spot` errors with JSON-pointer locations `/tree/edits/<i>` or `/tree/edits/<i>/<field>` (prefixed with `/spot` for `gs.spotdoc/2` documents): `/op`, `/at`, `/size`, `/action`, `/bet`, `/raise`, `/seat`, `/streets`, `/scope`, `/cap`, or `/note`. A `replace_sizes` with `"scope": "node"` that matches nothing at `at` (wrong seat, street excluded by `streets`, bet-only at a facing node, or raise-only at an opening node) is an error at `/tree/edits/<i>`. An `add_size` obeys the spot's `force_allin_spr`, `allin_threshold_pct_stack`, `raise_cap`, `dont_3bet`, `cap_mode`, and `force_flop` rules, and reports subtree expansion failures at `/tree/edits/<i>/size`.
  * Subtree-regenerating edits (`replace_sizes` with `"scope": "subtree"` and `raise_cap`) replay earlier edits whose `at` lies under the regenerated node (in order), so the resulting tree equals applying all edits in order.
  * Note for U9: `raise_cap(at, 0)` at an unfaced decision node when `tree.cap_mode` is `"nl"` (`pio.cap_allin = true`) turns opening bets at and below `at` on that street into all-in (`A<stack>`), matching PioSOLVER's NL 1-bet cap rule.
  * `normalized_json` keeps canonical `tree.edits` (`"scope"` is always written explicitly as `"node"` or `"subtree"`, default `"streets"` and `"seat"` are omitted, optional `seat:` prefixes are stripped from `at`, seat ids and size tokens are canonicalized, and display-only `note` is trimmed / whitespace-only dropped and **excluded** from `normalized_json` and `spot_key` (version 3 since MC0b) — `note` stays in the stored `.ispot` spot document for display). Edits deterministically change `spot_key` and normalize idempotently.
* **`describe_tree` (engine.hpp, types.hpp; `noexcept`).**
  * `TreeDescription describe_tree(const std::string& spot_json, const std::string& from_path, int32_t depth) noexcept` and `describe_tree(spot_json)` (defaults `from_path = ""`, `depth = -1`).
  * Validates the spot, builds the edited template `ActionTree` without allocating a solver or arena, and returns `TreeDescription`: `status`, `outline` (`TreeOutline` from `from_path` up to `depth`, capped at `kOutlineMaxNodes`), `streets` (template decision counts per street present in the tree; `boards = 0`), `total_nodes`, `decision_nodes`, `chance_nodes`, `fold_nodes`, `showdown_nodes`, `max_depth`, `spot_key`, and `normalized_json`.
  * Spot validation errors return `kInvalidArgument` with `Status::location` set to the first error's JSON pointer; invalid `from_path` returns `kInvalidArgument` / `kNotFound` with the offending token (matching `spot_outline`).
* **Stored-tree `.isol` loading.** `solution_open` and `probe_solution` construct the `ActionTree` from the file's stored `tree` section (`ActionTree::from_stored`) with full structural validation (amounts, kinds, commits, canonical child order, DFS ordering) rather than rebuilding from spot defaults; `Solution::outline` on an opened HU `.isol` reuses the loaded backend's in-memory `ActionTree` and `Navigator` directly (no second file read or tree build). Corrupt `tree.fingerprint` or malformed stored tree structure fails with `kFormat`.

#### 4.11.1 Bet-size provenance (E8b, for U9)

Additive C1 / gs.sol contract (`docs/design/v02_e8b_e10b.md`) reporting every input that produced each bet / raise / all-in action in a built tree (e.g., Pio's *"This betsize has been added by: 2.8x, 45, e"*):

* **Types (`include/gpusolver/api/types.hpp`).**
  * `SizeSourceKind`: `kConfigBet` (`tree.sizes[street][seat].bet`), `kConfigRaise` (`tree.sizes[street][seat].raise`), `kConfigDonk` (`tree.sizes.donk[street]`), `kAfterRaiseBet` / `kAfterRaiseRaise` (`tree.one_size_after_raise`), `kAddAllIn` (`tree.add_allin` / per-seat `add_allin`), `kAddAllInSpr` (`tree.add_allin_spr`), `kAllInThreshold` (`tree.allin_threshold_pct_stack` promotion), `kForceAllInSpr` (`tree.force_allin_spr` promotion), `kRaiseCapAllIn` (`tree.cap_mode: "nl"` converting the last allowed bet/raise to all-in), `kEditAddSize` (`tree.edits[edit_index]` op `"add_size"`), `kEditReplaceSizes` (`tree.edits[edit_index]` op `"replace_sizes"`).
  * `SizeSource`: `{kind, street, seat, expr, merged, original_amount, edit_index, clamped_min}`.
    * `expr` preserves the trimmed size expression text as entered (e.g. `"52"`, `"e"`, `"3x"`, `"2.8x"`, `"100%"`; empty for rule-only sources such as `kAddAllIn` / `kAddAllInSpr` / `kAllInThreshold` / `kForceAllInSpr` / `kRaiseCapAllIn`).
      The text is that of the spot document the tree was built from: as entered for a live build and in files
      written since E8b (their `tree_provenance` section keeps it), but the normalized engine syntax (`"52%"`
      for Pio `"52"`) when a tree is built from a normalized spot (`check_spot`'s `normalized_json`, the spot
      stored in a `.isol`, as when `build_from_file` continues a file written before E8b; that continuation
      reports and saves the rebuilt provenance as known). The kinds and amounts do not depend on the syntax.
    * `original_amount` (street-to chips, at most the stack): for expression sources the amount after the
      minimum clamp and before merging / all-in promotion; for `kAddAllIn`, `kAddAllInSpr` and `kRaiseCapAllIn`
      the stack; `0` for `kAllInThreshold` / `kForceAllInSpr` (their expression source carries the amount).
    * `merged` is `true` when the candidate was merged into this action from a smaller candidate amount under `tree.merging` (`merging_threshold`), with `original_amount` holding the pre-merge (or pre-promotion) street-to chip amount in engine units.
    * `edit_index` is the 0-based index into `tree.edits` for `kEditAddSize`, `kEditReplaceSizes`, or a `kRaiseCapAllIn` triggered by a `raise_cap` edit (`-1` otherwise).
    * `clamped_min` is `true` when the candidate was raised to `min_bet` / min-raise (also when that minimum is
      the stack or more and the action is the all-in).
  * A `replace_sizes` edit at a node replaces the provenance of the bet actions it keeps there (earlier sources at
    that node, such as an `add_size` edit, are dropped: the replace alone keeps the action); a later `add_size`
    of an existing amount adds its source.
  * `ActionProvenance`: `{SizeSourceVec sources; double merging_threshold = 0;}`. Multiple inputs (two expressions resolving to the same chips, merged expressions, an all-in rule plus an expression, or a duplicate `add_size` edit) all appear in `sources`. Non-bet actions (`Fold`, `Check`, `Call`) have empty `sources`.
* **Exposure on `OutlineNode` (`OutlineNode::action_provenance`).**
  * Returned by `describe_tree`, `spot_outline`, live `Solution::outline`, and loaded `Solution::outline` (and core `describe_tree()` on `TreeNodeSummary::action_provenance`).
  * When provenance is known, `action_provenance.size() == actions.size()` on every decision node (`action_provenance[a]` describes `actions[a]`) and is empty on non-decision nodes.
  * When provenance is **unknown** (trees loaded from older `.isol` files without `tree_provenance`, or stub backends), `action_provenance` is **empty** even on decision nodes.
* **gs.sol `tree_provenance` section (optional, codec `json`, schema `gs.tree_provenance/1`).**
  * Written by `HuBackend::save` (all save modes) whenever the built `ActionTree` has provenance, kept by Save As of an opened `.isol`, and loaded by `LoadedSolution` and `HuBackend::build_from_file`.
  * Stores the deduplicated interned `pool` of `ActionProvenance` entries and per-node `nodes` index array (`-1` for non-bet / non-provenance nodes). Does not alter the `tree` section or `tree.fingerprint`. Absent in older `.isol` files, which load cleanly with `action_provenance` empty.

#### 4.11.2 Preflop trees (MC21a, for MC21b)

`describe_tree` and `spot_outline` accept a **preflop-rooted** spot (`start.street: "preflop"`, or a rules tree
without a street: `check_spot`'s routing). They compile the rules tree with `tree.edits` applied (spot_v2.md §5.9)
and provenance, without hands or an engine:

* **Outline.** Nodes in depth-first order with C4 paths (node_paths.md §8); fold terminals `kTerminalFold`, all-in
  showdowns `kTerminalShowdown`, flop roots `kChance` with no child (`child_count` 0) and `pot_type` (`limped`,
  `srp`, `3bp`, `4bp`, `5bp+`). `street` is `kPreflop`; `committed` includes antes. `from_path` is a C4 path or an
  edit selector (node_paths.md §9); `outline.from_path` is answered as the C4 path.
* **Per decision** (`OutlineNode`): `selector` (the edit selector with every seat), `rule` (the `tree.preflop`
  index of the base menu; `-1` the default rule 3; `-2` the cap), `edits` (the `tree.edits` indices applied here:
  matching patterns, node menu ops, raise removes), `base_actions` (filled only where an edit changed the node: the
  actions the rules alone give, so the editor can strike out removed ones), and `action_provenance` for **every**
  action, fold, check and call included: `kPreflopRule` (`rule_index`, `expr` for a sized raise; also MC20a's capped
  raise sizes), `kPreflopCap` (the cap's fold / check / all-in, rule 7's fold or all-in), `kEditSetMenu`,
  `kEditAddSize` (node edits) and `kEditPattern` (any op of a pattern edit), with `edit_index` and `expr`. A raise
  that several sizes give lists each source (`merged` on the later ones); `clamped_min` marks a size raised to the
  minimum raise, `clamped_max` one above the pot-limit maximum that plays as it.
* **TreeDescription.** `preflop` true; `edits` (`PreflopEditStatus` per edit in list order: `status` `applied`,
  `no_effect`, `unmatched`, `stale` or `error`; `decisions` matched, `changed`; `path` and `selector` of the node a
  node edit names (an anchored pattern: its anchor); `stale_step` (0-based) and `message` of the diagnostic);
  `streets` one preflop entry; `chance_nodes` the flop roots; `flop_roots_by_pot_type`, `allin_by_players`.
* **Errors.** A spot whose tree builds but has errors (stale or refused edits) answers the first error in `status`
  (`kInvalidArgument`, location = its pointer, as `check_spot`) **and** the description of the tree without those
  edits, with their statuses, so the editor can show where an edit went stale; `spot_key` and `normalized_json`
  are then empty. A spot that does not build answers the error only. `spot_outline` answers the outline part.
* **MC21b additions (2026-12-12).** `OutlineNode::subtree_decisions` and `subtree_flop_roots` (preflop only: the
  decisions and flop roots in the node's subtree, the node itself included; the root's are the tree's), so a depth-1
  query tells what lies below each child without the whole outline. `TreeDescription::edited`
  (`PreflopEditedNode`: `path`, `selector`, `actor`, `rule`, `edits`, `changed` = the actions differ from the
  rules') lists every decision edits apply at in the whole tree, pre-order, whatever `depth` was asked: the setup
  tab's "edited at N spots" marks and the Tree edits row read it from one depth-0 query.

### 4.12 Values v0.2: `kMatchups` ("real" frequency), EQR fields and automatic in-run value refresh (C1 / C5, E2b, for U15)

Additive C1 / C5 contract implemented by E2b (`docs/design/v02_e2b.md`) and consumed by U15's browser extras
(real-frequency toggle, EQR view, auto-refresh while solving):

* **`kMatchups` (`Fields::kMatchups = 32`) and "real" action frequency.**
  * `NodeView::matchups` (`seats × 1326`, display suits, C1 combo order): filled when `q.fields & kMatchups`
    is set (otherwise empty), for both live jobs, loaded `.isol` files, `nav::Navigator` (with or without a
    `ValueSource`) and the synthetic stub (`hu_postflop_stub`). Each entry `matchups[s × 1326 + c]` is the sum
    of seat `1 − s`'s display reach at the node over all opponent combos card-disjoint from combo `c` and the
    board (0 for board-blocked combos or combos outside seat `s`'s starting range), including on isomorphic
    (non-solved) cards so a UI recomputing real frequency from `reach × matchups × strategy` agrees with
    `action_freq_real`. Matchups depend only on reach and are always current, even before any value pass.
  * `NodeView::action_freq_real` (per action of the actor at decision nodes; empty at non-decisions):
    `Σ_c (reach[actor][c] × matchups[actor][c] × strategy[a][c]) / Σ_c (reach[actor][c] × matchups[actor][c])`
    (0 when the joint reach mass vanishes). Matches Pio's "real" frequency (card-removal weighted), sums to 1
    over the actions, and recombines `action_ev_avg` into `seat_ev[actor]` (`Σ_a action_freq_real[a] ×
    action_ev_avg[a] = seat_ev[actor]` when values are fresh).
* **EQR fields (`NodeView::eqr`, `NodeView::seat_eqr`).**
  * Filled by the HU engine (`HuBackend`, `LoadedSolution`), `nav::Navigator`, and the synthetic stub whenever
    **both** `kValues` and `kEquity` are requested, values exist (`values_iteration > 0`), **and values are
    fresh (`!values_stale`)** (and `pot > 0`). When values are stale (`values_stale == true`), `eqr` and
    `seat_eqr` are left **empty** rather than dividing an earlier pass's EV by current reach-based equity (the
    UI displays "–" and offers Refresh). On river nodes, EV is evaluated from the current profile
    (`values_stale == false`) so EQR is filled; on flop/turn nodes after further iterations, `values_stale` is
    `true` until the next value pass. The synthetic stub keeps filling `seat_eqr` on fresh nodes so C7 fixtures
    stay unchanged, while gating per-combo `eqr` on `kValues | kEquity` and leaving both empty when stale.
  * Per combo (`seats × 1326`): `eqr[s × 1326 + c] = ev / (equity × pot)` when `equity > 0` and `pot > 0`,
    else `0` (always finite, NaN/Inf-free).
  * Per seat (`seats`): `seat_eqr[s] = seat_ev[s] / (seat_equity[s] × pot)` when `seat_equity[s] > 0` and
    `pot > 0`, else `0`. Without rake, `Σ_s seat_equity[s] × seat_eqr[s] = 1` on fresh values.
* **Automatic in-run value refresh (`ValueRefreshOptions`, `Job::set_value_refresh`, `Progress` counters).**
  * `struct ValueRefreshOptions` (`include/gpusolver/api/types.hpp`): `enabled` (default `false`),
    `min_interval_s` (default `10.0` s; `0` disables the time trigger), `min_iteration_fraction` (default `0.10`;
    `0` disables the iteration trigger), `max_time_share` (default `0.10`, in `[0, 1]`).
  * `Status Job::set_value_refresh(const ValueRefreshOptions&) noexcept` (`include/gpusolver/api/engine.hpp`):
    non-blocking, applied between batches without changing `JobState`. Validates finite non-negative fields and
    `max_time_share ∈ [0, 1]` (`kInvalidArgument` otherwise); returns `kStale` after `close()`.
  * Additive `Progress` counters (for the G-QoS gate and diagnostics; zero when disabled):
    `auto_value_passes` (count of automatic passes in this build), `auto_value_pass_s` (cumulative seconds
    spent in automatic passes), and `auto_value_pass_share` (share of enabled solve + auto-pass time in
    `[0, 1]`).
  * Scheduling, budgets and G-QoS rules (`gui.md §3.6`, `src/session/value_refresh.hpp`):
    * Disabled by default (`enabled = false`): zero overhead for headless solves, Strategy-only browsing, and
      C7 fixtures.
    * When `enabled = true` and the job is `kRunning`, the worker runs an automatic `value_pass()` between
      batches only when the last pass is stale (`iteration > values_iteration`), either at least
      `min_interval_s` of solve+refresh time or at least `min_iteration_fraction × iteration` iterations have
      elapsed since the last pass, and the projected share of this pass (plus any unpaid deficit from an
      underestimated pass) against enabled solve time since the last pass does not exceed `max_time_share`
      (≤ 10% by default). Solve time while disabled is not counted and surplus credit is not banked across
      passes or disabled periods, so every window of `N` consecutive passes stays within `max_time_share`.
      Before the first pass is timed, one pass is estimated at `1.5 × ms_per_iteration` (measured 1.2–1.5× on
      CPU and Metal hybrid).
    * **Decoupled budgets:** `max_time_share` bounds automatic value refreshes alone and `JobCoreOptions::measure_budget`
      bounds exploitability measurement alone (`measure_budget = 0` does not disable refresh). `JobCore`
      excludes all in-run value-pass time from the measurement base so value passes never distort measurement
      budgeting. Near the target when both budgets are active at their defaults (10% + 10%), combined worst-case
      non-iteration overhead is `((m/(1−m)) + (r/(1−r))) / (1 + m/(1−m) + r/(1−r))` ≈ 18.2% (bounded above by
      `measure_budget + max_time_share` = 20%).
    * **G-QoS and check-schedule respect:** never runs during GPU warm-up, when stopping/finishing, on a
      sub-`check_every` batch that already ran `measure()`, or when `CheckSchedule` (recomputed after this
      batch's `measure()`) expects a predicted fine check on the next batch (`next_fine_it <= it + next_k`).
      When a user query is pending, auto refresh defers unless values have aged past `2 × min_interval_s` (or
      `2 × min_iteration_fraction` when `min_interval_s == 0`), still within `max_time_share`, so continuous
      queries cannot starve refresh.
    * **Elapsed-time accounting:** any value pass run by the worker while `kRunning` (automatic pass, manual
      `request_value_pass`, or query-triggered `allow_stale_values = false`, also when the query is answered in
      the drain between a batch and its check, §4.10) counts toward `Progress::elapsed_s`
      and `Targets::max_seconds` (wall time of the run); value passes run while paused / `kReady` / `kStopped`
      / `kFinished` do not. Manual and query-triggered passes reset the staleness window without charging the
      automatic pass budget. If a manual or automatic value pass throws, the worker logs an error line without
      crashing.
  * Verified by `tests/api/test_api_e2b.cpp` (`api_e2b_*`): S1/S2 brute-force `reach × matchups` checks
    (including display-reach matchups on isomorphic cards), stale/fresh EQR consistency, and bounded refresh
    rate, query-starvation escape, post-measure near-check guard, and elapsed-time accounting under a fake
    clock. Across packages (wave B, `v02_wave_b.md`): `tests/api/test_api_wave_b.cpp` (`api_wave_b_*`) checks
    E7c x E8 x E2b together (edited trees continued, saved as, refreshed and queried).

### 4.13 E10 additions: node locking (C1, C8, gs.sol; 2026-12-07)

E10 (`v02_e10.md`) implements node locking for the HU engine on every backend (cpu, Metal hybrid, CUDA hybrid;
`RefSolver` for tests). Additive and `noexcept` like the rest of §4. `Capabilities.node_locking` is **true**
for `hu_postflop`; the UI enables the Node Locking window (gui.md §2, Pio interface 2.0) by capability.

* **`Job::check_locks(json)` / `apply_locks(json)` → `LockResult`; `clear_locks()`, `get_locks()`;
  `set_locks(json)` = `apply_locks(json).status`** (engine.hpp; was `kUnsupported` "v0.3"). The argument is a
  gs.locks/1 document:
  `{"schema":"gs.locks/1", "isomorphism":"reject"|"apply_to_class", "locks":[{"path", "all_runouts", "lock",
  "actions", "strategy", "combos"}]}`.
  - `path`: one decision node instance (canonical path, Pio node id or link; isomorphic cards resolve as in
    every query), or with `"all_runouts":true` a canonical path whose deal steps may be `D*`. All its deal steps
    read as `D*`: the lock holds on every instance of the template node (Pio's "Lock on: all runouts").
  - `lock` (optional boolean, default `true`; E10b): when `false`, the rows are written once into the strategy
    without keeping the node locked (U11 "change strategy without locking"). For each written `(instance, hand)`
    row with normalized strategy `v[a]`, the solver writes `cum_strategy[a] = v[a]` and
    `regret[a] = reg_scale * v[a]`, where `reg_scale` is a power-of-2 near `starting_pot / num_combinations`
    (clamped to `[2^-24, 1.0]`). The exact exponent shift makes `current_strategy()` and `average_strategy()`
    bitwise equal to `v[a]` immediately after applying (and node values equal the values of the set strategy).
    The next iteration plays `v`; the regrets are small next to one iteration's regret at a reached node
    (counterfactual values are in units of `starting_pot / num_combinations` times the opponent's reach), and the
    cumulative strategy has the weight of one iteration, so the row has little inertia and then follows the solve.
    `lock: false` entries are **dropped** from `get_locks()` and the `.isol` `locks` section
    (their rows are already in `strategy/<street>` and `state/<street>`); if a later `lock: false` entry
    overrides combos of an earlier `lock: true` entry on the same instance or template node, those overridden
    combos are cleared from the stored `lock: true` entry's `combos` mask (dropping it if empty), so the kept set
    re-applies to exactly the locked rows. A single-board `lock: false` that would release combos an earlier
    `all_runouts` `lock: true` entry holds on that board cannot be kept that way (the `all_runouts` entry holds on
    every runout) and is an error (`kInvalidArgument` at `/locks/j/lock`) unless a later `lock: true` entry locks
    those combos again; apply it with `all_runouts`, or take the combos out of the `all_runouts` lock. Works on
    `cpu` and `hybrid` (including resident devices, which sync the updated shards without allocating persistent
    device lock tables).
  - `strategy`: one row of 1326 values per action, in the node's action order, display suits, combos.hpp
    order. Each locked combo's row is normalized. A combo whose row is all zero is not locked, so rows copied
    from a `NodeView` need no mask. Values must be finite and ≥ 0 as 32-bit floats (a value above FLT_MAX is
    refused), and each combo's row sum, added in float in action order, must stay finite; otherwise
    `kInvalidArgument` at `/locks/i/strategy/a/c`. `check_locks` makes the same checks, so a document it accepts
    `apply_locks` accepts too, unless the solve lacks the memory.
  - `combos` (optional): 1326 flags (0/1 or booleans) restricting the lock (Pio `combo_lock_node`).
  - `actions` (optional): must equal the node's tokens. Use it to guard against a document written for
    another tree.
  - Later locks override earlier ones on the same instance and combo (both strategy values and `lock` state).
    Blocked combos are ignored.
* **States (C8).** `check_locks` works in any state with a tree: kReady..kFinished, and also while Running,
  between batches. `apply_locks` works in kReady / kStopped / kFinished and returns `kBusy` while Building,
  Running or Stopping. Both return `kInvalidArgument` without a tree and `kStale` once the job is closed. Both
  block until the worker answers.
* **After an applied change**, the job re-measures its metrics at once (Progress shows the locked game's
  numbers), restarts the exploitability check schedule, runs a value pass if values existed, and logs one line.
  The next Go re-solves from the current state (Pio's "Save and Close", then Go). A rebuild drops the locks;
  `build_from_file` restores a Full save's locks.
* **`LockResult`** (types.hpp):
  - `locks`: entries in the document.
  - `instances`, `rows`, `unlocked_rows`: affected `(node, board)` instances, persistently locked (`lock: true`)
    `(instance, hand)` rows, and one-shot unlocked (`lock: false`) `(instance, hand)` rows (after later-entry
    overrides).
  - `conflicts`: `LockConflict{lock, path, solved_path, runouts, reason}`.
  - `rebuild_offer`, plus `bytes` and `bytes_without_isomorphism`: the arena now, and after a rebuild without
    isomorphism.
  - `applied`.
  - `errors`: `LockError{lock, status}` listing every failing lock in document order (both parse-time and
    tree-resolution errors; `lock = -1` for document-level errors), each with its JSON pointer in
    `status.location` (such as `/locks/0/strategy/1/100`, `/locks/0/lock`, or `/locks/2/path`). **Errors-only
    contract (E10b):** when `errors` is non-empty, `status` holds `errors[0].status`, and `conflicts` and
    `max_symmetry_adjustment` are empty, `rebuild_offer = false`, `bytes = bytes_without_isomorphism = 0`, and
    `instances = rows = unlocked_rows = 0` (no partial conflict list or rebuild offer alongside document errors).
    Malformed documents are `kInvalidArgument`; an unknown action or card is `kNotFound` at `/locks/i/path`.
  - `max_symmetry_adjustment` (E10b): `DoubleVec` of length `locks` (empty when `errors` is non-empty) giving
    the largest `|symmetrized - input|` normalized probability adjustment applied to lock `i` under isomorphism
    (`0.0` when already bit-for-bit symmetric or without isomorphism).
  - `apply_locks` is all or nothing: a refused document leaves the previous locks in effect (`get_locks`
    unchanged). `kOutOfMemory` means the solve could not hold the lock set. On the hybrid backend with CUDA, the
    device's copies of the locked rows on its boards count against the device memory budget; when they do not
    fit, apply returns `kOutOfMemory` with the bytes needed and left, and nothing changes.
* **Isomorphism conflicts and exact symmetry (E10b).** These exist only for solves built with isomorphism;
  without it nothing conflicts. There are three cases:
  - A specific lock whose path deals a card that is solved together with other cards. `runouts` lists those
    other cards in display suits, e.g. `["3d"]` for `X/X/D3c` on Ks7s2s5h.
  - An all-runouts lock whose strategy differs between isomorphic runouts above the node. `runouts` is empty,
    and `reason` names the suits.
  - Any lock (specific or all-runouts, on any street) whose rows or locked combo mask are not invariant under the
    suit-symmetry group that the solve exploits on the lock's own board (suits still interchangeable there, e.g.
    `{c, d}` on QsJh2h and QsJh2h 8s 7h, or `{c, d, h}` with $|G|=6$ on monotone QsJs2s). Such a lock makes the
    reach into isomorphic, shared runouts asymmetric (directly below it, or through the strategies above it).
    `runouts` is empty, and `reason` names the suits in display suits.

  Locked combo masks must match exactly across each suit-permutation orbit. Rows are accepted when every orbit's
  normalized probability diameter (`max - min` across the full orbit) is at most 0.05 (so a lock copied from a
  solve's own strategy passes despite float rounding drift). **Exact symmetrization (E10b):** before storing and
  applying any accepted lock under isomorphism, each non-exact orbit is averaged in `double` (in sorted combo
  order), renormalized in `float` in action order, and written identically to every combo in the orbit. Stored
  rows (in the solver and in `get_locks()` / `.isol`) are therefore bit-for-bit symmetric; re-checking
  `get_locks()` reports `0.0` adjustment; the largest adjustment per lock is returned in
  `LockResult::max_symmetry_adjustment`.

  How a conflict is handled depends on `"isomorphism"`:
  - `"reject"` (the default) refuses any conflict with `kInvalidArgument`, naming the first conflicting lock in
    `status.location` (`/locks/i/path`). The result still carries `conflicts`, `rebuild_offer = true` and both
    byte counts. The UI offers "Rebuild without isomorphism (+X MB)", then re-applies the document to the new build.
  - `"apply_to_class"` applies locks whose conflicts are only on deals **above** the locked node (cases 1 and 2:
    the isomorphic cards share the lock, suit-permuted, and the conflicts are still reported). Case 3
    (rows or combo mask not symmetric on the lock's board) is **still refused** under `"apply_to_class"` with
    `kInvalidArgument` and `rebuild_offer = true`. **Refused-conflict status (E10b):** when `"apply_to_class"`
    refuses a document that also contains resolvable dealt-card conflicts, `status.message` counts only the
    refused board-symmetry conflicts and `status.location` points to the first refused lock (`/locks/j/path`),
    not an earlier resolvable dealt-card conflict.
* **Lock-aware stop rule.** Best responses respect locks: a locked row of the best-responding seat plays its
  lock. So `exploitability_pct` / `_chips` / `mes_seat*` are the locked game's, and they converge to 0 at the
  constrained equilibrium.
  - New metrics `gain_pct_seat0` / `gain_pct_seat1` give each seat's best-response gain (br − value, % of the
    starting pot). They are reported when the solve has locks, or rake (one average-strategy traversal), and
    are absent otherwise. The registry lists them in `EngineInfo::metrics`.
  - **`Targets::target_seat`** (new field, default −1) is the stop metric: 0 / 1 stops on that seat's gain,
    e.g. the unlocked seat. The trace then shows that metric. (MC18: any seat s ≥ 0 whose `gain_pct_seat<s>`
    the engine reports; otherwise the primary metric.)
  - The iteration and time caps (`max_iterations`, `max_seconds`) are unchanged.
* **`Solution::locks_json()`** returns the document in effect: the live job's, or the file's `locks` section.
  It is empty when there are no locks.
* **gs.sol `locks` section** (optional, codec `json`, gsol_format.md §4.6 addition). This is the normalized
  gs.locks/1 document (compact, floats `%.9g`).
  - Every save of a locked job writes it.
  - `build_from_file` re-applies it after restoring the state, so a continued locked Full save equals the job
    that went on, bit for bit.
  - Save As of an opened file keeps it.
  - The strategy sections already hold the locked strategies; the section records which rows are locked.
* **`adjust_lock_strategy(LockAdjust)` → `LockAdjustResult`** (poker.hpp; stateless) implements the lock
  editor's sliders with Pio 2.0 semantics:
  - It moves the selected combos towards target action frequencies (reach-weighted over the selection).
  - Each step serves the action with the largest deficit from the combos and donor actions whose EV loss
    (`ev_donor − ev_receiver`) is smallest.
  - Entries within `mixing_threshold` chips of that smallest loss move together, proportionally.
  - `dont_touch` actions keep every combo's frequency.
  - The result is the adjusted k × 1326 strategy, the achieved frequencies, and two reach-weighted mean EV
    figures over the selection, both ≥ 0: `ev_loss`, what moves to lower-EV actions give up, and `ev_gain`,
    what moves to higher-EV actions win (an unconverged solve, a dominated action). The net EV change is
    `ev_gain − ev_loss`. Without EVs both are 0 and every move is proportional.
  - It returns `kInvalidArgument` for wrong sizes.

| Test | Checks |
|---|---|
| `node_lock_*` (`tests/test_node_lock.cpp`) | locked rows bitwise stable on cpu and ref (flop / turn / river, hand subsets, iso), merge and blocked hands, refusals; constrained best responses = brute force; IP's exploit of a fixed OOP strategy = brute force on S1 and S2; hand-computed river best responses (toy river, S1); a converged lock is a fixed point; E10b `locked = false` writes once and evolves freely (cpu and ref, mixed overrides) |
| `hybrid_host_locked_*`, `hybrid_host_unlocked_*`, `solver_hybrid_lock_rows_reach_the_next_command_buffer`, `solver_hybrid_unlocked_rows_apply_and_evolve`, `cuda_hybrid_locked_solve_matches_cpu`, `cuda_hybrid_unlocked_rows_apply_and_evolve` | host models bitwise = cpu (full offload, both locked and unlocked); Metal / CUDA locked and unlocked solves = cpu (iteration-1 arrays to 1e-4, locked rows bitwise, unlocked rows evolve freely with zero device lock copies, best responses on the CPU path) |
| `api_e10_*`, `api_e10b_*` (`tests/api/test_api_e10.cpp`) | the calls above on cpu and hybrid, states, malformed documents, all failing locks reported in order (`LockResult::errors`), conflicts and the rebuild offer, Full save and continue with locks (bitwise), `target_seat`, `adjust_lock_strategy`; E10b `"lock": false` (values match set strategy, dropped from `get_locks()` / `.isol`, evolves freely, mixed `lock:true` + `lock:false` combo override, bitwise Full continuation), errors-only result, and `"apply_to_class"` refused-conflict pointer |
| `api_e10_int_*`, `api_e10b_exact_symmetry_and_monotone_orbit` (`tests/api/test_api_e10_integration.cpp`) | with wave B (`v02_e10_integration.md`): locks on an edited tree (E8), automatic value refresh during a locked solve and real frequency / EQR at locked nodes (E2b), Save As and continuation of a locked edited Full file (E7c), queries and lock commands during a locked solve's batches, isomorphism conflicts of locks that are not symmetric on their board (every street; own-strategy locks pass), E10b exact orbit symmetrization (bit-for-bit symmetric stored rows, `max_symmetry_adjustment`, gains vs exploitability and iso vs non-iso agreement, monotone $S_3$ orbit and 3-cycle rejection) |
| `api_job_core_target_seat_seeds_last_metric` (`tests/api/test_session.cpp`) | `JobCore` seeds `last_metric_` from `gain_pct_seat<target_seat>` after a stop or lock change |

#### 4.13.1 MC18 addition: node locking on `nlhe_mccfr` (2026-12-09)

`nlhe_mccfr` implements the same calls on preflop decision nodes of live jobs (mc18.md); opened files and
`pushfold_exact` answer `kUnsupported`. `Capabilities.node_locking` is **true** for `nlhe_mccfr` since MC18's
GUI part (registry and live solutions; false for opened files, `pushfold_exact` and the stub's live jobs), and
`NodeFlags::locks` is set at preflop decisions (not at blueprint postflop nodes or flop roots), bounded by the
capability like every flag (§4.15). The app's preflop documents gate the lock editor by that flag; its class
editor and the rules it follows are in mc18.md §8. What differs from the heads-up engine:

* **Hand classes.** The engine's infoset is (node, the actor's hand class of 169), so a lock is a class lock. The
  document still gives 1,326 combos per action. Within each class the combos in the actor's range must be all
  locked or all not, with normalized rows at most 0.05 apart; accepted rows are made exactly class-symmetric
  (E10b's symmetrization with the class as the orbit; `max_symmetry_adjustment` reports the change). Anything
  else is a `LockConflict` naming the class, refused under both `"isomorphism"` values with
  `rebuild_offer = false` (there is no build without the classes). `rows` / `unlocked_rows` count in-range
  combos; `instances` count nodes.
* **Paths.** Preflop canonical paths (optional `seat:` prefixes) or `isolver://` links; `all_runouts` changes
  nothing preflop. A path into a blueprint's postflop answers `kUnsupported` at `/locks/i/path` (bucket nodes are
  not lockable in v1); Pio node ids `kUnsupported`.
* **Training.** A locked infoset plays its lock in every traversal (the traverser's value is the lock-weighted
  sum over the lock's actions; other seats and the average pass sample from it) and its regrets and averages are
  not updated; the average strategy reported there is the lock. Deterministic mode stays bitwise reproducible
  at any thread count. `"lock": false` writes averages = the row and regrets = `reg_scale` × the row (a power of
  two near pot / 1024, clamped to [2^-24, 1]); the strategy equals the row to float rounding (not bit for bit).
* **Metrics.** With locks, on games with the exact evaluator (2-3 seat push/fold, full ranges, no rake),
  `nashconv_mbb` is the locked game's (best responses play the lock at locked infosets) and
  `gain_pct_seat<s>` (% of the starting pot) are reported for every seat s, so `Targets::target_seat` stops on any
  of the 2-3 seats (JobCore looks up `gain_pct_seat<target_seat>` for any seat ≥ 0). Elsewhere the metrics
  are the sampled ones (`avg_pos_regret_mbb` leaves locked infosets out).
* **Files.** The `locks` section (gsol_format.md §8.3) is written by every save of a locked job; a continued
  Full save re-applies it (bit for bit in deterministic mode); `Solution::locks_json()` reads it from opened files.

| Test | Checks |
|---|---|
| `mccfr_locks_*` (`tests/mccfr/test_trainer.cpp`) | Kuhn: the unlocked player learns an exact best response to a locked one (gain 2e-7), locked tables untouched; Leduc: deterministic at 1 and 3 threads, lock-and-clear = unlocked bitwise, refusals |
| `pushfold_locked_best_response` (`tests/pushfold/test_pushfold.cpp`) | lock-aware best responses of the exact evaluator against an explicit construction |
| `mc18_*` (`tests/mccfr_engine/test_preflop_locks.cpp`, `test_blueprint_api.cpp`) | the calls, errors, class conflicts and symmetrization; HU push/fold with the small blind locked: its strategy is the lock, the big blind's matches the exact best response class for class, the exploit's value against the unlocked solve; `"lock": false`; Full save and continue bitwise; lock-then-clear = unlocked; blueprint postflop refused |
| `gpusolver_mccfr_mc18_lock_*` (CTest, `mc6_validate lock`) | HU push/fold (either seat locked) and three-handed: gains and best-response agreement against the exact evaluator |

### 4.14 MC0 additions: N-seat and preflop engines (C1, C2, C4, C8, C9; 2026-12-07)

Contract only for the GUI side (MC7, the preflop browser, consumes it); the engines come with MC4-MC6.

| Contract | Where | What |
|---|---|---|
| C1 (code, additive) | `include/gpusolver/api/types.hpp` | `Capabilities::card_abstraction`, `Capabilities::sampled`, `ChanceView::cards_per_deal`; the HU fixtures `tests/fixtures/api/engines.json` and `chance_X_B18_C.json` gained the keys (false, false; 1) |
| C1 (semantics) | docs/design/mccfr.md §7 | seats in postflop order with position roles, folded seats keep reach, estimated values, mbb/hand metrics, flop roots as 3-card chance nodes, `kNotFound` past a flop root without postflop, no Pio ids |
| C2 | docs/design/spot_v2.md, `schemas/gs.spot.v2.json`, `schemas/gs.spotdoc.v2.json` | gs.spot/2; gs.spot/1 was deleted outright by MC0b (docs/design/mc0b.md) |
| C4 | docs/design/node_paths.md §8 | preflop paths and `gs.pathvectors/2` vectors |
| C7 | `tests/fixtures/mccfr/api/` (README there) | N-seat seeds from `nlhe_mccfr_fixtures` |
| C8 | docs/design/jobcore.md §9, mccfr.md §8 | rounds, Hogwild vs deterministic, autosave hook |
| C9 | docs/design/gsol_format.md §8 | gs.sol/2 sections; HU solutions are gs.sol/2 since MC0b and gs.sol/1 reading is deleted (§8.6 option B, user decision 2026-12-07) |

UI rules that follow: a preflop browser is driven by `caps.preflop` / `caps.multiway`, never by the engine
id; it shows `Seat::role`; it badges `caps.sampled` values as estimates and `caps.card_abstraction` solutions as
abstracted; it does not offer runouts, locks, tree editing or Pio paths when the capabilities say so.
MC7 (docs/design/mc7.md) implements these rules in the document window: a preflop spot's Tab 1 is "Preflop Setup
and Calculations" and the Browser gains the SpotSelector strip; mc7.md §8 lists the engine-side gaps it found.

### 4.15 UA1 additions: node flags, live seats, flop roots (C1, C7; 2026-12-09)

Contract for the unified browser (unified_app.md §3.2–§3.4); engine side built in UA1 stage 1 (`ua1.md`), the
GUI side in stage 2. All additive: new types and fields at the end of their structs, one new free function.

| Addition | Where | What |
|---|---|---|
| `PostflopState`, `NodeFlags` | types.hpp | per-node flags: `abstracted`, `runouts`, `locks`, `tree_edit`, `postflop_available`, `postflop`, `postflop_reason` |
| `NodeView::flags`, `NodeView::live_seats` | types.hpp | filled by every backend whenever `status` is ok (`navigate` and `node`) |
| `ChanceView::postflop`, `ChanceView::postflop_reason` | types.hpp | the flop root's state; only `kAvailable` deals |
| `live_seat_view(const NodeView&)` | poker.hpp, `src/api/live_seats.cpp` | the two-seat form of a node with two live seats |
| C7 | `tests/fixtures/api/*.json`, `tests/fixtures/mccfr/api/*.json` | `flags` and `live_seats` in every node, `postflop` / `postflop_reason` in every chance view; new seeds `nav_F_F_F_R250_F_C.json` (a heads-up flop root), `nav_3way_F_F_F_R250_C_C.json` and `chance_3way_F_F_F_R250_C_C.json` (a three-way one); `chance_F_F_F_R250_F_C.json` is now the `kNotFound` answer |

**The node's street** is `NodeHeader::street` (no new field): a chance node carries the street it ends,
`ChanceView::street` the one it deals.

**Flags.** Each backend sets what the node allows; `Solution::navigate` and `Solution::node` then clear any flag
the solution's `Capabilities` rule out (`abstracted` needs `card_abstraction`, `runouts` needs `runouts`, `locks`
needs `node_locking`, `tree_edit` needs `tree_editing`), so the capabilities stay the upper bound and a UI may
gate by the node alone.

| Backend | `abstracted` | `runouts` | `locks` / `tree_edit` | `live_seats` | `postflop` |
|---|---|---|---|---|---|
| `hu_postflop` / hybrid (live and opened), `hu_postflop_stub` | false | a turn or river deal on the node's line, or the node is before the river | decisions (bounded: an opened file cannot lock; the stub cannot edit) | `{0, 1}` everywhere | `kNone` |
| `nlhe_mccfr`, preflop nodes | false | false | `locks` at decisions (MC18; live jobs only) | empty; at a flop root the seats still in | at a flop root: `kAvailable`, `kMultiway`, `kNoPostflop` or `kAbstractionMissing` |
| `nlhe_mccfr`, blueprint postflop nodes | true | true | false | `[OOP, IP]` of the pot | `kNone` |
| `pushfold_exact`, `nlhe_mccfr_stub` | false | false | false | as `nlhe_mccfr` (the stub has no postflop: `kMultiway` / `kNoPostflop` at flop roots) | as left |

**Flop roots.** `postflop_available` equals `postflop == kAvailable`. `postflop_reason` is English and short:
"multiway: ends at equity", "this solution has no postflop", "abstraction missing"; empty when available.
`chance()` at a flop root answers `cards_per_deal` 3 and `street` kFlop in every case; when not available its
status is `kNotFound` (multiway, no postflop) or `kUnsupported` (abstraction missing) with the reason as message
and the flop root as `location`, and all 52 cards are `kDead` with `representative` −1. Navigating past such a
root keeps the MC6 answer (`kNotFound`, "postflop is not part of this solution"; `kUnsupported` naming the
missing abstraction file).

**Live seats and values.** At a blueprint postflop node the engine fills, for the two live seats only:
`matchups` (kMatchups: the opponent's reach disjoint from combo and board), `equity` / `seat_equity` (kEquity:
showdown equity over the remaining runouts against the opponent's reach, nodeview.md §5; computed on the query
thread and cached per node and iteration), `action_freq_real` at decisions, and with fresh values `eqr` /
`seat_eqr`. The aggregates `seat_ev`, `seat_equity` and `action_ev_avg` of those seats are matchup-weighted as in
heads-up; other seats' rows and entries are 0. `kCategories` is filled at every node with a board
(`classify_into`).

**`live_seat_view`** keeps rows and entries of the two live seats in [OOP, IP] order (`present`, `reach`, `ev`,
`equity`, `eqr`, `matchups`; `seat_combos`, `seat_ev`, `seat_equity`, `seat_eqr`; `header.stacks` /
`committed`), keeps those two `seats` with their solution indices (`seats[r].index == live_seats[r]`, so the
strip can still name them), and turns `header.actor` and every action's `seat` into the row (0 or 1). Per-actor
data, board, categories, buckets, flags and `live_seats` are unchanged. Any other view is returned as it is
(no live seats, three or more, an error, or a view already in two-seat form). `runouts()` uses it for every row
and for the template node, and refuses a flop deal (`kUnsupported`: reports deal one card).

**UI rules.** Show the flop picker only where `flags.postflop_available`; otherwise show `postflop_reason` at the
flop root (and, for `kAbstractionMissing`, the find / build actions of unified_app.md §3.4). Badge
`flags.abstracted` nodes. A UI may enable Analysis ▸ Runouts, the lock editor and tree editing by the node's
flags within the capabilities. The app (UA1 stage 2; locks by MC18, `Workspace::node_lock_access`) does so for
runouts and locks in preflop documents only (an opened preflop file shows its locks read-only where they hold):
heads-up documents keep the capability gate (`Capabilities.runouts`, `node_locking`; a river-start spot still
offers Runouts though no node there has `flags.runouts`), and tree editing follows `Capabilities.tree_editing`
in every document (`flags.tree_edit` is filled but not read yet; ua1.md §2.7, question 3). Hand math, runout
panels and Compare Nodes take `live_seat_view(node)` at postflop nodes of N-seat solutions; so do the seat ids of
runout metrics (`ev:r` is row r of the report, the live pair [OOP, IP]), including the card picker's list
before its report arrives (`runout_seat_choices`).

**Open options (UA1 stage 2).** `struct OpenOptions { int32_t load_mode = kLoadDefault; std::string
abstraction_file; }` and the overload `solution_open(file, const OpenOptions&, Status&)`; the old
`solution_open(file, load_mode, out)` is `OpenOptions{load_mode}`. A non-empty `abstraction_file` is the gs.abs/1
file a blueprint (`nlhe_mccfr`) loads instead of the one its header's `file_hint` and the cache would give; the
fingerprint is still checked. A missing or wrong file is not an open error: the solution opens, preflop browses,
and flop roots answer `kAbstractionMissing` with the message naming the file. Other engines ignore the field.

### 4.16 MC11 additions: projection, path translation, flop evaluation (C1, C9; 2026-12-09)

The engine side of unified_app.md §3.5 (UA2 builds the GUI command on it) and of preflop_scope.md §5.6 / §6
(T1-T3). All additive: new types at the end of types.hpp, three `Solution` methods, three free functions in
poker.hpp, one `hu_postflop` engine option, one optional provenance key (gsol_format.md §3.1).

| Addition | Where | What |
|---|---|---|
| `ProjectQuery`, `Projection` | types.hpp | the query (`path`, optional `tree_json`) and the projected spot with its key, `derived_from_json`, the source's root path, the queried node's projected path, seats, pot, stack, combos |
| `Solution::project(q)`, `project(path)` | engine.hpp | the heads-up flop spot of a preflop-rooted solution's flop decision (milliseconds) |
| `PathTranslation`, `to_projected_path`, `to_blueprint_path` | types.hpp, poker.hpp, `src/api/bridge.cpp` | paths both ways through `derived_from` and a suit map (pure string work) |
| `SuitMap`, `spot_suit_map(from, to)` | types.hpp, poker.hpp | the suit permutation between two spots with one `spot_key` (a cache hit on an isomorphic flop) |
| `FlopEvalQuery`, `FlopEval`, `Solution::evaluate_flop(q)` | types.hpp, engine.hpp, `src/api/flop_eval.cpp` | T1-T3 at one flop decision: blocking, CPU, the caller's thread |
| engine option `derived_from` | `hu_postflop` options schema | an object, recorded as `provenance.derived_from` (live and saved); not read by the solve; `null` = not given, as for every engine option |

**Projection.** `path` is a flop decision `<preflop line>/D<flop>` (any card order; the answer's `root_path` is
canonical) or a node below it (`projected_path` then names that node in the projected spot; the spot is the
same). The node is looked up in the projected spot's tree: the blueprint's, or the chosen `tree_json` (also at a
root without a `tree.postflop` entry). Seats are `[OOP, IP]` of the pot (the projected spot's seats 0 and 1; `seats` / `seat_ids` name them in the
source). Ranges are each seat's reach at the flop root, per combo, with the board's combos removed (`Range` text;
`combos` = their sums). Pot = the line's pot (antes and dead money included); stacks = the effective stack behind
for both; the tree is the root's `tree.postflop` sizes entry, or `tree_json` (a gs.spot/2 `tree` object;
`blueprint_tree` false, `derived_from.tree` `"chosen"`). Projection is exact for the heads-up game it defines:
folded players' cards are not removed (preflop_scope.md §4.1). Codes: `kInvalidArgument` (not a flop decision or
below one, a malformed flop, a bad `tree_json`, an empty range), `kNotFound` (no such node), `kUnsupported` (a
heads-up engine's solution, a multiway flop, no tree for the root without `tree_json`). Live jobs and opened files
answer alike; a live job's `derived_from.solution_id` is `""` (it has none until saved).

**Solving it.** Build a `hu_postflop` job on `spot_json` with engine options `{"derived_from": <derived_from_json>,
...}`; the solution's `provenance_json()` and every save carry it. `isolver eval --project` writes such a
gs.spotdoc/2 and `isolver solve` passes the document's `derived_from` through.

**Paths.** `to_projected_path(derived_from, blueprint_path, map)` turns `<prefix>/D<flop>/<suffix>` into `<suffix>`
(`-` at the flop decision); `to_blueprint_path` the reverse. `map` (`map[blueprint suit] = projected suit`, c d h s
= 0..3) defaults to `derived_from.translation.suit_map`; for another flop of the same line with an empty map the
permutation carrying that flop onto `derived_from.board` is searched. Seat prefixes (`BB:X`) are accepted and
dropped. `kNotFound`: another line, another (non-isomorphic) flop, or a node above the flop decision;
`kInvalidArgument`: malformed input. Turn and river cards keep their display suits after mapping: each solution's
`canonical_path` resolves isomorphic cards, as for any typed path.

**Suit maps.** `spot_suit_map(from, to)`: both must be valid postflop spots with equal version-3 keys; the map is
`inverse(to.suit_perm) ∘ from.suit_perm` (spot_key's `suit_perm[old] = canonical`), so it carries `from`'s board and
ranges onto `to`'s. Different keys: `kInvalidArgument`.

**Evaluation (`gs.flop_eval/1`).** `evaluate_flop` needs a flop decision (`projected_path` "-") with the
blueprint's abstract postflop (an `nlhe_mccfr` blueprint whose abstraction is loaded; `kUnsupported` otherwise). It
solves the projection on the CPU engine (DCFR defaults, `threads`, `isomorphism`) until `target_pct` or
`max_iterations`, then sets the blueprint's strategy on every node instance (each combo plays its bucket's row on
that instance's board) and measures it. That is valid under isomorphism only if the bucket map is invariant under
the suit swaps the engine uses: before solving, every swap the engine will use on this flop and these ranges is
checked against the bucket map, hand by hand, and isomorphism is turned off when one fails
(`projection.isomorphism` false, `buckets_suit_invariant` false, `isomorphism_note` names the board). The report:

| Key | Content |
|---|---|
| `schema`, `units` | `"gs.flop_eval/1"`; the units used below |
| `source` | the projection's `derived_from` |
| `projection` | `spot_key`, `root_path`, `seats` (ids), `pot`, `stack`, `combos`, `hands`, `nodes` (template), `isomorphism` (in effect), `isomorphism_requested`, `buckets_suit_invariant` (`null` when isomorphism was not requested), `iso_check_s`, `isomorphism_note` (only when the check turned it off), `abstraction`, `buckets`, `memory_bytes` (the exact solver) |
| `exact` | `iterations`, `target_pct`, `exploitability_chips` / `_pct` / `_mbb`, `br`, `value` (per seat), `game_value`, `trace` (`[iteration, seconds, pct]`), `build_s`, `solve_s` |
| `t1` | the blueprint in the same game: `exploitability_*`, `br`, `value`, `game_value`, `gain_chips` / `gain_pct` (each seat's best response minus its value against the blueprint), `br_vs_exact_pct` (that best response minus the exact value), `value_diff_chips`, `l1` (`flop`, `turn`, `river`, `all`: reach-weighted Σ\|blueprint − exact\| over actions, 0 to 2, weighted by the hand's reach, the opponent's compatible reach and the chance probability under the exact profile), `seconds` |
| `t2` | `null` without sizes; else `sizes`, `translation`, `br` (each seat's best response on its richer tree), `gain_vs_t1_pct`, `br_vs_exact_pct`, `unmapped_decisions`, `nodes`, `memory_bytes`, `not_extended` (per seat: JSON pointers of the bet size lists left as they were), `seconds`, or `error` |
| `t3` | `seats`: per seat `mean_diff_bb`, `mean_abs_diff_bb`, `max_abs_diff_bb`, `max_class`, `classes` (`class`, `combos`, `ev_exact_bb`, `ev_blueprint_bb`, `diff_bb`; weights = range weight × the opponent's compatible weight); `preflop_shift` `null` (not built, mc11.md §5) |
| `peak_memory_bytes` | the largest sum of solver arenas alive at once (the exact solver is released before T2, so this is the largest single arena) |
| `seconds` | wall time |

Values are the engine's best-response convention (chips relative to half the starting pot), so `br` and `value`
compare within one report; percentages divide by the starting pot. T2 adds the sizes to every bet size list of the
best responder: its per-street `bet` entries, OOP's donk sizes and the `bet` of `tree.edits`' replace_sizes (one for
both seats is split per seat; its raises unchanged). A donk street set to `"none"` and
`tree.one_size_after_raise.bet` (shared by both seats) stay as they are and are listed in `not_extended`. The blueprint seat plays its own strategy, mapping each of its
actions to the richer tree's same-kind action nearest in pot-relative size, and maps the responder's off-tree
bets to the blueprint's two neighbouring sizes by the pseudo-harmonic rule (Ganzfried & Sandholm 2013), rounded
to the likelier one (deterministic, so the number is a best response to one fixed strategy). `isolver eval` runs
it from the command line (`gs.flop_evals/1`: `{schema, file, reports: [gs.flop_eval/1 ...]}`).

### 4.17 MC19 additions: standard errors of sampled values (C1, C5; 2026-12-09)

Additive: two fields at the end of the value block of `NodeView` (types.hpp), no new query field.

| Field | Layout | Filled |
|---|---|---|
| `ev_se` | seats x 1326, as `ev` | with `ev` (kValues) |
| `action_ev_se` | actions x 1326 (the actor), as `action_ev` | with `action_ev` (kActionValues) |

**Meaning.** The standard error of the value beside it, in the same unit (chips won from the pot as it stands,
nodeview.md §5). Filled only where the values are estimates that the engine measures: today `nlhe_mccfr` at
preflop and blueprint postflop nodes and `pushfold_exact` (whose node values are sampled the same way), live and
opened (mccfr.md §7, mc19.md §2). `hu_postflop`, hybrid and the stubs leave both empty, which means "exact or
not measured", never "zero error". Entries are 0 where the combo is not `present` (and for a fold: its value is
exactly 0), and +infinity
where a present combo has no usable error: its class never reached the node in the deals (the value beside it is
a placeholder 0), or its value rests on fewer samples than the engine trusts an error from (`nlhe_mccfr`: fewer
than max(32, 8); the value is a rough estimate, shown as uncertain with "±?"). `live_seat_view()` (§4.15) moves `ev_se`'s rows with `ev`'s; `action_ev_se` is per actor and
stays. The range aggregates (`seat_ev`, `action_ev_avg`) get no error field; a UI that needs one may use the
weighted mean of the combos' errors with the aggregate's own weights, an upper bound (the combos' errors are
correlated).

**UI rules.** Where an EV is shown as text and its error is known, show it as "EV ±se" in the EV's units; mark
an EV whose error is above a threshold (the app: `NumberFormat::kEvUncertainBb`, 0.2 bb, or not finite) as
uncertain, and grey its heat colour where the EV is a colour. The app (src/app) does so in the EV grid view (the
cell greyed toward the grid grey, the corner "~" and the error in the cell's accessible text), the Strategy+EV
corner ("~"), the combo table (every EV column "~3.2 bb ±0.05 bb"), the combo tiles (the EV line with "±", an
action EV's "~", the EV view's fill greyed) and the node panel's per-seat EVs (with the upper bound above).
Compare EV (a difference of two action EVs), the action boxes and the range graph show no error yet.

### 4.18 MC14 additions: three-way pots and standalone three-way spots (C1, C7, C9; 2026-12-09)

Additive. Contract for UA4 (the three-seat browser); engine side in MC14 and its review fixes (mc14.md §5, §6.3,
§13). The app's two-seat views follow the new flag; three-seat panels are UA4's.

| Addition | Where | What |
|---|---|---|
| `NodeFlags::pot_players` | types.hpp | `nlhe_mccfr` postflop nodes: the number of players who saw the flop in this pot (2 or 3; stays 3 after a postflop fold); 0 elsewhere (preflop nodes, `hu_postflop`, stubs) |
| standalone three-way spots | `job_create("nlhe_mccfr")`, `estimate`, `solution_open` | a gs.spot/2 of three seats starting on the flop, turn or river builds, solves, saves and opens (gs.sol/2 game `nlhe_postflop3`, gsol_format.md §8.7) |
| metrics | `nlhe_mccfr_info().metrics` | `exploitability_pct` (% pot) and `exploitability_chips` for those spots: sampled best-response estimates; also `gain_pct_seat0..2`, `ev_seat0..2` |

**Three-way pots.** A node with `flags.pot_players` > 2 is not a heads-up node even when `live_seats` has two
seats (after a postflop fold the folded hand's cards are dead; heads-up hand math would ignore them):
`live_seat_view()` returns it unchanged, `runout_report` refuses it (`kUnsupported`), and the app's
`has_live_pair` is false (its panels list every seat, the node badge adds "3-way pot"). `matchups`, `equity`,
`eqr`, `seat_eqr`, `seat_equity` and `action_freq_real` stay empty there (since UA4 the engine fills them: §4.21); `seat_ev` and `action_ev_avg` are
range averages over sampled joint deals. A heads-up pot of a blueprint has `pot_players` 2 and keeps §4.15.

**The node of a standalone three-way spot.** `seats` are the spot's three seats in postflop order with roles
OOP, MID, IP; `live_seats` `{0, 1, 2}` (two after a fold); `flags.abstracted` true, `runouts`, `locks`,
`tree_edit` false; `pot_players` 3. Paths are the spot's postflop tokens (`X`, `C`, `F`, `B<n>`, `R<n>`, `A<n>`,
optionally `SEAT:`-prefixed; `D<card>` at the turn and river chance nodes; the root is `-`, no flop step);
`r:` node ids are `kUnsupported`. `header.pot` is the contested pot (uncalled chips left out). Strategy,
`bucket`, `reach` and `present` per seat as blueprint postflop nodes; values (`ev`, `ev_se`, `action_ev`,
`action_ev_se`) are sampled on demand per seat and combo (`values_estimated`; §4.17's error rules, infinite
under 32 samples); a folded seat's rows are 0. `chance()` deals one card (`street` the one it starts).
`Capabilities`: `card_abstraction`, `max_seats` 3, `preflop` false, `runouts` false, `node_locking` false,
`resumable` and Full saves for live jobs and opened Full files, Standard always. `probe_solution` reports
`abstraction_available` for `nlhe_postflop3` files as for blueprints. The primary metric of such a job is
`exploitability_pct` (a target stops it), though `EngineInfo::primary_metric` stays `avg_pos_regret_mbb` (the
engine's default for preflop spots); `isolver solve` picks `nlhe_mccfr` for three-seat spots.

### 4.19 MC12a additions: local best response (C1; 2026-12-09)

Additive: two types at the end of types.hpp and one `Solution` method (§4.18 is reserved for MC14). The engine
side of preflop_scope.md §6 V7; the algorithm, its bias and the measurements are in mc12a.md.

| Addition | Where | What |
|---|---|---|
| `LbrQuery` | types.hpp | `deals` (100,000; each played twice, the responder in either seat), `seed`, `threads` (0 = all cores), `max_seconds` (0 = no cap), `extra_sizes` (the responder's extra bet sizes, pot percentages, `"25,150"`), `preflop` (`"call"`, the default, or `"lbr"`), `equity` (`"range"`, the default, or `"calling_range"`), `path` (`""`: the whole game; `<flop root>/D<flop>`: that subgame), `tables_dir` (preflop `"lbr"`: the directory of `hu_class.gseq`; `""` = the gs_equity cache) |
| `LbrReport` | types.hpp | `status`, `report_json` (`gs.lbr/1`), `lbr_mbb`, `se_mbb`, `deals`, `seconds` |
| `Solution::lbr(q)` | engine.hpp | LBR on a live job or an opened file: an `nlhe_mccfr` blueprint or preflop solution, or a `pushfold_exact` one; heads-up here, 3+ seats since MC12b (§4.19b) |

**Threading.** `lbr` blocks the caller's thread: seconds to minutes (mc12a.md §4: 600-1,800 hands a second at 6
threads on a real blueprint). The backend is held only to copy the strategy (a live job: at its next batch boundary);
the deals are then played on a pool of `threads` workers, so a running solve continues meanwhile. A UI calls it
off the UI thread. Without `max_seconds` the result is the same bits for any thread count; with it the run stops
at a chunk of 32 deals, `timed_out` is true and the numbers are not reproducible. Memory does not grow with
`deals` (deals run in blocks).

**Variants.** The library default is the paper's (preflop `"call"`, `"range"`). V7's headline number is preflop
`"lbr"` with `"calling_range"` (mc12a.md §5): the paper's variant goes negative against our blueprints and then
bounds nothing. A subgame (`path`) starts at the flop and ignores `preflop` (it needs no class table).

**Codes.** `kUnsupported`: more than two seats (until MC12b; since then the multiway LBR, §4.19b), a heads-up engine's (`hu_postflop`) solution, a blueprint whose
abstraction or leaf equities are not at hand, or preflop `"lbr"` on the whole game without `hu_class.gseq` in
`tables_dir` (or the cache). `kInvalidArgument`: `deals` < 1, `preflop` or `equity` not one of the names, a `path`
that is not a flop decision (or is below one), malformed `extra_sizes`. `kNotFound`: a path with no such node (as `navigate`).

**`gs.lbr/1`.** Values are mbb per hand; a subgame's are relative to half the root's pot (the exact engine's
convention, so they compare with `gs.flop_eval/1`'s `t1.br`).

| Key | Content |
|---|---|
| `schema`, `units` | `"gs.lbr/1"`; the units |
| `source` | `engine`, `iteration`, `spot_key`, `solution_id` (`""` live), `abstraction` (blueprints), `seats` (ids, seat order), `bb` |
| `query` | the query's fields as used, `threads` resolved |
| `seats` | per seat `{seat, value_mbb, se_mbb}`: the responder's winnings in that seat |
| `lbr_mbb`, `se_mbb` | their mean over the duplicate pairs and its standard error: without rake a lower bound on the exploitability (NashConv / 2) up to the error; a negative value bounds nothing |
| `deals`, `seconds`, `deals_per_s`, `timed_out` | |
| `raked`, `note` | with rake the game is not zero-sum: `lbr_mbb` is then the responder's mean winnings, not a bound |
| `responder_actions` | per street (`preflop` ... `river`): `fold`, `check_call`, `bet_raise` |
| `rich_nodes` | the largest richer tree per responder position (OOP, IP); 0 without extra sizes |
| `unmapped_decisions`, `unmapped_fallback`, `unmapped_actions`, `unmapped_runs`, `unmapped_value_mbb` | with extra sizes: blueprint decisions the translation cannot place (the template has no decision left there, typically its all-in was called where the richer tree leaves chips behind); the blueprint then checks or calls (`unmapped_fallback` `"check_call"`, `unmapped_actions` counts it), the runs that reached one, and their share of `lbr_mbb` |
| `warnings` | options that were not (fully) used: extra sizes without a postflop blueprint (push/fold, preflop only), size lists the richer tree leaves as they are (a donk street set to `"none"`, one size after a raise); empty otherwise |

### 4.19b MC12b additions: multiway LBR and head-to-head (C1; 2026-12-10)

Additive: two fields at the end of `LbrQuery`, two types after `LbrReport` and one `Solution` method; `Solution::lbr`
now measures solutions of 3+ seats instead of refusing them. The heads-up path and its report are unchanged. The
algorithms, their bias and the measurements are in mc12b.md.

| Addition | Where | What |
|---|---|---|
| `LbrQuery::samples`, `boards` | types.hpp | 3+ seats: opponent-hand tuples per responder decision (256) and board completions per tuple (16) |
| `Solution::lbr` on 3+ seats | engine.hpp | the multiway LBR: every seat in turn against the solution, with a self-play run on the same deals |
| `H2hQuery` | types.hpp | `deals` (100,000; each played once per hero seat), `seed`, `threads`, `max_seconds`, `preflop_boards` (64), `hero_seats` (ids or indexes, comma separated; `""` = every seat) |
| `H2hReport` | types.hpp | `status`, `report_json` (`gs.h2h/1`), `value_mbb`, `se_mbb`, `plain_mbb`, `plain_se_mbb`, `variance_factor`, `deals`, `seconds` |
| `Solution::head_to_head(opponent, q)` | engine.hpp | this solution (A) against `opponent` (B): A in one seat, B in every other, rotated over the hero seats with the same cards; AIVAT estimate and plain Monte Carlo on the same hands |

**Threading** as `lbr` (§4.19): each backend is held only to copy its strategy, the hands are played on the caller's
thread with `threads` workers, the same bits for any thread count without `max_seconds`.

**Codes.** `lbr` with 3+ seats: kUnsupported for `extra_sizes` or a `path` (the whole game with the solution's sizes
only), kInvalidArgument for `samples` < 1, `boards` outside 1-4096 or `samples` x `boards` above 65,536 (each
worker keeps that many sampled deals); `equity` `"range"` is reported in `warnings`
(the multiway responder always values a called bet against the hands that continue). `head_to_head`: kUnsupported
when either side is not an `nlhe_mccfr` or `pushfold_exact` preflop-rooted solution, or the two are not the same
game (seats, tree, chips at a node, rake, ranges, terminal model: the first difference is named; card abstractions
may differ); kInvalidArgument for `deals` < 1, `preflop_boards` outside 1-4096 or an unknown hero seat.

**Multiway `gs.lbr/1`.** The keys of §4.19, with `multiway: true`; `seats` has an entry per seat with `value_mbb`,
`se_mbb`, `self_mbb`, `self_se_mbb` (the solution's own winnings in that seat on the same deals), `gain_mbb`,
`gain_se_mbb` (value - self, paired); `gain_sum_mbb`, `gain_sum_se_mbb` (a lower bound on NashConv, rake or not);
`lbr_mbb` is the mean of the seats' values; `tuples_dropped`; `query` adds `samples`, `boards`; the `unmapped_*` keys
and `rich_nodes` are 0.

**`gs.h2h/1`.** Values are A's net winnings in mbb per hand.

| Key | Content |
|---|---|
| `schema` | `"gs.h2h/1"` |
| `a`, `b` | each side's `source` as in `gs.lbr/1` |
| `query`, `units` | the query as used (`threads` resolved); the units |
| `value_mbb`, `se_mbb` | AIVAT over the hero seats |
| `plain_mbb`, `plain_se_mbb` | plain Monte Carlo on the same hands |
| `diff_mbb`, `diff_se_mbb`, `diff_z` | plain - AIVAT per deal: 0 in expectation (the unbiasedness check) |
| `variance_factor`, `plain_equivalent_deals` | var(plain) / var(AIVAT) per deal; deals x factor |
| `seats` | per hero seat `{seat, value_mbb, se_mbb, plain_mbb, plain_se_mbb, variance_factor}` |
| `deals`, `seconds`, `deals_per_s`, `timed_out`, `raked`, `note` | |

### 4.20 UA3 addition: abstraction presets and their cache state (C1; 2026-12-09)

Additive: free functions in engine.hpp next to `store_open`; nothing in the engines or the file formats changes.

| Name | What |
|---|---|
| `AbstractionPreset {id, buckets, fingerprint, verified}` | one MC9 preset: `bringup`, `default`, `b500`, `b2000`, `b5000`, `b10000`, `b20000`; `verified` false for b20000, whose fingerprint no `--preset b20000` build has confirmed yet (ua3.md §5) |
| `abstraction_presets()` | the presets in that order, each with the fingerprint its build gives (builds are deterministic) |
| `AbstractionFileState` | `kMissing`, `kCached`, `kBuilding` |
| `abstraction_cache_entry(fingerprint, preset_id)` | the file's state in the cache, and its path |

**Meaning.** `kCached`: the cache (`$GPUSOLVER_ABS_DIR`, else the user's cache folder, MC9) holds
`<hex>.gsabs` of the fingerprint (files are named by their fingerprint, so a build that gives another fingerprint,
for instance if b20000's entry is wrong, is never reported as that preset's file). Otherwise `kBuilding` while
`gsabs build --preset <preset_id>` runs into that cache: the tool keeps a marker `<preset>.gsabs-building` next to
the output. A thread of its own refreshes the marker's time every 10 s, whether or not the build logs; the tool
removes it when the build ends, on an exception, and on Ctrl-C or SIGTERM. A marker not refreshed for
`kAbstractionBuildFreshSeconds` (60 s) was left by a build that was killed and counts as `kMissing`. The marker is
named after the preset only when every setting that shapes the tables is the preset's (`effective_preset()`,
build.hpp): `--seed`, `--iters`, `--init-sample`, `--lloyd-*`, `--no-hamerly` or `--buckets` make the build
"custom", with no marker. An empty or malformed fingerprint is `kMissing` with an empty path. Only the file system
is read, so a setup tab may call it on each refresh. The app's preflop setup tab shows it beside the abstraction
preset (ua3.md §1.3).

### 4.21 UA4 additions: three-way pots in the app (C1, C3′, C10′; 2026-12-09)

Additive. One NodeView field at the end of types.hpp and new node data in pots of three; the rest is app core
(`src/app/three_way.{hpp,cpp}`, `live_seats.hpp`) and the 3-way setup tab. This changes §4.18's "stay empty" for
`matchups`, `equity`, `eqr`, `seat_eqr`, `seat_equity` and `action_freq_real`: the engine now fills them in pots of
three (below). Design and tests: ua4.md.

| Addition | Where | What |
|---|---|---|
| `NodeView::pot_seats` | types.hpp | `nlhe_mccfr` postflop nodes: the seats that saw the flop in this pot, in postflop order (`[OOP, IP]` or `[OOP, MID, IP]`); unchanged after a postflop fold (a folded seat stays listed); empty elsewhere |
| three-way showdown data | `navigate` / `node` with `kEquity`, `kMatchups` in a pot of three | `matchups` (each live seat's combo weight times the joint weight of its two opponents' ranges after card removal), `equity` (each live seat's exact pot share at showdown against the other two, ties split two or three ways, the rest of the board enumerated), `seat_equity` (weighted by the joint weights; the live seats' shares add up to 1), `eqr` / `seat_eqr` (EV over equity times pot), `action_freq_real`; a folded seat's rows and its `seat_equity` are 0 and its cards are dead for the other two. Where two seats have folded (a fold terminal with one seat left) there is no showdown: these stay empty, as in MC14, and the node browses for any fields |
| `pot_equity3(board, reach, live, pool, with_equity)` | mccfr_engine/node_equity.hpp | the computation (inclusion-exclusion over the two opponents' card removal; brute-force tested) |

**Cost.** Exact: one sorted sweep per full board, so a flop node enumerates every completion of its board,
C(49,2) = 1,176 runouts (a turn node 48, a river node one; 1,081 and 46 of them are consistent with any one
hand). The engine caches the result per node and iteration; on a flop with wide ranges it takes tens to a few
hundred milliseconds on the box's pool (ua4.md §6, deferred measurement). Without `kEquity` no runout is swept: the
joint weights alone (microseconds) are computed for `kMatchups`, a decision's `action_freq_real` and, on
blueprints, the values' range averages.

**App rules (C3′).**
* `three_way_pot(n)`: a postflop node with `flags.pot_players` > 2. `pot_seat_list(n)` gives its three seats
  (`pot_seats`; a three-seat view's 0, 1, 2 when the engine leaves it empty; an older N-seat file without them lists
  every seat, as in MC14), `panel_seats(n)` lists them in the node
  panel, the line view and the graph (a 6-max blueprint's three-handed pot shows those three seats, not six), and
  `folded_in_pot(n, s)` marks a seat that folded postflop (the node panel's name gets " (folded)").
* Heads-up-only views stay off in a three-way pot and say why: Runouts, the runout strip, Solve This Flop Exactly
  and Node Locking get " (heads-up pots only)" in their menu titles (`heads_up_only_suffix`), and
  `heads_up_only_reason` gives the sentence ("Runouts is for heads-up pots: this node is in a 3-way pot."), shown
  on the status line when such a view is invoked while it is off (its shortcut, or a button that sends the
  command). The menus have no tooltips, so the title suffix is the menu's form of the reason. Compare Nodes works seat by seat: when either node is in a three-way
  pot neither is mapped to `[OOP, IP]`, so a seat index means the same solution seat on both sides. When a new
  after node switches the pair between the two forms, the chosen seat is carried over as the same solution seat
  (the actor when that seat has no row in the new form).
* The node panel's strategy note starts with the badge (`node_badge`: "≈ abstracted · ≈ estimates (sampled) · 3-way
  pot") at such nodes, so standalone 3-way solves (no seat strip) show it too.
* A 3-way postflop document (`Workspace::three_way()`: three seats starting on the flop, turn or river) runs on
  `nlhe_mccfr` whatever `--engine` forces, with the document's engine options only (as preflop documents), a 120 s
  time stop by default, and `exploitability_pct` as its primary metric (`JobModel::primary_metric()`, overriding
  `primary_metric_display(engine)`: §4.18's job metric, not the engine's listed one). Node locking is read-only
  there with the reason.

**C10′.** File ▸ New's third game, "NLHE 3-way postflop" (`Feature::kThreeWayPostflop`, now on), opens
`three_way_document()` in a window whose Tab 1 is "3-way Postflop Setup and Calculations" (`ThreeWayTab`,
`ThreeWayState`, `DocumentWindow.three-way`; probe slots 530-549).

### 4.22 UA5 addition: rake cap tiers and the app's rake structures (C9, C1; 2026-12-09)

Additive. gs.spot/2 keeps its version: `game.rake.cap_tiers` had a schema already and was refused by the check; it is
now accepted (spot_v2.md §4, ua5.md).

| Name | What |
|---|---|
| `game.rake.cap_tiers {by, tiers: [{players_gte, cap}]}` | `by`: `dealt` (players dealt in) or `saw_flop` (players who saw the flop); 1..10 tiers, `players_gte` 2..10 strictly ascending, `cap` in chips >= 0. The last tier whose `players_gte` is at most the count replaces `cap`; none: `cap` (null: uncapped). The check normalizes it (`check_spot().normalized` keeps it as given, numbers as numbers) and reports schemas/diagnostics.md's `/game/rake/cap_tiers...` rows |
| Preflop-rooted spots (`nlhe_mccfr`) | settle with the tiers: `by dealt` counts the seats of the spot, `by saw_flop` the players who saw this hand's flop. A pot that ends before the flop is not raked with `no_flop_no_drop`; with it off, `by dealt` counts the seats as for any pot and `by saw_flop` counts 0 (nobody saw the flop), so no tier applies and `cap` does (null: uncapped; the check warns at `/game/rake/cap`) (`RakeRule::cap_for`, `settle_pots`, src/core/showdown.cpp). `pushfold_exact` refuses any rake as before |
| Postflop-rooted spots (`hu_postflop`, the 3-way flop game) | `by saw_flop`: one constant cap, the tier for the spot's seat count (2 or 3); a tier cap of 0 with `pct` > 0 warns at `/game/rake/cap_tiers/tiers/<i>/cap` (the spot solves rake-free); `by dealt` is an error at `/game/rake/cap_tiers/by` (not part of a postflop spot) |
| `Solution::project` / `postflop_root_spot` (§4.16, §4.18) | a projected pot gets a flat rake: `cap` = the cap the tiers give that pot (players dealt in = the source's seats, saw_flop = the pot's live seats), no `cap_tiers`; `provenance.derived_from.rake` holds the source's `game.rake` when it had tiers (absent otherwise, so earlier projections are unchanged) |
| `spot::rake_rule(rake_json, chip_unit)` | src/spot (internal): the normalized `game.rake` as the core's `RakeRule` (validated; throws `std::invalid_argument`) |

**The app's rake structures** (src/app/rake_library.hpp, rake_editor.hpp; the app core, not the C1 API).
`RakeStructure {name, pct, cap_bb, no_flop_no_drop, by, tiers[{players_gte, cap_bb}]}` is kept in big blinds and
written into a spot in its chips (`rake_json(s, bb)`, rounded to 1e-6 chips; `no_flop_no_drop` only when false).
The library is the built-in structures (None, 5% cap 4bb (50NL), 5% cap 0.6bb (500NL), and two tiered examples)
followed by the user's, saved to `rake_structures.json` in the app's configuration folder:

```json
{"schema": "isolver.rake/1",
 "structures": [{"name": "Club 6-max", "pct": 4, "cap_bb": 1, "no_flop_no_drop": true,
                 "tiers": {"by": "dealt", "rows": [{"players_gte": 3, "cap_bb": 2}, {"players_gte": 5, "cap_bb": 3}]}}]}
```

Names are unique ignoring case and may not be a built-in's. The library never loses a user's structure: an entry
that does not read, does not validate, repeats a name or takes a built-in's is not listed (counted in the load
message) but kept, and every save writes it back after the listed ones as it was. A file that cannot be read or is
not this schema is refused (the built-ins stay) and kept as it is; the load message says so, the editor's save note
names the backup, and the next Save or Delete first renames the file to `rake_structures.unreadable.json` (or
`.unreadable-2.json`, ... the first free name), then writes the new library; if that rename fails nothing is
written. A document keeps
only `game.rake`, never a structure's name: the preflop tab's Rake choice shows the structure whose rake equals the
document's, else "As in the spot file: <the rake in words>". The heads-up tree tab's "from structure" row writes a
flat `pct` / `cap` (`heads_up_rake(s, players_dealt_in, bb)`: tiers by players who saw the flop count two). Its
Rake cap field shows the cap the solve uses: for a spot opened with `cap_tiers` by `saw_flop`, the tier for two
players (else `cap`), and the row's note says the tiers give it; typing a cap writes `cap` and removes `cap_tiers`,
so the field and the compiled tree always agree (diagnostics under `/game/rake/cap_tiers` show at the field).

### 4.23 UA6 additions: live fields that keep their place (C3′ / C10′; 2026-12-09)

Additive; ua6.md has the audit. §4.21 and §4.22 are UA4's and UA5's.

| Name | What |
|---|---|
| `gs::app::live` (`src/app/live_fields.hpp`) | the live-number formats and their templates; pure, no Slint |
| `kIterationTemplate`, `kElapsedTemplate`, `kExploitTemplate`, `kNone` | "8,888,888", "88 min 88 s", "Exploitable for 888.888 % of the pot per hand", "–" |
| `kRunningPhases`, `state_template()` | the phases a running job reports ("warming GPU"); the widest readout state over every split state, phase and saving where a save can run (Stopped, Finished): "Running (warming GPU)" |
| `metric_template(MetricDisplay)`, `readout_metric_template(engine_id)` | the widest text of a metric's format ("888.88% pot", "888.8%", "88888 <unit>", "-" first when higher is better); the readout's: the wider of the engine's primary metric and "888.88% pot" |
| `iteration(n)`, `elapsed(s)`, `fixed_width(v, int_digits, decimals)`, `metric(md, v)` | formats that stay within their template: "12.3M" past 10 M iterations, "123 h" past 100 h, decimals dropped one by one as the integer part grows, three significant digits then "k" / "M" |
| `fits(value, tmpl)` | the tests' model: no more digits and no more code points than the template |
| `widest_like(value, can_be_negative)` | each number as at least three 8s with its decimals, "-" first when it can be negative or carries a sign; a word's digits ("As2c") stay. `gs::app::TileLine::value_template` (pk_combo.hpp) is built from it part by part: a combo tile line's value template |
| `ReadoutInput`, `Readout`, `readout(in)` | the status bar's readout as fields (iteration, metric, time, state) while the job is Running, Stopping, Stopped or Finished (from iteration 0 on), else one text |
| `run_detail_rows(job, targets)` | Run details: the same labels in the same order for a job's life ("–" until reported) |

**Slint.** `components/live_text.slint`: `LiveText` (its width from `template` in its own font, right-aligned by
default, tooltip when elided), `LiveLines` (a caption of fixed `lines` in a box that many of the font's own lines
tall, measured; wrapped then elided, tooltip when elided), `LiveRow` ("label value", the value a LiveLines),
`global LiveLayout` (the templates C++ pushes; probes) and `LiveProbe` (`LiveRect` carries `elided` and `wrapped`). `StatusBar` gains `readout-split` and `readout-fields`
(DocumentWindow passes them). `TileLineData` gains `value-template`: a tile line chooses its label form for the
template's width when that fits, so the form does not switch as the value's digits change. A new live number in the
UI goes in a LiveText or LiveRow with a template from `gs::app::live`, never in a box sized by its text.

**Probes.** `apps/isolver/live_layout.hpp` `live_slot`: status bar 0-10, tree tab 20-45, preflop tab 50-93
(`kCount` 96); on under `--gate`, `--e2e` and `--perf`. The UA6 gate (gate_ua6.cpp) samples them with TreeState's
and ViewsBridge's probes and fails on any move; `clear_live_probes()` empties the slots and bumps the epoch so a
probe that went away shows as gone.

### 4.24 UA7 additions: the card-abstraction library and in-app builds (C1, C3′, C10′; 2026-12-10)

Additive; ua7.md has the design. Nothing existing changes meaning: `pf.abstraction` keeps items 0..6 (the presets)
and gains the library's other entries and "Custom..." after them.

| Name | What |
|---|---|
| `gpusolver/api/abstractions.hpp` (C1) | `AbstractionBuildSpec` (buckets a street, Lloyd updates, seed, threads, dir, `test_tables`), `check_abstraction_spec`, `abstraction_spec_preset` / `abstraction_spec_of_preset`, `estimate_abstraction_build` (seconds, peak bytes, file bytes, per phase; available memory), `AbstractionBuildControl` (cancel, phase, fraction), `build_abstraction` (blocking; the caller's thread), `abstraction_build_phases()`, `AbstractionFileInfo`, `read_abstraction_file`, `list_abstraction_files`, `import_abstraction_file`, `delete_abstraction_file`, `abstraction_cache_folder()`; all `noexcept` |
| `gpusolver/abs/control.hpp` (gs_abs) | `BuildPhase`, `BuildControl`, `BuildCancelled`, `ControlScope` (thread-local; the pipeline's chunks check it); `build_abstraction(..., const BuildControl*)`, `estimate_build`, `read_summary` |
| `gs::app::AbstractionLibrary` (C3′) | the presets, the cache's files, the app's records (`abstractions.json`: names, settings, build time); refresh, rename, forget, record, `with_abstraction` |
| `gs::app::AbstractionBuilds` (C3′) | one background task (build or import) for the app; `start`, `import_file`, `cancel`, `snapshot` (phase, overall fraction never going back, ETA), `finished(id)`, `finished_since(id)`; `set_test_tables` (gate) |
| `gs::app::AbstractionSheetModel` (C3′) | the sheet's Library and New pages and the build strip; `blueprint_store_estimate` |
| `AppModel` | `abstraction_library()`, `abstraction_builds()`, `poll_abstractions()`; `AppPaths::abstraction_file` |
| `PreflopTabModel` | `set_abstraction_sources`, `abstraction_editor_item`, `apply_abstraction` (undo "Change Card Abstraction"), `set_pending_build`; `AbstractionState` gains `spec`, `can_build`, `app_build` |

**Slint (C10′).** `files/abstraction_sheet.slint`: `global AbstractionSheetState`, `AbstractionSheet`,
`AbstractionRowData`, `AbstractionPairData`; DocumentWindow's `focus-abstraction-sheet()`. `PreflopState` gains
`abstraction-can-build`, `-can-find`, `-can-cancel`, `-can-build-solution` and `abstraction-action(string)`.
Probe slots: preflop tab 380-383 (Build, Find…, Cancel build, Manage…) and 398 (the Browser's "Build abstraction…");
the sheet reports geometry ids (`abs_geo`, abstraction_controller.hpp).

**Commands.** `solver.abstractions` (Solve ▸ Card Abstractions…, shell extra) and the window commands
`abstraction.library`, `.new`, `.build`, `.cancel`, `.find`, `.build_for_solution` (AbstractionController). Quit while
a build runs asks first, and so does closing the last document window (`App::close_asks_quit`, `App::last_open`).
`platform::request_attention()` (macOS: the Dock icon once, when inactive). `build_abstraction` returns `kBusy` for a
preset whose marker is fresh (gsabs builds it now). `PreflopTabModel::apply_abstraction` clears the pending build (a
choice made while a "Use when built" build runs wins). Test-tables entries are offered in the picker and for Use only
while the app builds test tables (the gate).
