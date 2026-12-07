# L2: Browser layout (results)

Package L2 of the layout plan (ui_layout_plan.md §3.2 B1–B10), branch `ui/l2-browser` from main dd7a410.
The Browser tab now has Pio's three-column layout on the design tokens. gui.md §2.5 describes the result.
Screenshots, logs and the side-by-side with the wireframe are in the session scratchpad only.

## 1. What changed, per scope item

- **Node info box, top left** (`ui/browser/node_info.slint`):
  - The heading reads "OOP (BB) Decision", or "Turn card" / "River card" at a chance node (`NodeValues::heading`).
  - The node id shows as text. A click or ⌘L turns it into the field, which accepts either form.
  - A right click offers three copies:
    - Copy Node ID (Pio form): `browser.copy_node_id:pio`
    - Copy Node ID (canonical): `browser.copy_node_id:canonical`
    - Copy Link to Node: `browser.copy_node_link`, built by `gs::app::node_link`, as `isolver://open?sol=…&file=…&path=…`. It is disabled until the solution has an id, and then shows a status message.
  - The Board button runs `nav.choose_card`.
  - The board's cards are drawn in the deck's colours. Clicking a card dealt on this line opens the picker at the chance box that dealt it (`gs::app::board_card_boxes`). Clicking a card of the spot's own board shows a status note pointing to the tree-building tab.
  - Below that come the pot with each seat's chips ("Pot 55 (OOP 27 · IP 27)"), the stacks, and the muted stamps "strategy @ it N · values @ it N" with [Refresh].
  - Seats and cards are lists from the model.
- **Chip line view** (`components/line_view.slint`):
  - A Root chip, then one column per decision with one chip per action. Chips show no frequencies; the action taken on this line is yellow (`GridColors.taken`).
  - A chance column has a card chip: the dealt card, or "?" until one is dealt. "~" marks an isomorphic card.
  - The view scrolls horizontally and keeps the end in view (`keep-end()`).
  - The ‹ › buttons are gone. Back and Forward are ⌘[ ⌘] and the Navigate menu.
  - Geometry for the gate is exported: `line-x`, `line-pitch`, `line-chip-top`, `line-card-width`, `line-card-height`.
- **Two frames**, "Frequencies vs one combo" and "Frequency across runouts", sit top right with the note "Arrives in v0.2". U10 fills them.
- **Grid**:
  - It sits at x 0–47 % of the content width with near-square cells (about 45 × 46 px at 1280 × 840).
  - Cell anatomy:
    - black 1 px lines (`GridColors.line`)
    - regular-weight labels at clamp(0.30 × cell height, 9, 18) px
    - per-action numbers ("Bet 18 0.52 / Check 0.48", `GridCell::numbers`) in cells at least 64 px wide, when Settings ▸ Appearance ▸ action numbers is on
    - grid greys for classes out of range and for the part of an in-range cell above its weight (pairs lighter)
    - board-blocked classes hatched
    - outlines for folded hands, selection, focus, pin and hover
  - The column count comes from the model (`ViewsBridge.grid-columns`, rows derived from the cell count).
- **Middle column** (`ui/browser/views.slint`):
  - **Data buttons** (`gs::app::data_buttons`): Strategy, Strategy+EV, Strategy+React (disabled, v0.2) and Compare (disabled, v0.2), then a Range / Equity / EV row per seat of the node. The ids are `view.data:strategy`, `…:strategy_ev`, `…:range:<seat>`, `…:equity:<seat>`, `…:ev:<seat>`. They are window commands in `Workspace`, so they change the same view state (saved with the window) as ⌥⌘1–7 and the View menu.
  - **Options:**
    - "Update the tiles on click only" toggles `data.refresh_on_hover` and is wired.
    - Square size by weight, Normalize squares and Bar width by weight are disabled with tooltips (U15).
    - The suit filter rows are disabled with a tooltip (U7). There is one row per hole card, from `gs::app::suit_filter_rows(kHoldemHandCards)`.
  - **Graph slot:** a framed "Values" table per seat (combos, EV, Eq, EQR) with the values note, until U7's graph.
  - **Combo tiles** (`ComboTiles` in `components/combo_detail.slint`, data from `gs::app::combo_tiles`):
    - 2 × 2 tiles of the hovered or pinned class: cards, strategy bar, and per-action frequencies (plus EV in Strategy+EV; EV / Eq / EQR / Weight in the value views, heat-filled).
    - Blocked combos are hatched with the reason.
    - Pairs and offsuit hands page with ‹ ›. A new class starts on page 1, and ⌥ freezes the tiles.
