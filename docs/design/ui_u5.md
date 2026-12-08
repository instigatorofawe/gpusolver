# U5: library, Save Full, favorites (results)

Package U5 of `docs/design/gui.md` §6.3, branch `ui/u5`, built on top of `ui/hide-unbuilt` and the v0.2
engine deliverables (`v02_e7b.md`, `v02_e7c.md`, `gui_contracts.md` C4/C9/C11, and `mc0b.md`).

User decisions applied:
- Flip only U5's feature switches (`Feature::kSaveFull`, `Feature::kFavorites`, `Feature::kLibraryWindow`) in
  `src/app/features.hpp`; every unbuilt feature outside U5 stays hidden with zero user-visible version text.
- Decide the MC0b open question in the Library UI: old-version files (`gs.sol/1`, `gs.spot/1`, `gs.spotdoc/1`)
  are explicitly listed as **"Made by an older version"** instead of only counted in scan errors.
- Design tokens only (`tools/isolver/lint_tokens.py --strict` passes with zero violations on all new `.slint`
  files; light theme default; both light and dark themes verified).
- Acceptance covers saving Full, reopening browse-only, and continuing solving on both `hu_postflop_stub`
  (`--e2e`) and the real `hu_postflop` engine (`--e2e`, Apple Silicon hybrid + CPU unit test).

## 1. What was built

### 1.1 Save Full, browse-only open, Save As, and Continue Solving
- **Feature switches** (`src/app/features.hpp`): enabled `kSaveFull`, `kFavorites`, and `kLibraryWindow`.
- **Browse-only opens** (`src/app/solution_loader.{hpp,cpp}`): switched `gs::api::solution_open` to
  `kLoadBrowseOnly` (E7b), using `browse_bytes` / `browse_fits_ram` for open-memory reporting and adding
  `resumable()`, `save_modes()`, `unload()`, and async `save_as(file, mode)` over `gs::api::Solution::save`
  (E7c).
- **Save Solution sheet & Settings** (`src/app/solution_sheet.{hpp,cpp}`, `src/app/settings.cpp`,
  `apps/isolver/ui/files/solution_panels.slint`, `apps/isolver/solution_files.{hpp,cpp}`,
  `apps/isolver/ui/settings_window.slint`, `apps/isolver/app.cpp`):
  - `SaveSolutionSheet` now offers selectable **Standard** and **Full** rows (clickable via pointer and
    keyboard Up/Down arrows), works for both live solves and opened `.isol` solutions (Save As; Full is
    disabled when saving from an opened Standard file), and honours `Settings::files.default_save_mode`.
  - `Settings ▸ Files ▸ Default save mode` is bound to `Settings::files.default_save_mode` and persisted
    through `Settings::from_json` (unbuilt smaller modes still clamp to `Standard`).
- **Continue Solving** (`src/app/job_model.{hpp,cpp}`, `src/app/workspace.{hpp,cpp}`,
  `apps/isolver/ui/browser/nav_state.slint`, `apps/isolver/ui/files/solution_panels.slint`,
  `apps/isolver/document.{hpp,cpp}`):
  - `BrowseBanner` shows `"read-only (Full, resumable)"` and a primary **Continue Solving** button for Full
    saves.
  - Clicking **Continue Solving** frees the browse-only arena before allocating the training arena, calls
    `JobModel::build_from_file` (restoring the saved iteration on `cpu` or `hybrid`), transitions the window
    to live edit/solve mode at `Ready (it N)`, and lets the user adjust targets and press **Go** to continue.

### 1.2 Library window over `Store` (`Window ▸ Library`, `⌥⌘L`)
- **App core** (`src/app/library_model.{hpp,cpp}`):
  - Toolkit-free `LibraryModel` wrapping `gs::api::Store` (C11) with all blocking SQLite and filesystem calls
    run off the UI thread on `QueryWorker` + `UiPoster`.
  - Sidebar sections: **All Solutions**, **Recent**, **Full Saves**, **Spots Without Solution** (unsolved
    `.ispot` files under `Trees/`), **Older Version**, **Folders**, and **Tags**.
  - Supports `Store::list_json` search grammar (`board:`, `tag:`, `mode:`, `explo<`, etc.) with inline query
    error reporting, sorting (`Newest`, `Title`, `Exploitability`, `Board`, `Size`), MC0b `spot_key` grouping,
    tag editing (`Store::set_tags`), index removal, and on-disk deletion.
  - **MC0b old-version listing**: alongside `Store::scan("")`, the worker inspects unindexed `.isol` and
    `.ispot` files in the library root so `gs.sol/1`, `gs.spot/1`, and `gs.spotdoc/1` files are consistently
    listed with the badge **"Made by an older version"** (both in **All Solutions** and in **Older Version**),
    even across repeated rescans where `Store`'s `scan_errors` cache skips unchanged files.
