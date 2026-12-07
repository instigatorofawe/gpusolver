# L2 + L4 integration (ui/integrate-l2-l4)

Branch `ui/integrate-l2-l4` from main 97b7a32. It merges the two reviewed layout packages in the plan's order,
**ui/l2-browser** (L2: the Browser layout, docs/design/ui_l2.md, tip 47ffde7) and then **ui/l4-dialogs** (L4:
the dialogs and the end of the token migration, docs/design/ui_l4.md, tip 120bf2b). It then applies both
packages' merge notes, makes the combo tiles show every combo at once, makes Light the default theme and fixes
the stub's `e2e-iso-compare` failure at its root. With it the layout packages L1–L4 are done
(ui_layout_plan.md §5).

## Commits

| Commit | What |
|---|---|
| `9f6b7aa` | Merge ui/l2-browser |
| `181a570` | Merge ui/l4-dialogs; token lint baseline regenerated |
| `9d05bea` | Both packages' merge notes (below); `Theme` / `PkStyle` deleted; token lint `--strict` |
| `c75cebb` | Stub backend serves an isomorphic card from its solved instance (e2e-iso-compare root cause) |
| `846f0b5` | Combo tiles: every combo at once in the app core's grid, Browser and range editor |
| `803e338` | Light is the default theme; a stored choice stays |
| `0e34420` | Gate: the tile scenes in both themes (and, until the fix round, the pointer moved off the Browser before the Save sheet) |
| `c8a4e66` | Range editor: blocked tiles muted throughout |
| `5a2f12e`, `f529403` | Docs: this file, gui.md / ui_layout_plan.md status, ux_tokens.md token rows; the Linux results |
| `5ca4b2e` … | The review's fix round (below) |

The fix round rewrote this branch's unpublished history once for commit hygiene (review nit 5): subjects of
about 70 characters with a body, and the old "Docs" commit split into its code part (`c8a4e66`) and its docs
part. The trees are unchanged (`git diff addcc86 f529403` is empty); the hashes before it were 4a23baf,
c73001d, b881cec, 2fc9c8b, 2920897, d88cda2, 5c7d5c9, 66d513b and addcc86.

## Conflicts and how they were resolved

| Where | Merge | Resolution |
|---|---|---|
| `apps/isolver/gate.cpp` | L4 | Both blocks kept: L4's `l4-dialog-themes` / `l4-settings-controls` steps, then L2's "S2 U4b, L2" comment and steps. |
| `docs/design/gui.md` menu table | L4 | Solver row from L2 (Show Log brings up the tree-building tab); Analysis row from L4 (Node Locking / Compare Nodes v0.2). |
| `tools/isolver/token_lint_baseline.json` | L4 | L4's side, then `lint_tokens.py --update-baseline` on the merged tree (never `--allow-increase`). |

After the L4 merge, `isolver_components_input` failed: its grey and folded-outline expectations were light
values while the testbed pins the dark theme. They now read the `GridColors` globals of the theme being checked
(see below).

## Merge notes applied (`9d05bea`)

