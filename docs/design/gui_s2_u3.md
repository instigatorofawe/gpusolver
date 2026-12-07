# S2 U3: Tab 1, "Tree building & calculation" (results)

Package s2/u3 of the iSolver Slint GUI. Scope: gui.md §2.3 (Tab 1), §2.4 (range editor, v0.1 scope), the
U3 row of §6.2, §2.12-§2.14 where they touch Tab 1, R3.1-R3.5 and Appendix F. The Swift reference never had
S2, so gui.md is the spec. Branch `s2/u3`.

## 1. What was built

The S1 placeholder of Tab 1 (a read-only spot summary) is replaced by the spot editor. The calculation
column stays and gains the Tree block and the calculation fields.

| Area (gui.md) | Built |
|---|---|
| Ranges (§2.3) | One text field per seat. Typing is parsed live by `gs::api::parse_range`. A valid text goes into the document at once, and one typing burst is one undo step ("Edit OOP Range"). An invalid text stays in the field, red, with the engine's message ("invalid range token 'KQx': …"). The document keeps its last valid range and Build is blocked. Each seat has a 13 x 13 preview grid; clicking it opens the sheet. The combo caption counts live combos, so board-blocked combos are excluded. The ⇄ Swap action is labelled "Swap". |
| Range editor sheet (§2.4, v0.1) | An in-window modal sheet with the editable `RangeGrid`: click / drag / ⌥ erase / ⇧ rectangle via `RangeStroke`, and keys 0-4 for the brush. The S1 `WeightBar` is bound to the brush. A text box syncs both ways (`format_range` / `parse_range`, exact round trip). Also: the combo caption, Invert, Clear, and Undo / Redo on the sheet's own stack (D29), with ⌘Z routed to the sheet while it is open. Cancel / OK: OK is one document undo step. |
| Ranges folder | **Load ▾** lists Library/Ranges as a tree (subfolders as headers) and loads into that seat. **Save…** writes a plain `.txt`; "/" makes subfolders; the proposed name is "BB QsJh2h". File ▸ Save Range As… (`file.save_range_as`, formerly owned by U3) opens Save… for the active seat. File ▸ Load Range ▸ *x* loads into the active seat, or into the sheet's text box when the sheet is open. |
| Board | A text field ("qs jh 2h" is normalized to QsJh2h; 3-5 cards set the street), board slots, and **Pick…**: a 4 x 13 `CardPicker` where click order fills the slots, plus a text field. |
| Pot, stacks, game | Pot (equal committed halves follow it), OOP and IP stacks, big blind, rake % and rake cap. Summaries in bb, plus the SPR. |
| Bet sizes | A grid of flop / turn / river x OOP bet / OOP raise / IP bet / IP raise / donk (turn, river). Each cell is validated by `gs::api::parse_sizes` in Pio or engine syntax (a selectable choice). A bad element is underlined with the engine's message. The tooltip shows the engine form and syntax help, and notes that Pio's `c` in a raise means chips over the call (§2.14 item 12). **Same for both** writes both seats; Copy OOP → IP and Copy IP → OOP. |
| Options | Add all-in (+ the max % pot), all-in threshold % stack, add / force all-in SPR, merging, raise cap per street, limit cap mode, don't 3-bet, force flop actions, min bet, one size after a raise (bet / raise). `check_spot` diagnostics with a JSON pointer are shown on their field; the others are listed under the options. |
| Templates | A Template combo + **Use**. Built-in setups (SRP BB vs BTN, SRP BB vs CO, 3-bet pot SB vs BTN; 100bb, 10 chips = 1 bb) keep the current board and rake. Spot files (bundled examples, Library/Trees) replace the whole setup. Each is one undo step. |
| Config | **Copy JSON** puts the spot's gs.spot/1 JSON, pretty-printed, on the clipboard. **Copy Pio** is Tree ▸ Copy Config. **Paste** accepts a gs.spot/1 or gs.spotdoc/1 JSON, or Pio's tree configuration text, in one undo step. Tree ▸ Paste Config now goes through the same path. |
| Tree block (estimate) | `gs::api::estimate` runs on a worker thread (`EstimateWorker`), debounced 150 ms, latest wins, on every document or engine-option change. It shows decisions and boards per street, the fp32 arena, the available RAM and the GPU buffer check (hybrid). The block turns red above Settings ▸ Solver ▸ memory warning (default 70%) or over the GPU buffer. The stub engine ids are estimated as `hu_postflop`. |
| Calculation | Threads (empty = auto), accuracy % pot (with "= X chips"), max iterations: the .ispot's engine block / targets. Also the backend (Hybrid / CPU = Solver ▸ Backend) and suit isomorphism. The isomorphism is chosen at Build, so a change after Build marks the tree stale. A threads change while a job exists goes to `set_performance`. |
| Build / Go / Stop (C8, D34) | The JobModel state machine, shown as a strip (Empty, Building, Ready, Running, Stopping, Done) with a sentence on what comes next. Build is disabled, and refused from the menu with the reason, while any field holds an invalid text. The stats block, log pane and sparkline are as in S1. The stale bar appears after a setup edit, as in S1. |
| Undo | Every edit is an undoable document step with its label (Edit Pot, Swap Ranges, Use Template, Paste Config, Load Range, …). External changes (Undo, Paste, templates, Revert) reach the fields without overwriting a draft in another field. |