- **UI & controller** (`apps/isolver/ui/library_window.slint`, `apps/isolver/library_controller.{hpp,cpp}`,
  `apps/isolver/app.{hpp,cpp}`):
  - Token-only three-pane window (`LibraryWindow inherits AppWindowBase` with `ThemeSync {}`): sidebar,
    centre list with spot group headers and badges (`Full`, `Standard`, `Made by an older version`, `Missing`,
    `No solution`), and right inspector showing provenance, root EV / Equity / MES per seat, convergence
    `Sparkline`, tags editor, and actions (**Open**, **Continue…**, **Re-solve…**, **Copy Link**, **Reveal**,
    **Delete…**).
  - Automatically indexes newly saved or opened `.isol` files via `AppModel::on_solution_file_used` and
    re-roots when `Settings ▸ Files ▸ Library folder` changes.
  - Deferred background startup until the main-thread event loop is running so macOS `winit` never initializes
    its `EventLoop` from a worker thread.

### 1.3 Favorites (`⌘D`, `SolutionID`-based) and `isolver://` deep links
- **App core** (`src/app/deep_link.{hpp,cpp}`, `src/app/library.{hpp,cpp}`, `src/app/app_model.{hpp,cpp}`):
  - Implements C4 URL codec (`base64url`, `ViewState` query codec, `parse_deep_link`, `format_open_link`,
    `format_solve_link`) and `DeepLinkRouter`.
  - Resolves `isolver://open?sol=<SolutionID>&file=<hint>&path=<path>&v=<view>` by checking open windows by
    `SolutionID`, then verifying the file hint, then querying `Store::get_json` (with one `Store::rescan`
    fallback) so favorites and links keep working after the Library folder is moved or files are renamed.
  - Routes `isolver://solve?spec=<base64url>` into a new validated Spot window.
  - Extends `Favorites` with `remove_at` and `rename_at` plus `AppModel::add_spot_favorite`.
- **UI & OS integration** (`apps/isolver/ui/favorites_window.slint`, `apps/isolver/shell_catalog.cpp`,
  `apps/isolver/menus.cpp`, `apps/isolver/ui/document_window.slint`, `apps/isolver/Info.plist.in`,
  `apps/isolver/platform.{hpp,mac.mm,other.cpp}`, `apps/isolver/main.cpp`, `apps/isolver/document.cpp`):
  - Dynamic `Favorites` menu (`Add Current Node ⌘D`, `Add Current Spot`, live favorites list, `Manage Favorites…`)
    and token-only `FavoritesWindow` (Open, Rename, Copy Link, Delete).
  - Registers the `isolver://` URL scheme in macOS `Info.plist.in` (`CFBundleURLTypes`) and handles
    `kInternetEventClass` / `kAEGetURL` in `platform_mac.mm`.
  - Accepts positional `isolver://...` arguments on the CLI (`main.cpp`) and routes `isolver://...` links
    entered in the Browser's node field (`Document::bind_window`).

### 1.4 `SolverRegistry` window parking and one-solving-job rule
- **App core** (`src/app/solver_registry.{hpp,cpp}`, `src/app/workspace.{hpp,cpp}`, `src/app/app_model.{hpp,cpp}`):
  - Tracks live `Workspace` arenas, focus order, and a memory budget (default 60% of available memory,
    overridable for tests).
  - Enforces the one-solving-job rule (`running_other_than`): starting **Go** while another window is solving
    prompts to stop the other solve first.
  - Parks the oldest unfocused idle window when total resident arena bytes exceed the budget (browse-mode
    windows unload their `Solution`; finished/stopped live jobs save a Standard cache file under
    `recovery_dir/Parked/` and drop their arena) and reserves the expected arena bytes *before* unparking on
    focus so two arenas are not simultaneously resident. Cleans parked cache files on shutdown.
