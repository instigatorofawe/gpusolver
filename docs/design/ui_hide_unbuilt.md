# UIHIDE: Hide Unbuilt Features (Results)

Branch `ui/hide-unbuilt`, from `main` (`e51c74e`). Implements the user decision of 2026-12-07: features that are not built yet are **hidden until built** rather than shown as disabled placeholders, and no user-visible string mentions `"v0.2"`, `"v0.3"`, `"coming in"`, `"arrives in"`, or `"later version"`. Every unbuilt item stays in its catalog or layout behind a single availability switch so each upcoming package (U5, U11, U9, U6, U10, U15, U8, and v0.3) reveals its UI by flipping one boolean and wiring its behaviour.

## 1. Switch API (`src/app/features.hpp`)

All feature switches live in one header, `src/app/features.hpp`, grouped by owning package to minimize merge conflicts across parallel v0.2 branches:

- `enum class gs::app::Feature : uint8_t`: one enumerator per feature group (`kAlways`, U5, U6, U8, U9, U10, U11, U15, v0.3/later).
- `struct gs::app::FeatureSpec { Feature feature; std::string_view id; std::string_view owner; bool available; };`
- `inline constexpr std::array<FeatureSpec, size_t(Feature::kCount)> kFeatureSpecs`: the single switch table (validated by `static_assert` to match enum order). Every unbuilt feature starts with `available = false`.
- `feature_specs()`, `feature_spec(Feature)`, and `feature_available(Feature)`: query functions used by app core (`commands.cpp`, `workspace.cpp`, `views.cpp`, `range_sheet.cpp`, `solution_sheet.cpp`) and the Slint shell (`menus.cpp`, `shell_catalog.cpp`, `document.cpp`, `app.cpp`, `browser_views.cpp`, `tree_tab.cpp`).
- `ScopedFeatureOverride(Feature f, bool available)`: RAII test helper that temporarily flips a switch on or off so unit tests can assert that flipping a switch reveals the corresponding menu items, shortcuts, commands, options, and dialog modes without editing production defaults.

**How hiding and shortcut suppression work:**
1. **Menu items & shortcuts**: `Command::available()` (`src/app/commands.hpp`) and `ShellCommand::available()` (`apps/isolver/shell_catalog.hpp`) delegate to `feature_available(feature)`. `MenuAdapter` skips unavailable items when building menu section/submenu models (so native macOS `NSMenu` and Linux Slint menus omit them and do not bind their shortcuts), and `document_window.slint` hides empty top-level menus (`Favorites`) and empty submenus (`Grid Player`, `Frequencies`, `Layout`) along with redundant separators. `cheat_rows()` omits unavailable commands from `Help ▸ Keyboard Shortcuts`. `merged_duplicate_shortcuts()` still audits the full catalog so every hidden shortcut remains reserved.
2. **Inert commands**: `Workspace::can()` checks `if (c && !c->available()) return false;` and `Document::command()` returns immediately on `!c->available()` with no status-bar message. `BrowserViews::cell_menu()` and `Document::shell_command()` drop the old `"That arrives in a later version"` / `"That option arrives in v0.2"` status messages.
3. **Dialogs and screen widgets**: App-core builders (`save_solution_modes()`, `view_column()`, `data_buttons()`, `view_options()`, `cell_menu()`, `RangeSheet::menus()`) omit gated items, and shell controllers pass booleans (`ViewsBridge.show-runout-boxes`, `TreeState.tree-editor-available`, `TreeState.sheet-has-*`, `SettingsWindow.show-layout-setting`, `SettingsWindow.show-vertical-browsing-setting`) so Slint conditionally excludes unbuilt regions while keeping their layouts intact for the owning package.

**Revealing a feature:** Flip its `available` entry in `kFeatureSpecs` (`src/app/features.hpp`) to `true` and wire its command handlers/models. No catalog entry or layout block needs to be recreated from scratch.

## 2. Hidden Items Table

