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
- **Multi-node lock manager**: list all locked nodes across the tree inside `Util ▾` with one-click jump or selective unlock per node.

## 6. Open Questions

- Should `Analysis ▸ Compare Nodes…` eventually compare two arbitrary nodes or two separate saved solutions (in addition to before/after node locking)? Currently scoped to before/after lock application and Node Locking's `Original` vs `Adjusted` preview per U11 spec.

## 7. Merge Notes

- Branch: `ui/u11`.
- Ownership: new app-core files `src/app/node_lock.{hpp,cpp}`, `src/app/compare_nodes.{hpp,cpp}`, `tests/app/test_app_node_lock.cpp`; new GUI files `apps/isolver/node_lock_controller.{hpp,cpp}`, `apps/isolver/compare_nodes_controller.{hpp,cpp}`, `apps/isolver/gate_u11.{hpp,cpp}`, `apps/isolver/ui/node_lock_window.slint`, `apps/isolver/ui/compare_nodes_window.slint`; additive edits in `src/app/{features,job_model,spot_document,tree_tab_model,line_view,browser_model,workspace}.*`, `apps/isolver/{app,document,browser_views,tree_tab,component_adapters,gate,gate_e2e}.*`, `apps/isolver/ui/{app,tree_tab,tree/tree_state,tree/tree_widgets,browser/views_state,browser/views,browser/node_info,components/strategy_grid,components/line_view}.slint`, `cmake/GpusolverGui.cmake`, and `docs/design/{gui,ui_u11}.md`.
- Outside-ownership edit: `src/api/stub/stub_backend.cpp` (minimal additive lock support for `--gate`; existing fixtures untouched).
- Linux arm64 Docker verification was skipped in this sandboxed macOS environment and should be run during review.

## 8. Fix Round

All 8 Major, 7 Minor, and 2 Nit findings from the adversarial review were verified against the code and resolved (0 rejected):

### 8.1 Per-Finding Resolution

