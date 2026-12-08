# U11: Node Locking, Compare Nodes, Browser Lock Marks, and Stop-on-Gain (results)

Package U11 of [gui.md](gui.md) §6.3, branch `ui/u11`, built on the E10 / E10b engine contracts ([v02_e10.md](v02_e10.md), [v02_e10_integration.md](v02_e10_integration.md), [v02_e8b_e10b.md](v02_e8b_e10b.md), [gui_contracts.md](gui_contracts.md) §4.13) and the layout spec ([ui_layout_plan.md](ui_layout_plan.md) §3.6).

## 1. What Was Built

### 1.1 Feature Visibility Switch
- Flipped `gs::app::Feature::kNodeLocking` in `src/app/features.hpp` from `false` to `true`, revealing:
  - `Analysis ▸ Node Locking…` (`⇧⌘L`)
  - `Analysis ▸ Compare Nodes…`
  - StrategyGrid cell context menu item `Lock Strategy…` (`cell.lock`)
- Every other unbuilt v0.2/v0.3 feature remains hidden behind its switch with zero user-visible version placeholders.

### 1.2 App Core (toolkit-free, unit-tested)
- **`src/app/node_lock.{hpp,cpp}`**:
  - `gs.locks/1` JSON parser/formatter (`parse_locks_json`, `format_locks_json`, `remove_lock_entries`) supporting `"isomorphism": "reject" | "apply_to_class"`, `"all_runouts"`, and E10b `"lock": false` unlocked strategy edits.
  - Path/subtree lock matching (`canonical_template_path`, `path_has_deal_step`, `lock_entry_matches_path`, `line_box_lock_state`, `summarize_node_locks`).
  - `NodeLockModel`:
    - Five presentations: `Adjusted`, `Original`, `Equity`, `EV`, and `EV mistakes` (`max_a EV_a - sum_a s_a EV_a`).
    - Three highlight layers: `Selected`, `Locked`, `Unlocked`.
    - Selection block: criterion (`All` / `Unlocked` / `Locked`), mini 13×13 class toggle grid, `FilterSet` expression evaluator with inline error reporting, Range Explorer category picker (`explorer_for_selection`), Browser filter import, `Select All` / `Clear` / `Invert` / `Select Locked` / `Select Unlocked`, and per-combo tile click-to-toggle.
    - Drift-free slider editing via `gs::api::adjust_lock_strategy` with per-action `Don't touch`, EV cost readout (`ev_loss` and `ev_gain`), configurable mixing threshold (`%` of pot, default `1.0%`), and click-action-to-set-100%.
    - `Lock Selected`, `Unlock Selected`, `Revert Strategy`, `Lock All`, `Unlock All`, `"Lock on: This card / All runouts"` (disabled when path has no deal step), Copy / Paste (`gs.locks/1` JSON or `k × 1326` probability floats), read-only mode, and solving-state gating.
    - Emits `"lock": true` for locked combos and `"lock": false` for unlocked modified combos (E10b).
- **`src/app/compare_nodes.{hpp,cpp}`**:
  - `CompareNodesModel`: before/after comparison supporting `Strategy`, `EV`, `EV Diff` (`After − Before`), and `Strategy Diff` modes, data-driven seat switching, seat EV/equity deltas, action frequency shifts, and per-combo delta table (`tile_slot` order).
- **Workspace, Job, Tree Tab, and Line View integration**:
  - `src/app/job_model.{hpp,cpp}`: `check_locks`, `apply_locks`, `clear_locks`, `get_locks`, plus per-seat gain readouts (`gain_pct_seat0/1`) in `status_line()` and `stats().gains`.
  - `src/app/spot_document.cpp` & `src/app/tree_tab_model.{hpp,cpp}`: serialize/compare/edit `Targets::target_seat` (`calc.stop_on`), data-driven `stop_on_options()` (`Exploitability (both)` + `<Seat> gain`), `stop_on_suffix()`, and Undo/Redo sync.
  - `src/app/line_view.{hpp,cpp}` & `src/app/browser_model.{hpp,cpp}`: optional `const LockDoc*` populates `LineBox::locked` and `LineBox::subtree_locked`.
  - `src/app/workspace.{hpp,cpp}`: lock state tracking (`locks_doc_`, `saved_locks_json_`), `check_locks`, `apply_locks` (captures `compare_before_`, refreshes Browser immediately without waiting for `values_iteration` to move), `clear_locks`, `rebuild_without_isomorphism` (sets `isomorphism: false` and auto-reapplies on `t.job.rebuilt`), manual rebuild re-apply offer (`ReapplyOffer`, listing vanished paths from `LockResult::errors`), and read-only browse-mode lock loading from `Solution::locks_json()`.