## 2. Files

App core (toolkit-free, unit-tested; std + gs::api; nlohmann only in .cpp):

- `src/app/spot_setup.{hpp,cpp}`: the field table (37 text fields; the index is the Slint `fields[]`
  index), the field ↔ gs.spot/1 mapping, validation, flags and choices, swap, copy sizes, and
  `check_spot` pointer → field.
- `src/app/tree_tab_model.{hpp,cpp}`: `TreeTabModel` over a `Workspace`. It holds drafts and revisions, coalesced
  undo, sync, the calculation fields, Load / Save range, templates, config text, the board picker, the
  sheet and the estimate.
- `src/app/range_sheet.{hpp,cpp}`: `RangeSheet` (the §2.4 v0.1 editor with its own `UndoStack`).
- `src/app/spot_estimate.{hpp,cpp}`: `present_estimate`, `EstimateWorker` and `estimate_engine_id`.
- `src/app/spot_templates.{hpp,cpp}`: built-in setups and file templates.
- `tests/app/test_app_tree_setup.cpp` (11 tests) and `tests/app/test_app_tree_tab.cpp` (10 tests).

Shell:

- `apps/isolver/tree_tab.{hpp,cpp}`: `TreeTabController`. It binds the `TreeState` global to the model
  and holds the feeds (RangeGridFeed x3, BoardFeed, CardPickerFeed). It gets first refusal on window commands.
- `apps/isolver/gate_tree.{hpp,cpp}`: the U3 gate checks (§5).
- `apps/isolver/ui/tree/tree_state.slint`: the per-window `TreeState` global and its structs.
- `apps/isolver/ui/tree/tree_widgets.slint`: `SetupField`, `FlagBox`, `ChoiceBox`, `LinkButton`.
- `apps/isolver/ui/tree/tree_overlays.slint`: the range sheet, board picker, Load ▾ list and Save… name.
  These are in-window overlays, not native popups, so they behave the same on every OS and the gate can click them.
- `apps/isolver/ui/tree_tab.slint`: rewritten. It keeps every S1 property (spot-rows, ranges-text and
  sizes-text are still accepted but no longer drawn) and adds `probe` and `focus-tab()`.

Hooks in shared files (additive):

- `apps/isolver/document.{hpp,cpp}`: the `tree_` member and `tree_tab()` accessor. It is constructed after
  `bind_window()`, gets first refusal in `command()`, is refreshed at the end of `command()`, ticked in
  `tick()`, gets `apply_settings()`, and is detached in `close_confirmed()`. A `Host::changed` callback
  refreshes the title, menus and job view after edits made in the tab.
- `apps/isolver/document.cpp` `~Document()`: the window component is released from the event loop's queue
  (`slint::invoke_from_event_loop([w = window_] {})`) instead of in the destructor; see §6.
- `apps/isolver/ui/document_window.slint`: `out property tree-probe` and `public function focus-tree-tab()`.
- `apps/isolver/ui/app.slint`: exports `TreeState` and its structs.
- `apps/isolver/shell_catalog.cpp`: removed `Owner{"file.save_range_as", "U3"}`. It shares a line with the
  first U4a entry; the integrator should keep U4a's entries.
- `apps/isolver/gate.cpp`: one call, `add_tree_tab_gate_steps(...)`, at the end of `build_steps()`.
- `src/app/workspace.hpp`: `build_options()`, public, which returns the private `engine_options()`.
- `cmake/GpusolverGui.cmake`: one line each in the gpusolver_app, gpusolver_app_tests and isolver_gui
  source lists.