- **Shell integration** (`apps/isolver/app.cpp`, `apps/isolver/document.cpp`):
  - `App::note_activated` activates/unparks the focused window and updates parked status views; `Document::tick`
    enforces the budget after builds and `.isol` opens.

## 2. Deviations from the reference and spec (with reasons)
- **Old-version files in the Library (MC0b decision)**: `gs::api::Store` does not expose `scan_errors` rows
  through the C11 public API and skips unchanged failed files on later scans. Rather than expanding `gs::api::Store`
  (which is owned outside U5), `LibraryModel` performs a lightweight worker-thread pass over unindexed `.isol` /
  `.ispot` files alongside `Store::scan("")` and surfaces `gs.sol/1`, `gs.spot/1`, and `gs.spotdoc/1` files
  explicitly with the **"Made by an older version"** badge and explanation.
- **Stub engine Full-save / resume**: `hu_postflop_stub` previously refused `SaveMode::kFull` and ignored
  `_resume_file`. Minimal additive support was added to `src/api/stub/stub_backend.{hpp,cpp}` and
  `src/api/registry.cpp` so both `--engine hu_postflop_stub --gate` and `--engine hu_postflop_stub --e2e`
  exercise the full Save Full -> reopen -> Continue Solving path required by U5 acceptance.
- **Parked live jobs reload browse-only**: per `gui.md` §3.7, parking a finished live solve writes a fast
  Standard cache file rather than a large Full dump; focusing the window reloads the solution for browsing and
  notes `"Reloaded parked solution (Build to solve again)"`.
- **macOS `isolver://` URL Apple Event**: registered and wired in `Info.plist.in` and `platform_mac.mm`;
  exercised in the gate through `App::open_url` and the node field (LaunchServices registration of an
  uninstalled build-dir `.app` is a manual desktop check).

## 3. Gate steps and E2E coverage
- **New gate file** (`apps/isolver/gate_u5.{hpp,cpp}`, called from `apps/isolver/gate.cpp`):
  - `u5-save-full`: Save Solution sheet picks Full (mode 1) via pointer click, saves `u5_full.isol`, verifies
    `probe_solution` reports `save_mode=full` and `resumable=true`.
  - `u5-continue-solving`: opens `u5_full.isol` browse-only, verifies `BrowseBanner` shows `Continue Solving`,
    tests Save As Standard (`Solution::save`), clicks `Continue Solving`, verifies `Ready` at saved iteration,
    raises cap, and finishes at a higher iteration.
  - `u5-library`: seeds two real CPU `gs.sol/2` solutions (Full + Standard of the same spot), an unsolved
    `.ispot`, and two v1 legacy files (`LegacyV1.isol`, `LegacySpotV1.ispot`); verifies `Store` indexing, spot
    grouping, tag editing, invalid search error reporting, unsolved spots, and both legacy files badged
    `"Made by an older version"`.
  - `u5-favorites-links`: adds node (`⌘D`) and spot favorites, renames in `FavoritesWindow`, moves the entire
    Library folder to a new path, updates `library_root`, resolves a closed solution's `isolver://open` link
    with a stale file hint via `SolutionID` + `Store`, and opens a new Spot window from `isolver://solve`
    pasted into the node field.
  - `u5-parking`: lowers `SolverRegistry` budget to fit `A` + one browse window, verifies oldest unfocused
    browse window parks (`arena_bytes() == 0`), then focuses it and verifies it unparks and reloads while the
    other browse window parks.
- **Updated existing gate checks**:
  - `gate.cpp`: `uihide-hidden-inert` (removed `Favorites` and `Library` from hidden-title checks);
    `l4-settings-controls` (verifies `["Standard", "Full"]` and `default_save_mode=full` persistence).
  - `gate_nav.cpp`: `u4a-save-sheet` and `l4-save-modes` (verifies `Standard | Full`).
- **Extended E2E (`apps/isolver/gate_e2e.cpp`)**:
  - Added `e2e-save-full`, `e2e-reopen-full`, and `e2e-continue-solving` (Save Full via sheet -> reopen
    browse-only -> verify root EV match -> click Continue Solving -> Go -> verify continued iterations and
    finite root EVs), recording `full_save_wall_s`, `continued_from_iteration`, and `continued_to_iteration` in
    `e2e_result.json`.