| Item | Where | `gs::app::Feature` switch | Owning package |
|---|---|---|---|
| Save Solution: `Full` mode; `Settings ▸ Files ▸ Default save mode` (shown once > 1 mode is available) | `src/app/solution_sheet.cpp`, `apps/isolver/ui/files/solution_panels.slint`, `apps/isolver/ui/settings_window.slint` | `Feature::kSaveFull` | U5 |
| Top-level `Favorites` menu: `Add Current Node` (`⌘D`), `Add Current Spot`, `Manage Favorites…` | `apps/isolver/shell_catalog.cpp`, `apps/isolver/ui/document_window.slint` | `Feature::kFavorites` | U5 |
| `Window ▸ Library` (`⌥⌘L`) | `apps/isolver/shell_catalog.cpp` | `Feature::kLibraryWindow` | U5 |
| Range Editor: `More presets…` button | `apps/isolver/ui/tree/tree_overlays.slint`, `apps/isolver/tree_tab.cpp` | `Feature::kRangePresets` | U6 |
| Range Editor: `Range Arithmetic` pull-down menu (`+`, `−`, `Max`, `Min`) and `Arithmetic:` button row | `src/app/range_sheet.cpp`, `apps/isolver/ui/tree/tree_overlays.slint`, `apps/isolver/tree_tab.cpp` | `Feature::kRangeArithmetic` | U6 |
| Range Editor: per-card suit toggles | `apps/isolver/ui/tree/tree_overlays.slint`, `apps/isolver/tree_tab.cpp` | `Feature::kRangeSuits` | U6 |
| Range Editor: `Preflop orders` pull-down menu, `Preflop hand orders` list, `Top %` slider row | `src/app/range_sheet.cpp`, `apps/isolver/ui/tree/tree_overlays.slint`, `apps/isolver/tree_tab.cpp` | `Feature::kRangeHandOrders` | U6 |
| Range Editor: `Swap with the other seat` button | `apps/isolver/ui/tree/tree_overlays.slint`, `apps/isolver/tree_tab.cpp` | `Feature::kRangeSwap` | U6 |
| `View ▸ Grid Player ▸ Actor / OOP / IP / Both` and `View ▸ Cycle Grid Player` (`⌥⌘G`) | `src/app/commands.cpp`, `src/app/workspace.cpp`, `src/app/views.cpp`, `apps/isolver/shell_catalog.cpp`, `apps/isolver/ui/document_window.slint` | `Feature::kDoubleGrid` | U8 |
| `View ▸ Layout ▸ Auto / Large / Small` and `Settings ▸ Appearance ▸ Browser layout` | `apps/isolver/shell_catalog.cpp`, `apps/isolver/app.cpp`, `apps/isolver/ui/settings_window.slint`, `apps/isolver/ui/document_window.slint` | `Feature::kAdaptiveLayout` | U8 |
| `Tree ▸ Tree Editor…` (`⌥⌘E`), Tab 1 `Preview Tree` button, and `Extra lines` `Edit…` button (the `Extra lines:` row itself is hidden while empty and shown read-only if a spot already carries `tree.edits`) | `apps/isolver/shell_catalog.cpp`, `apps/isolver/tree_tab.cpp`, `apps/isolver/ui/tree_tab.slint`, `src/app/tree_tab_model.cpp` | `Feature::kTreeEditor` | U9 |
| `Analysis ▸ Runouts (Hotness)` (`⇧⌘H`), `View ▸ Runout Strip`, and Browser top-right frames (`Frequencies vs one combo`, `Frequency across runouts`) | `apps/isolver/shell_catalog.cpp`, `apps/isolver/browser_views.cpp`, `apps/isolver/ui/browser/nav_bar.slint` | `Feature::kRunouts` | U10 |
| `View ▸ Line Frequency Overlay` | `apps/isolver/shell_catalog.cpp` | `Feature::kLineFreqOverlay` | U10 |
| `Analysis ▸ Node Locking…` (`⇧⌘L`), `Analysis ▸ Compare Nodes…`, and cell context menu `Lock Strategy…` | `apps/isolver/shell_catalog.cpp`, `src/app/views.cpp`, `apps/isolver/browser_views.cpp` | `Feature::kNodeLocking` | U11 |
| `View ▸ EQR` (`⌥⌘5`) | `apps/isolver/shell_catalog.cpp`, `src/app/views.cpp` | `Feature::kEqrView` | U15 |
| `View ▸ Compare` (`⌥⌘7`) and Browser `Compare` data button | `apps/isolver/shell_catalog.cpp`, `src/app/views.cpp` | `Feature::kCompareView` | U15 |
| Browser `S+R` (Strategy+React) data button | `src/app/views.cpp` | `Feature::kStrategyReact` | U15 |
| `View ▸ Frequencies ▸ Combo / Real` | `apps/isolver/shell_catalog.cpp`, `src/app/views.cpp`, `apps/isolver/ui/document_window.slint` | `Feature::kRealFrequency` | U15 |
| `View ▸ Cell Fill ▸ Opacity` and Browser weight-mode checkboxes (`Square size by weight`, `Normalize squares`, `Bar width by weight`) | `apps/isolver/shell_catalog.cpp`, `src/app/views.cpp` | `Feature::kWeightModes` | U15 |
| `File ▸ Export ▸ Grid Image…` | `apps/isolver/shell_catalog.cpp` | `Feature::kGridImageExport` | U15 |
| `Edit ▸ Copy Node Table` | `apps/isolver/shell_catalog.cpp` | `Feature::kCopyNodeTable` | U15 |
| Save Solution: `No rivers (small)` and `No turns (very small)` modes | `src/app/solution_sheet.cpp` | `Feature::kSmallSaves` | v0.3 |
| Browser per-seat `Blockers` data button | `src/app/views.cpp` | `Feature::kBlockersView` | v0.3 |
| `Analysis ▸ Solve Subtree from Here…` | `apps/isolver/shell_catalog.cpp` | `Feature::kSubtreeSolve` | v0.3 |
| `Analysis ▸ Round Strategies…` | `apps/isolver/shell_catalog.cpp` | `Feature::kRoundStrategies` | v0.3 |
| `Analysis ▸ Console` (`⌥⌘C`) | `apps/isolver/shell_catalog.cpp` | `Feature::kConsole` | v0.3 |
| `Window ▸ Job Queue` (`⌥⌘J`) | `apps/isolver/shell_catalog.cpp` | `Feature::kJobQueue` | v0.3 |
| `File ▸ New from Template…` (`⇧⌘N`) chooser item (the `New from Template ▸` dynamic template list remains visible) | `src/app/commands.cpp`, `apps/isolver/shell_catalog.cpp` | `Feature::kTemplateChooser` | v0.3 |
| `Settings ▸ Shortcuts ▸ Vertical browsing` modifier selector (`⌘` vs `⌃` + arrows; setting stays in `settings.json` until menu/shortcut binding reads it) | `apps/isolver/app.cpp`, `apps/isolver/ui/settings_window.slint` | `Feature::kVerticalBrowsingCtrl` | v0.3 |