### 1.3 Slint UI and Shell Controllers (100% Design Tokens)
- **Node Locking window** (`apps/isolver/ui/node_lock_window.slint`, `apps/isolver/node_lock_controller.{hpp,cpp}`):
  - Pull-down menus (`Util ▾`, `Select ▾`, `View ▾`, `Settings ▾` with mixing threshold presets), `Copy`, `Paste`, read-only / solving banners, all 5 presentations, highlight checkboxes, whole-range `ActionSummary`, main `StrategyGrid`, `HeatLegend`, Selection block (criterion, mini `RangeGrid`, filter expression + `?` syntax help, collapsible Range Explorer category picker), per-action `Slider` + editable `%` box + `Don't touch`, preview bar + EV cost + `This card / All runouts`, click-to-select combo tiles (`2×2` suited, `3×2` pairs, `3×4` offsuit, `⌥` freeze), bottom controls (`Lock All`, `Unlock All`, `Compare…`, `Cancel`, `Save and Close`).
  - Save and Close runs `check_locks`: validation errors open an error sheet listing `LockResult::errors` in document order; isomorphism conflicts open a conflict sheet listing affected paths/runouts and memory delta (`bytes` → `bytes_without_isomorphism`) with `Apply to Whole Class` (disabled when `apply_to_class` fails, e.g. board-symmetry conflicts) and `Rebuild Without Isomorphism (+X MB)`.
- **Compare Nodes window** (`apps/isolver/ui/compare_nodes_window.slint`, `apps/isolver/compare_nodes_controller.{hpp,cpp}`):
  - Accessible from `Analysis ▸ Compare Nodes…` (before/after last apply with `Refresh After` after re-solving) and from Node Locking's `Compare…` button (`Original` vs `Adjusted`).
  - All 4 modes (`Strategy`, `EV`, `EV Diff`, `Strategy Diff`), data-driven seat switcher, summary strip, synchronized hover/pin across grids, and bottom per-combo delta table.
- **Browser locked-node marks & Tree tab stop-on-gain**:
  - `StrategyGrid`: dashed `Status.warning` perimeter and crisp vector `Path` padlock badge on locked classes (`locked-cells`), plus `unlocked-cells` highlight for Node Locking.
  - `LineView`: solid vector padlock on locked node chips and muted outline padlock on chips whose subtree contains locks.
  - `NodeInfo`: clickable lock badge reporting `"Locked: all hands"` or `"Locked: X / Y combos"` (opens Node Locking).
  - `TreeTab`: `Stop on` `ChoiceBox` (`calc.stop_on`) under `Stop conditions`, dynamic accuracy suffix, and `Gains` row in Run details / exploitability detail line.
  - `Document`: rebuild re-apply confirmation dialog, `autostart_` guard while prompts/re-apply offers are open, and live Light/Dark theme sync (`Document::apply_theme`) to auxiliary windows.

### 1.4 Outside-Ownership Edit
- **`src/api/stub/stub_backend.cpp`** (minimal, additive): enabled `capabilities().node_locking = !loaded_`, implemented `set_locks` / `locks_json` (including `all_runouts`, `"lock": false`, isomorphism conflict detection with `rebuild_offer` and byte delta, and `node_strategy` overrides) and `gain_pct_seat0/1` in `measure()` only when locked. Verified via `dump_fixtures` that all 16 existing API fixture files remain byte-for-byte unchanged.

## 2. Deviations from Reference (with Reasons)

