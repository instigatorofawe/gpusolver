# L1 + L3 integration (ui/integrate-l1-l3)

Branch `ui/integrate-l1-l3` from main 12f3090 (docs pass 5, `ui_layout_plan.md` approved). It merges the two
reviewed layout packages in the plan's order, **ui/l1-shell** (L1: window shell, docs/design/ui_l1.md) and then
**ui/l3-tree** (L3: the Postflop Tree Building and Calculations tab, docs/design/ui_l3.md), applies both
packages' merge notes, and merges main again at 6fdbe1b (s3/box: G-QoS harness on Linux, the --perf / --e2e
scroll before Build).

## Commits

| Commit | What |
|---|---|
| `84587aa` | Merge ui/l1-shell |
| `d019862` | Merge ui/l3-tree |
| `47f430e` | The tree tab's right-column log replaces the window's bottom log pane there (L3 notes 1, 9) |
| `32aa47f` | One ThemeSync per window (L3 notes 2, 8) and the gate's L3 light screenshots under the Dark default |
| `7a39956` | The tree tab's unused S1 summary inputs go (L3 note 6), TreeStyle.warning (unused) goes |
| `acc4142` | The Browser's empty state loses its own Build Tree button (L3 note 4) |
| `68410dc` | ux_tokens.md lists the L1 and L3 tokens |
| `ed00d44` | Merge main 6fdbe1b; main's `reveal()` ported to L3's control probes |
| (this doc) | docs: this file, gui.md log mentions |

## Conflicts and how they were resolved

| Where | Merge | Resolution |
|---|---|---|
| `docs/design/gui.md` D2 row | L1 into main | main's docs pass had already marked D2 superseded (decision 16 / D44); kept main's wording and added L1's "(§2.1)" reference. |
| `ui/tokens/primitives.slint` | L3 | Keep both: L1's `amber-50 #fff4ce` / `amber-900 #5a4a1e` and L3's `amber-700 #8a6100`, in ramp order. |
| `ui/tokens/theme.slint` `Status` | L3 | Keep both: L1's `warning-surface` (amber-900 / amber-50, the stale-tree bar) and L3's `warning` (amber / amber-700, warning ink). |
| `docs/design/gui.md` §2.3 | L3 | L3's text (sparkline over the collapsed Run details), ending "stay in the status bar (L1; there is no toolbar)" instead of "toolbar". |
| `tools/isolver/token_lint_baseline.json` | L3 | Merged without a conflict; `lint_tokens.py --update-baseline` then changed nothing (totals color 56, font 58, layout_px 618, color_scheme 9; no `--allow-increase`). |
| `apps/isolver/gate_e2e.cpp` | main | main's `reveal()` (scroll the Build row into view before clicking it) read the old `TreeTab.probe` array, which L3 replaced by the control probes (`tree_probe_rect`). Rewritten for both `gate_e2e.cpp` and `gate_perf.cpp` (the latter merged textually but no longer compiled): it reads `tree_probe_rect(kBuild)` and scrolls only when the Build button is not above the status bar. In L3's layout the button row sits under the left column's scrolling editor, outside it, so the row is visible at once and the click follows without a scroll (e2e-build passes on both platforms). |

`app.cpp` and `gate_e2e.cpp` were touched by both packages and merged cleanly; both packages' changes are in.

## Merge notes applied

L3's notes for L1 (docs/design/ui_l3.md "Merge notes for L1"):

1. **Bottom log pane** (`47f430e`). The window's `LogPane` (renamed `bottom-log`) no longer shows on the tree tab:
   `visible: show-log && tab == 1 && !show-dock`, so it is only the Browser's while the dock (which has the
   same log) is hidden; ui_layout_plan.md removes the dock and with it this pane in L2. The window's `log-*`
   geometry properties now read the tree tab's log (new `TreeTab.log-*` outs), so the gate's `log-pane` check
   (scrolled to the newest line) and the Linux `context-menu` step (right click, Copy Log) exercise the tab's
   log. New `log-pane-place` (both platforms): the tab's log is in the right column, at least 100 px high,
   above the status bar, and the window's bottom pane is 0 px. `log-pane-height` (Linux) checks the same
   instead of the old 150 px pane. `u3-layout` no longer turns Show Log off for room.
