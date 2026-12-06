# S1 integration: core + components + shell

Branch `s1/integrate`, from main at 7e9d98e (the three S1 packages merged). It puts the shell on the app
core's AppModel / Workspace API, binds the S1 components in the document window, and adds the CI coverage.
This file records what changed, how it was checked, and the edits that docs owned elsewhere still need.

## What changed

| Commit | Change |
|---|---|
| 5a244ce | ODR fix: one `gs::app::LineBox`. s1/core and s1/components each defined a struct with that name, with different layouts, and both were linked into one binary. A new guard compiles one TU that includes every `src/app` header (`gs_header_union`, `gpusolver_app_include_check`), so a clash like this now fails to compile |
| 358e45a | `cmake/api_header_check.cmake`: the `omp/` pattern matches include paths, not the checkout's location; added a negative test (`tests/api_header_check/includes_ompeval.hpp`) |
| 91e4c00 | Core additions the shell needs:<br>• `WorkspaceEnv::{adjust_options, adjust_targets, force_engine_id}` (launch overrides)<br>• `go_targets()`, `job_engine_id()`, `awaiting_save()`<br>• Panels: `log` on by default, with `set_panels` / `encode_panels` / `decode_panels`, persisted in `DocumentUiState::panels`<br>• `AppModel::{on_recent_changed, customize_env}`<br>• Only an `.ispot` saves in place; a gs.spot/1 `.json` goes through Save As<br>• `SolutionLoader`'s destructor no longer blocks: it abandons a running open, and the thread releases what it opened |
| 7554a30 | Shell catalog. The extras never shadow a core id, and every core command has a menu slot or an owner: U3 (`file.save_range_as`) or U4a (`nav.rank*`, `nav.suit*`, `nav.outer_*`, `nav.choose_card`). Submenu anchors are Open Recent and Load Range. `isolver_shell_tests::shell_catalog_matches_core` checks the result |
| 47dd070 | The shell runs on AppModel / Workspace (details below) |
| 2aae675 | Review fixes: a close request that arrives while another question is open waits for the answer; App teardown walks a copy of the document list |
| bbc09ce | Linux and layout fixes:<br>• The two tabs no longer add their minimum heights to the window's. The hidden browser had pushed the log pane and status bar below the edge of a 1280×840 window<br>• Node-panel labels were doubled<br>• The gate copies its example spots with read + atomic write; `fs::copy_file` failed on a read-only container mount<br>• A smoke run removes its temporary config directory<br>• The header check's negative-test regexes tolerate CMake's line wrapping |

The shell after 47dd070:

* **Documents.** Each window is a `gs::app::Workspace` owned by the AppModel. The shell's own
  `SpotDocument`, `RecentFiles`, `WindowStateStore`, settings file and job driving are gone.
  `shell_store` keeps only the template-folder lookup, and `core_shim.hpp` is deleted.
* **Outcomes.** The shell handles each Workspace outcome with its platform dialogs:
  * `kPrompt` opens the confirm dialog. The accept button uses `answer_title` ("Save…", "Stop and Save",
    "Open Anyway"), and Discard uses the prompt's `discard_title`.
  * `kNeedsPath` opens the save dialog with the `.ispot` / `.isol` filter and adds the default extension. The
    result goes to `save_to`, or to `cancel_pending` if the user cancels.
  * `kClose` closes the window.
  * A close request reports `done(false)` once it can no longer complete (Cancel, a failed save). A Quit
    stops at that point.
* **Saving solutions.** Save Solution and the close guard's Save go through `JobModel::save_solution` on its
  helper thread. The outcome is read in `tick()`. The shell starts no thread and never blocks the UI thread.
* **Menus.**
  * Every core command takes its enabled state from `can` and its checked state from `is_on`.
  * Submenus and checkable items come from the merged catalog.
  * Open Recent comes from `RecentFiles` and refreshes through `on_recent_changed`.
  * Load Range lists the library's ranges. The range goes to the clipboard until U3's editor exists.
  * New from Template and Tree ▸ Templates are built from the template list. The Window menu lists the
    documents.
  * Text fields report focus through `set_text_input_active`. Number keys 1–9 go through
    `take_action_key`, which follows the setting.
