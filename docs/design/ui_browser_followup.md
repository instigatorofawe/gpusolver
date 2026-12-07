# Browser follow-up (ui/browser-followup)

Branch `ui/browser-followup` from main b5833c6 (L1–L4 merged). A small follow-up to L2 (budget about 0.1
cycle) with three parts:

1. the combo tiles in the reference product's layout;
2. no other product's name in the app's text;
3. the 3.8 browser deltas on the L2 follow-up's "now" list.

Targets the newest reference behaviour (3.8 over 3.3). Anything bigger or uncertain is on the backlog below
instead of built.

## Commits

| Commit | What |
|---|---|
| `b32343b` | Combo tiles: suited 2 × 2, pairs 3 × 2, offsuit 3 wide × 4 high; the reference tile order; short tiles drop the bar before a line |
| `517e256` | No other product's name in the app's text (save types, node-id label, shortcuts column, grid menu, help texts) |
| `67a870b` | Browser: bet size in % of pot on chips and boxes, the action-box hover line, the selection ring, S+R / Eq / Blockers |
| `619e66a` | This file; gui.md status, decision 17, §2.4, §2.5, §2.12, §2.13; ui_layout_plan.md; ux_tokens.md. (It said the §2.14 deviation register too; that came in the fix round below) |
| `c3424b3` | Fix round: the configuration text importer's diagnostics name the format, not the product |
| `c44f9db` | Fix round: a new action count clears the action-box hover; gate step `fu-box-hover-node` |
| `657f6c5` | Fix round: Settings ▸ Data presentation's v0.2 note names the real-frequency display |
| `429fb10` | Fix round: the seat probe slots stop below the options' (7 seats), with a `static_assert` |
| (docs) | Fix round: gui.md §2.6 and the §2.14 deviation register; ui_layout_plan.md; this file |

Both intermediate code commits were built and passed `ctest -R "gpusolver_app|isolver"` on their own.

## 1. Combo tiles

The layout is the user's statement, confirmed in the reference videos (3.3.15 K2o, 3.8 93o / 65o / AA).

- **Shape: `gs::app::tile_grid(count)`** (`src/app/pk_combo.{hpp,cpp}`):
  - columns = ⌈√count⌉, at most `kTileMaxColumns` = 3; rows = as many as the count needs;
  - 4 → 2 × 2, 6 → 3 × 2, 12 → 3 × 4, 9 → 3 × 3, 24 → 3 × 8;
  - before: rows = ⌊√n⌋, which gave 4 × 3 for 12.

  The rule still depends only on the combo count, never on a hand kind or the 13 × 13 grid. The cap keeps a
  tile about a third of the panel wide, room for one line of numbers. A hand space with many combos per class
  (PLO) needs another view (scrolling or summarised tiles), not a bigger grid. This is noted in
  `pk_combo.hpp` and is backlog item B5.
- **Order: `gs::app::tile_slot`**, the reference product's:
  - suited ♠♠ ♥♥ / ♦♦ ♣♣ (unchanged);
  - pairs by the second suit, then the first: Q♠Q♥ Q♠Q♦ Q♥Q♦ / Q♠Q♣ Q♥Q♣ Q♦Q♣ (3.8 AA frame; before, the
    matrix order Q♠Q♥ Q♠Q♦ Q♠Q♣ / …);
  - offsuit: one row per suit of the high card (♠ ♥ ♦ ♣), its columns the low card's other three suits:
    A♠J♥ A♠J♦ A♠J♣ / A♥J♠ …. Before, one column per suit of the high card.

  The range editor uses the same helper.
- **Short tiles** (`components/combo_detail.slint`, ComboTile). At the default window (1280 × 840) the
  offsuit tiles are 108 × 56. With the bar they had room for one line, so Check went to "+1". Now a tile
  too short for every line leaves its strategy bar out when that shows more lines. The lines' swatches and
  frequencies carry the mix. Both action lines now show. Suited (164 × 117) and pair (108 × 117) tiles keep
  the bar.
- **Blocked / out-of-range tiles** (now-list L-6): grey with the cards, hatched with "blocked by J♥". The
  text fits the 3 × 4 tiles, so it stays.

## 2. Labels: no other product's name