| ID | Finding | Resolution |
|---|---|---|
| **M1** | Disabled primary/active `LockChipButton` rendered invisible white-on-white text in Light theme | Guarded `LockChipButton` caption color on `!enabled ? Ink.muted` first in `apps/isolver/ui/node_lock_window.slint`. Verified in updated `u11_nodelock_readonly_light.png`. |
| **M2** | `NodeLockModel::move_slider()` produced unnormalized targets (> 100%) on 3+-action nodes when another movable action was at 0% | Tracked `const bool use_target = other_sum > 1e-9;` before the fallback sum and selected `ref` consistently across all movable actions in `src/app/node_lock.cpp`. Added regression test `app_node_lock_three_action_slider_with_zero`. |
| **M3** | `EV mistakes` heat legend inverted relative to grid colors (and palette kind mismatched in Dark theme) | Unified `active_heat_scale()` (`HeatScale::Kind::kDiverging`), `build_grid()`, and new `NodeLockModel::active_heat_legend()` so both grid cells and legend use the same inverted mapping (`0.00` green on left, max mistake red/purple on right). Added regression test `app_node_lock_ev_mistakes_heat_legend_consistency` covering both palettes; visually verified in Light and Dark screenshots. |
| **M4** | `CompareNodes` EV mode showed bogus `0.00 .. 1.00` sequential legend and seat switch left heading stale | Added `GridOptions::scale_override` (`src/app/grid_model.{hpp,cpp}`), computed a shared EV `value_heat_scale` across `before_` and `after_` in `CompareNodesModel::diff_scale()`, applied it to `before_grid()`/`after_grid()` in `CompareMode::kEv`, and updated `CompareNodesWindow` heading/title on `on_seat_changed`. Added unit (`app_compare_nodes_ev_scale_and_seat_heading`) and gate (`u11-compare-nodes`) checks. |
| **M5** | `build_from_file` dropped `locks_doc_`; rebuild re-apply missed isomorphism conflicts; `cancel_pending()` left stale `pending_reapply_locks_json_` | Synced `locks_doc_` from the source on `t.job.rebuilt` (`t.locks_changed = true` when locks are present, e.g. resumed locked solves), inspected `chk.conflicts` in `ReapplyOffer` (resolving via `use_apply_to_class` when allowed or excluding unresolvable conflicts), and cleared `pending_reapply_locks_json_` in `Workspace::cancel_pending()`. Added unit test `app_workspace_rebuild_without_iso_cancel_and_seat_gains`. |
| **M6** | Saving a lock on a second node forced `"isomorphism": "reject"` over previously accepted `"apply_to_class"` locks | Added `NodeLockModel::existing_isomorphism()` and `build_current_node_locks_json()`. When `existing_isomorphism() == "apply_to_class"`, `NodeLockController::trigger_save()` checks the edited node alone under `"reject"`; if only previously accepted nodes conflict and the combined doc passes under `"apply_to_class"`, it applies directly without re-prompting. Covered in unit test `app_node_lock_isomorphic_sibling_and_revert_all` and gate `u11-sibling-and-second-node`. |
| **M7** | Stale `NodeLockWindow` on Browser navigation or tree rebuild, and heading followed Browser path | Formatted `NodeLockWindow` heading from `model_.node_path()` / `model_.node().header.pio_id` instead of `ws_->browser().node_id(...)`, and closed `node_lock_` on `t.job.rebuilt` and `t.loader_changed` in `apps/isolver/document.cpp`. Verified in gate `u11-sibling-and-second-node`. |
| **M8** | Third-party product name mentions in newly committed comments (`src/app/node_lock.{hpp,cpp}`) | Replaced all 5 comment occurrences with generic wording. Verified zero remaining third-party product name mentions in the branch diff. |
| **m1** | `ReapplyOffer` dialog lost if another modal was active on the rebuild tick | Changed `Document::tick()` to check `else if (ws_->reapply_offer() && !asking_)` instead of single-tick `t.reapply_offer`. |
| **m2** | Isomorphic sibling nodes did not show Browser lock marks or load existing locks after `Apply to Whole Class` | Added transient `LockEntry::resolved_path` populated in `Workspace::resolve_lock_entry_paths()`, updated `lock_entry_matches_path()`, `line_box_lock_state()`, `build_line()`, `summarize_node_locks()`, `NodeLockModel::open()` (preserving `original_ = adjusted_` without spurious unlocked edits), and `build_locks_doc()` to match isomorphic siblings under `apply_to_class`. Verified in unit tests and gate `u11-sibling-and-second-node` (`X/B18/C/D8c`). |
| **m3** | `Util ▾ ▸ Revert All Hands` skipped hands excluded by current `criterion` and clobbered selection | Added `NodeLockModel::revert_all()` reverting all in-range combos without modifying `selected_` and wired `handle_action("revert_all")` to it. Verified in `app_node_lock_isomorphic_sibling_and_revert_all`. |
| **m4** | Synchronous `navigate`, `check_locks`, `apply_locks`, `clear_locks` blocked the UI thread | Added `JobModel::job_handle()`, `Workspace::on_locks_applied()` / `on_locks_cleared()`, and `gs::app::QueryWorker` + generation/alive/busy guards to `NodeLockController` and `CompareNodesController`. Full-field open queries, lock checks/applies/clears, and Compare Nodes live queries/refreshes all execute off the UI thread. |
| **m5** | Slider `%` input clipped `"100.0%"` and focus-out mutated strategy without edits | Widened `pct-edit` to `Size.control-h * 3`, guarded blur commit on `self.text != data.pct-text` in Slint, and skipped unchanged text in `NodeLockController::commit_slider_text()`. Visually verified in `u11_nodelock_conflict_light.png`. |
| **m6** | Conflict modal spacing, dark-theme `CheckBox` label lag, pull-down menu `x` alignment, unwired `ActionSummary`, padlock overlap on narrow grid cells | Added `alignment: start` to conflict and explorer `ScrollView` layouts; replaced std-widget `CheckBox` in `NodeLockWindow` with tokenized `LockCheckBox` (instant Dark/Light theme repaint); anchored pull-down popovers to each button's `absolute-position.x`; wired `ActionSummary.action-clicked` / `filter-cleared` to `NodeLockController`'s action filter; moved `StrategyGrid` padlock badge to the bottom-right corner. Verified in updated Light/Dark screenshots and gate `u11-nodelock-presentations`. |
| **m7** | Missing regression coverage for `Rebuild Without Isomorphism` and board-symmetry conflicts | Added unit tests (`tests/app/test_app_node_lock.cpp`), stub gate step `u11-rebuild-without-iso` (`apps/isolver/gate_u11.cpp`), and real-engine e2e step `e2e-u11-board-sym-conflict` (`apps/isolver/gate_e2e.cpp`) asserting board-symmetry conflict disables `apply_to_class` and `Rebuild Without Isomorphism` auto-reapplies the lock. |
| **n1** | Hardcoded `"OOP"` / `"IP"` labels in `JobModel` gain readouts | Parsed spot seat labels in `JobModel::build()` and added optional `seat_labels` override parameters to `JobModel::status_line()` and `JobModel::stats()`, falling back to `"Seat 0"` / `"Seat 1"`. Verified in `app_workspace_rebuild_without_iso_cancel_and_seat_gains`. |
| **n2** | Redundant `Discard Locks` / `Cancel` buttons in `Document::show_reapply_offer()` and hardcoded `"real engine:"` in `gate_e2e.cpp` | Simplified `show_reapply_offer()` to `Re-apply Locks` / `Discard Locks` (when `valid_locks > 0`) or single `OK` dismiss (when `valid_locks == 0`), and logged the active `app.options().engine_id` in `gate_e2e.cpp`. |