* **State.** Recent files, the per-kind window frame, and each document's view and panels come from
  AppModel's `RecentFiles` / `UiStateStore` (state.json); settings come from its `SettingsStore`.
  `LaunchOptions::library_root` keeps the smoke and gate runs out of `~/Documents/iSolver`.
* **Components** (gui_s1_components.md §4.2):
  * StrategyGrid: ⇧/⌘-click selection, keyboard focus, ⌥ freeze, double-click activation and per-cell
    descriptions, all through `GridInteraction`.
  * ActionSummary: filter chip states, with 25 % band alpha for filtered-out actions (`ActionFilter`,
    `filter_view`). The filter is cleared on navigation.
  * ComboDetail: the suit matrix, header sorting (`sort_on_click`) and TSV copy.
  * LineView: action re-branch and box navigation.
  * HeatLegend: shown in the EV / Equity / EQR / Range modes.
  * Sparkline: fed with `SparkData` from `sparkline_path`, at each view's aspect ratio.
  * Esc clears the pin and focus first, then the selection, then the filter.
* **Tabs.** A spot opens on Tree building and a solution on Browser (gui.md §2.14). The window's last tab is
  restored from the UI state.
* **CI** (`gui` job):
  * builds `gpusolver_app_tests`, `isolver_gui`, `isolver_shell_tests`, `isolver_components` and `isolver`;
  * runs `ctest -R "gpusolver_app|isolver"` on macOS and Linux;
  * on Linux, also runs smoke, the gallery and the gate under Xvfb.

  The `build-test` and `cuda-compile` jobs are unchanged.

## Verification

* **macOS arm64, `build/gui` (GUI on).** All targets build without warnings. ctest: 25/25 pass and one test
  is skipped (`gpusolver_schema_validate`, no python jsonschema). `gpusolver_app_tests` passes 85/85 and
  `isolver_shell_tests` 7/7.
* **macOS default preset** (`cmake --preset macos -G Ninja`, build, `ctest --preset macos`): 22/22 pass and
  one test is skipped; no warnings. The one warning, a missing `panels` initializer in a test, was fixed in 2aae675.
* **macOS gate** (`iSolver --engine hu_postflop_stub --gate DIR --auto-quit 200`): 50 PASS, 0 failures,
  about 25 s, exit 0. New checks: `components`, `combo-sort`, `heat-legend`, `esc-order`, `line-view`,
  `save-solution-enabled`, `close-guard-save`, `close-deferred-ask` and `close-deferred`.
* **Other macOS runs:**
  * `--smoke`: SMOKE PASS.
  * `iSolver --gallery --auto-quit 2`: exit 0.
  * `isolver-components --gallery DIR`: exit 0.
  * No iSolver process was left after any run.
* **Linux arm64** (Docker `gpusolver-gui:24.04`, clang 18, worktree mounted read-only, GUI on):
  * full ctest: 25/25 pass and one test is skipped;
  * under `xvfb-run`: SMOKE PASS, and the gallery exits 0;
  * gate: 48 PASS, 0 failures, exit 0, including `context-menu` and `log-pane-height`.

  The first Linux run found the header-check regex, the gate's `copy_file` and the window-height problem;
  all three are fixed in bbc09ce.
* **Later (S2).** The gate's default time limit is 300 s (it was 150 s; the merged S2 gate runs about 45 s
  on the M4 Pro) and CI's `timeout` for it 420 s (was 240 s). The `save-solution` step now goes through the
  Save Solution sheet first (gui_s2_u4a.md). The open issues below on the weight bar, the U4a placeholders
  and Linux G-QoS were closed by S2 (gui_s2_integration.md, eng_followups.md §5).

### Screenshot caveat

