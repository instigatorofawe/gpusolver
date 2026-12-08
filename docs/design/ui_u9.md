# U9: tree editor (results)

Package U9 of `docs/design/gui.md` §6.3 (and `docs/design/ui_layout_plan.md` §3.3 / §4), branch `ui/u9`, built on top of `ui/u5` and the v0.2 engine deliverables (`v02_e8.md`, `v02_e8b_e10b.md`, `gui_contracts.md` C2+).

User decisions applied:
- Flip only U9's feature switch (`Feature::kTreeEditor`) in `src/app/features.hpp`; every unbuilt feature outside U5/U9 stays hidden with zero user-visible version text.
- Replicate the established desktop solver's Preview Tree line-editor workflow (chip-strip tree preview with sizes and `% pot`, bet-size provenance, add/remove lines, ordered edit list persisted in `tree.edits`, and Tab 1 `Extra lines:` summary row) using generic wording with zero third-party product names, logos, or artwork.
- Design tokens only (`tools/isolver/lint_tokens.py --strict` passes with zero colour/font/color-scheme violations and `layout_px` unchanged at 117; light theme default; both light and dark themes verified).
- Scope bounded to the spec; polish ideas are collected in the tuning backlog below for the user's hands-on pass.

## 1. What was built

### 1.1 Feature switch and entry points
- **Feature switch** (`src/app/features.hpp`): enabled `Feature::kTreeEditor`.
- **Entry points** (`apps/isolver/ui/tree_tab.slint`, `apps/isolver/document.{hpp,cpp}`, `apps/isolver/app.{hpp,cpp}`):
  - **Tree ▸ Tree Editor…** (`⌥⌘E` on macOS, `Ctrl+Alt+E` on Linux/Windows), enabled whenever the document is editable (disabled in read-only browse mode).
  - **Preview Tree** button on Tab 1 (`Postflop Tree Building and Calculations`, slot 15), directly below the street size boxes.
  - **Extra lines: … Edit…** link on Tab 1 (slot 25), displaying the live edit summary (`No extra lines`, `1 added, 1 removed`, etc.) and opening the editor.