| Reference behaviour | iSolver U11 | Reason |
|---|---|---|
| Modal Win32 dialogs & separate pop-up Range Explorer window | In-window modal sheets (isomorphism conflict, validation errors) and inline collapsible Range Explorer category picker inside Node Locking | Matches iSolver's Slint window architecture (gui.md §2.14) and avoids nested modal window sprawl across macOS/Linux. |
| "Set strategy" vs "Lock" split across two tools | Unified in one Node Locking window: slider edits without clicking `Lock Selected` emit `"lock": false` (E10b), while locked combos emit `"lock": true` | Cleaner mental model with live status readout (`Locked: Xc · Changed (unlocked): N combos`). |
| Implicit rebuild on isomorphism conflict | Explicit conflict sheet naming each conflicting path/runout and showing exact `bytes` → `bytes_without_isomorphism` memory delta, with `Apply to Whole Class` disabled for board-symmetry conflicts | Required by E10/E10b contract (`gui_contracts.md` §4.13) and memory safety policy (`gui.md` §3.7). |
| Hardcoded OOP/IP stop-on radio buttons | Data-driven `Stop on` dropdown (`Exploitability (both)` + per-seat `<Seat> gain` from `SpotSetup::seat_count()`) | Multi-seat / suite readiness (`ui_layout_plan.md` §1.3). |

## 3. Gate Steps, E2E Checks, and Tests

### 3.1 Token Lint
- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`52 .slint files; color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0` — zero new `px` literals added).

### 3.2 Unit & Integration Tests
- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS** (including 186/186 `gpusolver_app_tests` with new `tests/app/test_app_node_lock.cpp`, `gpusolver_app_include_check`, `isolver_token_lint`, `isolver_shell_tests`, `isolver_token_tests`, `isolver_components_input`, `isolver_components_gallery`, and all CLI tests).
- Full `ctest`: **69/70 targets PASS** (7 skipped by environment flags); the only failed target inside the sandbox is `gpusolver_tests` solely due to `No Metal device available` on Metal GPU tests inside the sandbox (all CPU/API tests inside `gpusolver_tests`, including `api_*` 173/173, PASS).
- `dump_fixtures` diff against `tests/fixtures/api`: **0 diffs** across all 16 JSON fixtures.

### 3.3 macOS GUI Verification (via launcher)
- `--engine hu_postflop_stub --smoke --auto-quit 60`: **SMOKE PASS**.
- `--engine hu_postflop_stub --gate`: **0 failures** across the entire suite, including new U11 gate steps in `apps/isolver/gate_u11.cpp`:
  - `u11-tree-stop-on`: `Stop on` options, `Targets::target_seat`, suffix update, Undo restoration.
  - `u11-nodelock-presentations`: all 5 presentations (`Adjusted`, `Original`, `Equity`, `EV`, `EV mistakes`), `all_runouts` gating at root, highlights.
  - `u11-nodelock-selection-tiles`: criterion (`All`/`Unlocked`/`Locked`), valid + invalid filter expressions, Range Explorer category pick, mini 13×13 grid, combo tile grids (`2×2` suited, `3×2` pairs, `3×4` offsuit), and click-to-toggle individual combo tiles.
  - `u11-nodelock-sliders-and-unlocked`: `adjust_lock_strategy` sliders, `Don't touch`, mixing threshold, Copy/Paste, and unlocked strategy write (`"lock": false`).
  - `u11-nodelock-lock-and-browser-marks-apply` & `u11-browser-marks`: cell context menu `Lock Strategy…`, `Lock Selected`, Save and Close, Browser `NodeInfo` lock badge, `StrategyGrid` locked cells, `LineView` padlock, `Compare Nodes…` enablement.
  - `u11-nodelock-conflict`: turn node `X/B18/C/D8d`, `all_runouts` toggle, isomorphism conflict sheet with memory delta, `Apply to Whole Class`, and ancestor subtree padlock.
  - `u11-compare-nodes`: all 4 modes (`Strategy`, `EV`, `EV Diff`, `Strategy Diff`), seat switch, and per-combo delta table.
  - `u11-reapply-after-rebuild`: manual rebuild triggers re-apply offer; accepting restores locks.
  - `u11-readonly-browse-mode`: opened `.isol` opens Node Locking read-only with edit/save disabled and banner.