User decision: no product name in any app label; generic wording. I searched every `.slint` file and every
C++ string literal in `apps/isolver`, `src/app`, `src/api`, `src/nav`, `src/spot` and `src/core`.

| Where | Before | Now |
|---|---|---|
| Save Solution sheet and Settings ▸ Files | Standard; Full (Pio: full save); No rivers / No turns (Pio: small / very small save) | Standard; Full; **No rivers (small)**; **No turns (very small)**. Four modes, named by content: the reference product's small save drops the rivers, its very small save the turns |
| Settings ▸ Data presentation ▸ Node id | "Pio form (r:0:c:b18)" | "r:0 form (r:0:c:b18)" (the node box's menu already said "Copy Node ID (r:0 form)") |
| Help ▸ Keyboard Shortcuts | a fourth column "Pio" (the reference keys where ours differ) and a caption explaining it | the column is **dropped**: under a generic heading ("Reference key") it no longer says whose key it is. The keys are in gui.md §2.12. The catalog's `pio` field and `CheatRow::pio` are gone |
| Grid cell menu | "Copy Range of AJs (Pio)" | "Copy Range of AJs (range text)" (the same text syntax as other solvers'; beside "Copy Combos of AJs (table)") |
| Help ▸ What the Numbers Mean | "… as Pio does"; "Pio's form r:0:c:b18 … or ours X/B18" | "… measured from the start of the street's pot"; "in the r:0 form r:0:c:b18 … or the canonical form X/B18" |
| About ▸ credits | "Interaction model after PioSOLVER" | "Interaction model after the established desktop solvers". **For the user:** this was an attribution, not a label. Restore it if you want the credit to name the product |
| Component gallery sample | "8 actions, classic palette (Pio full cell)" | "… (full cell)" |
| Node field errors (engine, `src/api/poker.cpp`, `src/nav/navigator.cpp`) | "expected a Pio node id (r:0...)", "Pio node ids start with r:0" | "expected a node id in the r:0 form (r:0...)", "node ids in the r:0 form start with r:0" |

### User-facing places that still name another product's format (kept, for the user)

All of these come from the tree configuration text importer / exporter or the spot JSON. Each names the
format it reads or writes.

1. **Tree ▸ Paste Config, Tree ▸ Copy Config and loading a configuration `.txt` from the Trees list.** The
   importer's and exporter's diagnostics go to the log and the status bar (`src/spot/pio_config.cpp`). Only
   line 242 still names the product, because it names the format the text is not: "no PioSOLVER tree
   configuration found (expected #TreeBuilding#V2 lines)". The fix round reworded the others to "the
   configuration text" (for example "the configuration text has one cap for all streets: wrote 3 bets").
2. **Spot JSON validation** (an invalid hand-edited `.ispot` / pasted JSON). `src/spot/spot.cpp:562`:
   `/tree/syntax must be "pio" or "engine"`. The value `"pio"` is the stored format key of the size syntax.
3. **Tree option validation.** `src/core/tree_config.cpp:271–282`: "pio.allin_threshold …", "pio.min_bet …",
   "pio.force_flop …", "pio.after_raise …". These are the internal option group's key names, shown only for
   an invalid spot.
4. **The command-line tool** (not the GUI): `isolver pio import|export` and its usage text "convert PioSOLVER
   tree configuration text …" (`tools/isolver/main.cpp:33–34`).

Items 2–4 are stored keys, internal option names or the command-line tool, not GUI labels.

## 3. The 3.8 deltas (L2 follow-up "now" list)

- **Bet size in % of the pot** on the line's chips and the action boxes (notes D6, L-2):
  - "Bet 18 (32.7%)", as 3.8's "BET 96 (51.9%)": one decimal, a whole number kept whole ("Bet 100 (100%)").
    It applies to bets, raises and all-ins.
  - Core: `gs::app::pot_share_text` and `sized_action_label` in `src/app/line_view.{hpp,cpp}`. The action
    boxes use the same helper (`build_grid`), so a box now follows View ▸ Units like the chips.
  - In % pot units nothing is added: the label already is the share ("Bet 33%").
  - The line's columns are five control heights wide (110 px, was 88) so the longer chips fit.
- **Action-box hover line** (L-3): while the pointer is on a box, its line replaces the mix bar:
  - "Bet 18 (32.7%)  195.4 combos (52.54%)  ·  real 52.54%";
  - built in the core (`gs::app::action_hover_text`), with the "real" value from `NodeView::action_freq_real`
    (new `ActionChip::freq_real`);
  - the bar is one caption line high now (13 + 2 px, was 8) so the text fits in its place;
  - `ActionSummary.hovered-chip` reports the box under the pointer (ViewsBridge `hovered-box`).
- **Data buttons** (D5, L-4):
  - the short labels are **S+R** and **Eq**; the tooltips carry the long names ("Strategy+React (…) arrives
    in v0.2", "Equity of OOP (BB) as a heat map");
  - a **Blockers** button per seat, disabled, with the tooltip "Blockers of OOP (BB): arrives in a later
    version";
  - probe slots per seat are now `kSeat0 + kSeatButtons × seat + k`, with kSeatButtons = 4.
- **Selected action box** (L-5): a ring **outside** the box in the new token `Accent.selection`. It is green
  like the reference product's outline: `#1F8A3A` light (3.9:1 on the light chrome), `#5FD47A` dark (8.9:1).
  It sits a hairline away and is 2 px wide, in the gap between boxes, so it reads against every action
  colour, including our green Check. The keyboard focus border (`Accent.focus`) is separate. Before, a
  selected box had the focus colour's thick border, the same as keyboard focus.
- L-7 ("Refresh on new selection" wording): unchanged, as the notes planned (L2's documented deviation).

## Deviations

- **Wording.** The box label is the chip's ("Bet 18 (32.7%)"), not 3.8's abbreviated "B 96 (51.9%)". The
  hover line is in our words and the box's label ("Call  242.9 combos (61.08%)  ·  real 59.58%" for the
  reference product's "CALL 242.9 combos (61.08%) real 59.58 %").
- **The ring is outside the box.** The reference product draws a lighter green outline on the box's edge,
  which would vanish on our green Check box.
- **No share in % pot units** (it would repeat the label).
- **Box labels follow View ▸ Units** now (before: always chips, with an integer %).
- **Raises:** the share is the engine's `pot_fraction` (raise-to ÷ pot after calling), the same number the
  chips' tooltips already showed. How 3.8 computes it for raises is not visible in the footage (backlog B6).
- **Pair tile order** changed to the reference product's along with the shape (not asked for explicitly).
- **Shortcuts column dropped**, not renamed (the brief allowed either).
- **Offsuit tiles without the bar at the default size.** The reference product draws a tile's strategy as its
  background. Ours is a bar, which the 108 × 56 offsuit tiles at 1280 × 840 leave out so every action's line
  shows; the lines' swatches and frequencies carry the mix. Suited and pair tiles keep the bar.
- **Box labels in % pot units lose the chip amount** ("Bet 33%"; before "Bet 18 (33%)"), a side effect of the
  boxes following View ▸ Units. Kept: one units setting for chips and boxes.

These deviations are in gui.md §2.14's register (since the fix round).
- **About's credit line generalised** (see the table above; the user may restore it).

## Backlog (not built; size guesses in cycles)

| # | Item | Size |
|---|---|---|
| B1 | Compact action boxes when narrow ("105.1 c"), and 3.8's abbreviated "B 96" label (notes D7 / LB-1; with U8's double grid) | 0.03 |
| B2 | Bet-size colours graded by % pot with user thresholds and an all-in colour (notes D8 / B9) | 0.06 |
| B3 | The Blockers data view per seat (semantics not public; notes B8) | 0.2+ |
| B4 | 3.8's "Strat+EV" short label for Strategy+EV (not in this brief's list) | 0.005 |
| B5 | A tile view for classes with many combos (PLO: scrolling or summarised tiles); `tile_grid` caps at 3 columns and the gate's probes stop at 64 tiles | 0.05 |
| B6 | Check 3.8's % for raises against a frame with a raise, and match it if it differs | 0.005 |
| B7 | Line columns sized to their longest chip (today a fixed 110 px; a "Raise to 1250 (152.4%)" chip would elide). The action-box hover line has the same limit: one elided caption (about 312 px at 1280 × 840), so a long line ("Raise to 1250 (152.4%)  242.9 combos (61.08%)  ·  real 59.58%") cuts off the "real" value. Options: a second line, a shorter label in the line, or the line in a tooltip-like popup | 0.02 |
| B8 | The hover line for a hovered Range Explorer row and for a selection (∧ filter), as the reference product shows: U7's N5 / N6 | in U7 |
| B9 | Bind the reference keys (Ctrl+↑ / ↓ / ← / → on macOS, Ctrl+H) as extra keys, so the dropped column's information becomes a working alias | 0.01, a user decision |
| B10 | ~~Rename the configuration importer's diagnostics~~: done in the fix round | – |

## Tests

New and changed:

- **Unit tests**:
  - `app_pk_combo_tile_grid`: 2 × 2, 3 × 2, 3 × 4, 3 × 3, 3 × 6, 3 × 8, and the invariants for 1–300 tiles
    (fits; at most 3 columns; ⌈√n⌉ below the cap);
  - `app_pk_combo_tiles`: AKo rows by the ace's suit; QQ in the second-suit order;
  - `app_tree_range_sheet_l4_select_all_and_tiles`: the editor's AKo order and 3 × 4;
  - `app_pk_sized_action_labels` (new): chips, bb, % pot, 100 %, raise, all-in, call;
  - `app_pk_line_boxes`: "Bet 18 (32.7%)";
  - `app_grid_model_strategy_bands`: the box label and `action_hover_text`, with and without "real";
  - `app_views_data_buttons`: S+R, Eq with the tooltip, Blockers disabled with "later version";
  - `app_views_cell_menu`: "(range text)";
  - `app_solution_sheet_save`: four modes, no product name;
  - `isolver_components_input`: the line's new pitch.
- **Gate**:
  - `l2-tiles-{suited,pair,offsuit}` now also check the tile order (first row in the reference order);
  - `l4-sheet-tiles-offsuit`: AsKh AsKd …;
  - `l4-save-modes` and `l4-settings-controls`: the four names;
  - `l2-layout`: S+R, Eq, a disabled Blockers per seat;
  - `table-view`: three columns;
  - new `fu-bet-size`: the bet's box and its line chip carry "(32.7%)";
  - new `fu-box-hover`: the pointer on box 0 gives `hovered-box` 0 and the line with "combos (" and "real";
    the pointer gone gives -1, the bar again;
  - new `fu-box-select`: a click selects box 0; the pixel 2 px left of it is `Accent.selection` in dark and
    light, and box 1's edge is not;
  - new `fu-data-buttons`;
  - new `fu-box-hover-node` (fix round): the pointer on box 0, then the turn's deal (0 boxes), the pointer
    elsewhere and back to the root gives `hovered-box` -1 (no stale hover line);
  - the action boxes report their rectangles (`views_slot::kBox0`).

| Check | macOS (build/uxfu) | Linux arm64 Docker gpusolver-gui:24.04, xvfb 1600 × 1000 |
|---|---|---|
| Build | no new warnings (ld's duplicate `-lSystem` / library notes as before) | clean in 338 s; only the Slint workspace's cargo manifest warning |
| Full ctest | 29/29 (schema_validate skipped) | 29/29 (same skip) |
| `ctest -R "gpusolver_app\|isolver"` | 17/17 | 17/17 |
| Lint `--strict` | OK: colour 0, font 0, layout_px 117, colour scheme 0 | OK, the same |
| Stub `--gate` | rc 0, 148 PASS, 0 failures, 125 s, window 1280 × 840, load below 3 | rc 0, 146 PASS, 0 failures, 118 s |
| Offsuit tiles (AJo, 3 × 4, 108 × 56) | Strategy: both lines shown, 0 in +N; Strategy+EV: 2 lines + "+1" each, 0 elided | the same; in Strategy+EV, 9 lines use the short label (Noto Sans is wider) |
| Stub / real `--e2e` | 16 / 16 PASS, iso-compare 0.000000 on both | 16 / 16 PASS, 0.000000 on both |
| Stub `--smoke` | PASS | PASS |

## Fix round (review of 619e66a)

The review found no blocker or major issue: 4 minor findings and 5 nits. Each was checked against the code
first.

| # | Finding | Done |
|---|---|---|
| Minor 1 | gui.md §2.14's deviation register had no rows for this work (the commit and this file said it had); §2.6, ui_layout_plan.md (data buttons, Save Solution names, shortcuts list) stale | **Fixed** (docs): eight register rows (box label, hover line, ring, % for raises, units in the boxes, offsuit tiles without the bar, Blockers, the labels decision); §2.6 says the hover line shows the real frequency and View ▸ Frequencies is v0.2; the plan's rows, including "Copy Node ID: r:0 form / canonical / link"; the commit table above corrected |
| Minor 2 | The importer's diagnostics named the product | **Fixed** (`c3424b3`): "the configuration text …" everywhere; line 242 keeps the product's name because it names the format the text is not. No test matched the old wording. B10 closed |
| Minor 3 | The hover line could stick after a node change by key (a box removed under the pointer sends no exit event) | **Reproduced and fixed** (`c44f9db`): `changed n => { hovered-chip = -1; }` in ActionSummary. The new gate step `fu-box-hover-node` fails without the fix (hovered box 0 at the deal and back at the root; `fu-box-hover` then failed too) and passes with it |
| Minor 4 | Settings ▸ Data presentation said real frequencies come in v0.2 | **Fixed** (`657f6c5`): "Coming in v0.2: real-frequency display in the boxes and grid (View ▸ Frequencies), line memory and refreshing while solving." One line on macOS; two on Linux (Noto Sans), wrapped cleanly |
| Nit 1 | Seat probe slots fit 7 seats, the 8th would overwrite the options' | **Fixed** (`429fb10`): `views_slot::kSeatProbeSeats` = (kOption0 − kSeat0) / kSeatButtons with a `static_assert`; a seat past it reports slot -1 (nothing) in views.slint. Moving the later slots was not needed for two seats |
| Nit 2 | A long hover line elides the "real" value | **Backlog** (B7, now 0.02): a tooltip on the line cannot help, the line is gone once the pointer leaves the box; the fix is a layout choice (second line or shorter label) |
| Nit 3 | % pot units drop the chip amount from the boxes | **Documented** (Deviations, §2.14), not changed: one units setting for chips and boxes, as before for the chips |
| Nit 4 | Pair tile reorder not asked for | No change (it matches the reference frame and is listed) |
| Nit 5 | The offsuit tiles' missing bar was only in §1 | **Fixed** (docs): in Deviations and §2.14 |

Re-verified on the final code (`429fb10`):

| Check | macOS (build/uxfu) | Linux arm64 Docker gpusolver-gui:24.04, xvfb 1600 × 1000 |
|---|---|---|
| Build | no new warnings (ld's duplicate `-lSystem` note) | clean in 346 s; only the Slint workspace's cargo manifest warning |
| Full ctest | 29/29 (schema_validate skipped) | 29/29 (same skip) |
| `ctest -R "gpusolver_app\|isolver"` | 17/17 | 17/17 |
| Lint `--strict` | OK: colour 0, font 0, layout_px 117, colour scheme 0 | OK, the same |
| Stub `--gate` | rc 0, 149 PASS, 0 failures, 124 s, load below 3 | rc 0, 147 PASS, 0 failures, 119 s |
| Stub / real `--e2e` | 16 / 16 PASS each, iso-compare 0.000000 | 16 / 16 PASS each, 0.000000 |
| Stub `--smoke` | PASS | PASS |

## Screenshots (session scratchpad only, never committed)

`/private/tmp/claude-501/s/590796259784/scratchpad/uxfu/shots/`. Each file comes in `_light` and `_dark`,
from the fix round's macOS gate:
- Browser: `browser_root` (chips, boxes, data buttons), `browser_turn`, `browser_tiles_{suited,pair,offsuit}`,
  `browser_tiles_{strategy_ev,facing,ev}`, `browser_strategy_ev`, `browser_range`, `browser_big` (1920 × 1080),
  `browser_box_hover` and `browser_box_selected`;
- dialogs: `range_editor_{offsuit,suited}`, `save_sheet`, `settings_data` (node id), `settings_files`,
  `shortcuts`, `about` and `numbers`;
- `linux/`: a set from the fix round's Linux gate (with `l4_settings_data_{light,dark}`).

## Open issues

1. The About credit (above) waits for the user's call.
2. `tile_grid`'s 3-column cap is tuned for hold'em classes; another hand space needs B5.
