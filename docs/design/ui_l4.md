# L4: dialogs and the end of the token migration (results)

Branch `ui/l4-dialogs`, from main dd7a410. Scope: ui_layout_plan.md §3.4 (range editor frame), §3.5 (card
pickers), §3.7 (Settings and the other dialogs) and §5 L4 (end of the token migration for every legacy file not
owned by L2). The screens follow the reference product's structure, placement, order and short labels; longer
sentences and help text are our own. Nothing of Pio's (name, logo, icons, card art, screenshots) is in the repo
or the app, except nominative "Pio" in the Save Solution brackets, the Shortcuts list's Pio column and the
existing "Pio form" node-id choice (open issue 1).

## What changed

| Scope item | As built |
|---|---|
| §3.4 Range editor frame | `tree/tree_overlays.slint` RangeSheet, in the wireframe's layout (gui.md §2.4 has the sketch): (1) pull-down menu buttons File / Copy / Paste / Preflop orders / Selection / View / Range Arithmetic, as an in-window dropdown (works the same on every OS, the gate drives it by pointer); (2) Select [All] [None] [More presets… U6] and Arithmetic [+] [−] [Max] [Min] (U6); (3) the RangeGrid in a column as wide as the square grid (the editing column takes the rest; fix round), with weight numbers (View ▸ Weights in Cells, on); (4) suit toggles (one row per card of a hand, U6), "Weight for selection" field with − / + (0.05 steps), slider, presets 0 / 25 / 50 / 75 / 100; (5) Save current range over the library's Ranges list (a click loads that file into the editor); (6) Preflop hand orders (U6 placeholder) and the hovered class's combo tiles, 2 × 2 and paged by four (pairs 6, suited 4, offsuit 12), read-only; (7) From clipboard and the top-X % row (U6); the range text; (8) combos and %, Invert, Swap with the other seat (U6), Undo, Redo, Cancel, OK. U6 controls are disabled with a tooltip saying what they will do (the app says "v0.2", never the package code). |
| App core for the frame | `RangeSheet::select_all()`, `combo_tiles(class)` (cards high first, weight, board-blocked) and `replace_text(text, label)` (a whole range from a file or the clipboard: one undo step, the box shows it formatted; an invalid text changes nothing and returns the parse error). `TreeTabModel::save_range` saves the editor's range while the editor is open on that seat (Save current range); the document changes only on OK. New TreeState: `sheet-tiles`, `sheet-tiles-title`, `sheet-hovered(class)`; actions `sheet.all`, `sheet.copy`, `sheet.paste`, `sheet.save`, `sheet.range:<row>`, `sheet.ranges_folder`. |
| Fix on the way | File ▸ Load Range into an open editor (and the editor's own list / From clipboard) used `set_text`, which never told the text box: the box kept the old text. All three use `replace_text` now. |
| §3.5 Card pickers | `components/card_picker.slint` keeps the 4 × 13 layout and its exact geometry (the gates compute card centres from it), now in tokens: suit column chips on `CardColors.face`, dead cards `CardColors.dead`, current `Accent.base`, focus `Accent.focus`, hover in the grid ink (the faces are light in both themes, so `GridColors.hover`, white in dark, vanished). The board field's link reads "select…" (L3 had renamed the label; L4 renames the remaining comments, the gate's messages and the model's comment). BoardPicker, LoadRanges and SaveRange sheets moved to the tokens (scrim, raised panel, PanelHeader, row height `Size.control-h`). |
| RangeGrid | Grid lines `GridColors.line`, not-in-range `GridColors.nir` (pairs `nir-pair`), hatch, the fill default the top of `DataColors.range-ramp` (yellow), regular-weight labels in the grid ink, label and number sizes clamped to `Type.grid-*`, new `show-weights` (the weight number at the bottom right of each in-range cell, "1" for a full class where the cell is wide enough). Geometry unchanged: `(w − 12 gap) / 13`. |
| §3.7 Settings | Tabs Appearance, Data presentation, Solver, Files, Shortcuts. Appearance opens with Theme, then **Browser layout** (Auto / Large / Small, disabled at Large, tooltip: U8), then a **Colours** heading with Action colours + swatches, Size shading, Band order, Cell fill, new **EV and equity maps** (Standard / Red–green, the setting S2 only read from the file) and new **Cards** (two- / four-colour deck). The "(Pio)" markers on the choices are gone. Files: library row, Choose… / Reveal / Default, the folder layout, and a disabled **Default save mode** listing the Save Solution names. |
| §3.7 Save Solution | Modes Standard; Full (Pio: full save); No rivers / No turns (Pio: small / very small save). The version moved out of the name into the detail ("Coming in v0.2: …"). `save_solution_modes()` / `save_mode_title()` (`src/app/solution_sheet.hpp`) feed both the sheet and Settings. The sheet itself: scrim, raised card, Title, radio marks, semibold mode names with a caption each. |
| §3.7 Other screens | Open-solution panel (phase muted / danger, the progress bar, the memory line in warning when it does not fit), browse banner (raised strip with an accent stripe, Edit Spot as New), Numbers (sunken list, Emphasis term over a muted definition), Keyboard Shortcuts (Menu / Command / Shortcut / Pio columns, a caption explaining the Pio column), About (blocks on raised panels, notices in Caption), confirm dialog, the in-app path dialog (accent selection, folders in the link colour). Every window has `ThemeSync {}` instead of forcing the dark colour scheme. |
| U11 fix | `shell_catalog.cpp`: Node Locking… and Compare Nodes… are "(v0.2)" (were v0.3); `test_shell` checks it. gui.md's Node Locking mentions updated. |
| Sparkline | Accent line and dot, the target line in muted ink at `Opacity.inactive`, empty text a Caption: no legacy Theme colours. |
| Gallery | `gallery.slint` on the tokens with a theme switch; `isolver-components --gallery DIR` writes every page in light and dark (`gallery_p<N>_<name>_{light,dark}.png`). Page 3's third sample shows the weight numbers. The testbed pins the dark theme and the range fill its pixel checks sample (new testbed properties `range-fill`, `range-show-weights`). |
| §5 Token migration | T1 colour, T2 font, T3 weight / family and T5 colour scheme are **0 in every file L4 owns** (lint baseline totals: colour 56 → 35, font 58 → 31, layout px 618 → 485, colour scheme 9 → 0; what remains is in L2's files and the alias files). `TreeStyle` (tree_widgets.slint) deleted; `PkStyle.card-dead` and `PkStyle.outline` deleted (no users). The `Theme` and `PkStyle` globals stay: every remaining property is still used by an L2 file (merge note 3). |

Commits (no trailers): `19c27aa` U11 versions, `8f64276` Save Solution names, `5e23ecc` dialogs on tokens,
`515f833` Settings, `d24e604` range grid and card picker, `0ca31f1` range editor frame, `84d3d76` gallery,
`b352e7d` gate, `03bc304` lint baseline, then the docs commit.

## Deviations and why

1. **No bracket on Standard.** The plan said "Standard (Pio: small)". Pio's small save drops the rivers, which
   is our No rivers mode; Standard (every strategy, no regrets) has no Pio equivalent, so a bracket would
   mislead. Full = full save; No rivers / No turns = small / very small save.
2. **Menus are an in-window dropdown, not a native menu bar inside the sheet.** A menu bar inside a sheet is
   not a macOS pattern, and Slint's PopupWindow is not drivable by the gate's pointer events everywhere. The
   dropdown closes on a choice, a click elsewhere or Escape.
3. **Combo tiles are read-only and follow the hovered cell.** Editable tiles are U6's per-combo weights; the
   tiles keep the last hovered class when the pointer leaves the grid, so they can be read.
4. **"None" is Clear.** The plan's Select row has Pio's preset list; All and None work, the other presets are one
   disabled "More presets…" button until U6 defines them.
5. **Weight presets stay 0–100 in steps of 25** (ours, kept since S2), next to Pio's +/− field and slider.
6. **The range editor's weight entry is its own** (field, −/+, slider, presets) instead of L2's `WeightBar`,
   which L4 may not change; WeightBar is now used only by the gallery (merge note 2).
7. **"Pio form" in Settings ▸ Data presentation ▸ Node id stays** as a nominative compatibility label, like
   Copy Node ID's; the other "(Pio)" markers on Settings choices are removed (open issue 1).
8. **Window sizes stay in px** (e.g. confirm 460 × 400, Settings 640 × 520): the lint's layout ratchet counts
   them; expressing them as token multiples would hide literals rather than remove them.
9. **The open-solution panel has no own screenshot**: it shows only while an `.isol` is opening (under a
   second) or after a failure; the browse banner and the window after opening are shot in both themes.

## Tests

macOS arm64 (M4 Pro), build `build/l4` (Ninja, `-DGPUSOLVER_BUILD_GUI=ON`):

- No new warnings (the baseline's duplicate-library linker notes only).
- Full `ctest`: 100 % of 29 (schema validation skipped, as on main). `ctest -R "gpusolver_app|isolver"`:
  17 / 17. New unit tests: `app_tree_range_sheet_l4_select_all_and_tiles` (Select All, tiles of AKs / QQ /
  AKo with the board's blocked combos, `replace_text` undo and invalid text), `app_tree_tab_sheet_saves_its_range`,
  Save Solution titles in `app_solution_sheet_save`, the v0.2 marks in `shell_catalog_core_wins`.
- Token lint OK (baseline lowered, never raised).
- Stub `--gate`: **0 failures, 124 PASS** (load 1–2). New steps: `l4-dialog-themes` (18 screenshots: five
  Settings tabs, About, Shortcuts, Numbers, confirm, each light and dark), `l4-settings-controls` (layout
  placeholder at Large; EV and equity maps → Red–green and Cards → the other deck reach the stored settings;
  the save-mode names), the path dialog / Save Solution sheet / browse window in the other theme,
  `l4-save-modes`, and by pointer on the range editor: `l4-sheet-select` (frame controls on screen, Select All,
  Selection ▾ ▸ Select None), `l4-sheet-ranges` (the editor's list loads 'u3 oop', the box shows it, one undo
  step, the document unchanged), `l4-sheet-weight-tiles` (+ moves 0.50 → 0.55; hovering AA gives 6 tiles),
  `l4-sheet-save` (Save current range writes the editor's range), `l4-sheet-clipboard` (Copy, None, From
  clipboard), `l4-sheet-cancel`, `l4-overlay-themes` (board picker, Load ▾, Save… in both themes). Every S0–S3
  and L1 / L3 step still passes; `TreeTab.probe` 0–32 unchanged, the new ones appended (33–51), and Load ▾
  clicks use the probed row height instead of a literal 22.
- `--e2e` (default engine): **0 failures, 14 PASS**. With `--engine hu_postflop_stub`, `e2e-iso-compare` fails
  (max diff 2.34) the same way with the main-tree build (`build/gui`), so it is not from L4 (open issue 4).
- `--smoke`: PASS. `isolver-components --gallery`: 16 PNGs (8 pages × 2 themes).

Linux arm64 (Docker `gpusolver-gui:24.04`, clang, Xvfb 1600 × 1000, container-local build of this branch):
build 328 s with no warnings from our code (only Cargo's note on the Slint workspace manifest); token lint OK
(same totals); `ctest -R "gpusolver_app|isolver"` 17 / 17; full `ctest` 29 / 29 (schema validation skipped);
`--smoke` PASS; stub `--gate` **0 failures, 122 PASS** in 79 s (the macOS-only menu steps are INFO there), every
L4 step passing; `--e2e` **0 failures, 14 PASS**.

## Screenshots (scratchpad only, never committed)

`claude_l4/shots/`: `l4_range_editor_{light,dark}`, `l4_range_editor_menu_light`, `l4_board_picker_*`,
`l4_load_ranges_*`, `l4_save_range_*`, `l4_settings_{appearance,data,solver,files,shortcuts}_*`, `l4_about_*`,
`l4_shortcuts_*`, `l4_numbers_*`, `l4_confirm_*`, `l4_path_dialog_*`, `l4_save_sheet_*`, `l4_browse_window_*`
(each `_light` and `_dark`), `gallery/gallery_p<N>_<name>_{light,dark}.png`, and `sbs_wire_range_editor.png`
(the layout study's wireframe beside the built editor).

## Where preflop and PLO plug in

- The editor frame is hand-space neutral except for the grid: RangeGrid is one view (169 classes). A PLO or
  preflop-chart hand space supplies its own grid component in the left pane; the menus, Select / Arithmetic
  row, weight entry, Ranges list, text and bottom row do not change.
- (Paging superseded at the L2 + L4 integration: every combo at once in `gs::app::tile_grid`'s shape,
  `TreeState.sheet-tile-columns` / `-rows`; ui_l2_l4_integration.md.)
- The combo tiles take any number of combos per class (`TreeState.sheet-tiles`, paged by four) and any
  number of cards per combo (`TreeComboTile.cards`, `RangeSheet::ComboTile::cards` is a vector), so a PLO
  class (many four-card combos) pages the same way. The suit-toggle rows follow `RangeSheet::hand_cards()`
  (`TreeState.sheet-hand-cards`, 2 today).
- Seat labels come from the model ("Range: OOP (BB)"); "Swap with the other seat" is worded for any seat list.
  The Save Solution modes and the Settings rows are engine-neutral.

## Open issues

1. Nominative Pio labels in the app (decision 17, ui_layout_plan.md §6): the Save Solution brackets, the
   Shortcuts Pio column and Settings' "Pio form (r:0:c:b18)" node id. Built as nominative references; to
   confirm with the user. (The Shortcuts caption no longer names the product: "the reference solver's key".)
2. U6 fills the disabled parts of the editor (suits, editable tiles, presets, arithmetic, hand orders, top-X %,
   Swap inside the editor, paste importer). The weight numbers show only where a cell is at least 30 px wide.
3. The Browser around the Save Solution sheet and the browse banner is still on the legacy dark colours in the
   light theme (L2's files).
4. `--e2e` with the stub engine fails `e2e-iso-compare` before and after L4 (the stub does not solve isomorphic
   runouts alike); the default-engine e2e passes.
5. (Resolved in the fix round: the probes convert through one `Probe.px()` helper, 52 → 1 layout px.)
6. **For the user: Save Solution names differ from the approved plan.** The plan reads "Standard (Pio:
   small)"; the build has Standard with no bracket and maps Pio's small / very small saves to No rivers /
   No turns (deviation 1: Pio's small save drops the rivers, which Standard does not). Keep the build's
   mapping, or follow the plan's text?

## Merge notes (changes needed in L2's files)

1. `src/app/views.cpp:233`: the cell menu's "Lock Strategy… (v0.3)" should read "(v0.2)" (U11 moved).
2. `components/weight_bar.slint`: the range editor no longer uses `WeightBar`; only the gallery's page 3 and
   testbed do. Keep or retire it with L2's migration.
3. `theme.slint` (`Theme`) and `components/style.slint` (`PkStyle`): every remaining property is used only by
   L2's files (browser, views, nav bar, nav card picker, strategy grid / cell, board, heat map, line view,
   combo detail, action summary). Delete both once L2 no longer imports them; the lint baseline then drops
   their 16 colour entries.
4. `browser/nav_card_picker.slint` can stop passing `header-suit-colors`: CardPicker now draws the suit
   column from `suit-colors` (the property is kept, unused, so it still compiles; L4's own callers no longer
   pass it). Then the property, `BrowserNav.pick-header-suit-colors` and `PickFeed::header_suit_colors` can go.
5. The gallery (`gallery.slint`) uses L2 component APIs (StrategyGrid, ActionSummary, ComboDetail, LineView,
   BoardSlots, HeatLegend, WeightBar); if L2 renames properties, the gallery follows.
6. `components/strategy_grid.slint` / `strategy_cell.slint` (L2's branch) draw a blocked cell on
   `Surface.control`; the fix round added `GridColors.blocked` (the same colour) and `GridColors.blocked-ink`
   (muted label): switch to them so both grids keep one blocked look.

## Edits needed elsewhere

- **Default theme flip**: `kDefaultUiTheme` (`src/app/settings.hpp`) stays Dark; it flips in the final step
  after L2 and L4 merge. The testbed's pixel checks pin Dark explicitly, so the flip does not break them.
- Data-colour defaults are unchanged (L2's).
- gui.md revised here: §2.1 / §2.2 / §2.12 / §2.13 Node Locking v0.2, §2.4 the editor frame, §2.13 Settings
  and the Save Solution names, the open question on nominative labels, the L4 row of the plan table.

## Fix round (independent review of e20c233)

Commits (no trailers): `d9eac21` blocked cells, `eadeefd` grid column and tiles, `443ecf9` wording,
`345f28e` menus and weight field in the core, `0cc9949` gallery, `7f0386a` blocked label, then this docs
commit. Each fix-round commit that lowers the lint baseline carries its own baseline drop.

| # | Finding | What was done |
|---|---|---|
| 1 (major) | Blocked cells invisible in RangeGrid | Verified (light: hatch n450 on nir-pair n450). New `GridColors.blocked` (= `Surface.control`, the colour L2's strategy grid uses) under the hatch, and `GridColors.blocked-ink` (muted) for the label, which the black grid ink made unreadable on the dark blocked cell. The testbed checks a blocked pair in both themes: the background is the blocked colour (not nir / nir-pair) and the hatch shows (contrast light 82, dark 52; the old grid fails all four checks, contrast 1 / 10). |
| 2 | Tiles fixed at two cards | Fixed as suggested: `TreeComboTile { name, cards: [TreeTileCard] }`, `ComboTile::cards` a `std::vector<int>`, suit-toggle rows from `RangeSheet::hand_cards()`; the grid's minimum comes from `RangeGrid.columns` instead of a 13 in the sheet. |
| 3 | Grid not filling its column (dead band) | Fixed: the grid's column is `min(grid height, sheet width − the editing column's minimum)` wide and the editing column stretches. The caption under the grid is one shorter line, so the column's height never depends on its width (no binding loop). At 1280 × 840 the grid spans x 146–637 and the editing column starts at 649 (was 748). |
| 4 | Gallery raw spacing | Fixed: 27 `spacing: Npx` → `Space.*`; gallery layout px 115 → 88. The remaining px are sample sizes and the testbed's fixed geometry (its pixel checks compute from it). |
| 5 | "PioSolver" in the Shortcuts caption | Fixed: "the reference solver's key". |
| 6 | Save Solution vs the plan | Kept, and made a separate question for the user (open issue 6). |
| 7 | Package codes in user text | Fixed in every L4 file, plus L3's two tree-editor tooltips and Settings' layout tooltip: "(v0.2)" / "in v0.2". A unit test checks that no menu title carries "(U". |
| 8 | View logic in .slint | Fixed: `RangeSheet::step_brush`, `set_brush_text` (0..1; a number above 1 or with "%" is a percentage; an invalid text changes nothing), `brush_field_text` and `menus()` (titles, ids, enabled / checked), with `show_weights` in the core. The sheet draws `TreeState.sheet-menus` and calls `sheet-brush-step` / `sheet-brush-typed`. Unit test `app_tree_range_sheet_l4_weight_field_and_menus`. |
| 9 | Commits before 03bc304 fail the lint ctest | Not rewritten: a history rewrite is the owner's call. The fix-round commits fold each baseline drop into the commit that earns it. |
| nit | Dead plumbing | `sheet-brush-text` now feeds the weight field ("0.55"); L4's `header-suit-colors` / `picker-header-colors` passes are gone (tree overlays, TreeState, tree_tab.cpp, gallery); L2's stays (merge note 4). |
| nit | Dropdown | One click on another menu button switches menus (the closing areas leave the menu row free); a click on the backdrop closes the menu. Gate step `l4-sheet-menu-switch`. |
| nit | Gate | The menu row height is probed (`RangeSheet.probe[35]`, TreeTab probe 52), Copy Range is clicked in Copy / Paste ▾ by pointer (probe 53–54). Show Ranges Folder stays unexercised: it opens Finder / the file manager during the gate; it runs the shell's `file.ranges_folder`, as File ▸ Show Ranges Folder does. |
| nit | "EV and equity maps" also drives Range | Renamed "EV, equity and range maps". |
| nit | Range fill yellow | No change: §3.4 asks for yellow; noted for L2 (data colours). |

Also: `tree_overlays.slint` layout px 52 → 1 (the probes convert through one `Probe.px()`). Lint totals now
colour 35, font 31, layout px 407 (was 485), colour scheme 0.

### Tests after the fix round

macOS arm64 (build `build/l4`, incremental, -j6): no new warnings (the duplicate-library linker notes only);
full `ctest` 29 / 29 (schema validation skipped, as on main); `ctest -R "gpusolver_app|isolver"` 17 / 17
(`gpusolver_app_tests` 150 / 150 with the new weight-field / menus test); token lint OK (colour 35, font 31,
layout px 407, colour scheme 0); `isolver-components --test` 53 / 53 (4 new blocked-pair pixel checks);
`--gallery` 16 PNGs; `--smoke` PASS; `--e2e` (default engine) 0 failures, 14 PASS. Stub `--gate`: **0
failures, 125 PASS** at 08:01 (load 2.3) on the fix-round code before `7f0386a` (that commit only changes a
blocked cell's label colour; the testbed covers it). Two later runs of the final binary had 2 failures each
(`log-pane`, and `u3-undo` / `u3-tab`) outside L4's steps: the AeroSpace tiling window manager had started
tiling the gate's windows on the ultrawide display (every window 960 × 1367 instead of 1280 × 840; the
main-tree build `build/gui` gets the same 960 × 1367 windows), so steps that assume the gate's window size
fail; every L4 step passed in both runs, and the range editor shot at 960 wide shows the new layout at the
minimum width (grid width-limited, editing column at its minimum).

Linux arm64 (Docker `gpusolver-gui:24.04`, Xvfb, container-local build of `7f0386a`): build 543 s (the Mac
was busy), no warnings from our code (Cargo's workspace-manifest note only); lint OK (same totals);
`ctest -R "gpusolver_app|isolver"` 17 / 17; full `ctest` 29 / 29 (schema validation skipped); `--smoke`
PASS; stub `--gate` **0 failures, 123 PASS** in 85 s, every L4 step passing (new: `l4-sheet-menu-switch`);
`--e2e` **0 failures, 14 PASS**.

Screenshots (scratchpad): `claude_l4/gate4/l4_*_{light,dark}.png` (macOS gate at 1280 × 840),
`claude_l4/gate_fix/l4_*` (final binary, 960 × 1367 windows), `claude_l4/gallery_fix/` (gallery, both themes),
`claude_l4/fix_crop_{light,dark}.png` (the blocked AA cell enlarged).