- **Right column:**
  - Action boxes (`components/action_summary.slint`) filled with the action colour: label, combos, frequency, and EV in Strategy+EV. The range's strategy bar sits under them.
  - Click filters the grid, ⌘-click adds, and keyboard focus and Escape behave as before.
  - Under the boxes are the tabs Range Explorer (a frame with a short note until U7) | Combos (the per-combo table, `ComboDetail` with `show-matrix: false`). Combos is the default tab.
- **Removed:**
  - the NODE and VIEW columns
  - the log dock and the window's bottom log pane. Solver ▸ Show Log is now a plain command that switches to the tree-building tab.
  - the units, frequency and folded-hands on-screen controls. They live on in View ▸ Units (Space), View ▸ Frequencies and View ▸ Show Folded Hands.
  - the grid-player segment. The seat rows of the data buttons replace it. View ▸ Grid Player and ⌥⌘G stay in the menu, disabled, until U8 drops the submenu and gives ⌥⌘G to Double Grid (D44); see §9.
  - the back and forward buttons
  - The panels menu reads Graph, Combo Tiles, and Range Explorer and Combos.
- **Defaults flipped** (`src/app/settings.*`, schema 4): Warm, Red–green and the four-colour deck. The v3→v4 migration drops stored `classic`, `standard` and `four_colour_deck: false`. Earlier builds wrote those values on every save, so they were never real choices. The Range view's legend uses the yellow range ramp with Red–green.
- **Kept:**
  - every key and mouse behaviour: 1–9, ⌫, Esc levels, Space, ⌘[ ⌘], ⌥⌘↑, typing a card, hover / pin / select / ⌥ freeze, cell context menu, action filter, and Combos sort and Copy
  - every S0–S3, L1 and L3 gate and e2e step
  - The steps that used removed widgets now go through their replacements; see §5.
- **Tokens:** every rewritten file is on the tokens (no colour or font literals; type scale and spacing tokens). The lint baseline dropped for 18 entries.
  - Files at zero: `views`, `browser_tab`, `nav_bar`, `nav_state`, `action_summary`, `combo_detail`, `heat_map`, `line_view`, `strategy_cell`, `strategy_grid`.
  - `nav_card_picker` has 2 px left (its fixed popover size).
  - `document_window` went from 5 px to 4.

## 2. Commits

| Commit | What |
|---|---|
| b0eae34 | Flip the data-colour defaults to Warm, Red-green and the four-colour deck (settings schema 4 + migration) |
| d9433e6 | Browser layout models: data buttons, combo tiles, node info lines, right-column tabs, Show Log → tree tab |
| 360d5b0 | Node links, board card boxes, suit filter rows; `view.data:*` as window commands |
| 780866f | Browser components on the tokens (grid, cell, heat legend, action boxes, chip line, combo tiles); component tests |
| 07c175b | The three-column layout (Slint + BrowserViews + Document wiring, probes) |
| 65753a2 | Gate: U4b steps through the new controls, the new l2-* steps, lint baseline |
| (this file) | Docs: gui.md §2.5 revised, ux_tokens.md defaults note, ui_l2.md |

## 3. Screenshots (scratchpad only)

`claude_l2/shots/` under the session scratchpad holds these images. They come from the macOS stub gate, at 1280 × 840 logical.

