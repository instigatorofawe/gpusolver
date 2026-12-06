# GUI wave S1, package s1/core: the app core (2026-12-06)

> **Corrections after the S1 integration** (gui_s1_integration.md). `line_view.hpp` holds the app's one
> `LineBox` (merged with s1/components'). Added for the shell: `WorkspaceEnv::{adjust_options,
> adjust_targets, force_engine_id}`, `Workspace::{go_targets, awaiting_save, set_panels, encode_panels,
> decode_panels}` with the log panel on by default and persisted in `DocumentUiState::panels`,
> `AppModel::{on_recent_changed, customize_env}`, a public `BrowserModel::grid_options()`; only an `.ispot`
> saves in place; `SolutionLoader`'s destructor no longer waits. `gpusolver_app_tests` has 85 tests. The
> §2 shell API is current apart from these; the contracts are in gui_contracts.md §2.2. §5's doc issues are
> fixed in gui_contracts.md, gui.md and multiplatform.md §3 (the Linux Balanced ordering stays open).

S1/core ports the SwiftUI app's SuiteCore, SuiteCoreTesting and SuiteCoreTests (Swift at b845c16) and
the window logic of AppShell (Workspace.swift, Documents.swift, WindowCloseGuard.swift) to the C3′ app
core in `src/app`, on top of S0. Everything is toolkit-free C++20 that depends on `gs::api` and std
only (plus nlohmann/json inside `.cpp` files). It is UI-thread only, except the QueryWorker and two
helper threads (save, open). All of it is unit-tested in `tests/app` without a UI, on the stub engine.

The v0.1 scope applies. S2 items (U3 tab contents, U4a card navigation, U4b views) are left out except
as placeholders: their catalog commands exist and report `can() == false`.

**Status.**

* `gpusolver_app_tests` has 61 tests (36 in S0; 3 added by the review fixes in §6). It and the include check pass on macOS arm64 and on Linux
  arm64 (Docker, clang 18).
* The full ctest passes on macOS.
* The GUI build (`build/gui`, `-DGPUSOLVER_BUILD_GUI=ON`) still compiles `isolver_gui` unchanged
  against the extended headers. The S0 gate (`--engine hu_postflop_stub --gate`) passes all 12 checks
  with the longer native menus (75 shortcut rows).
* Every S0 public declaration is still there, unchanged or extended. The one exception is that
  `NodeIdForm` moved from `settings.hpp` to `node_path.hpp`, and `settings.hpp` includes it, so existing
  code still compiles.

## 1. What was built

| Header | What | Swift origin |
|---|---|---|
| `node_path.hpp` (new) | C4 canonical paths: parse, format, depth, dealt cards. Pio node ids both ways through a replay of the HU betting rules (b<n> = cumulative chips, `c` = check or call, all-in from the root stacks). Also the node field's input in either form and the display form (D20) | NodePath.swift, PioNodeID.swift |
| `errors.hpp` (new) | Status codes in the fixture spelling, user-facing titles, `describe(Status)`, `AppError` with its display site (status bar / log / field / alert) | AppError.swift |
| `file_io.hpp` (new) | Read, atomic write (tmp + rename, directories created), file-name sanitising, `unique_path` (`x-2.isol`) | Documents.swift helpers |
| `spot_document.hpp` (new) | `SpotDocument` (gs.spotdoc/1, `.ispot`; a bare gs.spot/1 also loads): engine block, targets, saved solutions, UI state. Stable pretty JSON. `DocumentModel`: undoable edits, the Edited state from the undo clean mark, save / save as (relative solution references re-based), crash-recovery copies, `add_solution` (D36), `reset` (browse mode) | SpotDocument.swift, Documents.swift |
| `undo.hpp` (extended) | Groups (one undo step for several edits) and a clean mark that survives undo / redo and is lost when it becomes unreachable | UndoManager use in Workspace |
| `recent_files.hpp` (new) | File ▸ Open Recent: newest first, deduplicated, limit 10, parent folder shown on name clashes, pruning, `recent.json` | NSDocumentController recents |
| `ui_state.hpp` (new) | State restoration (§3.8): window frames per kind (fitted to the screens on restore, cascaded), split fractions, last node and view per document (capped at 200), the documents open at quit, `state.json` | SceneStorage / AppStorage |
| `library.hpp` (new) | Library folders (Trees, Ranges, Solutions). The Ranges menu tree with subfolders. Load and save of range files (sanitised, cannot leave the folder). Templates (built-in plus Trees). Proposed save paths. Favorites (D36: solution id + file hint + path + view, `favorites.json`) | Library.swift, Favorites.swift |
| `settings.hpp` (extended) | The gui.md "Settings" groups. New keys: heat palette, four-colour deck, action numbers, default save mode (Standard in v0.1), document autosave on / interval, solution autosave on finish (off, D25), reopen documents. Schema versioning (`isolver.settings/2`, step-by-step migration, newer files flagged). Range checks. `SettingsStore`: listeners that fire only on a change (U1-8), auto-save, and a newer file's unknown keys kept on save | Settings.swift |
| `job_model.hpp` (extended) | Async `save_solution()` on a helper thread (`Job::save` blocks for seconds), with the result arriving in `poll()`. Unsaved-solve tracking (`has_unsaved_solve`, `is_solving`, `close_needs_confirmation`). The stats block and trace for the sparkline. The G-QoS readout (`solver_thread_class`, `solver_below_ui`) | JobModel.swift |
| `solution_loader.hpp` (new) | Browse mode: `probe_solution`, then `solution_open` on a helper thread, polled. A file that does not fit in RAM waits for confirmation (§3.7) | Workspace.openSolution |
| `line_view.hpp` (new) | Display data for the line view and the node panel: action labels in the current units, frequencies (D16), taken action, the chance card and the card it was "solved as", the re-branch path (D15 cut), and per-seat EV / equity / EQR with a "values @ it N (stale)" note | LineView, ValueDisplay |
| `browser_model.hpp` (extended) | `go_to_input` (node field, either form), `rebranch`, history access, `set_mode` / `set_units` / `cycle_units` / `set_grid` / `cycle_grid`, `line_boxes()`, `node_panel()`, `node_id()`, `root_stacks()`, `number_format()` | BrowserModel.swift |
| `commands.hpp` (extended) | The §2.12 v0.1 items that were missing: New from Template, Open Recent, Save As, Load / Save Range, Cut, Select All, grid / units / cell-fill / panel submenus, Show Folded Hands, outer-card arrows, Clear Selection, Reset, Performance and Backend submenus, Show Log, Help, What the Numbers Mean. New fields `submenu`, `checkable`, `browser_key`. 75 commands (42 in S0), no duplicate shortcuts, groups 0..3 per menu (the S0 `.slint` indexes four sections) | MenuCommands.swift |
| `workspace.hpp` (new) | One Spot window's model: the document, job, browser and loader together. `can(id)`, `is_on(id)` and `perform(id)` for every window command. Asynchronous prompts and save paths (§2 below), the close guard and the rebuild question (U1-5), Stop and Save, browse mode, Edit Spot as New, the live grid feed, solution autosave on finish, crash-recovery autosave, settings pushes (U1-8), and the U1-4 rule (bare keys off while a text field has focus) | Workspace.swift, WindowCloseGuard.swift |
| `app_model.hpp` (new) | The app: SettingsStore, recents, UI state, favorites, and windows (new, from a template, open by type, find, close). Also the quit review over every window, session save and reopen, crash recovery restore, settings fan-out, and favorites of the current node | AppState, Documents.swift |
| `gpusolver/api/threads.hpp` (new, C1 additive) | G-QoS (§3 below) | — |

Tests (`tests/app`, new files):

* `test_app_node_path`: all 4241 C4 vectors of `tests/fixtures/path` both ways, the grammar, and the node
  field.
* `test_app_documents`: every `schemas/examples/*.ispot` round-trips; DocumentModel; file helpers; recents;
  UI state; library, ranges, templates and favorites.
* `test_app_threads`: classes, the platform ordering, the QueryWorker's class, and the JobModel profile.
* `test_app_workspace`: on `hu_postflop_stub`:
  * build, go and browse;
  * the close guard with Save… through the async save;
  * the rebuild / reset question;
  * Stop and Save on a running solve, then browse mode on the written `.isol`, plus a corrupt file;
  * a save in progress: Go / Build / Reset disabled, Close with Save… waiting for it, Discard closing at
    once; and Go after a save making the solve unsaved again;
  * edits, undo and stale state; performance; settings pushes;
  * every catalog command answered.
* `test_app_app_model`: windows, settings fan-out and persistence, the quit review, session restore
  (reopening a document brings back its units, view and last node), error paths, a library-root change,
  crash recovery, favorites, and opening the saved `.isol` as a browse window.
* `test_app_undo` and `test_app_settings` got tests for groups, the clean mark, schema versions,
  migration and the store.

The tests are deterministic. They wait with `wait_until` (scaled by `time_scale()`) and never assert on
timing. A run takes about 3 s.

## 2. API for the shell

What `apps/isolver` (s1/shell, s1/components) needs. All of it is UI-thread only.

**Start-up and windows.**

```cpp
gs::app::AppPaths paths = gs::app::AppPaths::defaults();
paths.templates_dir = bundle / "schemas/examples";          // the built-in templates (empty: none)
gs::app::AppModel app(paths, poster /* slint::invoke_from_event_loop */);
app.load();                       // settings, recents, state, favorites; show app.load_errors() once
for (auto& p : app.documents_to_reopen()) app.open(p);      // session restore (setting, default on)
for (auto& r : app.recoveries()) /* offer */ app.restore_recovery(r);
gs::app::Workspace* w = app.new_window();                   // File ▸ New Spot
w = app.new_from_template(path);                            // File ▸ New from Template (list_templates)
w = app.open(path, &status);                                // .ispot / .json / .isol; returns an open window if any
app.edit_as_new(*w);                                        // File ▸ Edit Spot as New…
```

`AppPaths` is a struct the shell fills before constructing the `AppModel` (`app.paths()` is read-only
afterwards). `AppPaths::under(dir)` puts everything under one folder. `app.open()` of a `.ispot` restores
the window's units, view and last node from the UI-state store (written at every close and at quit), so
session restore needs nothing more than the loop above.

**Timer.** Every window calls `Workspace::Tick t = w->tick();` at `w->job().poll_interval_s()` (10 Hz
while active, 1 Hz idle). Then the shell:

* redraws from `t.job` (`state_changed`, `progressed`, `new_log_lines`, `saved`, `save_failed`);
* reads `w->status_message()` for the status line;
* shows `t.prompt` if it is set;
* closes the window when `t.close` is set.

The browser's `on_changed` still fires for grid and line updates.

**Commands.** For a menu item or shortcut:

* **Enabled:** `w->can(id)`. **Check mark:** `w->is_on(id)` when `Command::checkable`.
* **Run:** `gs::app::Outcome o = w->perform(id)`, then act on `o.kind`:

| `o.kind` | Shell does |
|---|---|
| `kDone` | nothing more. If `!o.status.ok()`, the message is in `status_message()` |
| `kUnhandled` | the app handles it: `is_window_command(id)` is false for app.\*, help.\*, New / Open / Open Recent / templates, ranges, clipboard, Edit Spot as New, Show Folded Hands (a setting), `nav.clear` (Esc; the shell's `browser.escape` stays the shell's), Go to Node focus, Choose Card |
| `kDisabled` | nothing (beep) |
| `kPrompt` | show `o.prompt` (title, message, `buttons` in order, the first one default, `answer_title()` texts, `discard_title` for the destructive one), then call `w->answer(Answer)` and handle its Outcome the same way |
| `kNeedsPath` | open a Save dialog proposing `o.proposed` (`o.save_kind`: spot `.ispot` or solution `.isol`), then call `w->save_to(path)`, or `w->cancel_pending()` |
| `kClose` | close the window, then call `app.close_window(w)` |

* **Window close button:** call `perform("file.close")` instead of closing directly. Closing never
  blocks the UI thread. While a Save Solution is still writing, the prompt says so: Save… waits for that
  save and closes when it is done (through `t.close`), Discard closes at once.
* **Quit:** walk `app.quit_review()`. Bring up each window and handle its `perform("file.close")`.
  Cancel on any of them stops the quit. Then call `app.save_state()`.
* **Bare keys** (⌫, 1-9, Esc, Space): call `w->set_text_input_active(true/false)` when a text field gains
  or loses focus. 1-9 go to `w->take_action_key(n)` (display order); it answers `kDisabled` (and
  `can("nav.action")` is false) when Settings ▸ Shortcuts "Number keys 1-9 take actions" is off, so the
  shell does not check the setting itself. Space is `view.units` (`Command::browser_key`).
* **Submenus:** catalog items with the same `Command::submenu` in one menu form a submenu
  ("Grid Player", "Units", "Cell Fill", "Panels", "Performance", "Backend").
* **Dynamic items:** the Open Recent list (`app.recent().items()` and `titles()`), Load Range
  (`list_ranges(app.library_root())`, `load_range_file`) and the template chooser
  (`list_templates(...)`) are filled by the shell under the `kOpenRecentId`, `kLoadRangeId` and
  `kTemplatesId` entries.

**Browser.**

* `w->browser().line_boxes()` and `node_panel(settings.data.node_id)` give ready-to-draw line and node
  panel data in the current units.
* The node field calls `go_to_input(text)`. It returns false and sets `error()` when the text is not a
  node id.
* A click on an action in a line box calls `rebranch(box, action)`.

**Settings.**

* `app.settings().current()` is the current value. The Preferences window calls
  `app.update_settings(s)`.
* Windows whose presentation changed are reported through `app.on_settings_applied` (U1-8). Nothing
  fires when nothing changed.
* A new library root (Settings ▸ Files) is created at once, the favorites move to its `favorites.json`
  (the old list is saved first), and every window proposes Save Spot / Save Solution paths and autosaves
  under it.

**Window state.**

* Call `app.ui_state().frame(kind)` and `set_frame(kind, f)`. Pass the frame through
  `fit_to_screens(f, screens, fallback)` before restoring it, and `cascade(f, n)` for the n-th new window.
* Splits use `split(name, fallback)` and `set_split(name, fraction)`.
* `app.save_state()` writes it all at quit.

**Favorites.** `app.add_favorite(*w)` and `app.is_favorite(*w)`. A favorite needs a solution id: an
opened `.isol`, or a solve saved in this window.

## 3. G-QoS (thread priorities)

**How engine threads get their priority today.**

* The priority is a job-level option that already exists: `EngineOptions::perf` at Build, and
  `Job::set_performance()` between batches.
* `session::HuBackend::qos_for` maps the profile to the class of the job worker (the pool's participant
  0) and of every pool worker, through `gs::set_current_thread_qos` (src/platform):

| Profile | Solver class | macOS | Linux |
|---|---|---|---|
| Max | user-interactive | QoS user-interactive | SCHED_OTHER |
| Balanced (default) | user-initiated | QoS user-initiated, one level below the main thread | SCHED_OTHER |
| Background | utility | QoS utility | SCHED_BATCH |

Nothing was missing in the job option, so no option was added. **What was added** is
`include/gpusolver/api/threads.hpp` (additive C1, every function `noexcept`, header and noexcept checks
extended). It holds:

* the `ThreadClass` enum and `thread_class_name`;
* `solver_thread_class(perf)`, the engine's own mapping;
* `kUiThreadClass` and `kQueryThreadClass`;
* `set_current_thread_class` and `current_thread_class`;
* `schedules_below(lower, higher)`, which says whether the platform actually orders two classes.

`JobModel::solver_below_ui()` uses it.

**Two findings.**

1. **macOS: the query thread ran below the solver (fixed).** A `std::thread` starts at
   `QOS_CLASS_DEFAULT`, which is below a Balanced solver (user-initiated). Node queries and the grid
   build therefore waited behind the solver's workers. The QueryWorker now sets
   `kQueryThreadClass` (user-initiated) when it starts, as the Swift app's `solverkit.query` queue did.
   The save and open helper threads do the same. A test checks it.
2. **Linux: Balanced is not below the UI (open).**
   * Every class except utility and background maps to SCHED_OTHER. A Balanced solve therefore competes
     with the UI thread at equal weight. Only Background (SCHED_BATCH) is below it.
   * `schedules_below()` reports this, and a test pins it, so the fix will show up as a test change.
   * The fix belongs in `src/platform/platform_linux.cpp`, which this package does not own. Proposal:
     keep SCHED_OTHER for user-initiated but raise the thread's nice value (per thread,
     `setpriority(PRIO_PROCESS, tid, 5)`; default +2). An unprivileged thread cannot lower its nice value
     again, so a later switch from Balanced to Max needs fresh threads or CAP_SYS_NICE; the pool would
     have to handle that.
   * Alternatively, map Balanced to SCHED_BATCH as R3.1 says ("SCHED_OTHER for the UI and SCHED_BATCH
     for the solver"). That costs some wake-up latency for the pool's barriers, which a benchmark should
     check first (GPU or perf benchmarks wait for the user's go-ahead).

## 4. Appendix F review fixes applied

* **U1-4.** Bare keys are disabled while a text field has focus: `set_text_input_active`, and
  `can()` returns false for bare-key commands.
* **U1-5.** The close guard also covers running and stopping solves ("Stop and Save…"). Build and Reset
  over an unsaved solve ask Save… / Cancel / Discard and Rebuild (Discard and Reset). Quit reviews every
  window (`quit_review` iterates all of them, minimized ones included). A save started from a prompt
  continues the pending action when it finishes.
* **U1-8.** Settings reach every open window. `SettingsStore` notifies only on a change, and
  `Workspace::apply_settings` reports a change only when a presentation value differs.
* **D25.** Solution autosave is off by default. The close and rebuild questions protect unsaved solves.
  Spot documents get crash-recovery copies (on by default, every 30 s while edited) that are removed on
  save or a clean close.

## 5. Issues in the shared docs (not edited here)

* **gui_contracts.md §1** lists `undo.hpp` as `UndoStack<T>`. It is a non-template class (`UndoStack`, with
  closures), unchanged in S1 apart from the additions.
* **gui_contracts.md** places `NodeIdForm` in `settings.hpp`. It is now in `node_path.hpp`, which
  `settings.hpp` includes.
* **gui.md line 94** ("G-QoS: thread priorities … are not set yet; that is platform-layer work") is out
  of date. The engine sets them per profile (§3). What is missing is the Linux ordering for Balanced.
* **multiplatform.md** ("one level below the UI only matters on macOS"; Linux "setpriority … or
  SCHED_BATCH") does not match the code. Linux uses SCHED_BATCH for utility and background only, and
  the GUI makes the ordering matter on Linux too.
* **gui_contracts.md (C3′ list)** should gain the new headers of §1 and `gpusolver/api/threads.hpp` in C1.

## 6. Review fixes (round 1)

| Finding | Fix | Test |
|---|---|---|
| Go during a running Save Solution left the newer solve marked saved, so Close / Rebuild discarded it silently | `JobModel::can(kGo)` and `can(kBuild)` are false while `saving()` (covers `solver.go`, `tree.build`, `solver.reset`), and `build()` / `go()` answer kBusy then. A solve generation is also recorded when the save starts and `finish_save()` marks the solve saved only if no Build / Go came after it | `app_workspace_save_in_progress`, `app_workspace_save_then_go_is_unsaved` |
| The last node and view stored per `.ispot` were never read back | `AppModel::open()` calls `restore_ui_state()` for spot files too. The store wins over the document's own ui block, since it is written at every close and the block only on save | `app_model_windows_settings_and_state` reopens the file and checks units, view and last path |
| A new library root did not reach open windows or favorites | `Workspace::apply_settings()` moves `env_.library_root` when the setting's root changes. The AppModel listener runs `ensure_library()` on the new root and moves the favorites to it (saving the old list first). `Favorites::file()` was added | `app_model_library_root_change` |
| Discard while a save ran blocked the UI thread on a join | The save result now lives in a shared task, and `JobModel::close()` / the destructor detach a running save thread instead of joining (it holds its own job reference; `Job::close()` answers a save that has not reached the worker with kStale and never waits). The close prompt says a save is in progress; Save… waits for it, then closes | `app_workspace_save_in_progress` |
| `number_keys_take_actions` was never read | `take_action_key()` and `can("nav.action")` check it | `app_workspace_build_go_browse` |
| The start-up snippet set `templates_dir` through the read-only `app.paths()` | The snippet fills `AppPaths` before constructing the `AppModel` (§2) | — |

A detached save thread can still be running when the process exits after the user chose Discard. That
is the same situation as the engine's own worker after the last release (engine.hpp: the last release
never joins). A save that had not reached the job worker ends with kStale at `close()`; one that was
already writing finishes on its own, and if the process exits first the file the user chose to discard
may be left incomplete.

Verification after the fixes:

* macOS arm64: `gpusolver_app_tests` 61/61 (3 runs, about 3 s each), also under ASan/UBSan (Debug,
  2 runs). The include check, the API header checks and the noexcept check passed.
* Full macOS ctest: 19/19 in two runs; `gpusolver_schema_validate` skipped itself as before. One earlier
  run had `gpusolver_tests` fail once under the parallel ctest load. It passed alone and in both later
  full runs. It does not link `src/app`, so the failure is not from this change, but it may be a
  timing-sensitive engine test (not investigated: no profiling in this wave).
* `build/gui`: `isolver_gui` and `gpusolver_app_tests` build, `ctest -R gpusolver_app` passes 2/2, and
  the S0 gate passes all checks (0 failures) and exits on its own.
* Linux arm64 (Docker `gpusolver-dev:24.04`, clang 18): `gpusolver_app_tests`, the include check, the
  four API header checks and the noexcept check, 7/7.

## 7. Commands run

```
cmake --preset macos -G Ninja && cmake --build --preset macos && ctest --preset macos   # 19/19 (schema_validate skipped as before)
cmake --preset macos -B build/gui -G Ninja -DGPUSOLVER_BUILD_GUI=ON && cmake --build build/gui --target isolver_gui gpusolver_app_tests
build/gui/iSolver.app/Contents/MacOS/iSolver --engine hu_postflop_stub --gate <dir>             # 12 PASS
docker run --rm --name gs-s1core-linux -v <worktree>:/src:ro gpusolver-dev:24.04 \
  bash -c 'cmake -S /src -B /tmp/b -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ && cmake --build /tmp/b --target gpusolver_app_tests -j8 && cd /tmp/b && ctest -R "gpusolver_app|api_header|noexcept"'
```