## 4. Unit tests and verification results
- **Design-token linter**:
  - `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`52 .slint files; baseline totals: color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0` — both new `.slint` files at 0 violations).
- **App & shell tests (`ctest -R "gpusolver_app|isolver"`)**: **17/17 PASS** (100%):
  - `gpusolver_app_tests`: **186/186 PASS**, including 4 new U5 tests in `tests/app/test_app_u5.cpp`
    (`app_u5_save_full_reopen_continue_real_engine`, `app_u5_deep_links_and_favorites_survive_moved_library`,
    `app_u5_library_model_store_and_legacy_files`, `app_u5_solver_registry_parking`).
  - `gpusolver_app_include_check`, `isolver_token_lint`, `isolver_shell_tests`, `isolver_token_tests`,
    `isolver_components_input`, `isolver_components_gallery`, and all 10 CLI tests: **PASS**.
- **Full `ctest`**: **69/70 PASS** (7 skipped by environment/labels; only `gpusolver_tests` failed inside the
  sandbox on its Metal GPU subtests with `No Metal device available` — `api_e7c` 7/7 and `api_save_probe_open`
  1/1 passed).
- **macOS GUI verification (`iSolver.app`)**:
  - `--smoke`: **PASS** (`SMOKE PASS  document window, 1 grid update(s), state running`).
  - `--engine hu_postflop_stub --gate`: **0 failures** (59/59 menu shortcuts, 59/59 native NSMenu key
    equivalents, 54/54 native menu clicks, `menu-order` including `Favorites`, all S1/S2/L1–L4/U7/U5 checks).
  - `--engine hu_postflop_stub --e2e`: **0 failures** (saved Full in 0.15 s, reopened browse-only with max EV
    diff `0.000000`, continued from iteration 1574 to 1586).
  - `--e2e` (real `hu_postflop` engine, Apple M4 Pro `hybrid`): **0 failures** (saved 107 MB Full solve in
    0.91 s, reopened browse-only with max EV diff `0.000001`, continued on `hybrid` from iteration 439 to 451).
- **Linux arm64**: skipped per environment constraints (Docker blocked in sandbox; left for the reviewer).

## 5. Screenshots (session scratchpad under `v02/u5/`)
All new screens verified visually in both Light and Dark themes (never committed to the repo):
- `v02/u5/gate/u5_save_sheet_light.png`, `v02/u5/gate/u5_save_sheet_dark.png` — Save Solution sheet with Full selected
- `v02/u5/gate/u5_browse_full_light.png`, `v02/u5/gate/u5_browse_full_dark.png` — BrowseBanner with `Continue Solving` on a reopened Full save
- `v02/u5/gate/u5_library_light.png`, `v02/u5/gate/u5_library_dark.png` — Library window (sidebar, spot grouping, tags, Full/Standard/Older-version badges, right inspector with root values and actions)
- `v02/u5/gate/u5_library_legacy_light.png`, `v02/u5/gate/u5_library_legacy_dark.png` — Library Older Version view with `"Made by an older version"` warning banner and inspector
- `v02/u5/gate/u5_favorites_light.png`, `v02/u5/gate/u5_favorites_dark.png` — Manage Favorites window
- `v02/u5/e2e_stub/e2e_reopened_full.png`, `v02/u5/e2e_stub/e2e_continued.png` — Stub E2E Full reopen and continue
- `v02/u5/e2e_real/e2e_reopened_full.png`, `v02/u5/e2e_real/e2e_continued.png` — Real engine E2E Full reopen and continue

## 6. Tuning backlog (for the user's hands-on pass)
- Add keyboard navigation (Up/Down/Enter/Delete) in `LibraryWindow`'s centre list and `FavoritesWindow`'s list.
- Add inline search-syntax help popover or quick-filter chips (e.g. `mode:full`, `explo<0.5`) beside the Library search bar.
- Consider exposing `scan_errors` directly from `gs::api::Store` so `LibraryModel` does not need a secondary directory walk for legacy/unreadable files on very large libraries.
- Show a subtle status pill or toolbar indicator on parked windows when returning from focus-driven reload on large multi-GB files.
- Add a manual desktop check of macOS LaunchServices `open isolver://open?...` against an installed `.app` bundle.