- `--engine hu_postflop_stub --e2e`: **0 failures**.
- Real-engine `--e2e` (`hu_postflop` hybrid GPU): **0 failures**, including `e2e-u11-readonly`, `e2e-u11-node-lock` (root lock + `target_seat=1` + `Go`), and `e2e-u11-compare` (lock persists across re-solve + Compare Nodes deltas).

## 4. Screenshots (Scratchpad Only, Not Committed)

Captured in both Light and Dark themes under the session scratchpad (`v02/u11/`):
- `u11_tree_stop_on_light.png`, `u11_tree_stop_on_dark.png`
- `u11_nodelock_light.png`, `u11_nodelock_dark.png`
- `u11_nodelock_ev_mistakes_light.png`, `u11_nodelock_ev_mistakes_dark.png`
- `u11_nodelock_conflict_light.png`, `u11_nodelock_conflict_dark.png`
- `u11_nodelock_readonly_light.png`, `u11_nodelock_readonly_dark.png`
- `u11_browser_locked_light.png`, `u11_browser_locked_dark.png`
- `u11_compare_strategy_light.png`, `u11_compare_strategy_dark.png`
- `u11_compare_ev_diff_light.png`, `u11_compare_ev_diff_dark.png`

## 5. Tuning Backlog

- **Custom mixing threshold numeric input**: `Settings ▾` currently offers 5 preset thresholds (`0%`, `0.5%`, `1.0%`, `2.0%`, `5.0%` pot); add an inline custom `% pot` numeric field inside the `Settings ▾` menu for arbitrary values.
- **Per-combo lock drag-painting**: allow click-and-drag across combo tiles and mini-grid cells in addition to click-to-toggle.
- **Slider numeric keyboard shortcuts & lock-weight locking**: allow holding a modifier while dragging a slider to step by 5% increments.
- **CheckBox dark-theme label repaint on instant theme toggle**: when switching theme programmatically in the same frame before `ThemeSync` flushes `Palette.color-scheme`, std-widget `CheckBox` labels wait one frame to update; adding a 1-frame settle in automated dark screenshots (or custom tokenized checkboxes) keeps even instantaneous captures uniform.
- **Multi-node lock manager**: list all locked nodes across the tree inside `Util ▾` with one-click jump or selective unlock per node.

## 6. Open Questions

- Should `Analysis ▸ Compare Nodes…` eventually compare two arbitrary nodes or two separate saved solutions (in addition to before/after node locking)? Currently scoped to before/after lock application and Node Locking's `Original` vs `Adjusted` preview per U11 spec.

## 7. Merge Notes

- Branch: `ui/u11`.
- Ownership: new app-core files `src/app/node_lock.{hpp,cpp}`, `src/app/compare_nodes.{hpp,cpp}`, `tests/app/test_app_node_lock.cpp`; new GUI files `apps/isolver/node_lock_controller.{hpp,cpp}`, `apps/isolver/compare_nodes_controller.{hpp,cpp}`, `apps/isolver/gate_u11.{hpp,cpp}`, `apps/isolver/ui/node_lock_window.slint`, `apps/isolver/ui/compare_nodes_window.slint`; additive edits in `src/app/{features,job_model,spot_document,tree_tab_model,line_view,browser_model,workspace}.*`, `apps/isolver/{app,document,browser_views,tree_tab,component_adapters,gate,gate_e2e}.*`, `apps/isolver/ui/{app,tree_tab,tree/tree_state,tree/tree_widgets,browser/views_state,browser/views,browser/node_info,components/strategy_grid,components/line_view}.slint`, `cmake/GpusolverGui.cmake`, and `docs/design/{gui,ui_u11}.md`.
- Outside-ownership edit: `src/api/stub/stub_backend.cpp` (minimal additive lock support for `--gate`; existing fixtures untouched).
- Linux arm64 Docker verification was skipped in this sandboxed macOS environment and should be run during review.