| Image | Shows |
|---|---|
| `l2_{root,strategy_ev,ev,equity,range,turn,picker}_{light,dark}.png` | each data view at the root with the tiles of a hovered class, the turn, and the picker, in both themes |
| `l2_tiles_hover.png`, `l2_turn.png`, `l2_picker.png`, `l2_range_explorer.png` | the tiles, the turn's four cards, the picker opened from the turn's card chip, and the Range Explorer tab |
| `u4b_ev_view.png`, `u4b_range_view.png`, `u4b_folded_hands.png`, `u4b_okabe_ito.png` | the U4b steps on the new layout |
| `gallery_p0…p7_*.png` | the component gallery (L4's testbed, which still renders the token components light on its legacy dark background; see §7) |
| `side_by_side_wire_vs_l2.png` | the wireframe (`pio_layout/wire_browser.png`) next to `l2_root_light.png` |

Dialogs: the picker appears in the screens above. Settings, About and the path dialog belong to L4 and L1, and L2 left them unchanged. Their gate screenshots (`s1_*`) are in the gate directory.

## 4. Deviations from the brief and why

- **"Refresh on new selection" is worded as "Update the tiles on click only".** It is the existing `refresh_on_hover` setting inverted, and the box is checked when hover updates are off. The wording describes what happens in our app. Pio's label would read as the opposite of our setting's polarity.
- **The node id stays a `LineEdit` under a text overlay** instead of a label that becomes a field. The field always exists, so ⌘L, typing and the gate's focus checks keep working. The overlay draws the text and takes the click and the right click while the field is unfocused.
- **Copy Link to Node** names the solution id, so it needs a saved solution. Unsaved jobs get a status line ("Save the solution first …"). The gate records this as INFO because its job is never saved.
- **The top row is taller than Pio's** (about 150 px against about 90). The node info box shows six lines in our type scale, and the row grows with that box (`min-height` 124 px) instead of clipping the stamps. The line column takes the width the row has left.
- **The board cards of the spot's own board do not open a picker.** There is no chance node to re-deal, so a status note points to the tree-building tab. The Board button, Pio's "nearest deal" behaviour, uses `nav.choose_card`, which finds the nearest chance node above.
- **Strategy+React and Compare** are present and disabled (v0.2), with tooltips.
- **Suit rows:** the rows come from `suit_filter_rows(hand cards)`, so PLO gets four. The hold'em hand size is a named constant in the app core (`kHoldemHandCards`), not in the UI.
- **Folded-hand outlines in the light theme** use `GridColors.ink`. `GridColors.folded` in the light theme equals `GridColors.nir` and would vanish on the grey. The dark theme keeps `GridColors.folded`. A token follow-up (a light `folded` value) is in §7.
- **Not-in-range backdrop:** an in-range cell with weight below 1 shows the grid grey above its weight, as in Pio. Before L2 it showed a darkened copy of the cell colour.
- **Gallery light and dark:** `gallery.slint` belongs to L4, has no ThemeSync and does not export `ThemeState`, so `isolver-components --gallery` cannot render a dark pass, and its legacy dark background sits behind light token components. The merge note in §8 has the fix. Both themes are checked in the app instead (the `l2_*_{light,dark}` screens and the gate's theme steps).
- **Splitters** are still fixed proportions. The layout plan does not ask for them, and U1's autosave remains future work.

## 5. Test results

macOS (Apple M4 Pro, `build/l2`, Release, Slint 1.19.1):

- Build: no new warnings. The only warning left is the pre-existing `ld: warning: ignoring duplicate libraries: '-lSystem'`.
- Full `ctest`: 29/29 passed (`gpusolver_schema_validate` skipped as on main).
- `ctest -R "gpusolver_app|isolver"`: 17/17 passed, including `isolver_token_lint` after `--update-baseline` (counts only went down) and `isolver_components_input` (49/49 checks).
- `python3 -I tools/isolver/lint_tokens.py`: passes.
- Stub `--gate`: 0 failures (load 3.0 when started).
- Stub `--e2e`: 1 failure, `e2e-iso-compare`, which is **pre-existing**. It compares X/X/D7d with its representative X/X/D7c, and their EVs differ by 2.337438. The same failure occurs with the same number on the older main build in `build/gui`, so it is in the engine or stub, not the UI. All other e2e steps pass, including `e2e-picker` through the new chip line.
- Stub `--smoke`: PASS.

Linux arm64 (Docker `gpusolver-gui:24.04`, container-local clang Release build, xvfb 1600 × 1000):

- Build: the only warnings are 4 Cargo manifest warnings from Slint's workspace ("unused field `description` in `workspace.package`"). None come from our code.
- `ctest -R "gpusolver_app|isolver"`: 17/17 passed.
- `--smoke`: PASS.
- Stub `--gate`: 119 PASS, 0 FAIL. That includes the real right-click cell menu (`u4b-cell-menu`) and every l2-* step.
- `--e2e`: 13 PASS and the same pre-existing `e2e-iso-compare` failure (max diff 2.337438).

Gate changes:

- **u4b-view-column:** clicks the acting seat's EV data button (probe), checks the button, the heat legend and the heat-coloured cells.
- **u4b-units:** Space → % pot, then View ▸ Units ▸ Chips as a command.
- **u4b-grid-player:** the other seat's Range button → grid of that seat in the Range view.
- **u4b-strategy-button (new):** Strategy returns to the actor.
- **u4b-refresh:** clicks Refresh in the node info box.
- **u4b-folded:** View ▸ Show Folded Hands as a command.
- **u4b-dock:** clicks the Range Explorer and Combos tabs, then Solver ▸ Show Log switches to the tree tab and its log.
- **u4b-palette:** restores the palette it found (Warm), not index 0.
- **window-state:** hides the combo tiles (`view.panel.combo`) instead of the log pane and checks that the restore brings that back.
- **log-pane-place / log-pane-height:** no longer read the removed bottom pane.
- **gate_nav card-picker and gate_e2e e2e-actions:** click the card chip from the exported line geometry. The e2e step renders a screenshot first, so the new column's card chip exists before the click is hit-tested.
- **u4a history:** Back is ⌘[ now that the ‹ button is gone.
- **New steps:**
  - l2-layout: column positions, near-square cells, every control present via probes, data button and option states, and the node info texts
  - l2-node-id: a click focuses the field; Copy in both forms; the link
  - l2-tiles: hover an offsuit class, then the pager
  - l2-option
  - l2-board: turn card chip → picker, Board button → picker, a flop card → note
  - l2-screens: both themes

## 6. Where preflop and PLO plug in

- **Hand space.** The grid takes `ViewsBridge.grid-columns` and derives rows from the cell count. A preflop or PLO grid model (a different class table, or a list layout for PLO) sets the columns and cells. Labels, numbers and outlines are per cell.
- **Seats.** The data button rows, the values table, the pot line ("committed per seat") and the stacks line iterate `NodeView::seats`. A three-way preflop node gets three rows. The heading takes the actor's role and id.
- **Hand size.** `suit_filter_rows(hand_cards)` and the combo tiles' cards (`ComboTile::high/low`, extend to a list for PLO's four cards) are the two places that know a hand has two cards.
- **Streets.** The node info shows whatever board cards the node has, and the line has as many chance columns as the line deals. Neither assumes three streets. Preflop has no board, so the box shows the Board button with no cards.
- **Data views.** `data_buttons()` builds the rows from `kSeatData`. Preflop-only views (for example RFI charts) would add entries there, and the UI draws them.

## 7. Open issues

- `e2e-iso-compare` fails on this branch and on the older main build (engine or stub isomorphism); it is not L2's.
- A light-theme `GridColors.folded` token that differs from `nir`, so the grid can use the token instead of `GridColors.ink`.
- Pio-named copy labels ("Copy Node ID (Pio form)") follow the plan's §6 open item and are nominative, as allowed.
- The top row's height (§4). A compact node info box (pot and stacks on one line) would bring it to Pio's height if wanted.
- The real right-click cell menu is checked on Linux only (macOS uses the native NSMenu, as before). The Linux gate passes it.

## 8. Merge notes

- **Settings schema 4** is taken by L2 (the v3→v4 default flip). If L4 also bumps the schema, renumber the later step and keep both migrations in order.
- **app.slint** exports `ViewsBridge, ViewOptionData, DataRowData, NodeSeatData, BoardCardData, DockTabData, ViewsRect, ViewsGeometry` from `browser/views_state.slint` and `ComboTileData` from `components/combo_detail.slint`.
- **document_window.slint** (L1's file, minimal edits):
  - Removed `show-log`, `show-dock`, `tip-copy-node`, `bottom-log-height`, the `LogPane` import and the bottom pane, and the `nav-back-*` / `nav-forward-*` outs.
  - Added `line-pitch`, `line-chip-top`, `line-chip-height`, `line-card-height`, `line-card-width` and `node-field-focused`.
  - The `log-lines` and `copy-log` callbacks stay for the tree tab.
- **Token lint baseline:** regenerate with `--update-baseline` after merging with L4. Both packages lower counts in different files.
- **Edits needed in L4's files:**
  - `gallery.slint`: export `ThemeState` / `DataColors` and add ThemeSync to `Gallery` and `ComponentTestbed`, so the gallery renders the token components on the right background in both themes. The component tests' grey expectations (`#666666` / `#888888`, folded outlines in `GridColors.ink`) assume the light theme that the testbed renders today.
  - The legacy `WeightBar` and `BoardSlots` (`components/weight_bar.slint`, `board.slint`) were not rewritten: only L4's overlays and the gallery use them, and L4 deletes `Theme` / `PkStyle`.
  - The card picker (`components/card_picker.slint`) is used as is inside L2's token frame.