- **Lock Strategy v0.2**: the node menu says "Lock Strategy… (v0.2)" (`src/app/views.cpp`). Node locking is
  U11, so it is v0.2, not v0.3 (L4's shell change).
- **Blocked cells** on `GridColors.blocked` / `GridColors.blocked-ink` in the strategy grid
  (`strategy_grid.slint`: background, label and corner ink) and the strategy cell (`strategy_cell.slint`), the
  same as L4's range grid. The combo tiles in both places do the same (step 3).
- **light-backdrop in L4's GridCellData builders**: not applicable. L4 builds no `GridCellData`. Its range grid
  has its own cell model, and that model's pair shading is the open issue below.
- **Folded outline**: a new light-theme value `GridColors.folded = Prim.n0` (white). Dark stays
  `Prim.folded-dark`. The white outline is distinct from the black hover outline and grid lines in light.
  The strategy grid's `folded-color` input is gone; the grid reads the token. The gallery checks the
  outline in both themes.
- **header-suit-colors removed**: from `nav_card_picker.slint`, `nav_state.slint`
  (`pick-header-suit-colors`), `browser_nav.cpp`, `component_adapters.{hpp,cpp}` (`header_suit_colors`,
  `kLightInk`) and `card_picker.slint`. The picker's headers use the deck's colours from `DataColors.suits`.
- **Theme / PkStyle deleted** (`ui/theme.slint`, `ui/components/style.slint`). Their last users moved to the
  tokens:
  - `components/board.slint` (`BoardSlots`): card size from `Size.control-h` and `Space`, `CardColors.face`,
    `Radius.chip`, the font clamped between `Type.caption` and `Type.display`.
  - `components/weight_bar.slint` (gallery only).
- **Gallery** follows the components' APIs: grid greys come from `GridColors.nir` / `nir-pair` with the cell's
  `light_backdrop`, and the folded check runs per theme.
- **L4 open issue 3** (the browser around the Save sheet and the browse banner in light): resolved by L2's
  token Browser. The Browser, the sheet's scrim and the "read-only" banner are light in light and dark in dark
  (`save_sheet_*`, `browse_banner_*` screenshots). A tooltip for the control under the pointer had stayed up
  over the sheet's Cancel / Save buttons in the screenshots, because no pointer event reaches the window when
  the sheet appears. The integration first moved the gate's pointer away; the fix round found it is app
  behaviour (a keyboard user sees it too) and fixed it in the app (below, review minor 3).
- **Lint**: T1 colour, T2 font, T3 weight and T5 colour scheme are at **zero in every file**, and the ctest
  runs the lint with `--strict`. Totals for colour / font / layout_px / colour scheme:

  | Tree | colour | font | layout_px | colour scheme |
  |---|---|---|---|---|
  | main 97b7a32 | 56 | 58 | 618 | 9 |
  | after L2 | 41 | 30 | 345 | 9 |
  | after L4 | 35 | 31 | 407 | 0 |
  | merged (181a570) | 20 | 3 | 134 | 0 |
  | now | **0** | **0** | **117** | **0** |

  The remaining layout `px` (T4 geometry, decision 15's per-file ratchet) is in these files:

  | File | layout px |
  |---|---|
  | `gallery.slint` | 88 |
  | `about_window.slint` | 6 |
  | `document_window.slint`, `path_dialog.slint`, `settings_window.slint` | 4 each |
  | `browser/nav_card_picker.slint`, `confirm_dialog.slint`, `files/solution_panels.slint`, `numbers_window.slint`, `shortcuts_window.slint` | 2 each |
  | `tree/tree_overlays.slint` | 1 |

## Combo tiles: every combo at once (`846f0b5`)

User decision at this integration: the tiles show every combo of the hovered (or pinned) class at once, with
no paging.

- **App core** (`src/app/pk_combo.{hpp,cpp}`):
  - `TileGrid tile_grid(int count)`: rows = ⌊√count⌋, columns = ⌈count / rows⌉. That gives suited 4 → 2 × 2,
    pairs 6 → 3 × 2 and offsuit 12 → 4 × 3, and any count gets a near-square grid that is wider than tall. No
    hand-kind or 13 × 13 constant is involved.
  - `ComboTiles` carries every tile and its `grid`. `pages`, `pager`, `per_page` and `page` are gone.
  - A tile's `cards` is a vector (any hand size). Its lines are `TileLine {label, value, swatch, color}`.
- **Browser** (`components/combo_detail.slint`, `browser/views.slint`, `browser_views.cpp`):
  - `ComboTiles` lays the tiles out in the core's columns × rows across the whole panel.
  - Each `ComboTile` steps its type down (Body when every line fits, else Caption) and shows as many lines
    as fit. The rest becomes a "+N" mark in the chip row, and the full text is in the tile's tooltip.
    (The review found action labels eliding to a bare "…" on offsuit tiles in Strategy+EV; the fix round's
    short labels fix it.)
  - The ‹ 1/3 › control and its callbacks are gone.
  - ⌥ freeze is unchanged.
  - Each tile reports its rectangle to `ViewsBridge.probes[100 + i]` (`views_slot::kTile0`, up to 64) when
    probes are on.
- **Range editor** (`tree/tree_overlays.slint`, `tree/tree_state.slint`, `tree_tab.cpp`): the same rule. The
  columns and rows come from `gs::app::tile_grid` (`TreeState.sheet-tile-columns` / `-rows`), the type steps
  down (Title / Body / Caption), and the paging is gone. Blocked tiles are muted throughout (rank, suits and
  "blocked" in `GridColors.blocked-ink`). In dark the grid ink and the deck's dark suits had vanished on the
  blocked background.
- **Tests**:
  - `app_pk_combo_tile_grid`: 4, 6, 12, 0, −3, 1, 16 and 24 tiles, plus the invariants for 1–300 tiles.
  - `app_pk_combo_tiles`, rewritten: T9s 2 × 2; QQ 6 tiles 3 × 2 with 3 blocked; AKo 12 unique tiles 4 × 3;
    the Strategy+EV, EV heat and none cases.
  - `app_tree_range_sheet_l4_select_all_and_tiles`: the editor's AKs / QQ / AKo grids.
  - Gate:
    - `l2-tiles-{suited,pair,offsuit}`: hover a class of each kind. Checks that the tile count equals the
      class's combo count, that columns × rows equal `tile_grid`, that every tile lies inside the panel
      (±0.5 px) and that no two tiles overlap.
    - `l2-tiles-freeze`: ⌥ held keeps the tiles on the class while the pointer moves; let go, they follow.
    - `l4-sheet-weight-tiles`: the editor's AA tiles are 3 × 2.
    - The tile scenes are also shot in both themes.

  At the gate's 1280 × 840 the tiles panel is 340 × 268. Tiles measure 164 × 117 for suited, 108 × 117 for a
  pair and 80 × 76 for offsuit. The two strategy lines fit in all three in Strategy; in Strategy+EV they did not
  (fix round).

## Default theme Light (`803e338`)

- `kDefaultUiTheme = UiTheme::kLight` (`src/app/settings.hpp`).
- **Migration**: no new schema step was needed, and none was added. Since schema 3 the theme is stored only
  once the user picks it (`Appearance::theme` is optional), and the 2 → 3 step already drops the value v2
  builds wrote on every save. So:
  - a stored `"light"` or `"dark"` in a schema 3 or 4 file is an explicit choice and is kept, Dark included;
  - an unpicked theme, which is not stored, follows the new default.

  A schema step would have had nothing to distinguish.
- Test `app_settings_theme_default_flip_keeps_a_choice` covers:
  - schema 3 and 4 files with `"dark"` load Dark and save it back;
  - `"light"` stays Light;
  - schema 4 and 3 files without a theme, a v2 `"dark"` and `{}` all get Light and do not store it.
- Docs: ux_tokens.md ("Theme default during the layout packages", "Defaults until the layout packages"). Every
  default of the token sheet is now in place: Light chrome, Warm, Red–green and the four-colour deck.
- The gate's own screenshots: the steps that pin a theme for a pair of shots restore the one they found. With
  Light the default, the "other theme" shots of L4's sheet and banner are now `*_dark`, and the default-theme
  shots (`u4a_*`) are light.

## e2e-iso-compare: root cause and fix (`c75cebb`)

**Symptom.** `--e2e` with `--engine hu_postflop_stub` failed `e2e-iso-compare` at max diff 2.337438.

**Which commit.** The failure is not from L2 or L4. It fails the same way on main's own build (build/gui), on
the L2 tip and on the integration before the fix. With the real engine (the default) it passes at max diff
0.000000 on all of them. L1/L3 and L4 had run the e2e with the real engine, and L2 ran it with the stub, which
is why only L2 reported it. The scenario step came in with aeaa951, written against the real engine. The bug it
exposes is in the **W0 stub backend (356e41f)**:
- for an isomorphic card (X/X/D7d, whose representative is D7c) the stub reported "solved as" the
  representative;
- but it served the iso card its own pseudo-random strategies, keyed by the literal path, and values, keyed by
  the literal board.

So the two "same" spots disagreed, unlike the engine, which solves the representative and permutes the combos
back.

**Fix.** The stub now does what the engine does:
- `StubGame::suit_perm(walk)` gives the permutation, and `resolved()` and the new helper share one walk
  (`resolve_walk`).
- `StubBackend::served(walk)` returns the solved walk and the permutation.
- `line()`, `node()` and `navigate()` take the header from the solved walk, keeping the display path, Pio id
  and board.
- Every per-combo array is permuted back to the display suits through `permute_suit(combo_hole(c), perm)`:
  reach, strategy, ev, equity, eqr, action_ev, matchups, present, made_category and draw_flags.

The tolerance is unchanged. The stub e2e now passes at max diff 0.000000.

**Tests.**
- New `api_stub_isomorphic_card_is_its_representative`:
  - X/X/D8d against X/X/D8c: aggregates and line frequencies, and per-combo data through the suit swap;
  - 8d's combos are blocked.
- The C7 seeds that walk an iso card were regenerated (byte-identical on a rerun): `line_X_B18_C_D8d_X`,
  `nav_X_B18_C_D8d`, `v02_nav_categories_X_B18_C_D8d`, `v02_nav_line_freq_X_B18_C_D8d_X` and
  `v02_runouts_X_B18_C_Dstar_X`. The fixtures README row for `nav_X_B18_C_D8d` was updated.

## Fix round (review of addcc86)

The review found no blocker or major issue: three minor issues from the integration, two pre-existing ones and
six nits. Each was checked against the code first.

| Finding | What was done | Commit |
|---|---|---|
| Minor 1: action labels collapse to "…" on offsuit tiles in Strategy+EV | Fixed. `TileLine::short_label` (the action's token: B18, X, C, F; EV, Eq, EQR, W). `ComboTile` measures label, short label and value at the tile's type size and shows the label when label and value fit side by side, else the short label, else (an action's line) the swatch alone. No bare "…" is left. On the 80 × 76 offsuit tiles in Strategy+EV, the Check line now reads "X 60% 28.58" and the Bet line shows its swatch with "40% 25.93". The tooltip still has every line in full | `854a8ff` |
| Minor 2: the gate checks only tile geometry | Fixed. Each tile line reports how it fits (`line-fit`: label, short, swatch only, value elided, or left for "+N") into `ViewsBridge.tile-fits` when the probes are on. Every L2 scene with tiles asserts no elided value and no unreported line (`l2-tiles-text-{light,dark}`). New scenes on the smallest tiles: Strategy+EV on an offsuit class (`l2-tiles-strategy-ev-*`), a node facing a bet (X/B18: Fold, Call, EV; `l2-tiles-more-*` reports the "+N" count, which depends on the window size) and the EV view. `l2-big` checks the tile text at 1920 × 1080 and is now also shot dark. The range editor's AKs (2 × 2) and AKo (4 × 3) are checked and shot in both themes (`l4-sheet-tiles-{suited,offsuit}`) | `2ab5523`, `fd95ce9` |
| Minor 3: the Save sheet's tooltip is app behaviour | Fixed in the app. `Document::drop_hover()` sends a pointer exit on the next event-loop turn when an in-window sheet opens: Save Solution, the card picker, the range editor, its Load / Save range dialogs and the config save sheet. The next pointer move hovers the sheet. The gate no longer moves the pointer before the sheet. New step `sheet-drops-tooltip`: the pointer rests on Go until its tooltip shows, ⌥⌘S opens the sheet, Escape closes it, and the area around Go must match the window before the tooltip. With the call removed it fails (506 pixels differ); with it, 0 | `fffc456` |
| Pre-existing 1: grid per-action numbers clip at 1920 × 1080 | Fixed. `GridModel::numbers_sample` is the numbers at their widest ("Bet 18 0.00" / "Check 0.00"). The grid measures it and scales the number type down, not below `Type.grid-num-min`, until it fits the cell's room below the label; numbers that would not fit even then are left out. `numbers-shown` is now the measured fit, so `l2-big` asserts it; at 1920 × 1080 the 68 px cells show the numbers whole at about 12 px | `fd95ce9` |
| Pre-existing 2: Combos tab Eq / EQR blank in Strategy | Not fixed (open issue 6). Asking for `kEquity` whenever the Combos tab is visible would run the engine's equity pass (about 1,000 river showdown sweeps on a flop node) on every navigation in Strategy. Hiding the columns when empty would make the table's layout depend on navigation history instead. Either is a product decision, and it is a main issue, not this branch's | – |
| Nit 1: the range editor's tile order differs from the Browser's | Fixed. One helper, `gs::app::tile_slot()`, orders both; `RangeSheet::combo_tiles` sorts by it | `5ca4b2e` |
| Nit 2: the offsuit 4 × 3 reads across suit groups | Fixed in the same helper: offsuit tiles are keyed by (the low card's suit among the other three) × 4 + (the high card's suit), so each column is one suit of the high card (A♠J♥ A♥J♠ A♦J♠ A♣J♠ / A♠J♦ …). Suited and pairs keep the matrix order. Unit tests check the AKo columns and the QQ rows; the gate checks the editor's first tiles | `5ca4b2e` |
| Nit 3: the gallery's folded check reads the token back | Fixed. It also asserts a WCAG non-text contrast of at least 3:1 between `GridColors.folded` and `nir` / `nir-pair` in both themes (now 3.54:1 at the least, light on nir-pair) | `06878d4` |
| Nit 4: stale gui.md text | Fixed: the menu note no longer says v0.3; the sketch says "⌥ freezes". gui.md also describes the tile labels and order, and the plan the measured numbers fit | `db1ac8c` |
| Nit 5: commit hygiene | Fixed. The branch's history was rewritten before the fix round (see Commits): subjects of about 70 characters with a body, the merges included, and the old "Docs" commit split into its code part and its docs part. Same trees | – |
| Nit 6: the "(Pio: …)" labels | No action: they wait for the user's decision (ui_layout_plan.md §6, open issue 3) | – |

Token lint: still colour 0, font 0, layout_px 117, colour scheme 0 (`--strict` OK); the fix round added no raw
`px` (the measurement helpers use `Stroke.hairline`, the grid's number size `Type.grid-num-min`). No two-seat,
13 × 13 or street constant was added to UI code; the gate's range editor hover uses `gs::app::kGridSize`.

### Tests after the fix round

| Check | macOS (build/int) | Linux arm64 Docker gpusolver-gui:24.04, xvfb 1600 × 1000 |
|---|---|---|
| Build | no new warnings (ld's duplicate `-lSystem` note as before) | clean in 334 s; only the Slint workspace's cargo manifest warning |
| Full ctest | 29/29 (schema_validate skipped) | 29/29 (same skip) |
| `ctest -R "gpusolver_app\|isolver"` | 17/17 | 17/17 |
| Lint `--strict` | OK: colour 0, font 0, layout_px 117, colour scheme 0 | OK, the same |
| Stub `--gate` | rc 0, 144 PASS, 0 failures, 121 s, window 1280 × 840 (AeroSpace did not resize it), load below 2 | rc 0, 142 PASS, 0 failures, 114 s |
| Tile text (Strategy+EV, AJo, 80 × 76) | Check "X 60%  28.58", Bet swatch + "40%  25.93", EV line; 0 elided | both actions swatch + value (Noto Sans is wider), EV line; 0 elided |
| `l2-big` numbers at 1920 × 1080 | fit at about 12 px | fit at about 10 px |
| `sheet-drops-tooltip` | 506 px of tooltip, 0 left after the sheet (the same step without the fix: 506 left, FAIL) | 660 px of tooltip, 0 left |
| Stub / real `--e2e` | 16 / 16 PASS, iso-compare 0.000000 on both | 16 / 16 PASS, 0.000000 on both |
| Stub `--smoke` | PASS (no theme stored) | PASS |

## Tests (before the fix round)

| Platform | Result |
|---|---|
| macOS build | no new warnings (the ld duplicate `-lSystem` / duplicate library notes are pre-existing) |
| macOS full ctest | all pass (schema_validate skipped as before) |
| macOS `ctest -R "gpusolver_app\|isolver"` | 17/17 |
| macOS lint | `lint_tokens.py --strict` OK (48 files; color 0, font 0, layout_px 117, color_scheme 0) |
| macOS `--gate` (stub) | 0 failures, 137 PASS (window 1280 × 840; AeroSpace did not tile it) |
| macOS `--e2e` | stub 16 PASS, real engine 16 PASS; e2e-iso-compare max diff 0.000000 on both |
| macOS `--smoke` (stub) | PASS |
| Linux arm64 Docker build | clean in 332 s; no warnings from our code (one cargo manifest warning from the Slint workspace, as before) |
| Linux full ctest / `ctest -R` / lint | 29/29 (schema_validate skipped) / 17/17 / `--strict` OK |
| Linux `--smoke` (stub) | PASS |
| Linux `--gate` (stub, xvfb 1600 × 1000) | rc 0, 135 PASS, 0 failures; the tile steps as on macOS (same tile sizes) |
| Linux `--e2e` | real engine 16 PASS, stub 16 PASS; e2e-iso-compare max diff 0.000000 on both |

## Screenshots (session scratchpad only, never committed)

`/private/tmp/claude-501/s/590796259784/scratchpad/l24int/shots/`, each in `_light` and `_dark`, refreshed from
the fix round's macOS gate (the Linux gate's set is in `shots/linux/`):
- `browser_root`, `browser_turn`, `browser_tiles_suited`, `browser_tiles_pair` and `browser_tiles_offsuit`;
- fix round: `browser_tiles_strategy_ev` (Strategy+EV, offsuit), `browser_tiles_facing` (X/B18, Strategy+EV,
  offsuit), `browser_tiles_ev` and `browser_big` (1920 × 1080: the grid's numbers and the tiles);
- the data views `browser_strategy_ev`, `browser_ev`, `browser_equity` and `browser_range`;
- `browser_picker`;
- `range_editor_pair` (AA hovered), and from the fix round `range_editor_suited` (AKs) and
  `range_editor_offsuit` (AKo);
- `settings_{appearance,data,solver,files,shortcuts}`;
- `save_sheet` and `browse_banner`;
- side-by-sides with the approved wireframes, not refreshed (made before the fix round):
  `side_by_side_browser` and `side_by_side_range_editor`.

## Open issues

1. **RangeGrid** (`components/range_grid.slint`, L4's range editor grid) still hard-codes 13 columns and finds
   pairs on the diagonal itself. The strategy grid takes both from the model (`GridCellData`). Move it onto
   the same cell model when U6 or a second hand space needs it.
2. **Layout px**: 117 raw `px` remain (table above), 88 of them in the gallery. The ratchet holds them.
3. **Labels with the reference product's name**: the "(Pio: …)" names in the Save Solution modes (L4) and the
   Pio node-id form (L2) are as the packages left them. Both packages flagged them for the user.
4. **Stub flop strategies are not suit-symmetric**: the stub's flop strategies are pseudo-random per combo. On
   an iso turn, the turn's reach (from the flop line) therefore differs from what a suit-symmetric solve would
   give. The e2e compares the iso card with its representative on the same line, so it is unaffected. Only the
   real engine is symmetric.
5. **Very large classes**: `tile_grid` handles any count, but a hand space with many combos per class
   (PLO) would shrink the tiles below the Caption size. That space will want a scrolling or summarised tile
   view; the gate's probes stop at 64 tiles and 8 lines per tile (`views_slot::kTileLineProbes`).
6. **Combos tab Eq / EQR in Strategy** (main, review pre-existing 2): the Strategy view does not ask for
   equity, so the columns are blank unless an earlier view at the node computed it. Asking for it in Strategy
   costs an equity pass per navigation; hiding empty columns makes the layout follow navigation history.
   The user's call.
7. **The smallest tiles drop the bet's label**: on an 80 × 76 offsuit tile in Strategy+EV, "B18" does not fit
   beside "40%  25.93", so the Bet line shows its swatch alone while Check keeps "X". This is the designed
   fallback (no "…"); on Linux (Noto Sans is wider) Check's "X" goes too, so both action lines show their
   swatch. A larger tiles panel, one space instead of two in "40%  25.93", or a two-line layout per action
   would keep the tokens.
