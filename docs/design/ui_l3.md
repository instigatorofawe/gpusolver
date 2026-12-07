# L3: Postflop Tree Building and Calculations tab (results)

Branch `ui/l3-tree` (from main 530b5ba). Scope: the approved layout study's §3.3 Target, which means the tab
should feel familiar to Pio users without copying Pio's wording or artwork. The tab is described in gui.md §2.3
(revised in this package).

## What changed

| Scope item | As built |
|---|---|
| Three columns | Left **Tree building parameters** (scrolls), centre **Save current parameters** over the **Trees** list, right stop conditions / engine and tree / sparkline / log (`apps/isolver/ui/tree_tab.slint`). |
| Seat rows from the model | `TreeState.seats` (label, range field, stack field, 13×13 thumbnail) pushed by `TreeTabController::push_layout` from `SpotSetup::seat_count()` / `seat_label()`; the thumbnail and Edit… open the range sheet, Load ▾ / Save… as before. |
| Board, Starting Pot, Effective Stacks | Board text field + slots + select… (picker). Effective Stacks (new field `stack.eff`, the smaller stack; it sets every seat's stack). If the seats' stacks differ, its caption says so and the per-seat fields are under More. |
| Clear all | Empties every bet / raise / donk box, one undo step "Clear Bet Sizes" (`SpotSetup::clear_sizes`). |
| Change only betting structure when loading | "Load only the betting structure from configurations" (`ui.tree_only`): a Trees row or a Pio text then replaces the tree only (`SpotSetup::with_tree_of`, `import_pio_config(…, tree_only)`), undo label "Load Betting Structure". |
| Syntax help link | **Setting betsizes** opens a help sheet in our own words (`tree/tree_dialogs.slint` HelpSheet). |
| Street boxes | `TreeState.size-rows`: one row of boxes per seat, built from streets × seats, IP's row on top. Each box has Bet sizes / Donk sizes (OOP's turn and river) / Raise sizes, Add allin, and Don't 3-bet in IP's boxes (per-entry flags `opt.add_allin.<street>.<seat>`, `opt.dont_3bet.<street>`, written in the engine's canonical override form). Between the rows: **Copy from IP to OOP** and **Copy from OOP to IP**. Boxes of streets before the board's street are greyed. |
| Options in the documented order | Preview Tree (disabled, U9) · All-in threshold % of the starting stack · Add allin only below % of the pot · Minimum bet (chips) · two "After an earlier raise, bet / raise only [formula]" rows with checkboxes · "Merge sizes closer than [N] %" (stored /100) + **how does it work?** sheet · **Betting cap** group · **Force flop actions** · **Extra lines** row. |
| Betting cap | Checkbox + Flop / Turn / River bets fields (new kind `kBets`; N bets = `raise_cap` N − 1, empty = unlimited, all empty = `null`) + NL / LHE radios (`cap_mode nl / limit`; the engine supports limit, so LHE is enabled). Off writes `null` and keeps the texts greyed; on restores them (default 3/3/3). |
| Force flop | Two checkboxes, mutually exclusive (`opt.force_flop.oop_bet`, `opt.force_flop.oop_check_ip_bet`), greyed when the tree starts after the flop. |
| Extra lines | "No extra lines" / "N added, M removed[, K other edits]" from E8's `tree.edits`; **Edit…** disabled with a tooltip (no tree editor until U9). |
| More (iSolver) | Collapsed: Big blind, Rake %, Rake cap, Add all-in SPR, Force all-in SPR, each seat's stack. |
| Button row + exploitability | Build tree / Estimate tree size / Go / Stop / Calculate Results, the job-state strip (Empty … Done, fix round), the job's state sentence, and a Title-size line "Exploitable for 0.251 % of the pot per hand" with iteration, time and stop reason. Calculate Results = `nav.refresh` (enabled by `ws.can("nav.refresh")`); Estimate tree size = the EstimateSheet from the live estimate. |
| Trees list | "Save current parameters" sheet (name with `/` subfolders, asks before replacing) → `Library/Trees/<name>.ispot` (solutions and view state stripped). The list: **Templates** folder (built-in setups + bundled spot templates), then the library's Trees folder recursively (`.ispot`, and `.txt` Pio tree configurations through the importer). A click loads in one undo step. Replaces the Template combo + Use. |
| Right column | Stop conditions: "Stop at [N] % of the pot exploitability" (checkbox + field, chips under it), "Stop after [N] seconds" (new field `calc.max_seconds` → the document's `targets.max_seconds`), Max iterations. Engine and tree: Backend, Threads, Profile (new choice `calc.perf`), Suit isomorphism, the live estimate (incl. GPU buffer / GPU memory and backend rows). Sparkline, "Run details" (collapsed stats), Log with Clear log / Copy (`LogPane`, the window's log model). |
| Removed | Pio syntax ▾ and Same sizes for both (engine syntax still read when typed; `same_sizes_` defaults off). |
| No two-seat / 13×13 constants in the layout | Seats, rows, boxes and their field indices come from the C++ models; the only two-seat UI detail is the Swap link (shown when there are two seats) and the copy buttons between the first two rows. |
| Tokens | `tree_tab.slint`, `tree/tree_widgets.slint`, `tree/tree_state.slint`, new `tree/tree_dialogs.slint`: no colour, font or px literals (lint baseline entries removed: tree_tab 1/2/113 → 0, tree_widgets 3/2/9 → 0, tree_state 12 → 0). `ThemeSync {}` in TreeTab. Gate geometry moved out of `/ 1px` expressions into `TreeState.control-probes` / `field-probes`, written by `TreeProbeSlot` in each control. |

Commits (no trailers): `7211387` app core (model, fields, toggles, Trees folder; unit tests), `01fde1b` tokens
(Status.warning, ThemeSync re-apply), `669923d` the tab, `f5c2d33` gate, `1a202cd` wider option fields,
`b217d3c` gate More step, and the docs commit.

## Deviations from the spec and why

1. **Log in the tab without touching L1's files.** `TreeState.log-lines` is set to the window's own log model
   (`window.get_log_lines()`), its scroll tick mirrored each tick, Clear / Copy routed to the window's
   callbacks. The window's bottom log pane still exists (L1 merge note 1).
2. **ThemeSync re-applies once after start** (`tokens/theme.slint`, a 1 ms one-shot Timer). DocumentWindow's
   own `init` forces `Palette` dark and runs after its children's, so the std widgets of the light tab were
   drawn in the dark scheme. After L1 replaces that init with ThemeSync the extra apply is a no-op.
3. **New token `Status.warning`** (amber in dark, new primitive `amber-700 #8A6100` in light, 4.9:1 on the
   light base) for the amber underline and warning text; additive, outside my files (ux_tokens.md row needed).
4. **Boxes of streets not in the tree are greyed** (flop boxes on a turn spot). The U3 gate step that typed into
   the flop OOP box after the board became a turn now types into the turn OOP box.
5. **Help as in-window sheets** (Setting betsizes, how does it work?, Estimate tree size), like the S2 overlays,
   rather than popovers anchored to the link: they behave the same on every OS and the gate can drive them.
6. **Clear all** clears the size boxes only (ranges, board, pot and options stay); my reading of the control.
7. **Copy to clipboard / Paste / Copy JSON** sit as links under the range rows (Copy to clipboard = Tree ▸ Copy
   Config, the Pio text). The S2 "Copy Pio" name is gone.
8. **Run details** (the S2 stats block) is collapsed under the sparkline, so the log gets the height.
9. **Trees list folders are always expanded** (no collapse), and the selected row is only marked until the
   setup changes again.
10. **Tree ▸ Templates** menu stays (gate.cpp's S3 step uses `tree.template:N`); its unused TreeState plumbing
    (templates, template-index, template-apply) was removed in the fix round.

## Tests (macOS, build/l3, Apple M4 Pro)

- Build: no new warnings (only the pre-existing `ld: warning: ignoring duplicate libraries: '-lSystem'`).
- `ctest` (full): 28 of 29 passed and `gpusolver_schema_validate` skipped as on main (no jsonschema module).
- `ctest -R "gpusolver_app|isolver"`: 17/17 passed; `gpusolver_app_tests` 145/145 (new: `app_tree_setup_l3_fields`,
  `app_tree_setup_l3_box_flags`, `app_tree_setup_l3_clear_and_tree_of`, `app_tree_tab_l3_toggles`,
  `app_tree_tab_l3_trees_folder`).
- Token lint: passes; baseline updated with `--update-baseline` (only decreases, 13 entries removed).
- `iSolver --engine hu_postflop_stub --gate <dir>`: 0 failures. New steps: `l3-help`, `l3-box-flags`,
  `l3-cap` (bets → raise_cap mapping, LHE, off), `l3-force-flop` (exclusivity), `l3-more`, `l3-config-save`,
  `l3-copy-sizes`, `l3-tree-only`, `l3-estimate-sheet`, `l3-max-seconds`, `l3-calc-results`, `l3-finished`;
  `u3-template` now loads from the Trees list's Templates folder. All U3 steps updated to the new probes.
- `iSolver --e2e <dir>`: 0 failures (Build / Go / Stop through the control probes; gate_perf likewise).
- Linux arm64 (Docker, CI form): not run here; for the reviewer.

## Screenshots (scratchpad only, not committed)

`/private/tmp/claude-501/s/590796259784/scratchpad/claude_l3/shots/`: `l3_tree_{empty,built,solving,finished}_{light,dark}.png`,
`l3_options.png` (options and betting cap, LHE on), `l3_more.png` (More (iSolver) open), `l3_estimate.png`
(Estimate tree size sheet). The gate writes the same files (`<gate dir>/l3_*.png`).

## Where preflop / PLO plug in

- **Seats**: `SpotSetup::seat_count()` / `seat_label()` feed `TreeState.seats`; the range field and stack field
  of each seat are field indices, so a multiway setup adds `range.<seat>` / `stack.<seat>` ids and rows appear.
- **Streets and boxes**: `push_layout` builds boxes from `SpotSetup::streets()` (ids, titles) × seats, titles
  them with `seat_role()`, and asks `has_donk()` / `has_dont_3bet()` which controls a box has (a box's
  `donk-field` / `dont3-id` are optional, −1 / ""); the copy buttons are named from the seat roles. A preflop
  setup answers with its own streets and seats.
- **Two-seat / three-street constants still in the app core** (the HU engine's; each is where a multiway or
  preflop setup plugs in): `SpotSetup::seat_count()` returns 2 and `seat_key()` maps 0 / 1 to the `oop` / `ip`
  field ids; `streets()` is flop / turn / river; `has_donk` is OOP on turn and river, `has_dont_3bet` the last
  seat; `set_flag` / `write_add_allin` / `add_allin_boxes` loop over 3 streets × 2 seats; `push_previews`
  keeps two preview feeds (`oop_grid_`, `ip_grid_`); the setup field table (`setup_fields()`) has one id per
  seat and street.
- **Range thumbnail**: the seat's `grid` is a `RangeGridData`; a PLO tab supplies another preview component in
  the same slot (the 13×13 is not assumed by the row layout, only by today's feed).
- **Trees list**: `TreeTabModel::tree_configs` lists `.ispot` / `.txt`; another game's spot files list the same way.

## Open issues

- **Edit… (extra lines) and Preview Tree** are disabled until the tree editor (U9).
- The window chrome (tab strip, toolbar, status bar) and the **LogPane** are still the legacy dark style in the
  light theme (L1's files), and the range sheet / board picker / Ranges overlays (`tree_overlays.slint`, L4)
  still draw dark panels.
- `SpotSetup` field ids are still `oop` / `ip`; multiway needs per-seat ids in the app core (the UI is ready).
- Probes of controls inside a closed `if` keep their last rectangle (the gate opens them before use).
- **Component gallery pages** for the new tab widgets (SizeBoxView, the sheets, TreeRadio) with light / dark
  snapshots (layout.md §5 acceptance) are not done: `gallery.slint` is still on the legacy dark `Theme` with a
  forced dark Palette and no theme switch, and SizeBoxView / TreeRadio are private to `tree_tab.slint` and
  bound to the TreeState global. It needs the gallery's token migration first (shared by every L package).
  The gate's `l3_*` light / dark screenshots show the widgets in place meanwhile.

## Merge notes for L1

1. **Bottom log pane**: the tree tab now shows the log in its right column. In `document_window.slint` hide the
   window's `LogPane` on tab 0 (e.g. `visible: show-log && tab == 1 && !show-dock`) or remove it; the gate's
   `u3-layout` step toggles `solver.show_log` for room and can go once the pane is gone on tab 0.
2. **Theme**: replace `init => { Palette.color-scheme = ColorScheme.dark; }` with `ThemeSync {}`; the tree tab
   has its own ThemeSync, the two are idempotent.
3. **`tree-probe`** (`out property <[float]> tree-probe: tree.probe`) now carries the overlays only (33 values:
   sheet 0–15, picker 16–23, Ranges list 24–28, range name 29–32). Tab controls are read with
   `tree_probe_rect(window->global<TreeState>(), tree_slot::k…)` (`apps/isolver/tree_tab.hpp`); gate_e2e and
   gate_perf already use it.
4. **Toolbar Build / Go / Stop** duplicate the tab's row; when L1 removes the toolbar the gates are unaffected.
5. **Tab name**: the strip should read "Postflop Tree Building and Calculations" (gui.md §2.1 row, L1's).
6. TreeTab's in-properties `spot-name`, `board-text`, `spot-rows`, `ranges-text`, `sizes-text` are no longer
   shown; they can be dropped from the window when convenient (kept so this branch leaves L1's file alone).
7. `log_pane.slint` token migration makes the tab's log follow the light theme.
8. **ThemeSync clean-up after merge**: once DocumentWindow has its own `ThemeSync {}` (note 2), remove the
   one-shot Timer from `ThemeSync` in `tokens/theme.slint` and the `ThemeSync {}` inside TreeTab (one per
   window, ux_tokens.md §2.2).
9. **LogPane title**: the tab's log uses `LogPane { title: ""; }`, which still draws an empty title row
   (`tree_tab.slint`, the Log group). If L1 makes the title optional (no row when empty), nothing else is
   needed here; otherwise hide the row in `log_pane.slint`.
10. Small edits outside L1's files that touch shared shell code: `apps/isolver/app.cpp` (`App::reload_library`
    rescans every window's Trees list) and `apps/isolver/main.cpp` (`set_tree_probes_enabled` for --gate,
    --e2e and --perf). The overlay probes (`tree-probe` in `document_window.slint`) are unchanged and still
    always on.

## Edits needed elsewhere

- `docs/design/ux_tokens.md`: add `amber-700 #8A6100` to the primitives row and a `Status.warning` row
  (amber / amber-700), and note ThemeSync's one-shot re-apply (and its removal, merge note 8). Fix round:
  `Surface.scrim` and `Surface.shadow` (both `n1000` at `Opacity.overlay`; the in-window sheets' dimming and
  drop shadow) and `Opacity.inactive 0.6` (new primitive `inactive`; a group that does not apply, such as a
  street box before the board's street).
- `docs/design/gui.md` §2.1 (tab name) and §2.14 deviation register: help as in-window sheets, LHE enabled,
  greyed boxes for streets not in the tree, Clear all = size boxes, Trees list instead of the Template combo.
- README / PLAN: U3's "Template + Use" and "Pio syntax / Same sizes" mentions, if any, are superseded.

## Fix round (after the adversarial review)

Each review finding, checked against the code first:

| Finding | Result |
|---|---|
| M1 Add allin limit turns every box on | Fixed (`11d3ed6`). `apply("opt.add_allin_max_pot")` reads every box's effective value first and writes them back canonically around the global object (`write_add_allin`, shared with `set_flag`); clearing the limit drops the object again when no box is on. Test: all boxes off, type a limit, all still off; clear it, the global is null. |
| m1 Stop-condition checkbox stays checked on 0 | Fixed (`5153969`, gate `ac2a8f2`). `end_edit` turns an option off when the field just committed leaves nothing on in the document ("" or 0). Not on each keystroke: clearing a field to retype would otherwise disable it under the cursor. |
| m2 SPR readout | Fixed (`857ca61`): "SPR 17.7" after Effective Stacks. |
| m3 Job-state chips | Restored (`857ca61`): `JobStateStrip` (tokens) over the state sentence. |
| m4 Pio wording in size tooltips | Fixed (`705b979`): "Sizes: 33 = 33% of the pot, 20c = 20 chips, …", no design-document reference. |
| m5 Seat / street constants in the C++ glue | Fixed in the controller (`b2ad941`): `SpotSetup::streets()`, `seat_role()`, `seat_key()`, `has_donk()`, `has_dont_3bet()`; box titles and copy labels from them. The app core's own two-seat / three-street constants are listed under "Where preflop / PLO plug in". |
| m6 ThemeSync Timer in a shared component | Kept (needed until L1's window uses ThemeSync); merge note 8 tracks the clean-up. |
| m7 Primitive colours in the dialogs | Fixed (`8f4c5fd`): `Surface.scrim`, `Surface.shadow`. |
| m8 Dead TreeState API | Fixed for the UI plumbing (`9af1ca8`): templates / template-index / template-apply, same-sizes, syntax, add-allin, dont-3bet, oop-label / ip-label, oop-grid / ip-grid removed (the gate reads `seats[0].grid`; each preview is computed once). Kept in the model: the `opt.raise_cap.*` and `opt.merging` fields (rows of the setup field table; removing them renumbers every later index the .slint binds), and the `opt.add_allin` / `opt.dont_3bet` / `ui.same_sizes` toggles and `tree.syntax` choice (app-core API with unit tests, harmless). |
| m9 Save / load not symmetric | Fixed (`de347ce`): a whole load restores the targets and engine block the file has (same undo step); a file without them keeps the current ones; the save sheet's caption says what is saved. |
| m10 Trees list not refreshed | Fixed (`c5f1a0e`): rescanned whenever the tab is shown and on `App::reload_library` (every window); the marked row is cleared only when the rows move. Gate step `l3-trees-rescan`. |
| m11 Gate probes in normal use | Fixed (`5ee91bb`, `d377816`): `TreeState.probes-on`, set by main for --gate / --e2e / --perf; off, a probe neither tracks its geometry nor writes the model. |
| m12 Gallery pages, side-by-side image | Side-by-side made (scratchpad, below). Gallery pages not done (open issue: the gallery needs its token migration first). |
| n1 Misplaced comment | Fixed (`8b8e237`). |
| n2 Merging label | Fixed (`857ca61`): "Merge sizes closer than [N] %". |
| n3 Ad-hoc opacity | Fixed (`8f4c5fd`): `Opacity.inactive`. |
| n4 Empty LogPane title row | Merge note 9 (L1's file). |
| n5 Sheets ignore Escape | Fixed (`8f4c5fd`): Escape closes the Estimate, Save current parameters and help sheets; `l3-help` now closes with Escape. |
| n6 Magic field indices | Fixed (`fe8c1af`): each fixed index in `tree_tab.slint` carries `// field: <id>`; `app_tree_tab_l3_slint_field_indices` checks them against `setup_fields()`. |

Also: the gate's built light screenshot is taken after the theme switch settles (`abc2721`; the std checkboxes
were caught mid-animation and looked disabled).

Tests after the fix round:

- macOS (build/l3): build without new warnings; `ctest` full 28 of 29 passed, `gpusolver_schema_validate`
  skipped as on main; `ctest -R "gpusolver_app|isolver"` 17/17 (`gpusolver_app_tests` 147/147); token lint
  OK (baseline unchanged); stub `--gate` 0 failures (110 PASS, 59 s, load 1.4); `--e2e` 0 failures (14
  PASS); `--smoke` PASS.
- Linux arm64 (Docker gpusolver-gui:24.04, CI form, container build -j4): build OK in 306 s (only cargo's
  "unused field description" warning); `ctest -R "gpusolver_app|isolver"` 17/17; smoke PASS; stub gate 0
  failures (108 PASS, 53 s, `l3-trees-rescan` and the Escape `l3-help` included); e2e 0 failures (14 PASS).

Screenshots: `/private/tmp/claude-501/s/590796259784/scratchpad/claude_l3/fix_shots/`
(`l3_tree_{empty,built,solving,finished}_{light,dark}.png`, `l3_options.png`, `l3_more.png`, `l3_estimate.png`)
and the side-by-side `l3_sidebyside_boxes.png` (the street boxes region of the source documentation next to
ours), for the PR only, never committed.