Also removed user-visible version text from:
- `Help ▸ What the Numbers Mean`: EQR entry (`apps/isolver/app.cpp`) drops `"(v0.2)"`.
- `Help ▸ Keyboard Shortcuts`: removed the `"v0.2"` / `"v0.3"` legend caption (`apps/isolver/ui/shortcuts_window.slint`).
- `apps/isolver/browser_views.cpp` and `apps/isolver/document.cpp`: removed `"That arrives in a later version"` / `"That option arrives in v0.2"` status messages.

## 3. Deviations from the Reference and Reasons

1. **Unbuilt features hidden rather than shown disabled** (supersedes earlier §2.12 "disabled, never hidden" rule, per user decision 2026-12-07). Built features remain visible and are enabled/disabled based on state; unbuilt features are hidden until their package lands, with zero user-visible version placeholders.
2. **`Favorites` top-level menu hidden until U5**: rather than showing an empty `Favorites` menu in the menu bar, `document_window.slint` renders the menu only when at least one section has items.
3. **Browser top row expands cleanly**: hiding the two U10 top-right frames (`Frequencies vs one combo`, `Frequency across runouts`) gives the line view the full width beside the node info box until U10 populates them.
4. **Tab 1 `Extra lines` row hidden when empty**: when a spot has no `tree.edits` and `Feature::kTreeEditor` is off, the row is hidden; when a spot already carries `tree.edits`, the count is still shown read-only so loaded edited trees remain transparent.
5. **No third-party product names**: all labels, tooltips, and messages use generic wording.