2. **ThemeSync in DocumentWindow**: already done by L1 (`ThemeSync {}` and no dark-forcing `init`).
3. **`tree-probe`**: unchanged after the merge; it carries the overlays only, every tab control is read with
   `tree_probe_rect` (gate_tree, gate_e2e, gate_perf). gate_e2e's stale comment fixed (`7a39956`).
4. **Build / Go / Stop duplicates** (`acc4142`). L1 removed the toolbar. The one remaining duplicate was the
   Browser's empty-state **Build Tree** button; it goes, and the placeholder text points to the tree tab ("Build
   it on the Postflop Tree Building and Calculations tab (or Tree ▸ Build Tree)"). Left as they are: the tab's
   own row, the status bar's compact Go / Stop, the menus, and the stale-tree bar's **Rebuild** (gui.md §2.2's
   bar, L1; see open issues).
5. **Tab name**: "Postflop Tree Building and Calculations" (L1's `document_tabs()`; the strip, View menu and
   gate all use it).
6. **Unused TreeTab in-properties** (`7a39956`): `spot-name`, `board-text`, `spot-rows`, `ranges-text`,
   `sizes-text` removed from TreeTab; the window keeps only `board-text` (the gate's `tree-tab` check reads it),
   and `Document::apply_spot_summary` now only sets the board (the S1 summary rows, ranges and sizes text are
   gone, with `spot_rows_`).
7. **log_pane token migration**: done by L1; the tab's log follows the theme (screenshots).
8. **ThemeSync clean-up** (`32aa47f`): the one-shot 1 ms Timer in `ThemeSync` and TreeTab's own `ThemeSync {}`
   are removed; one ThemeSync per window (DocumentWindow's). No other window placed a ThemeSync inside a
   component whose window forces its own scheme, so nothing else depended on the Timer.
9. **LogPane title optional** (`47f430e`): `if title != "": Caption`; the tab's log has no empty title row.
10. **app.cpp / main.cpp**: `App::reload_library` rescans every window's Trees list and main calls
    `set_tree_probes_enabled` for --gate / --e2e / --perf; both merged unchanged.

L1's notes for L3 (docs/design/ui_l1.md §7):

- **Profile selector in the right column**: L3 already has it (Engine and tree ▸ Profile, choice `calc.perf`),
  bound to the same workspace state as Solver ▸ Performance and the status bar's profile link
  (`solver.perf.*`); `perf-profile` passes.
- **`TreeStyle.warning` could use `Status.warning-surface`**: L3's tab draws warnings with `Status.warning`
  (ink); `warning-surface` is a background, so it does not fit. `TreeStyle.warning` was unused and is removed.
- **Header comment** of tree_tab.slint already reads "Postflop Tree Building and Calculations".
- **Isomorphism checkbox dark on the light panel**: fixed by L3's token migration (screenshots).
- **Light screenshots**: L3's gate took its first "light" shot in the default theme, which L1 makes Dark until
  L4; the L3 screenshot pairs now switch the window to Light first and restore the earlier theme after the last
  pair (`32aa47f`).

Also from L3's "Edits needed elsewhere": ux_tokens.md now lists `amber-50 / 700 / 900`, `Status.warning`,
`Status.warning-surface`, `Surface.scrim / shadow` and `Opacity.inactive` (`68410dc`); gui.md's Show Log and
context-menu lines name the tab's log.

## Gate and e2e steps

Every step and record name of both branches' `gate*.cpp` is in the merge, except L1's own intentional removal
of `perf-combo` (the toolbar combo is gone; `perf-profile` replaces it). New here: `log-pane-place`,
`l3-shot-empty-light`.

## Tests

One run each, at ed00d44 plus this doc (the same code).

- **macOS** (Apple M4 Pro, `build/l13int`, Ninja Release, -j6): build without new warnings (only the existing
  `ld: warning: ignoring duplicate libraries: '-lSystem'`); full `ctest` 29/29 (`gpusolver_schema_validate`
  skipped as on main); `ctest -R "gpusolver_app|isolver"` 17/17 (`gpusolver_app_tests` 147/147); token lint OK
  (47 files; color 56, font 58, layout_px 618, color_scheme 9; baseline unchanged by `--update-baseline`).
  Stub `--gate`: 0 failures, 114 PASS, 63 s (1-minute load 5.5 at the start, from the parallel engine
  package's builds; nothing failed, so no rerun); `perf-popup` and `context-menu` info (native NSMenu, as in
  L1); `log-pane-place` tab log at x 914 of 1280, 320 px high. `--e2e`: 0 failures, 14 PASS, 11 s
  (`e2e-build` clicked Build without a scroll).
- **Linux arm64** (Docker `gpusolver-gui:24.04`, Xvfb 1600x1000, container build -j6): build 319 s, no compiler
  warnings (Cargo's `unused field description` manifest note only); `ctest -R "gpusolver_app|isolver"` 17/17;
  `--smoke` PASS; stub `--gate` 0 failures, 112 PASS, 57 s (`perf-popup`, `context-menu` on the tab's log,
  `log-pane-height`, `theme-switch` and every `l3-*` step PASS; tab log 136 px high with the Linux fonts);
  `--e2e` 0 failures, 14 PASS, 16 s.
- `--perf` was not run (it needs a real engine; GPU benchmarks wait for the user's OK). gate_perf.cpp builds on
  both platforms and shares the e2e's `reveal()`.

## Screenshots (not committed)

`/private/tmp/claude-501/s/590796259784/scratchpad/l13int/shots/`: `mac_l1_{browser,tree}_{dark,light}.png`,
`mac_l3_tree_{empty,built,solving,finished}_{dark,light}.png`, the same from Linux as `linux_*.png`, and the
side-by-sides `sbs_browser.png` / `sbs_tree.png` (the wireframes' proposed side next to the app, light theme).

## Open issues

1. **Rebuild in the stale-tree bar** (L1, gui.md §2.2) is a Build action outside the tab's row. Kept because the
   bar is a state-specific warning, not a toolbar; remove it if decision 2 is read strictly.
2. **The window's bottom log pane** still exists for the Browser while its dock is hidden (Show Log). L2 removes
   the dock (ui_layout_plan.md §3.2); the pane, its 150 px literal and `show-log` then go, and Show Log should
   switch to the tree tab ("Solver ▸ Show Log opens it there").
3. **Tab log height**: 320 px on macOS but 136 px on Linux (taller fonts) at 1280 x 840, close to its 110 px
   minimum; CUDA's extra estimate rows on the Linux box take more. The right column does not scroll. Consider
   collapsing the estimate rows like Run details, or a scrolling right column.
4. **`reveal()` scroll path** is no longer exercised: with L3's layout the Build row is always visible. It stays
   as a guard and was not tested by forcing a hidden row.
5. **Light theme is mixed** until L2 / L4: the Browser's contents, the range sheet / board picker / Ranges
   overlays and the dialogs are still dark (screenshots). Dark stays the default (`kDefaultUiTheme`) until L4;
   that deviation from the brief still needs the user's acceptance (ui_l1.md §8 M1).
6. Carried over: L1 §7 (Sparkline reads the old `Theme` for grid / target colours; `ux_tokens_sheet.png` not
   regenerated; the window's remaining `layout_px` literals), L3's open issues (Edit… / Preview Tree disabled
   until U9; gallery pages; `SpotSetup` field ids still `oop` / `ip`; probes inside a closed `if`).