Added by the review fixes (§8):
- `apps/isolver/document.cpp`: `Document::menu_state` ends with `if (tree_) tree_->menu_state(id, m);` (the
  range sheet's Edit ▸ Undo / Redo while it is open), and the TreeTabController's Host gets a sixth member,
  `[this] { refresh_menus(); }`.
- `src/app/undo.hpp`: `UndoStack::drop_redo()` (additive).
- `src/app/library.{hpp,cpp}`: `range_file_path(root, relative)`, split out of `save_range_file` (same
  behaviour), so Save… can ask before replacing a file.

## 3. Design decisions

- **Live commit with coalesced undo.** A valid keystroke writes the document immediately, so Build, Copy
  Config and the estimate always see what is on screen. If the same field is still being edited and the
  undo stack has not moved (and is not at its saved state), the previous step is taken back and the whole
  burst is recorded again. So one burst = one step. The burst ends on Return, focus loss, any other action
  or Undo.
- **Invalid drafts survive.** `sync()` only rewrites a field whose document value changed, so an invalid OOP
  range stays on screen through an unrelated edit or undo, and Build stays blocked until it is fixed.
- **Field ↔ widget text.** C++ pushes a text into a LineEdit only by moving the row's `rev`, never while
  the user types, so the cursor does not jump. Normalization ("qs jh 2h" → "QsJh2h") happens when focus
  leaves the field.
- **Estimate off the UI thread.** `gs::api::estimate` takes tens of milliseconds on big trees. It runs on a
  QueryWorker; older answers are dropped.
- **Overlays instead of native popups.** On macOS, ContextMenuArea and native menus cannot be driven by the
  gate and differ per OS. The sheet, picker, Load ▾ and Save… are drawn in the window.
- **Config text = the spot as written.** It is not `check_spot`'s normalized JSON, which turns Pio sizes into
  engine syntax and would switch the setup's syntax when pasted back.

## 4. Deviations and notes for gui.md / gui_contracts.md (the docs package owns them)

1. The range caption counts **live** combos ("412.0 combos (31.1%)" of the combos the board leaves), as
   S1's `range_caption`, not "% of 1,326".
2. The error underline covers the whole field. The span of the bad token (`FieldCheck::error_pos/len`) is
   computed but Slint has no text metrics to underline just the token. The message names the token instead.
3. The Template chooser is a combo plus **Use** (not apply-on-select), because a template replaces the setup.
4. Built-in setups keep the board and rake. File templates replace everything.
5. Config: Copy JSON / Copy Pio / Paste (JSON or Pio text). Tree ▸ Paste Config also accepts JSON now.
6. No time-to-target line: `spot::estimate` leaves `est_ms_per_iteration` at 0. `present_estimate` shows
   "est. time" as soon as the engine reports it (src/spot change, not made here).
7. gui_contracts.md should list the new `TreeState` global (ui/tree/tree_state.slint), `DocumentWindow.tree-probe`
   and `focus-tree-tab()`, and `TreeTab.probe` / `focus-tab()`.
8. ~~The bundled example spots have `game.bb: 2` with 975 stacks (487bb), while their names say 100bb.~~
   Resolved on `gem/s2-leftovers`: the bundled example spots (and fallback/stub/e2e 100bb copies) now use
   `game.bb: 10`, matching the built-in setups (975 = 97.5bb).

## 5. Gate checks (real input path)

These are appended to the S1 gate. They open their own copy of S3_QsJh2h.ispot (docs/u3_tree.ispot in the gate
directory) and use the gate's own library folder (<gate>/library). Clicks and drags go to the probed
geometry; keys go into the focused LineEdit / TextEdit; shortcuts go through the window's key path.

| Check | What it drives |
|---|---|
| u3-document | recorded (FAIL) only if the U3 window is gone before the end, so the remaining u3 checks cannot vanish silently |
| u3-sheet-key | on the freshly opened copy (document undo stack empty): Edit…, Invert; Edit ▸ reads "Undo Invert" (enabled); ⌘Z / Ctrl+Z undoes it in the sheet, ⇧⌘Z / Ctrl+Y redoes it; the document's stack is untouched |
| u3-sheet-key-closed | the sheet's Cancel: Edit ▸ Undo is the document's again ("Undo", disabled) |
| u3-tab | 13 probed controls on screen; 37 fields; screenshot |
| u3-range-invalid | type `AA,KQx`: the field turns red with the engine message, the document is unchanged, Build is disabled and the menu Build is refused |
| u3-range-field | Backspace, type `KQs`, Return: document `AA,KQs`, summary = preview caption, Build enabled, window Edited |
| u3-undo | ⌘Z / Ctrl+Z after focus leaves: "Undo Edit OOP Range" undoes the whole burst; the field follows; ⌘⇧Z redoes |
| u3-board-field | type `td 9d 4c` + Return: board Td9d4c, slots redrawn |
| u3-board-picker | Pick…: click 3 cards off and 4 on, then OK: AhKh7s2c, street turn |
| u3-sizes | `33, 75` goes to both seats (Same for both); tooltip shows the engine form; `, zz` turns the field red and the document keeps the old value |
| u3-sheet-invert-undo | Edit…: Invert, then the sheet's Undo |
| u3-sheet-paint | drag QQ → 99 on the sheet grid: one stroke, one undo step; the text box follows |
| u3-sheet-ok | OK: the document's range = the sheet's, one step "Undo Edit OOP Range" |
| u3-save-range | Save…: type `gate/u3 oop`, Save: Library/Ranges/gate/u3 oop.txt |
| u3-save-exists | Save… again with the same name: kept open, "“u3 oop” exists already: Replace overwrites it", the button reads Replace; a second click replaces the file |
| u3-load-range | Load ▾: click `u3 pairs` in the folder list: OOP range 22+ |
| u3-template | choose "3-bet pot SB vs BTN" + Use: seats SB/BTN, pot 230, board kept; ⌘Z undoes |
| u3-config | Copy JSON, type pot 60, Paste: pot 55 again |
| u3-swap | Swap twice: the ranges exchange and come back |
| u3-estimate | the Tree block fills (rows: decisions, boards, memory, available, GPU buffer) |
| u3-calc-fields | type Max iterations 1000000 and Accuracy 0: the next Go's targets |
| u3-build / u3-go / u3-stop | click Build Tree → Ready, Go → Running, Stop → Stopped; the state strip follows |
| u3-stale | type pot 60 after the build: the stale bar shows and Go waits for Rebuild |

The template combo's popup is not opened by the gate. It sets `TreeState.template-index`, as a pick in
the popup does, and clicks **Use**.

## 6. Results

See the StructuredOutput of this package for the exact test results per platform. Screenshots (macOS and
Linux Xvfb) are in the scratchpad (`s2/u3/`).

**A crash found on Linux and fixed: a window closing in a timer pass.** The Linux gate sometimes crashed
(SIGSEGV, no usable stack) right after the S1 step close-guard-save. With the U3 steps the gate now goes on
after that window closes. Under gdb, the link register pointed into `slint_callback_call`, called from
`LogPane_root_1::update_timers`' timer lambda in `TimerList::activate_expired`.

The cause is in Slint 1.19.1:
- `activate_expired` first collects every expired timer and then calls them in order.
- If a callback earlier in the pass removes a later timer, `remove_timer` only marks it `removed` and keeps
  its callback, so that timer still runs.
- `App::document_closed` destroys the closed Document in a `single_shot(0ms)` timer. When the closing
  window's log pane scroll timer (30 ms, armed by the "saved" log line) expired in the same pass, it ran on
  the freed component.

The fix (document.cpp, additive): `~Document()` hands its `ComponentHandle` to
`slint::invoke_from_event_loop`. The component outlives the timer pass and goes from the event queue.

Verified on main (4/4 clean under gdb, but main's gate ends at that step) and on this branch (see the
StructuredOutput). This also affects a user who closes a window right after a log line: it is S1 code, so
the integrator may prefer the fix in `App::document_closed` (post the `closing_.clear()` with
`invoke_from_event_loop` instead of a timer), and a Slint bug report.

## 7. Open issues

- The File ▸ Load Range menu list (`App::ranges()`) is only reloaded at start and on a library change.
  After Save… the new file is in Load ▾ (read live) but not in the menu until restart. A public
  `App::reload_library()` hook (app.hpp) is needed; it is not in U3's shared-file list.
- `spot::estimate` should fill `est_ms_per_iteration` (src/spot) for the time-to-target line.
- `Document::load_range()` (the S1 clipboard placeholder) is now unused: Tab 1 handles `file.range:N` first.
- v0.2 parts of §2.4 (library tree in the sheet, suit sub-grid, From-To slider, paste importer) and the
  ⇧⌘N template chooser window are not in v0.1.

## 8. Review fixes

Each finding of the package review was reproduced, then fixed with a test.

1. **Paste Config dropped the Pio importer's diagnostics** (major; S1 logged them). `TreeTabModel::paste_config`
   takes a `std::vector<std::string>* log` and fills it with every importer diagnostic, on success and on
   failure; the controller writes each one to the log pane as `[Paste Config] <message>`, as S1 did. Test
   `app_tree_tab_paste_config_reports_every_note` (pastes export_pio_config text plus `set_bogus_option 12`
   and `#Foo#Bar`).
2. **⌘Z did not reach the range sheet when the document had nothing to undo**, and Edit ▸ showed the
   document's step while the sheet was open (major). The menu bar fires shortcuts only for enabled items,
   and `Document::command` drops disabled ones, so the sheet branch was never reached. Now
   `TreeTabController::menu_state(id, m)` (asked last by `Document::menu_state`) makes Edit ▸ Undo / Redo
   the sheet's while it is open (enabled and titled from its own stack, "Undo Invert"), and `push_sheet`
   refreshes the menus whenever the sheet's undo state changes, opens or closes. New gate check
   `u3-sheet-key` on a document with an empty stack; it fails without the hook (verified: "Edit ▸ 'Undo'
   (disabled); ⌘Z/Ctrl+Z did NOT undo it") and passes with it.
3. **A typing burst back to its starting value left a stale Redo** (minor). When the coalesced re-apply
   changes nothing, `commit_doc` now drops the redo side (`UndoStack::drop_redo()`, which also forgets a saved
   state that was only on the redo side). Test `app_tree_tab_typing_back_to_the_start_leaves_no_step`.
4. **Threads / Max iterations had no upper bound** (minor; out-of-range float -> int casts are UB and differ
   between arm64 and x86-64). `number_check` refuses threads above `kMaxThreads` (1024) and iterations above
   `kMaxIterations` (4294967295, Targets' uint32) with a red field message. Test
   `app_tree_tab_calc_fields_are_bounded`.
5. **OK on the sheet with an empty result closed the sheet and lost the edits** (minor). `close_sheet(true)`
   now validates the result with the range field's check first; on an error ("empty range") the sheet
   stays open, returns false with the reason, and the sheet shows "OK: empty range" in red until the range is
   edited again (`sheet_error()`). Test `app_tree_tab_sheet_ok_refuses_an_empty_range`.
6. **Save… overwrote an existing range silently** (minor). `save_range(..., replace, &exists)` refuses an
   existing file unless `replace`; the Save… overlay then says "“name” exists already: Replace overwrites it"
   and its button reads **Replace**; a second Save with the same name replaces the file, editing the name
   goes back to Save. Test `app_tree_tab_save_range_asks_before_replacing`; gate check `u3-save-exists`.
7. **The Copy JSON tooltip said "normalized"** (minor): now "Copy the setup as gs.spot/1 JSON (as written:
   Pio-syntax sizes kept)", matching §3.
8. **Gate steps after u3-open returned silently when the window was gone** (minor). `alive()` records a
   single FAIL, `u3-document`, the first time the U3 window is missing.

Results after the fixes:
- macOS arm64: default preset `ctest --preset macos` 22/22 (schema_validate skipped, as before); GUI build
  `ctest --test-dir build/gui` 25/25 (schema_validate skipped), gpusolver_app_tests 111/111 (5 new); gate exit
  0, "0 failure(s)", 74 PASS lines (3 new: u3-sheet-key, u3-sheet-key-closed, u3-save-exists); smoke
  SMOKE PASS, exit 0. No iSolver process left; ~/Documents/iSolver not created.
- Linux arm64 (Docker gpusolver-gui:24.04, worktree mounted read-only, Release build in the container,
  xvfb-run): ctest 25/25 (schema_validate skipped); gate exit 0, "0 failure(s)", including u3-sheet-key,
  u3-sheet-key-closed and u3-save-exists; smoke SMOKE PASS, exit 0. Container removed.
- Linux x86-64 box: not used; ssh still reports a changed host key (known_hosts left alone).