## 7. Open questions and merge notes
- **Files touched outside GUI ownership** (small and additive, required by U5 stub E2E acceptance):
  - `src/api/stub/stub_backend.hpp`, `src/api/stub/stub_backend.cpp`, `src/api/registry.cpp`: added `SaveMode::kFull` and `Job::build_from_file` (`_resume_file`) support to `hu_postflop_stub` while keeping Standard-opened stub solutions non-resumable (`test_api_e7c.cpp:450` still passes).
  - `tests/api/test_api_facade.cpp`: updated `api_save_probe_open` to check `SaveMode::kNoRivers` for `Code::kUnsupported` and verify `SaveMode::kFull` on a separate file.
- **Parallel-branch merge notes**:
  - `src/app/features.hpp` flips only `kSaveFull`, `kFavorites`, and `kLibraryWindow`; merges cleanly with other UI packages flipping their own switches.
  - `apps/isolver/ui/app.slint` and `cmake/GpusolverGui.cmake` have additive line additions for `favorites_window.slint`, `library_window.slint`, `library_controller.cpp`, and `gate_u5.cpp`.
  - No edits in `src/store/`, `src/gsol/`, `src/mccfr_engine/`, `src/abs/`, `tools/isolver/`, or `schemas/`.

## 8. Fix round

All 18 findings from the adversarial review (3 blockers, 5 majors, 6 minors, 4 nits) were verified against the code and fixed:

### Per-finding changes
- **B1 (`SolutionLoader::unload()` mutex UAF)**: Ended the `std::lock_guard lk(task_->mu)` scope in `src/app/solution_loader.cpp` before `thread_.detach()` and `task_ = std::make_shared<Task>()`. Added regression coverage in `tests/app/test_app_u5.cpp` unloading after probe and open worker threads finish before `poll()`.
- **B2 (`Library ▸ Continue…` loading default flop spot into Tab 1)**: Stopped inheriting `document_.doc().spot_json` in `Workspace::continue_from_file()` (`src/app/workspace.cpp`). `LibraryController::continue_selected()` passes `detail()->spot_json` through `App::continue_solution_path()` / `AppModel::continue_solution_file()`; when called without a preloaded spot JSON, `Workspace::tick()` syncs `document_` off-UI-thread from `job_->solution()->spot_json()` on `t.job.rebuilt`, and `Document::tick()` refreshes the spot summary, window title, and `TreeTabController`. Added a regression test checking `AppModel::continue_solution_file(river_full)` populates `QsJh2h8d3c`.
- **B3 (Focus-driven unparking wired to real window focus)**: Added macOS native activation hooks (`register_window_activated` / `unregister_window_activated` over `NSWindowDidBecomeKeyNotification` and `NSWindowDidBecomeMainNotification`, plus `window_is_active` rising-edge check) in `apps/isolver/platform.{hpp,mac.mm,other.cpp}` and wired them in `Document` (`show`, `tick`, `close_confirmed`, `~Document`). Added cross-platform click-to-activate on `OpenSolutionPanel` (`BrowserNav.panel-clicked`). Wired `App::note_activated(*d)` into `App::open_path` and `App::app_command("window.doc:...")`. Updated `u5-parking` in `apps/isolver/gate_u5.cpp` to trigger unparking through `window.doc:<serial>`.
- **M1 (Reloaded parked live window unparkable, unsavable, and unguarded on Close)**: Added explicit `parked_reloaded_`, `parked_unsaved_`, `parked_status_line_`, and `parked_solution_id_` tracking in `Workspace` (`src/app/workspace.{hpp,cpp}`) and updated `save_solution_sheet()` (`src/app/solution_sheet.cpp`). Reloaded parked live windows now allow re-parking (reusing `parked_file_` synchronously), allow `file.save_solution` via `loader_.save_as` (or cache copy when saved from a Close prompt while unloaded), and preserve `close_prompt()` / `rebuild_prompt()` until saved or discarded. Extended `app_u5_solver_registry_parking` to verify re-parking, close guard before/after reload, and guard clearing on save.
- **M2 (Library Convergence sparkline trace indexing)**: Fixed `parse_detail()` in `src/app/library_model.cpp` to parse 3-element `provenance.trace` entries `[iteration, seconds, value]` using `pt[1]` (seconds) and `pt[2]` (exploitability) before falling back to 2-element arrays. Verified in unit tests (`lib.detail()->trace` positive finite exploitability values) and visually in `u5_library_light.png` / `u5_library_dark.png`.
- **M3 (Overwriting opened Full `.isol` as Standard leaving stale `BrowseBanner` and `solution_id()`)**: Updated `SolutionLoader::poll_save()` (`src/app/solution_loader.cpp`) to refresh `probe_.solution_id` when overwriting `file_`, and called `files_->apply_browse()` in `Document::tick()` (`apps/isolver/document.cpp`) when `t.loader_saved` fires. Added a unit test overwriting an opened Full `.isol` as Standard and asserting `can_continue_solution() == false` and an updated `solution_id()`.
- **M4 (Routing a favorite / `isolver://open` link to a parked window dropping `path` and `view`)**: Updated `DeepLinkRouter::route_link()` (`src/app/deep_link.cpp`) to always persist `w->document().set_ui_state(target, ...)` for matching open windows even when `browser().source()` is null (parked or still opening). Added a regression test routing `path="X"` + `ViewMode::kEv` to a parked window previously at `"-"`.
- **M5 (Blocking disk / SQLite / save calls on the UI thread)**:
  - `Workspace::park()` now writes unsaved live-solve Standard caches on a background `std::thread` (`parking_`, `t.park_changed` completion in `tick()`, with cancellation if re-focused before completion and `SolverRegistry::enforce_budget` excluding `parking()` arenas).
  - `LibraryModel::set_root()` now runs `ensure_library()`, `store_open()`, and the initial scan inside `worker_`, queuing any early `add_file()` calls until `store_` opens.
  - `DeepLinkRouter` added `allow_rescan` / `RouteResult::needs_rescan` and `resolve_solution_file_off_thread()`; `App::open_url()` and `App::open_favorite()` dispatch fallback library rescans off the UI thread with `"Searching library for solution..."` status.