### 1.2 Toolkit-free `TreeEditorModel` (`src/app/tree_editor_model.{hpp,cpp}`)
- Runs `gs::api::describe_tree(spot_json, "-", -1)` (E8) and `gs::api::estimate(spot_json, engine_opts)` asynchronously on `QueryWorker` + `UiPoster` with monotonic epoch cancellation so rapid edits never block the UI thread or apply out-of-order results.
- Projects the current template path into `gs::app::LineBox` columns (reusing `ActionPalette` and `NumberFormat{Units::kChips, bb}` so every bet/raise/all-in chip displays both size and `% pot`, e.g. `Bet 18 (32.7%)`, while chance nodes render `TURN` / `RIVER` with a `D*` placeholder and automatically step into the next street's opening decision).
- Formats E8b `OutlineNode::action_provenance` (`SizeSource` -> human-readable origin labels such as `Flop OOP bet`, `Turn donk`, `Add all-in`, `Force all-in`, `After raise bet`, `Edit #N (add size)`, `Edit #N (replace sizes)` plus merge/clamp notes).
- Supports all four E8 `tree.edits` operations:
  - `add_size` (`add_size(expr)` at the current decision node; validates single size expressions and rejects invalid tokens cleanly without mutating edits).
  - `remove_action` (`remove_selected_action()` at the selected action's parent node; steps back to the parent node when the removed action was on the active path).
  - `replace_sizes` (`replace_sizes(bet_expr, raise_expr, subtree, seat_index)` at the current node or its subtree, optionally scoped to one seat).
  - `raise_cap` (`set_raise_cap(cap_text)` below the current node on the current street).
- Supports dependency-safe edit deletion (`delete_edit(index)` validates the remaining edit list through `describe_tree` before mutating; if a later edit depends on the deleted edit's path/action, reports the engine's diagnostic and preserves the list).
- Supports `refresh_base()`, `revert()`, `clear_all_edits()`, edit-list category filtering (`All`, `Added`, `Removed`, `Other`), live before/after stats diffs (`Decisions: 180 -> 156 (-24) · Nodes: 471 -> 405 (-66) · Est. 1.80 GB -> 1.51 GB`), and canonical `spot_key` updates.

### 1.3 `TreeEditorWindow` & `TreeEditorController` (`apps/isolver/ui/tree_editor_window.slint`, `apps/isolver/tree_editor_controller.{hpp,cpp}`)
- Token-only window (`TreeEditorWindow inherits AppWindowBase` with `ThemeSync {}` and `FocusScope` Escape dismiss):
  - **Header**: spot title, current node summary (street, actor, pot, stacks), live base -> edited decision/node/memory diff, and **Refresh**.
  - **Chip line view**: reuses the Browser's `LineView` component in template-tree preview mode (horizontal scroll, yellow selected-action highlight, clickable `Root`, action chips, and `TURN`/`RIVER` `D*` chance boxes). Small additive update to `apps/isolver/component_adapters.cpp` lets `LineFeed` display `b.card` (`"D*"`) when `b.card_index < 0`.
  - **Selected line & E8b provenance bar**: shows the selected action's headline, formatted `Added by: ...` summary, individual provenance chips (`expr` + source label + merge/clamp note), and a danger-variant **Remove \<token\>** button.
  - **Left column (`Edit actions at <path>`)**: `Add Size`, `Replace Sizes` (Bet/Raise fields, `Subtree` / `This node only`, seat filter), `Set Cap`, and inline validation errors.
  - **Right column (`Tree edits (N)`)**: ordered `tree.edits` list with `All` / `Added` / `Removed` / `Other` `PkTab` filters, colour-coded operation badges (`Add`, `Remove`, `Replace`, `Cap`), click-to-jump-to-node, and per-row `×` delete.
  - **Bottom bar**: status / summary text, **Clear All**, **Revert**, **Cancel**, and primary **Apply**.
- **Commit & Undo**: clicking **Apply** commits the edited `tree.edits` array into `DocumentModel` as a single undoable step (`"Edit Tree Lines"`), automatically updating Tab 1's `Extra lines:` summary row and memory estimate via `TreeTabModel::sync()`, logging `[iSolver] Applied tree edits (...)`, and closing the editor. `Edit ▸ Undo Edit Tree Lines` reverts the entire edit batch in one step.

## 2. Deviations from the reference and spec (with reasons)
- **Window vs. sheet**: `docs/design/gui.md` §2.11 initially sketched the Tree Editor as an outline sheet, whereas `docs/design/ui_layout_plan.md` §3.3 / §4 and the reference solver open **Preview Tree** as a dedicated window with a horizontal chip view. U9 implements a dedicated `TreeEditorWindow` reusing `LineView`, which gives the chip strip and two-column edit workspace full width and lets users keep Tab 1 visible alongside it.
- **Full E8 operation set**: alongside the reference solver's add/remove line workflow, U9 also exposes E8's `replace_sizes` (node or subtree, optional seat filter) and `raise_cap` operations directly in the left edit column, grouped under an `Other` filter tab when present so the common `All / Added / Removed` view stays uncluttered.
- **Template chance placeholders (`D*`)**: `describe_tree` operates on the cardless template tree (E8); clicking `Check -> Check` automatically steps across the `TURN (D*)` chance placeholder into `X/X/D*`, and clicking the `TURN` / `RIVER` chip toggles between inspecting the chance node and stepping through `D*`.
- **Single-step Apply undo**: edits made inside the Tree Editor are staged locally until **Apply** (with **Revert** and **Clear All** inside the window), and **Apply** records one `Edit Tree Lines` entry on the document's undo stack so Tab 1 edits and undo history stay clean.

## 3. Gate steps and tests

### 3.1 Unit tests (`tests/app/test_app_tree_editor.cpp`, `tests/app/test_app_commands.cpp`, `apps/isolver/tests/test_shell.cpp`)
- `app_tree_editor_open_navigate_and_provenance`: opens S3 spot, checks initial outline/estimate stats, navigates Root -> Bet -> Check -> Turn (`D*`), toggles chance node, verifies E8b provenance on original bet and non-removable Check/Call/Fold.
- `app_tree_editor_provenance_formatting`: covers every `SizeSource` enum formatting case (`Flop OOP bet`, `Turn donk`, `Add all-in`, `Force all-in`, `After raise bet`, `Edit #N`, merge/clamp notes).
- `app_tree_editor_add_remove_dependency_and_spot_key`: tests invalid expression rejection, `add_size("100")` updating `spot_key` and E8b provenance (`Edit #1 (add size)`), removing an action inside an added branch, dependency-safe deletion rejecting removal of edit #1 while edit #2 depends on it, and succeeding after edit #2 is deleted.
- `app_tree_editor_replace_cap_refresh_and_tab_sync`: tests `replace_sizes`, `raise_cap`, category filters (`All`/`Added`/`Removed`/`Other`), `refresh_base`, `revert`, `clear_all_edits`, `apply()` -> `DocumentModel` -> `TreeTabModel::extra_lines_text()`, and single-step `Undo`.
- Updated `app_features_switch` (`test_app_commands.cpp`) and `test_shell.cpp` for `Feature::kTreeEditor` / `tree.editor` (`⌥⌘E`).

### 3.2 Gate steps (`apps/isolver/gate_u9.{hpp,cpp}`, called from `apps/isolver/gate.cpp`)
- `u9-entry-points`: opens a fresh S3 spot, verifies `Tree ▸ Tree Editor…` is enabled, `TreeState.tree-editor-available` is `true`, and `Extra lines` starts at `"No extra lines"`; opens via `tree.editor`, verifies 180 decisions and `Bet 18 (32.7%)` chip, closes with Cancel, and reopens via the `Preview Tree` button command path.
- `u9-provenance`: clicks the first bet chip in `LineView`, verifies E8b provenance (`"Added by: 33 (Flop OOP bet)"`), provenance chip row, and enabled `Remove B18`. Captures light and dark screenshots.
- `u9-chance-placeholder`: navigates `Check -> Check` to verify auto-step across `TURN (D*)` to `X/X/D*`, and clicking the `TURN` chip toggles `X/X <-> X/X/D*`.
- `u9-add-size`: verifies invalid `"3x"` at opening node is rejected without dirtying edits; adds `"100"` at Root, verifies `Bet 55 (100%)` appears with E8b provenance `Edit #1 (add size)` and `spot_key` changes.
- `u9-remove-line`: selects and removes `B18` at Root, verifies stepping back to Root, `"1 added, 1 removed"` summary, and `All (2) / Added (1) / Removed (1)` filter counts. Captures light and dark screenshots.
- `u9-advanced-ops`: applies `replace_sizes` (`40, 80` at node) and `raise_cap` (`1`), verifies 4 total / 2 other edits, then deletes them back to `"1 added, 1 removed"`.
- `u9-apply-and-summary`: clicks **Apply**, verifies editor closes, `spot_json` contains the 2 `tree.edits`, Tab 1 `Extra lines:` displays `"1 added, 1 removed"`, and `Edit ▸ Undo Edit Tree Lines` is enabled. Scrolls Tab 1 to reveal `Preview Tree` and `Extra lines:` and captures light and dark screenshots.
- `u9-escape-and-undo`: reopens via Tab 1's `Extra lines ▸ Edit…` link, verifies the 2 saved edits load cleanly, dismisses with `Escape`, runs `edit.undo`, and verifies Tab 1 reverts to `"No extra lines"`.
- Updated `uihide-hidden-inert` (`apps/isolver/gate.cpp`) and `uihide-tree-and-range` (`apps/isolver/gate_tree.cpp`) so `tree.editor` / `Preview Tree` / `Extra lines ▸ Edit…` are recognised as built while all remaining unbuilt items stay hidden.

## 4. Verification results
- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`53 .slint files; baseline totals: color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0`).
- Build (`cmake --build build/u9 -j4`): **PASS** (0 new warnings).
- `ctest --test-dir build/u9 -R "gpusolver_app|isolver"`: **17/17 PASS** (`gpusolver_app_tests` 191/191 PASS, `gpusolver_app_include_check`, `isolver_token_lint`, `isolver_shell_tests`, `isolver_token_tests`, `isolver_components_input`, `isolver_components_gallery`, and all 10 `isolver` CLI tests).
- Full `ctest --test-dir build/u9`: **69/70 PASS** (7 skipped by environment/labels; only `gpusolver_tests` 417/442 fails its 25 Metal GPU subtests inside the sandbox with `No Metal device available`, identical to baseline).
- `iSolver.app --smoke` (via launcher): **PASS** (`SMOKE PASS  document window, 1 grid update(s), state running`).
- `iSolver.app --engine hu_postflop_stub --gate` (via launcher): **PASS** (`0 failure(s)`, all 8 U9 gate steps + all existing checks PASS).
- `iSolver.app --engine hu_postflop_stub --e2e` (via launcher): **PASS** (`0 failure(s)`).
- `iSolver.app --e2e` (real `hu_postflop` hybrid engine on Apple Silicon, via launcher): **PASS** (`0 failure(s)`).
- **Linux arm64**: skipped per environment constraints (Docker blocked in sandbox; left for the reviewer).

## 5. Screenshots (session scratchpad under `v02/u9/`)
All new screens were visually inspected in both Light and Dark themes (layout clipping found on the first pass in the left edit column and provenance pill was fixed and re-verified; screenshots stay in the scratchpad and are never committed):
- `v02/u9/gate/u9_tree_editor_provenance_light.png`, `v02/u9/gate/u9_tree_editor_provenance_dark.png` — Tree Preview window at `B18` showing `LineView` chips with `% pot`, E8b provenance (`Added by: 33 (Flop OOP bet)` + provenance pill), `Remove B18`, and node edit controls.
- `v02/u9/gate/u9_tree_editor_edited_light.png`, `v02/u9/gate/u9_tree_editor_edited_dark.png` — Tree Preview window after adding `100` (`Bet 55 (100%)`) and removing `B18` at Root, showing live base -> edited stats delta (`Decisions: 180 -> 156 (-24) (Flop 4, Turn 28, River 124) · Nodes: 471 -> 405 (-66) · Est. 1.80 GB -> 1.51 GB`) and the ordered `Tree edits (2)` list with `Add` / `Remove` badges and filter tabs.
- `v02/u9/gate/u9_tree_editor_error_banner_light.png`, `v02/u9/gate/u9_tree_editor_error_banner_dark.png` — Tree Preview window showing the full-width validation / dependency-deletion error banner pinned visibly above the bottom action bar (`Apply` disabled while active) and high-contrast dark-theme `Remove` button fill.
- `v02/u9/gate/u9_tab1_extra_lines_light.png`, `v02/u9/gate/u9_tab1_extra_lines_dark.png` — Tab 1 (`Postflop Tree Building and Calculations`) after **Apply**, showing `Preview Tree`, `Extra lines: 1 added, 1 removed  Edit…`, updated memory estimate (`1.51 GB, fits`), and log/status confirmation.

## 6. Tuning backlog (for the user's hands-on pass)
- Add keyboard shortcuts inside `TreeEditorWindow` (e.g., `1–9` to step into action chips, `Backspace` to step up one node, `Delete` to remove the selected bet/raise chip) matching Browser muscle memory.
- Add right-click context menu on `LineView` chips inside `TreeEditorWindow` (`Remove this line`, `Add size at this node…`) as a quick shortcut alongside the provenance bar button.
- Show an optional compact diff highlight (e.g. a subtle `+` badge or accent border) directly on `LineView` chips whose provenance comes from an `Edit #N` entry.
- Offer an optional "Apply & Build Tree" convenience button or checkbox when the document already has a built tree (currently **Apply** writes `tree.edits` to the spot and lets the user click **Build tree** on Tab 1).
- Allow multi-street `streets` filtering on `replace_sizes` in the UI (the E8 schema supports a `streets` array; the current UI leaves it empty = all streets in the subtree).

## 7. Open questions and merge notes
- **No open blockers**.
- **Files touched outside primary U9 ownership** (small and additive):
  - `src/app/features.hpp`: flipped `Feature::kTreeEditor` to `true`.
  - `src/app/workspace.{hpp,cpp}`: added `Workspace::supports_tree_editing()` querying `Capabilities.tree_editing` via `gs::api::engines()` (normalized with `estimate_engine_id()`).
  - `apps/isolver/component_adapters.cpp`: allowed `LineFeed` to render `b.card` (`"D*"`) when `b.card_index < 0`, and compared `card` in `same_line_boxes`.
  - `apps/isolver/ui/tokens/theme.slint`, `apps/isolver/ui/tokens/controls.slint`: added `Status.danger-fill` (`Prim.red-600`) and used it for `PkButton`'s `ButtonVariant.danger` so white button text keeps WCAG AA contrast in Dark theme.
  - `apps/isolver/ui/app.slint`: exported `TreeEditorWindow`, `TreeEditRowData`, `TreeProvenanceRowData`.
  - `apps/isolver/ui/tree_tab.slint`, `apps/isolver/tree_tab.cpp`: wired `Preview Tree` and `Extra lines ▸ Edit…` buttons to `root.command("tree.editor")` and gated `TreeState.tree-editor-available` on `Workspace::supports_tree_editing()`.
  - `apps/isolver/app.{hpp,cpp}`: added `attach_tree_editor_menus` and `push_theme_to_window(TreeEditorWindow&, ...)`.
  - `apps/isolver/document.{hpp,cpp}`: owned `tree_editor_`, handled `tree.editor` in `menu_state` and `shell_command` (gated on `supports_tree_editing()`), refreshed `tree_` before `refresh_job_view()` on apply, propagated clean document edits via `sync_from_document_if_clean()`, and propagated `apply_settings()` and `close_confirmed()`.
  - `apps/isolver/gate.cpp`, `apps/isolver/gate_tree.cpp`: wired `add_u9_steps(h)` and updated `uihide-hidden-inert` and `uihide-tree-and-range`.
  - `apps/isolver/tests/test_shell.cpp`, `tests/app/test_app_commands.cpp`: updated feature-switch assertions for `Feature::kTreeEditor` / `tree.editor`.
  - `cmake/GpusolverGui.cmake`: added `tree_editor_model.cpp`, `tree_editor_controller.cpp`, `gate_u9.cpp`, and `test_app_tree_editor.cpp`.
  - `docs/design/gui.md`: updated §2.11, §2.12, §2.14, and §6.3 for U9.
- **Parallel-branch merge notes**:
  - No edits in `src/mccfr_engine/`, `src/abs/`, `src/api/`, `src/spot/`, `src/nav/`, `tools/isolver/`, or `schemas/`.
  - `src/app/features.hpp`, `src/app/workspace.{hpp,cpp}`, `apps/isolver/ui/app.slint`, `apps/isolver/gate.cpp`, and `cmake/GpusolverGui.cmake` changes are strictly additive single-line/small-block updates that merge cleanly alongside other v0.2 UI packages.

## 8. Fix round

All blockers (B1–B2), majors (M1–M3), minors (m1–m6), and nits (n1–n3) from the adversarial review were verified against the code and resolved:

- **B1 (use-after-destroy race on `TreeEditorModel::epoch_`)**: moved `alive` and `epoch` into `std::shared_ptr<SharedState>` captured by value on the worker thread (never dereferencing `this` outside the UI-thread `post` callback guarded by `shared->alive`), declared `std::unique_ptr<QueryWorker> worker_` as the last member of `TreeEditorModel`, and joined it first via `worker_.reset()` in `~TreeEditorModel()`. Added `app_tree_editor_destroy_while_busy`.
- **B2 (concurrent Tab 1 edits & failed `refresh_base()` corrupting base / committing invalid edits)**:
  - `PendingRequest` now carries `candidate_base_spot`, `candidate_engine_opts`, and `candidate_original_edits`; `base_spot_json_` is only updated inside `apply_describe_result()` on `desc.status.ok()`. When `refresh_base()` succeeds while dirty against a changed base spot, `base_stats_` is recomputed for the new base spot on the worker so header diffs compare against the updated base.
  - Added `TreeEditorModel::can_apply()` (`!read_only && !busy && dirty() && stats_.valid && error_text_.empty()`) and wired `TreeEditorWindow.can-apply` to the **Apply** button and `commit_and_close()`.
  - `commit_and_close()` compares live `doc.spot_json` against `base_spot_json_` (ignoring `tree.edits`) via `TreeEditorModel::base_spot_matches()`: if Tab 1 changed while the editor was open, it rebases and validates `edits_` onto the live spot via `describe_tree` before committing, keeping the window open with the error if conflicting. Clean open editors also auto-sync Tab 1 edits via `Document::apply_spot_summary()` -> `TreeEditorController::sync_from_document_if_clean()`. Added `app_tree_editor_concurrent_base_and_failed_refresh`.
- **M1 (error banner clipped below `left-scroll` fold)**: moved the error banner out of `left-scroll` into a full-width alert strip pinned directly above the bottom action bar so validation, dependency-deletion, and rebase-conflict errors are always visible at default window height without scrolling. Verified visually in Light/Dark screenshots and asserted via geometry probes in `u9-error-banner-and-controls`.
- **M2 (`TreeEditorController` Slint 1.19.1 window teardown contract)**: added `alive_` guard on `attach_tree_editor_menus`'s close lambda, `unbind_window()` clearing all 15 `TreeEditorWindow` callbacks plus `window().on_close_requested` and `AppMenu.on_command` in `detach()` and `~TreeEditorController()`, and deferred dropping the `ComponentHandle` via `slint::invoke_from_event_loop([w = std::move(w)] {})`.
- **M3 (permanent truncation above `kOutlineMaxNodes` and O(N) UI-thread scans)**: replaced linear scans over `TreeOutline::nodes` with `std::deque<OutlineNode>` + `std::unordered_map<std::string_view, size_t>` O(1) path lookup (`rebuild_line_view()` now walks only O(depth) parent paths and resolves action indices by step token). When `outline_truncated_` is true, `take_action()`, `click_chance()`, and `navigate_to()` lazily fetch the missing ancestor chain + bounded subtree (`kLazySubtreeDepth = 6`) via `gs::api::spot_outline()` on `worker_` and merge it into the cache; post-edit `describe_tree` also fetches the missing chain to `desired_path` so edits in truncated branches stay in place. Added `app_tree_editor_truncated_lazy_subtree_fetch`.
- **m1 (`Capabilities.tree_editing` check)**: added `Workspace::supports_tree_editing()` (checking `gs::api::engines()` normalized by `estimate_engine_id()`) and gated `Document::menu_state("tree.editor")`, `Document::command("tree.editor")`, and `TreeState.tree-editor-available` on it. Covered in `app_tree_editor_capabilities_stats_and_parsing`.
- **m2 (header stats ordering & memory estimate normalization)**: moved per-street decision counts `(Flop ..., Turn ..., River ...)` immediately after `Decisions:` (before `Nodes:`), normalized `opts.engine_id` with `estimate_engine_id()`, used `estimate_host_bytes(est)` to match Tab 1, and reset `stats_.est_bytes = 0` / `est_fits_ram = true` when `!has_est`. Covered in `app_tree_editor_capabilities_stats_and_parsing`.
- **m3 (E8b provenance pill strip overflow)**: wrapped `provenance-rows` in a horizontal `Flickable` (`content-width` / `content-height`) so multi-source actions stay bounded without squeezing `Remove` or widening the window.
- **m4 (`Document` `on_applied` ordering)**: moved `if (tree_) tree_->refresh();` before `refresh_job_view();` in `Document`'s `TreeEditorController` callback so `can_build` sees synced `TreeTabModel` state.
- **m5 (raise-cap parsing, Return submission, case-insensitive `"none"`)**: added `TreeEditorModel::set_raise_cap_text()` so non-integer cap errors live in `model_.error_text()`, wired `accepted =>` on both `Replace Sizes` `LineEdit`s, and made `"none"` comparison case-insensitive. Covered in `app_tree_editor_capabilities_stats_and_parsing`.
- **m6 (gate and unit test coverage gaps)**: removed the silent `LineView` click fallback in `gate_u9.cpp` (asserting real pointer hit), clicked Tab 1's `Preview Tree` button (`tree_slot::kPreview`) via pointer click, added `u9-error-banner-and-controls` (covering edit-row click-to-jump, dependency-error banner visibility probe, `replace_sizes` seat filter, `Refresh`, `Revert`, `Clear All`), and added `app_tree_editor_end_to_end_build_with_edits` verifying a real `hu_postflop` `Job::build()` reflects applied `add_size` and `remove_action` edits in the built `ActionTree`.
- **n1 (unused fields, option default, Slint compiler notices)**: removed unused `chip_unit_` / `start_street_` from `TreeEditorModel`, changed `seat-filter-options` default to `["All seats"]`, and removed the two redundant default bindings in `tree_editor_window.slint` (0 compiler `info:` notices on U9 files).
- **n2 (dark-theme danger button contrast)**: added `Status.danger-fill` (`Prim.red-600`) in `apps/isolver/ui/tokens/theme.slint` and used it in `PkButton` `ButtonVariant.danger` (`controls.slint`), giving 5.56:1 WCAG AA contrast in both Light and Dark themes (verified visually in `u9_tree_editor_provenance_dark.png` and `u9_tree_editor_error_banner_dark.png`).
- **n3 (low-load gate verification)**: re-verified full stub gate with **0 failures** across all checks.

### Final fix-round verification
- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`53 .slint files; baseline totals: color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0`).
- Build (`CARGO_BUILD_JOBS=4 cmake --build build/u9 -j4`): **PASS** (0 C++ warnings, 0 Slint warnings/notices on U9 files).
- `ctest --test-dir build/u9 -R "gpusolver_app|isolver"`: **17/17 PASS** (`gpusolver_app_tests` **196/196 PASS**, including 5 new U9 regression tests).
- Full `ctest --test-dir build/u9 -j4`: **69/70 PASS** (7 skipped by environment/labels; only `gpusolver_tests` 417/442 fails its 25 Metal GPU subtests inside the sandbox, identical to baseline).
- `iSolver.app --smoke` (via launcher): **PASS** (`SMOKE PASS  document window, 1 grid update(s), state running`).
- `iSolver.app --engine hu_postflop_stub --gate` (via launcher): **PASS** (**0 failure(s)**; all 9 U9 gate steps + all existing checks PASS).
- `iSolver.app --engine hu_postflop_stub --e2e` (via launcher): **PASS** (**0 failure(s)**).
- `iSolver.app --e2e` (real `hu_postflop` hybrid engine via launcher): **PASS** (**0 failure(s)**).
- **Linux arm64**: skipped per environment constraints (Docker blocked in sandbox).

## 8. Review and fix round (Claude, on `ui/int-v02`)

- Cancel, Escape and closing the window ask "Discard the tree edits you have not applied?" (Discard / Keep Editing) when the draft has unapplied edits. Before, they dropped the edits without asking.
- A clean editor now follows document changes that arrive while the preview is still computing: `refresh_base` supersedes the work in flight, and the busy guard was removed.
