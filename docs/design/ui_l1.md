# L1: shell and chrome (results)

Package L1 of the iSolver layout work (branch `ui/l1-shell`, from main 530b5ba). Scope: the window chrome of
the approved layout proposal (gui.md §2.1 "Window chrome", decisions of 2026-12-07: tab strip with Browser first, no
toolbar, the familiar menu order, a status bar with the engine, the readout and Go / Stop), and the token
migration of the files it rewrites. gui.md §2.1, §2.12 and §2.14 are revised to match. L3 (tree-building tab)
runs in parallel; what it has to pick up is in §7.

## 1. What changed, per scope item

| Scope item | Done |
|---|---|
| 1. Tab strip | `ui/chrome/tab_strip.slint`: text-sized tabs under the title bar, left aligned, Browser first: `Browser \| Postflop Tree Building and Calculations`. The active tab is raised and opens into the content (its bottom edge covers the strip's baseline). Each tab has a tooltip with its shortcut. The strip is drawn from a model (`TabEntry`, filled from `document_tabs()` in `shell_catalog.hpp`), so a tab is one row there. ⌘1 = Browser, ⌘2 = tree building (`view.tab.browser` now comes first in `src/app/commands.cpp`). A new spot opens on the tree-building tab and a solution on the Browser, as before. |
| 2. No toolbar | The global toolbar is gone. Build Tree / Go / Stop: on the tree-building tab (unchanged), in Tree ▸ Build Tree ⌘B and Solver ▸ Go ⌘R / Stop ⌘., and Go / Stop as compact buttons in the status bar. The performance profile: Solver ▸ Performance, and the status bar's profile link opens the same menu model as a popup. The stale-tree bar stays under the tab strip (now `Status.warning-surface`, a Body text and a PkButton "Rebuild"). |
| 3. Status bar | `ui/chrome/status_bar.slint`. Left `Connected: hybrid (CPU + Apple M4 Pro), 12 threads, Balanced` (the profile is a link); in browse mode `Viewing <file> (read-only)`. Middle: the status messages. Right: the readout `it 363 · 0.30% pot · 3.0 s · Finished` (before a solve: the job's status line), a 64 px sparkline and compact Go / Stop. The node id left the status bar (Edit ▸ Copy Node ID keeps it). The texts come from `apps/isolver/status_text.{hpp,cpp}` (pure C++, unit-tested). |
| 4. Menu order | macOS: `iSolver \| File \| Edit \| Favorites \| View \| Navigate \| Tree \| Solver \| Analysis \| Window \| Help` (checked on the native NSMenu by the gate). Linux, in the window: `File \| Edit \| Favorites \| View \| Navigate \| Tree \| Solver \| Analysis \| Settings \| Help`; Settings holds Settings… (Ctrl+,) and Theme ▸ Light / Dark, the Window items sit in View ▸ Window. One `.slint` menu bar for both, switched by `PlatformInfo.macos` (`ui/platform/{macos,other}/platform_info.slint`, the existing `@shell-platform` path). |
| 5. Tokens | `document_window.slint`, `log_pane.slint`, `chrome/*` and `platform_info.slint` use only the token layer (ThemeSync, Surface / Ink / Border / Accent / Status, Type, Space, Size, Radius, Stroke, Opacity). New token `Status.warning-surface` (`Prim.amber-50` light, `Prim.amber-900` dark). Token lint baseline lowered with `--update-baseline`: totals color 73 → 72, font 64 → 62, layout_px 777 → 740, color_scheme 10 → 9; `document_window.slint` 1/1/25/1 → 0/0/5/0, `log_pane.slint` 1 font / 17 px → 0. `app_menu.slint` and `platform/*/app_window_base.slint` needed no change (no literals). The chrome is right in light and dark (screenshots §3). The default theme is not flipped to Light (see §4), data-colour defaults are untouched. |
| 6. Gate / e2e | Updated: `tab-shortcut-1` / `-2` (⌘1 Browser, ⌘2 tree building), `tab-buttons` (pointer clicks on the strip's tabs at the geometry the strip reports, and the order), `perf-profile` (was the toolbar combo: Solver ▸ Performance and the status bar's profile), `tooltip` (hovers the status bar's Go). New: `status-bar`, `menu-order` (macOS), `theme-switch` with four screenshots. All §2.12 shortcuts: `menu-shortcuts` 59/59, `native-menu-keys` 59/59, `native-menu-click` 55/55. |
| 7. Docs | gui.md §2.1 (chrome paragraph, tab rows, the D2 row marked superseded), §2.12 (menu order paragraph, View tab items, Solver ▸ Performance, Window / Settings rows), §2.14 (tab strip row now "Same since L1", new rows for no toolbar, the menu bar and the status bar), §2.3 text on the readout while browsing; gui_contracts.md (document window); ux_tokens.md (theme default, `Status.warning-surface`). This file. |

Settings ▸ Appearance also gets a Theme choice (Light / Dark); Linux Settings ▸ Theme is the same setting as
radio items (`app.theme.light` / `app.theme.dark`). Both apply to every open window at once.

## 2. Commits

| Commit | What |
|---|---|
| 739405e | Shell catalog: Browser-first tab commands, menu order (Favorites after Edit), `document_tabs()`, `status_text.{hpp,cpp}`, shell tests |
| 66dd707 | Tab strip and status bar replace the toolbar; menu bar order and the Linux Settings menu; tokens in the chrome; Theme setting UI; lint baseline |
| 00f22ac | Gate: tab strip, status bar, menu order, theme switch and screenshots |
| c5a4294 | Dark stays the default theme until every screen is migrated (§4) |
| 0abeb68 | e2e message names ⌘1 for the Browser |
| 5e5e93e | Gate: the status-bar check allows Linux's in-window menu bar above the tab strip |
| bac36dd | gui.md, gui_contracts.md, ux_tokens.md, this file |
| cd0505e … 2b9dfa5 | Fix round after the review (§8) |

## 3. Screenshots

Under `/private/tmp/claude-501/s/590796259784/scratchpad/claude_l1/shots/` (not committed; written by the gate's
`l1-*` steps, 1138 x 1367 px on the M4 Pro at 2x):

| File | Shows |
|---|---|
| `l1_browser_dark.png` | Browser tab, dark: tab strip, status bar with readout, sparkline, Go / Stop |
| `l1_tree_dark.png` | Tree-building tab, dark |
| `l1_browser_light.png` | Browser tab, light: the chrome is right; the tab content is not migrated yet (L2) |
| `l1_tree_light.png` | Tree-building tab, light: chrome right, content not migrated yet (L3) |
| `s1_tooltip.png` | Tooltip of the status bar's Go ("Start or resume solving (⌘R)") |
| `s1_browser_tab.png`, `s1_tree_tab.png` | The tabs after a pointer click on the strip |
| `e2e_root.png`, `e2e_solved.png` | Real-engine e2e run: the Browser at the root, the tree tab after the solve |

The Linux run's gate screenshots (same names, 1280 x 840 at 1x) are in
`/private/tmp/claude-501/s/590796259784/scratchpad/claude_l1/linux/shots/`.

## 4. Deviations from the brief and why

- **The theme of a user who has not picked one is Dark (`kDefaultUiTheme`, src/app/settings.hpp).** The brief
  says not to flip the default theme; it was nominally Light already, but before L1 nothing followed the
  setting (the document window forced the dark scheme). Once the chrome runs through ThemeSync, Light turns the
  std widgets light while the unmigrated tab content still draws dark (some labels lose contrast, e.g. the
  tree tab's "Suit isomorphism" checkbox). Keeping what the user sees (dark everywhere) needed the effective
  default to be Dark. Fix round: the theme is stored only once the user picks it (`Appearance::theme` is a
  `std::optional`), so L4's change of `kDefaultUiTheme` to Light reaches everyone who never chose, and
  settings schema 3 drops the theme that v2 builds wrote on every save (no screen could pick it before L1).
  This keeps the deviation reversible in one line; it still needs the user's acceptance (§8).
- **Linux Window items in View ▸ Window.** Pio has no Window menu; Minimize / Zoom / the window list must stay
  reachable (Ctrl+M through the submenu), so they moved into View rather than disappearing.
- **The profile is a link in the status bar**, opening Solver ▸ Performance as a popup. The brief places the
  selector on the tree tab's right column; that column belongs to L3 (merge note), so until then the status
  bar and the Solver menu are the two places.
- **Status bar height 22 px** (`Size.control-h`) with compact Go / Stop (`Size.row-h - Space.xxs`), not
  PkButtons, so the bar stays a status bar.
- **Screenshots in `claude_l1/shots`**, not `gem/l1`: the workflow's rule for logs and screenshots.

## 5. Test results

macOS (M4 Pro, `build/l1`, preset macos, Ninja, GUI on):

- Build: no new warnings (the four duplicate-library linker warnings and the CMake deprecation warning are on
  main too).
- `ctest -R "gpusolver_app|isolver"`: 17/17 passed. Full `ctest`: 29/29 passed (`gpusolver_schema_validate`
  skipped: jsonschema missing, as on main).
- Token lint: OK, 46 `.slint` files, baseline totals color 72, font 62, layout_px 740, color_scheme 9.
- `--engine hu_postflop_stub --gate`: 0 failures, 100 PASS (load 4.2 at start, no hover or timing failure;
  rerun after 5e5e93e: 0 failures, 100 PASS).
  L1 records: `status-bar` "left 'Connected: hybrid (CPU + Apple M4 Pro), 12 threads, Balanced', right 'it 363
  · 0.30% pot · 3.1 s · Finished'"; `menu-order` PASS; `tooltip` PASS; `theme-switch` PASS; `menu-shortcuts`
  59/59; `native-menu-keys` 59/59; `native-menu-click` 55/55.
- `--e2e`: 0 failures, 14 PASS (root EV OOP 30.6865 / IP 24.3135, save and reopen agree).

Linux arm64 (Docker `gpusolver-gui:24.04` on the Mac, clang 18, Release, portable baseline, Xvfb 1600x1000):

- Build of the CI's GUI targets: no compiler warnings (4 Cargo manifest notes from Slint's workspace, as on main).
- `ctest -R "gpusolver_app|isolver"`: 17/17 passed.
- `--smoke`: PASS (2 s). `--gate` (timeout 420): 0 failures, 97 PASS, 44 s. `--e2e` (timeout 240): 0 failures,
  14 PASS, 19 s.
- The in-window menu bar reads `File Edit Favorites View Navigate Tree Solver Analysis Settings Help`; the tab
  strip sits under it at y 40. The first Linux gate run failed `status-bar` only, because the check expected the
  strip at y 0 (true on macOS only); fixed in 5e5e93e, both platforms rerun at 0 failures.

## 6. Where preflop and PLO plug in

- **A tab**: one row in `kTabs` (`shell_catalog.cpp`: command id, `gs::app::Tab` value, title, tip), the
  `view.tab.*` command with its shortcut in `src/app/commands.cpp`, and the pane in `document_window.slint`'s
  tab switch. The strip, the tooltips, the ⌘-digit shortcut and the gate's `tab-buttons` follow the model. A preflop document
  would show `Preflop Tree Building …` instead of the postflop tab; a PLO document keeps the same tabs with
  its own tab title. Two things to change when that happens: `document_tabs()` is one global list, so it needs
  the document's game (`document_tabs(GameVariant)`) or a list per document; and the panes are still chosen
  by an int (`set_tab(kBrowser ? 1 : 0)` in document.cpp, the reverse of the strip's order), which should
  become the tab's index in that list.
- **The connection text** is per engine: `connection_text()` takes the backend and threads from the
  document's build options and the estimate; a preflop or multiway engine fills the same struct (or names
  itself, e.g. "Connected: MCCFR, 12 threads").
- **The readout** takes iteration / exploitability / elapsed / phase; an MCCFR job without an exploitability
  number passes an empty string and that part is left out.
- **Menus**: game-specific items go in the existing Tree / Solver / Analysis sections of the shell catalog.

## 7. Open issues and edits needed elsewhere

1. Light theme is mixed until L2–L4 migrate the tab contents and dialogs; Dark stays the default for users
   who never picked a theme (§4). L4: set `kDefaultUiTheme` to Light (one line; unpicked themes are not stored).
2. (Fixed in the fix round.) Settings files written by v2 builds carry `"theme": "light"` from every save;
   schema 3 drops that value, so those users get the default.
3. `document_window.slint` keeps five `layout_px` literals: the window's preferred and minimum size
   (1280 x 840, 960 x 640) and the log pane's 150 px height (it goes when L3 moves the log).
4. The status bar's `Sparkline` still reads the old `Theme` global for its grid / target colours (its own
   file, out of L1's list).
5. The approved layout proposal is outside the repo (it references Pio material); code and docs cite gui.md
   §2.1 "Window chrome" and §2.12 "Menu order" instead.
6. ux_tokens.md: `Status.warning-surface` added to the text; the token sheet image (`ux_tokens_sheet.png`)
   is not regenerated.

**Merge notes for L3** (tree_tab.slint, tree/*, the tree-tab C++ are L3's):

- Put the performance profile selector in the right column (Solver ▸ Performance's model, `sub-perf` /
  `solver.perf.*`); the gate's `perf-profile` checks the menu and the status bar only, so it keeps passing.
- `tree_tab`'s `tip-build` / `tip-go` / `tip-stop` properties and its Build / Go / Stop are unchanged; the
  status bar's Go / Stop use the same `solver.go` / `solver.stop` commands.
- The bottom log pane is still in `document_window.slint` (150 px); when L3 moves the log, delete it there and
  the `log-pane` gate record's lookup.
- `TreeStyle.warning` could use `Status.warning-surface`.
- tree_tab.slint's header comment still says "Tree building & calculation"; the tab is now "Postflop Tree
  Building and Calculations".
- Both packages touch `token_lint_baseline.json`; on merge, rerun `lint_tokens.py --update-baseline` instead
  of resolving the JSON by hand.
- The tree tab's "Suit isomorphism (chosen at Build)" checkbox label is dark grey on the dark panel when the
  user picks Light (std widgets follow the theme, the panel does not): L3's token migration of the tab fixes it.
- Merging ui/l3-tree (9af1ca8) into this branch conflicts in three places, all keep-both: `primitives.slint`
  (L1's `amber-50` / `amber-900` and L3's `amber-700`), `theme.slint` `Status` (L1's `warning-surface` and
  L3's `warning`), and gui.md §2.3 (take L3's sparkline / Run details text, but end it "stay in the status
  bar", not "toolbar").
- The gate's `perf-popup` (Linux) clicks the status bar's profile link and `theme-switch` samples the tab
  strip's right end; neither depends on the tree tab.

**Notes for later packages**: L4 sets `kDefaultUiTheme` (src/app/settings.hpp) to Light; nothing else is
needed, because an unpicked theme is not stored. L1 raised the settings schema to 3 (`migrate_settings_json`
2 → 3 drops the stored theme); a package that also bumps the schema must renumber on merge.

## 8. Fix round (review of 2026-12-07)

The independent review found no blockers, 1 major, 6 minor and 7 nits. Every finding was checked against the
code first.

| Finding | Outcome |
|---|---|
| M1 Dark default flipped; theme always written | Fixed (cd0505e). The effective default stays Dark (the reviewer's other option, forcing the dark std-widget scheme with a Light default, would show light chrome around dark content to every user by default). `Appearance::theme` is a `std::optional` written only when the user picks a theme; `kDefaultUiTheme` is the one line L4 changes. Settings schema 3 drops the theme that v2 builds wrote on every save, which also fixes (b). The Settings combo sends the choice itself (`theme-picked`), so applying another setting never stores the theme. The deviation from the brief still needs the user's acceptance. |
| m1 strip bound lets a toolbar pass on macOS | Fixed (a2bcb09): y < 1 on macOS, < 45 on Linux. |
| m2 profile popup untested | Fixed on Linux (a2bcb09, 2b9dfa5): `perf-popup` clicks the link, finds the popup in the window (x 201–481, y 735–840 of 840: Slint clamps a popup into the window) and clicks Max. On macOS the popup is a native NSMenu (AppKit keeps it on the screen) whose modal loop the gate cannot drive: info record, as for the log pane's context menu. |
| m3 theme-switch checks only ThemeState | Fixed (cd0505e): Light goes through Settings ▸ Appearance ▸ Theme; the stored value and the tab strip's pixels against `Surface.base` are checked in both themes (#1e1e1e / #f0f0f0 on both platforms). |
| m4 Linux shortcuts window uses macOS menus | Fixed (ab74881): `menu_path()`; Linux lists Settings…, Quit, the window items under Settings, File, View ▸ Window. A shell test reads `document_window.slint`'s menu bar and checks both orders. |
| m5 theme switch refreshes twice | Fixed (cd0505e): a change refreshes once through `set_settings`; no change only resets the radio items. |
| m6 status bar hides the stub / fallback | Fixed (60f7f66): the estimate is used only before Build or when the job's backend is exactly the planned one; the stub shows "hybrid (stub)". |
| n1 `connection()` at 10 Hz | Not changed: `build_options()` and a ~50-byte JSON parse per progress tick per window is negligible, and a cache would need invalidation on settings, per-document overrides and the estimate. |
| n2 no thread count before Build | Fixed (60f7f66): threads 0 (profile default, every core for the HU engine) shows the core count; the job's count replaces it after Build. |
| n3 message runs on from the profile | Fixed (a2bcb09): a divider. |
| n4 "toolbar" leftovers | Fixed (a2bcb09, 6b0cc00): document.hpp, gui.md; the stale bar uses `Size.control-h + Space.sm` (a new token was avoided: L3 edits the token files too). |
| n5 accessibility | Fixed (a2bcb09): default actions on the tabs and the profile link; geometry reported on a height change. |
| n6 extensibility | Recorded in §6 (`document_tabs(GameVariant)`, panes by tab index). |
| n7 layout.md citations | Fixed (a2bcb09, 6b0cc00, earlier commits' files): code and docs cite gui.md §2.1 / §2.12. |

Tests after the fix round (one run each):

- macOS (`build/l1`): build without new warnings; full `ctest` 29/29 (`gpusolver_schema_validate` skipped as on
  main); `ctest -R "gpusolver_app|isolver"` 17/17; token lint OK (color 72, font 62, layout_px 740,
  color_scheme 9; unchanged). Stub `--gate`: 0 failures, 100 PASS, 49 s (load 3.1 at start); `perf-popup`
  info; `status-bar` "Connected: hybrid (stub), 12 threads, Balanced", strip y 0; `menu-shortcuts` and
  `native-menu-keys` 59/59, `native-menu-click` 55/55. `--e2e`: 0 failures, 14 PASS, 10 s.
- Linux arm64 (Docker `gpusolver-gui:24.04`, Xvfb): build 290 s, no compiler warnings (4 Cargo manifest
  notes); `ctest -R "gpusolver_app|isolver"` 17/17; `--smoke` PASS; `--gate` 0 failures, 98 PASS, 44 s
  (`perf-popup` PASS, strip y 40, `theme-switch` PASS); `--e2e` 0 failures, 14 PASS, 23 s. The first Linux
  run failed `perf-popup` only (the tab strip's hover change was counted as part of the popup); fixed in
  2b9dfa5 and rerun.

Screenshots of the fix round (not committed): macOS
`/private/tmp/claude-501/s/590796259784/scratchpad/claude_l1/fix_gate/` (`l1_{browser,tree}_{dark,light}.png`,
`u3_stale.png`, `s1_tooltip.png`), Linux `/private/tmp/claude-501/s/590796259784/scratchpad/claude_l1/fix_linux/shots/`
(the same plus `l1_perf_popup.png`, `s1_shortcuts.png`).