- **m1 (Spot-group header hiding count and detail)**: Populated `hdr.subtitle = hdr.badge + " · " + hdr.detail` in `src/app/library_model.cpp`; verified visually in `u5_library_light.png` / `u5_library_dark.png` and asserted in unit tests and `u5-library`.
- **m2 (`LibraryController::save_tags` masking `Store::set_tags` failures)**: Cleared `transient_status_` in `LibraryController::save_tags()` (`apps/isolver/library_controller.cpp`) and reported `"Saving tags..."` -> `"Tags saved"` / `"Tags: <error>"` through `LibraryModel::status_text()`.
- **m3 (One-solving-job confirmation starting second solve before first stops)**: Deferred `solver.go` in `Document` (`pending_go_after_stop_` polled in `Document::tick()`) until `registry().running_other_than(ws_)` is null, and moved `went_ = true` so cancelling the prompt no longer sets it. Added `u5-one-solving-job` gate step testing Cancel and Accept.
- **m4 (Blank inspector subtitle for solutions outside library root)**: Updated `LibraryController::apply_inspector()` (`apps/isolver/library_controller.cpp`) to fall back to `rec.primary_path()` when `rec.files.front().relative` is empty.
- **m5 (Sidebar count mismatches for `Recent` and `Older Version`)**: Unified `Recent` badge and query limit on `LibraryModel::kRecentLimit` (`50`), and filtered `LibrarySection::kOlderVersion` rows to `it.is_legacy` so the list matches `legacy_count()`.
- **m6 (Parked browse window showing empty-phase `OpenSolutionPanel`)**: Updated `SolutionFilesController::apply_browse()` (`apps/isolver/solution_files.cpp`) to populate `"Parked to save memory — focus this window to reload"` and clear stale rows when `ws->parked()`; asserted in `u5-parking`.
- **n1 (`SaveSolutionSheet` Full description mentioning unbuilt node locking)**: Gated `"and nodes can be locked"` on `feature_available(Feature::kNodeLocking)` in `src/app/solution_sheet.cpp`.
- **n2 (Hardcoded `⌘D` in `FavoritesWindow`)**: Switched empty-state text in `apps/isolver/ui/favorites_window.slint` to `PlatformInfo.macos ? "⌘D" : "Ctrl+D"`.
- **n3 (Repeated "older version" sentence in Library legacy warning)**: Displayed `iss.message` directly when non-empty in `apps/isolver/library_controller.cpp` with the generic sentence as fallback only; verified visually in `u5_library_legacy_light.png`.
- **n4 (Regression test & gate coverage)**: Added unit tests in `tests/app/test_app_u5.cpp` covering B1, B2, M1, M2, M3, M4, M5, m1, and m5 (`gpusolver_app_tests` 187/187 PASS), and expanded `apps/isolver/gate_u5.cpp` with multi-point convergence sparkline verification, group header subtitle verification, `window.doc:` focus unparking, parked `OpenSolutionPanel` verification, and `u5-one-solving-job`.