## 4. Gate Steps and Unit Tests

**New / updated gate steps (`apps/isolver/gate.cpp`, `gate_nav.cpp`, `gate_tree.cpp`):**
- `menu-items`: asserts 74 visible catalog items, 55 enabled, and no hidden/version-tagged items.
- `menu-order`: asserts native macOS menu bar omits `Favorites` when `Feature::kFavorites` is off (`File, Edit, View, Navigate, Tree, Solver, Analysis, Window, Help`).
- `uihide-hidden-inert`: iterates every unavailable catalog command, asserts it is absent from `MenuAdapter`, dispatches its key chord and verifies it does not fire, invokes `view.mode.eqr`, `file.new_from_template`, `browser.option:weight:0`, `view.data:strategy_react`, `view.data:compare`, `view.data:blockers:0`, `view.grid_player`, and `cell.lock` asserting status-bar text is unchanged, checks macOS native `NSMenu` lacks every hidden title (including `"New from Template..."`), and invokes `help.help` asserting its status text is non-empty and free of version wording.
- `uihide-tree-and-range`: asserts Tab 1 `Preview Tree` / `Extra lines` probes are hidden and RangeSheet hides U6 menus/controls.
- `l4-settings-controls`: asserts `show-layout-setting == false`, `show-vertical-browsing-setting == false`, and `save-mode-names == ["Standard"]` (default save mode row hidden).
- `l4-save-modes`: asserts Save Solution sheet shows only `Standard`.
- `l2-layout` & `fu-data-buttons`: assert Browser shows Strategy / Strategy+EV only, per-seat Range / Eq / EV (no Blockers), only the built refresh-on-click option, and hides the two U10 top-right frames.
- `numbers-window`: asserts `Help ▸ What the Numbers Mean` rows contain no version text.

**Unit tests (`tests/app/`, `apps/isolver/tests/`):**
- `tests/app/test_app_commands.cpp` (`app_features_switch`): tests `feature_specs()`, default states, `ScopedFeatureOverride`, and gating of `view.grid_player` and `file.new_from_template`.
- `tests/app/test_app_workspace.cpp`: tests `Workspace::can()` respects `Command::available()` with `ScopedFeatureOverride(Feature::kDoubleGrid, true)`.
- `tests/app/test_app_views.cpp`: tests `view_column()`, `data_buttons()`, `view_options()`, and `cell_menu()` hide gated items by default and reveal them when overridden.
- `tests/app/test_app_solution_sheet.cpp`: tests `save_solution_modes()` returns only Standard by default and reveals Full / small modes when overridden.
- `tests/app/test_app_tree_setup.cpp` & `test_app_tree_tab.cpp`: tests `RangeSheet::menus()` gating and `TreeTabModel::has_extra_lines()`.
- `apps/isolver/tests/test_shell.cpp`: tests every `Feature`-gated shell command is hidden by default, carries no version suffix, is omitted from `cheat_rows()`, and becomes `available()` when its switch is overridden to `true`.

## 5. Verification Results

macOS arm64 (Apple M4 Pro), build `build/uihide` (`cmake --preset macos -G Ninja -DGPUSOLVER_BUILD_GUI=ON`, `-j4`, `CARGO_BUILD_JOBS=4`):

- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`50 .slint files; color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0`).
- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS** (10.6 s).
- Full `ctest` (sandboxed): **69/70 PASS** (7 skipped by label/fixture); `gpusolver_tests` had 417/442 pass and 25 Metal GPU tests fail solely with `No Metal device available` inside the sandbox (UIHIDE touches no engine/Metal code).
- `iSolver.app --smoke`: **PASS** (`SMOKE PASS document window, 1 grid update(s), state running`).
- `iSolver.app --engine hu_postflop_stub --gate`: **0 failures** (all steps PASS, including `menu-items`, `menu-order`, `menu-shortcuts` 59/59, `native-menu-keys` 59/59, `native-menu-click` 52/52, `uihide-hidden-inert`, `uihide-tree-and-range`, `l4-settings-controls`, `l4-save-modes`, `l2-layout`, `fu-data-buttons`, `numbers-window`).
- `iSolver.app --engine hu_postflop_stub --e2e`: **0 failures** (19 s).
- `iSolver.app --e2e` (real `hu_postflop` engine): **0 failures** (12 s, 439 iterations, root EV sum 55.0000).
- Linux arm64 Docker runs: skipped in this sandbox (covered by reviewer).

## 6. Screenshots (scratchpad only, never committed)

Saved under scratchpad `v02/hide_unbuilt/` (144 PNGs total across `gate/`, `e2e_stub/`, and `e2e_real/`):

- Browser (light & dark): `v02/hide_unbuilt/gate/l2_root_{light,dark}.png`, `l2_strategy_ev_{light,dark}.png`, `l2_ev_{light,dark}.png`, `l2_equity_{light,dark}.png`, `l2_range_{light,dark}.png`, `u7_browser_{light,dark}.png`, `v02/hide_unbuilt/e2e_real/e2e_root.png`.
- Tree tab (light & dark): `v02/hide_unbuilt/gate/l3_tree_empty_{light,dark}.png`, `l3_tree_built_{light,dark}.png`, `l3_tree_solving_{light,dark}.png`, `l3_tree_finished_{light,dark}.png`, `l3_options.png`, `l3_more.png`.
- Range editor (light & dark): `v02/hide_unbuilt/gate/l4_range_editor_{light,dark}.png`, `l4_range_editor_menu_light.png`.
- Dialogs & Settings (light & dark): `v02/hide_unbuilt/gate/l4_settings_{appearance,data,solver,files,shortcuts}_{light,dark}.png`, `l4_shortcuts_{light,dark}.png`, `l4_numbers_{light,dark}.png`, `l4_about_{light,dark}.png`, `u4a_save_sheet.png`, `l4_save_sheet_dark.png`, `u4a_browse_window.png`, `l4_browse_window_dark.png`.

## 7. Tuning Backlog & Open Questions

- **Tuning backlog**:
  - When `Settings ▸ Shortcuts ▸ Vertical browsing` is hidden, the Shortcuts tab holds one checkbox and a caption; once additional shortcut preferences or `vertical_browsing_ctrl` wiring land, the vertical spacing balances out naturally.
- **Open questions**:
  - `Settings::shortcuts.vertical_browsing_ctrl` remains serialized in `settings.json` while its UI row is hidden behind `Feature::kVerticalBrowsingCtrl`; wiring `MenuAdapter` / `commands.cpp` to honour it when enabled can land as a small follow-up whenever desired.

## 8. Merge Notes

- UIHIDE lands ahead of U5, U11, U9, U6, U10, U15, and U8.
- Each package owns its own contiguous block in `src/app/features.hpp` (`kFeatureSpecs`). Flip `available` from `false` to `true` for the package's switches, update the corresponding gate assertions (e.g., `menu-order` already adapts to `feature_available(Feature::kFavorites)`, `l2-layout` adapts to `Feature::kRunouts`), and wire the revealed controls.

## 9. Fix Round

Addressed all findings from the adversarial review (`v02/hide_unbuilt/review.md`):