On the development Mac, AeroSpace (a tiling window manager) resizes new windows, including the confirm
dialog. Window sizes in the screenshots come from AeroSpace, not from the app's layout.

## Open issues

* **No window placement against screens.** `fit_to_screens` (ui_state) is unused, because Slint has no
  screens API. A restored frame is cascaded but not fitted to the current screens.
* **Fixed poll rate.** The poll timer is fixed at 100 ms; `JobModel::poll_interval_s()` is not used.
* **Weight bar not bound.** It belongs to S2's range editor (U3), so it is not bound in the document window.
* **U4a placeholders.** The line's chance box (the card picker) and the U4a navigation ids are not
  implemented; they show a status message.
* **Forced quit during a save.** A forced quit (auto-quit, the end of a gate run, `App::~App`) during a
  solution save detaches the save thread. gsol writes through a rename, so no partial `.isol` is left. The
  save may not complete. A normal Quit runs the close guard, which waits for the save.
* **Thread still running at exit.** The `SolutionLoader` and `JobModel` threads can outlive their owners on
  purpose (abandon, then release). A thread still running at process exit is not joined.
* **No confirmation on Revert.** File ▸ Revert has no confirmation prompt.
* **Duplicate grid adapters.** `iSolver --gallery` still fills the gallery's S0 overview page (page 0) with
  the S0 `GridAdapter` / `combo_detail` adapters (`adapters.cpp`), as gui_s1_components.md describes. Pages
  1–7 use the C10′ feeds. Dropping page 0 would remove the duplicate.
* **Linux G-QoS.** `set_current_thread_qos` maps Utility / Background to `SCHED_BATCH` only and does not
  change nice. multiplatform.md (§ thread QoS, line 62) says per-thread `setpriority` / nice. This is out of
  scope for S1: either the doc or `src/platform/platform_linux.cpp` needs to change.
* **CUDA `spot::estimate`.** Out of scope; not touched.

## Doc changes needed elsewhere

These docs were out of scope for this branch. **Applied by docs/wave3 (2026-12-06).** One correction to the
list: `Workspace::job_engine_id()` is private; the shell-facing additions are `go_targets()` and
`awaiting_save()`.

* **README.md:**
  * In the "GUI (prototype)" section, S0 → S1: a Spot window per document on the app core, with the S1
    components.
  * In the CI paragraph, the gui job now runs `ctest -R "gpusolver_app|isolver"` on macOS and Linux, and on
    Linux also smoke, the gallery and the gate under Xvfb.
* **gui_contracts.md:**
  * `WorkspaceEnv::{adjust_options, adjust_targets, force_engine_id}`.
  * `Workspace::{go_targets, job_engine_id, awaiting_save, set_panels, encode_panels, decode_panels}`, with
    `log` on by default.
  * `DocumentUiState::panels`.
  * `AppModel::{on_recent_changed, customize_env}`.
  * `BrowserModel::grid_options()` is public.
  * `SolutionLoader::~SolutionLoader` no longer waits.
  * A spot always opens on Tree building.
  * One `LineBox` (pk_line), and the header-union ODR guard.
* **gui.md:**
  * §2.12 / §2.5 Esc: the order is pin and focus, then selection, then filter (today it says "unpin the
    cell, then clear filters").
  * §2.14: nothing to change ("a new spot opens on Tree building, a loaded solution on Browser" now holds).
* **multiplatform.md:**
  * The Linux QoS text (above).
  * The gui CI job.
* **gui_s1_shell.md:**
  * The module table (§ layout, lines 36–39): `shell_store` is now template lookup only, `core_shim.hpp`
    is gone, and its tests are now the catalog and templates.
  * §4 window state: `windows.json` is replaced by AppModel's `state.json`, with a frame per kind and a
    view and panels per document.
  * §9 issue 1 and the review table row 3: done.
* **gui_s1_components.md:**
  * §4.2: the bindings are done (except the weight bar).
  * The `iSolver --gallery` page-0 note stays.