### Final verification results (post-fix)
- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`52 .slint files; baseline totals: color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0`).
- Build (`cmake --build build/u5 -j4`): **0 warnings** in U5 code.
- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS** (`gpusolver_app_tests` 187/187 PASS, `gpusolver_app_include_check`, `isolver_token_lint`, `isolver_shell_tests`, `isolver_token_tests`, `isolver_components_input`, `isolver_components_gallery`, 10 CLI tests).
- Full `ctest`: **69/70 PASS** (7 skipped by environment/labels; only `gpusolver_tests` 417/442 fails its 25 Metal GPU subtests inside the sandbox with `No Metal device available`).
- `iSolver.app --smoke` (via launcher): **PASS** (`SMOKE PASS  document window, 1 grid update(s), state running`).
- `iSolver.app --engine hu_postflop_stub --gate` (via launcher): **PASS** (`0 failure(s)`, including `u5-save-full`, `u5-continue-solving`, `u5-library`, `u5-favorites-links`, `u5-parking`, `u5-one-solving-job`).
- `iSolver.app --engine hu_postflop_stub --e2e` (via launcher): **PASS** (`0 failure(s)`, Full save 0.15 s, reopen max EV diff `0.000000`, continue it 1574 -> 1586).
- `iSolver.app --e2e` real `hu_postflop` hybrid (via launcher): **PASS** (`0 failure(s)`, 107 MB Full save 0.90 s, reopen max EV diff `0.000001`, continue on `hybrid` it 439 -> 451).

## 8. Review and fix round (Claude, on `ui/int-v02`)

Changes after reviews A and D (see `ui_v02_integration.md` §8):

- **Parking:** only Finished solves are parked. A Running or Stopped job is never parked, because a Standard cache file cannot keep its state. Saving a parked window's solve says when the result is Standard ("a parked solve keeps strategies only"). A reloaded parked solve shows its locks from the cache file and is read-only for locking. Limitation: a Finished solve that was saved Full and later parked reloads browse-only and cannot Continue; Build solves again.
- **Continue Solving** runs Build's memory preflight on the file (`open_bytes` against available memory). Between 70% and 95% it asks (Cancel / Open Anyway); above 95% it refuses.
- **Save modes:** the sheet offers only the modes the engine can write (`Capabilities::save_modes`). Autosave and the save paths fall back to Standard.
- **Links:** a `file=` hint is used only when it is a relative path without `..` inside the Library. Absolute hints are trusted only from Favorites. With no usable hint, the SolutionID is looked up in the Library off the UI thread. Commands are checked for availability before they are routed to the app.
- **Linux:** `isolver.desktop` registers `x-scheme-handler/isolver` with `%U`, and the README gives the `xdg-mime default` line. Each link starts a new process; forwarding to a running instance is backlog.
- **Library:**
  - "Spots Without Solution" compares exact spots, not `spot_key`.
  - Folder counts include subfolders.
  - A truncated list says "Showing the first N of M".
  - The Tags field is not overwritten while the user is typing.
  - Created shows local time.
  - The worker is joined before the members its tasks use.
- **Splitters:** a drag or reset starts from the stored fractions, so another window's drag is not reverted.

Backlog added:
- Debounce or narrow the Library walk that runs on every save, open and autosave (it re-reads every `.ispot` under `Trees/`).
- Park Finished solves as Full when the engine and disk allow, so they can Continue after a reload.
- Single-instance link forwarding on Linux.