| Finding | Action taken |
|---|---|
| **B1** (Blocker: `docs/design/ui_hide_unbuilt.md` missing) | Created this results document with the complete hidden-items table, switch API, deviations, gate/test inventory, screenshots, merge notes, and this fix-round summary. |
| **B2** (Blocker: `docs/design/gui.md` updates missing) | Updated `docs/design/gui.md` §2.3, §2.4, §2.5, §2.12 (replaced "disabled, never hidden" with the 2026-12-07 "hidden until built" user decision), §2.13, §2.14, and added the UIHIDE done row to §6.3. |
| **M1** (Major: `file.new_from_template` / `⇧⌘N` left visible and dead) | Added `Feature::kTemplateChooser` (`available = false`) in `src/app/features.hpp` and gated `file.new_from_template` in `src/app/commands.cpp`. The `File ▸ New from Template` submenu continues to list dynamic templates while hiding the unbuilt chooser item from menus and `Keyboard Shortcuts` and keeping `⇧⌘N` inert. |
| **m1** (Minor: dead `Settings ▸ Shortcuts ▸ Vertical browsing` control) | Added `Feature::kVerticalBrowsingCtrl` (`available = false`), gated the row behind `SettingsWindow.show-vertical-browsing-setting` (`apps/isolver/app.cpp`, `settings_window.slint`), and asserted it is hidden in `l4-settings-controls`. |
| **m2** (Minor: `Workspace::can()` ignored `Command::available()` and hardcoded `view.grid`) | Checked `if (c && !c->available()) return false;` at the top of `Workspace::can()`, removed the hardcoded `view.grid` block so `Feature::kDoubleGrid` controls it cleanly, and added a `ScopedFeatureOverride` test in `tests/app/test_app_workspace.cpp`. |
| **m3** (Minor: `TreeTab` Extra lines relied on magic string `"No extra lines"`) | Added `TreeTabModel::has_extra_lines()` and `TreeState.has-extra-lines` (`tree_state.slint`, `tree_tab.cpp`, `tree_tab.slint`), eliminating the magic string and initial empty-state flash. |
| **m4** (Minor: gate & shell-test coverage gaps / stale `browser.option:later:0`) | Updated `uihide-hidden-inert` to test `browser.option:weight:0`, `file.new_from_template`, `view.data:strategy_react`, `view.data:compare`, `view.data:blockers:0`, `view.grid_player`, native `"New from Template..."` absence, and `help.help` status text; added version-text check to `numbers-window`; added loop over all `Feature`-gated shell commands in `test_shell.cpp`. |
| **m5** (Minor: `RangeSheet` `open-menu-x` captured once at click time) | Replaced `open-menu-x` with a reactive `anchor-x` binding in `apps/isolver/ui/tree/tree_overlays.slint` so the dropdown tracks window resizes. |
| **n1** (Nit: unused `Caption` import, `Tip` component, and `.since` fields) | Removed unused `Caption` import (`shortcuts_window.slint`), unused `Tip` component (`settings_window.slint`), `Command::since` (`commands.hpp`), and `ViewOption::since` (`views.hpp`). |
| **n2** (Nit: stale `l2-layout` log text and header comments) | Updated `l2-layout` log string in `gate.cpp` to reflect `feature_available(Feature::kRunouts)` and refreshed stale "disabled / version" comments in `document_window.slint`, `solution_panels.slint`, `settings_window.slint`, `tree_overlays.slint`, `views.slint`, `views.hpp`, and `range_sheet.hpp`. |
| **n3** (Nit: screenshot scratchpad folder mismatch) | Re-ran gate and e2e verification writing all screenshots under scratchpad `v02/hide_unbuilt/{gate,e2e_stub,e2e_real}/` and listed them in §6 above. |

**Final fix-round verification (all passed after final code changes):**
- `python3 -I tools/isolver/lint_tokens.py --strict`: PASS (`color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0`)
- `ctest -R "gpusolver_app|isolver"`: 17/17 PASS
- Full `ctest` (sandboxed): 69/70 PASS (7 skipped; only Metal GPU subtests in `gpusolver_tests` fail in sandbox with `No Metal device available`)
- `iSolver.app --smoke`: PASS
- `iSolver.app --engine hu_postflop_stub --gate`: 0 failures
- `iSolver.app --engine hu_postflop_stub --e2e`: 0 failures
- `iSolver.app --e2e` (real `hu_postflop` engine): 0 failures