### 8.2 Final Verification Results (Post-Fix)

- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`52 .slint files; color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0`).
- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS** (10.4 s; all new regression tests in `tests/app/test_app_node_lock.cpp` pass).
- Full `ctest`: **69/70 targets PASS** (7 skipped by environment; only `gpusolver_tests` fails inside the sandbox on the 25 Metal GPU subtests, with all 417 CPU/API subtests passing).
- `iSolver.app --engine hu_postflop_stub --smoke --auto-quit 60`: **SMOKE PASS**.
- `iSolver.app --engine hu_postflop_stub --gate`: **0 failures** (including new `u11-sibling-and-second-node` and `u11-rebuild-without-iso` steps; all 16 Light/Dark screenshots refreshed in scratchpad `v02/u11/`).
- `iSolver.app --engine hu_postflop_stub --e2e`: **0 failures**.
- `iSolver.app --e2e` (real `hu_postflop` hybrid GPU engine): **0 failures** (including `e2e-u11-board-sym-conflict`: board-symmetry conflict disables `apply_to_class` and `Rebuild Without Isomorphism` auto-reapplies the lock).

## 7. Review and fix round (Claude, on `ui/int-v02`)

- **Opened during a solve:** when the solve stops, the window takes the node's current strategy if nothing was edited. If there were edits, a banner says Save would lock the strategy shown.
- **Rebuild Without Isomorphism** goes through Build's prompts (save the solve first, memory). The spot edit is undone when the build does not start. The conflict text says the solve restarts from iteration 0.
- **All-runouts locks** are kept whole when a "This card" lock is saved on one runout:
  - combos not in range there keep the all-runouts entry;
  - combos blocked by the dealt card take their suit twin's locked strategy.
  
  Save refuses an unlock that an all-runouts lock still holds.
- **The Workspace always hears about an apply**, even when the window was closed or reopened meanwhile. Node Locking cannot open while an apply is in flight.
- **Read-only cases:** the banner gives the real reason (opened file; reloaded parked solve; engine without locking). Node Locking is disabled on preflop spots.
- **Compare:** the adjusted preview recomputes the actor's EVs (Σ s·action_ev), so EV Diff shows the edit's cost. Compare Nodes forgets its Before snapshot on rebuild or when another solution opens.
- **Paste Strategy** refuses a strategy whose action tokens differ from the node's.
- **Slider % field:** accepts only a plain number, with an optional %.
- **Clear All Locks in Tree** asks first.
- **Save without changes** closes the window without re-applying.

Backlog added:
- Remember the mixing threshold across opens, in settings (review B nit 4).
