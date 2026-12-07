# iSolver layout plan: PioSolver-familiar screens (L1–L4) and the revised v0.2 UI packages

Status: **approved by the user on 2026-12-07** (the six decisions, the package plan L1–L4, the extensibility
constraints, and the goal and IP rules in §1). **L1–L4 done 2026-12-07** (integrated in
`ui_l1_l3_integration.md` and `ui_l2_l4_integration.md`; Light is the default theme, the token lint is strict).
Design only; the packages record what they built in their own results files (`ui_l1.md`, `ui_l2.md`,
`ui_l3.md`, `ui_l4.md`). Colours are not part of this plan: they come
from the approved token sheet ([ux_tokens.md](ux_tokens.md), UX-2a), which applies to every screen below.

This document is the in-repo version of the layout audit that was approved. It compares each iSolver screen
with PioSolver (the reference product, "Pio" below) and sets the target layouts. The approval material also
had wireframes (Pio | iSolver today | proposed) for the Browser, the Tree building tab, the range editor and
the node-locking window; they are not in the repository (no images of Pio are, see §1.2), and the tables in §3
carry their content. Pio's public pages, screenshots and videos are cited in §2 as references only.

Contents: 1 Decisions · 2 Reference: Pio's screens · 3 Our screens: differences and targets · 4 Effect on
the v0.2 UI packages · 5 Implementation plan (L1–L4) · 6 Follow-ups.

## 1. Decisions (user, 2026-12-07)

### 1.1 The six layout decisions

All six recommendations of the audit were approved as proposed:

1. **Tab order.** A tab strip with `Browser` first and the tree-building tab second, as in Pio; ⌘1 = Browser,
   ⌘2 = tree building (shortcuts follow the visual order). A new spot still opens on the tree-building tab, an
   opened solution on the Browser.
2. **No global toolbar.** Build / Go / Stop and the performance profile live on the tree-building tab (Pio has
   no toolbar). The status bar carries a compact solve readout with Go / Stop and the sparkline, so the solve
   can be watched and stopped while browsing (our addition).
3. **Browser layout.** Pio's 3.3+ three-column layout (grid | data selection, graph, combo tiles | action
   boxes, Range Explorer), Pio's default for new users since 3.12. No "classic" two-column option is planned.
4. **Grid player selector.** The `Actor | OOP | IP | Both` selector is dropped. The grid shows the actor's
   strategy; per-player `OOP:` / `IP:` buttons pick a player's Range / Equity / EV; View ▸ Double Grid (⌥⌘G)
   is Pio 3.5's two grids.
5. **Combo detail.** Pio's 2x2 per-combo tiles become the hover panel; our per-combo table (per-action EV,
   Eq, EQR, weight) moves to a `Combos` tab beside Range Explorer.
6. **Bet-size input.** `Same for both` and the `Pio syntax ▾` choice are dropped (Pio has neither; `Copy from
   IP to OOP` covers the first). The engine syntax is still accepted when typed.

The package plan **L1 shell → L2 Browser ∥ L3 tree building → L4 dialogs** was approved, each package doing the
token migration of the screens it rewrites (§5).

### 1.2 Goal and IP rules

**Goal (user):** replicate PioSolver's UX and make iSolver familiar to Pio users. **Rules:**

* Replicate structure, workflow, control placement and short functional labels (Strategy, EV, Range, Build
  tree, Go, Lock, …).
* Write longer option sentences, help text and documentation in our own words. Where §3 describes a Pio
  option row by its meaning, the L packages word it themselves; they do not copy Pio's sentence.
* No Pio name, logo, icons, card art or screenshots in the repository, the docs or the app, and nothing that
  suggests affiliation ("imports PioSolver configs" is fine). No look-alike window title, app icon or splash.
  Design notes may cite Pio as the reference product, as this document does.
* File and script formats only from public documentation.

### 1.3 Constraint: preflop and PLO later

The layouts will be extended for preflop and PLO (preflop_scope.md, plo_scope.md). Build the screens so that
this is not a rewrite:

* **Seats.** No layout region or component assumes exactly two players. Node info, the data buttons (`OOP:` /
  `IP:` rows), action boxes, Range / Equity / EV rows, stacks and ranges on the tree tab, and the node-locking
  window take a list of seats (named by position) from the model; two seats is today's data, not a structural
  constant.
* **Hand space.** The 13×13 grid is one hand-space view. Keep it behind a "hand grid" component fed by the app
  core's hand-class model (169 classes today), so PLO can supply a different hand space (grouped lists or
  another matrix) and the combo tiles can show 4-card hands. The 2x2 suit tiles are an NLHE detail view of
  that component.
* **Streets and boards.** The board display, line view and card pickers take the game's street list (preflop +
  flop / turn / river) and an empty board, so preflop trees (no board) and preflop → flop transitions fit.
* **Tabs.** The tab strip is data-driven, so a Preflop tab (Pio has one) and game-specific tree-building tabs
  can be added without reshuffling the shell.
* **Engine choice.** The tree tab's engine group and templates are per game variant (`GameVariant` in the
  preflop / PLO plans), not hard-coded to HU postflop.

Each L package records in its results file where a later preflop / PLO change would plug in.

## 2. Reference: Pio's screens

### 2.1 Sources

All public; each was downloaded into its own scratch folder for the audit (not kept in the repository). The
URLs are references only. Where no public image exists, the audit inferred from an older one and marks the
point [GK] (gap in public knowledge, as in gui.md).

| Tag | What | Version | Source |
|---|---|---|---|
| [B33] | Browser, large layout, single grid, Range Explorer column, graph | 3.3.15 | https://img.youtube.com/vi/i6q94QdoSZI/maxres1.jpg |
| [B35] | Browser, double grid, Blockers buttons | 3.5.2 | https://img.youtube.com/vi/xJ10vxU9wqM/maxres2.jpg |
| [B3c] | Browser, classic layout in 3.x | 3.x | https://www.pokerlistings.com/wp-content/uploads/2025/05/PioSolver-browser.png |
| [B1] | Browser, classic layout | 1.x | https://www.vip-grinders.com/wp-content/uploads/2026/05/PioSolver.webp |
| [B19] | Browser 1.9 and the flop selection dialog | 1.9.0 | https://img.youtube.com/vi/zLGpcZavxeQ/maxres2.jpg |
| [HOT] | Runout ("compare equity") windows, 4 suits × 13 ranks | 1.8.2 | https://img.youtube.com/vi/gJEPGSIpIBM/maxres2.jpg |
| [TB1] | Tree building tab, whole window; tree size estimate | 1.6.0 | https://www.pokerlistings.com/wp-content/uploads/2025/05/pro-viewer-piosolver.jpg, https://img.youtube.com/vi/RYmaokU6NoU/maxres1.jpg |
| [TBD] | Tree-building manual: text and 15 screenshots (bet-size area, options, extra-lines window) | 2.x / 3.x | https://piosolver.com/docs/viewer/postflop_tree_building/ |
| [QS] [SAV] | Quick start (workflow); saving trees (full / small saves; small saves cannot be node-locked) | current | https://piosolver.com/docs/, https://piosolver.com/docs/viewer/saving_trees |
| [DEV33] | The developer's 3.3.x videos: browser (light and dark), runout window | 3.3.x | https://img.youtube.com/vi/DGemqPgPgk4/maxres3.jpg, https://img.youtube.com/vi/7_7Xdf8Jbb4/maxres3.jpg |
| [PF] | Preflop tab | 1.8.2 | https://img.youtube.com/vi/mWEdZC-1ncQ/maxres1.jpg |
| [RE] | Range selection dialog | 1.6.0 | https://www.pokerlistings.com/wp-content/uploads/2025/05/Range-Explorer.jpg |
| [NL] [NLD] | Node-locking manual: text and 16 screenshots of the strategy set-and-lock window (interface 2.0 and 1.0) | 2.x / 3.x | https://piosolver.com/docs/viewer/node_locking/ |
| [UPI] | UPI command list (lock_node, unlock_node, combo_lock_node, show_locked_combos, set_strategy, lock_line, eliminate_path) | current | https://piosolver.com/docs/upi/commands/ |
| [R312] | 3.12 notes: task menus, classic menu layout option, adaptive large / small browser, persistent splitters, Settings tabs | 3.12 | https://piosolver.com/blog/2026-10-28-piosolver-3.12 |
| [R33] [R35] [R37] | 3.3 new browser layout; 3.5 double grid; 3.7 small options | 3.3, 3.5, 3.7 | https://piosolver.com/blog/2024-07-03-new-browser-layout, https://piosolver.com/blog/2025-03-14-double-grid, https://piosolver.com/blog/2025-08-15-small-qol-update |
| [FO] | Feature overview: vertical browsing keys, refresh on hover or click, settings list | – | https://piosolver.com/docs/feature_overview |

Not found publicly: a 3.x image of the whole tree-building tab (the manual shows the bet-size and option area
only), of the 3.x range editor, of the Settings window, of the "Tree information" tab, of the 3.12 small layout
and of the 3.12 menus.

### 2.2 What the reference screens contain (summary)

Sizes are for a 1920×1080 window.

* **Window chrome.** An in-window menu bar (3.12 default order: File, Favorites, View, Navigate, Tree, Solver,
  Analysis, Trainer, Settings, Help; the classic order is still selectable [R312]); a tab strip with Browser
  first; a status bar with the solver connection on the left and a done indicator on the right. No toolbar:
  Build / Go / Stop exist only on the tree-building tab.
* **Browser, 3.3+ large layout** [B33][B35]. Top row: node info at the top left (decision owner, node id, a
  `Board` button with the dealt cards in four-colour suits, pot and stacks), a tree line view of chips
  (`Root`, the actions taken, dealt cards; the current node's actions stacked in the last column; the taken
  chip and the dealt card highlighted yellow; no frequencies), and two small boxes, "frequencies vs one combo"
  and "frequency across runouts". Below: the grid at about 48% of the width, near-square cells with the class
  label top left, vertical action bands, small per-action numbers; a middle column with the `Select data to
  display` buttons (`Strategy`, `Strat+EV`, `Strat+React`, `Compare`, then per player `OOP:` / `IP:` `Range`,
  `Equity`, `EV`; 3.5 adds `Blockers`), four weight checkboxes and two rows of suit toggles, an equity / EV
  distribution graph with per-player legend values, and 2x2 combo tiles for the hovered class; a right column
  with large action boxes (action, combos, %), the range's strategy bar and the Range Explorer (two-sided rows
  of made hands, draws, equity and EV buckets and user groups, with a filter expression). 3.5 adds the double
  grid; 3.12 an adaptive small layout with two main tabs and persistent splitters.
* **Tree-building tab** [TBD][QS][TB1]. Workflow: pick a saved configuration, Build tree, wait for the
  build-OK log line, Go, Stop when accurate enough; saved trees can be resumed (small saves cannot). Three
  columns: the parameters (ranges and board in 1.x; starting pot, effective stacks, a "change only the betting
  structure when loading" option; six bet-size boxes, IP row first, each with bet / raise (and donk on turn and
  river OOP) sizes and its own add-all-in flag, don't-3-bet on the IP boxes, and a copy-from-IP-to-OOP button;
  then the options in the documented order: Preview Tree, all-in threshold, the add-all-in limit, minimum bet
  in chips, maximum spread (spread-limit games), one bet size and one raise size after an earlier raise, the
  merging threshold with a help popover, a `Betting cap` group with three per-street fields and an NL / LHE
  rule, the two force-flop checkboxes, and the extra / removed lines); a centre column listing the saved
  configurations; a right column with the stop conditions (accuracy, time) and the log. The bottom row holds
  Build tree, Estimate tree size, Go, Stop, Calculate Results and a large exploitability readout.
  `Preview Tree` opens a separate window that shows the tree as chips with sizes and % pot, lists which size
  expressions produced the selected size, and edits lines (add, remove).
* **Range editor** [RE] (1.6; 3.x not public). A modal window with a menu (file, copy / paste, preflop orders,
  selection, view, range arithmetic), select presets and `+ − Max Min` arithmetic, a yellow 13×13 grid with
  the weight in each cell, suit toggles, a weight entry with a slider, a Ranges folder tree, a hand-order tree,
  2x2 tiles, a clipboard import, a top-X % slider, the range text, combos and %, OK / Cancel.
* **Node locking** [NLD] (interface 2.0; 1.0 still offered as a separate tool). Two functions: change the
  strategy stored in the tree, and lock it (the whole range, or selected combos) so the re-solve keeps it. The
  user selects hands, moves per-action sliders (the documented rule takes frequency from the hands and actions
  that lose the least EV, mixing hands within a similarity threshold of 1% of the pot, and keeps disabled
  actions fixed), locks some hands, adjusts the rest, and saves; only saving applies the change to the tree.
  The window: a presentation choice (adjusted / original strategy, equity, EV, EV mistakes), highlight
  checkboxes (selected, locked, unlocked), action boxes and a whole-range bar, the grid, a selection block
  (locked / unlocked criterion, a mini range grid, a range expression, Range Explorer selection, clear, a
  filtered-combos count), per-action slider rows with a value box and a disable checkbox, a preview of the
  strategy to be set, Lock / Unlock / Revert Strategy, combo tiles (a click selects one combo), and the bottom
  row `Lock All`, `Unlock All`, `Save and Close`, `Cancel`. UPI equivalents: lock_node, unlock_node,
  combo_lock_node, show_locked_combos, set_strategy, lock_line / unlock_line, eliminate_path.
* **Runouts** [HOT][DEV33]. One window per request: a 13-rank × 4-suit heat grid (ranks 2 → A, rows ♣ ♦ ♥ ♠)
  with an average corner cell, metric buttons (equity / EV per player, strategy, ranges), a filter and a
  shortlist.
* **Settings** [R312]. Tabs, with Appearance (browser layout first) and one Data presentation tab.

Not documented publicly [GK]: the menus' item lists; how the browser marks locked nodes; a "compare nodes"
feature; how Pio reports exploitability or stops a solve with locks; whether node locking works while solving.

## 3. Our screens: differences and targets

Ranking: **H** = breaks a Pio user's muscle memory on every use (position or name of a primary control), **M** =
noticed often, **L** = cosmetic or rare. "Today" is the S2/S3 GUI as built.

### 3.1 Window chrome (L1)

| # | Difference | Rank |
|---|---|---|
| C1 | Tabs are toolbar buttons in the order Tree, Browser; Pio has a tab strip with Browser first | H |
| C2 | A global toolbar with Build / Go / Stop / profile on both tabs; Pio has none | M |
| C3 | Menu order differs from Pio 3.12 (Favorites after Analysis; Edit and Window are macOS needs) | L |
| C4 | Our status bar shows our state; Pio's shows the solver connection | L |

**Target.** Menus: macOS `iSolver | File | Edit | Favorites | View | Navigate | Tree | Solver | Analysis |
Window | Help` (Pio 3.12 order; Edit and Window stay because macOS requires them; Settings… in the app menu,
⌘,); Linux in-window `File | Edit | Favorites | View | Navigate | Tree | Solver | Analysis | Settings | Help`.
Item lists per gui.md §2.12. A tab strip under the title bar, `Browser | Postflop Tree Building and
Calculations`, ⌘1 / ⌘2 in tab order (decision 1). No toolbar (decision 2); the stale-tree bar stays under the
tab strip. Status bar: left the backend in Pio's connection place (backend, device, threads, profile);
middle, messages; right, the solve readout (iterations · exploitability · time · state), a small sparkline and
compact Go / Stop. The performance profile moves to the tree tab and Solver ▸ Performance.

### 3.2 Browser (L2)

| # | Difference | Rank |
|---|---|---|
| B1 | View selection: our radio list (one mode plus a grid-player segment) at the far right vs Pio's data buttons in the middle column | H |
| B2 | Grid geometry: ours 74% wide with wide cells; Pio's about 48% with near-square cells | H |
| B3 | No Board button and no dealt cards at the top left (the board is text inside NODE) | H |
| B4 | Action summary: small chips under the grid vs Pio's large boxes at the top right with the bar under them | H |
| B5 | Combo detail: a suit matrix and table at the bottom left, empty until hover, vs Pio's 2x2 tiles | H |
| B6 | Line view: tall boxes with frequencies vs Pio's compact chips, taken = yellow, no frequencies | M |
| B7 | Node info: Pio's block at the top left vs our node field at the top right plus the NODE panel | M |
| B8 | Missing Pio controls: frequencies vs one combo, frequency across runouts, the four weight checkboxes, suit filter rows, `Strat+React`, the graph, the Range Explorer column | M |
| B9 | Extras Pio users do not expect in the browser: the Log dock, the global toolbar, `‹ ›` buttons, the node field + Copy Node ID button, units / frequency / folded-hands controls on screen | M |
| B10 | Wording: `Compare EV` (Pio `Compare`), `Strategy+EV`, value views without a player | L |

**Target** (1920×1080):

| Region | Size | Content |
|---|---|---|
| Tab strip | 24 px | §3.1 |
| Node info (top left) | 15% × 120 px | actor + "Decision" (or the dealt street at a chance node); node id as text (click to edit, ⌘L; right-click Copy Node ID: r:0 form / canonical / link); **`Board` button + the dealt cards** in the four-colour deck; pot (committed per seat and the pot) and stacks; a muted line `strategy @ it N · values @ it N [Refresh]` (ours). The Board button opens the card picker for the nearest chance node above |
| Line view | 65% × 120 px | Pio chips in columns: `Root`, taken actions, dealt cards as card chips, the current node's actions in the last column; taken = yellow; click re-branches; a card chip opens the card picker; frequencies hidden (U10's overlay shows them); horizontal scroll keeps the end in view. `‹ ›` buttons go (⌘[ ⌘] and the Navigate menu stay) |
| Frequencies vs one combo / frequency across runouts | 2 × 10% × 120 px | frames and labels in L2, contents in U10 |
| Grid | x 0–47%, rest of the height | Pio cell anatomy per C6 / ux_tokens.md (bands, regular-weight label, per-action numbers when cells are ≥ 64 px and the numbers' widest lines fit, measured; smaller type down to 8 px before they are left out); right-click menu as built; value views colour the cell; the double grid (U8) splits it in two |
| Select data to display | middle column x 47–74%, ~95 px | two rows: `Strategy`, `Strategy+EV`, `OOP:` `Range` `Eq` `EV` `Blockers`; `S+R`, `Compare`, `IP:` `Range` `Eq` `EV` `Blockers` (3.8's short labels, long names in the tooltips; Browser follow-up) (the player rows come from the seat list, §1.3). EQR (ours) in View ▸, and as a third row only if wanted on screen. `Blockers` shown disabled until its view (v0.3). ⌥⌘1–7 stay, mapped to the same modes |
| Options | ~100 px | refresh on new selection (our refresh-on-hover setting, inverted), square size ∝ weight, normalize squares, bar width ∝ weight (C6 weight modes; none on by default), two rows of suit toggles |
| Graph | ~250 px | U7's equity / EV distribution with legend values and show checkboxes; until U7 it shows today's NODE values (combos, EV, Eq, EQR per seat, `values @ it N`, Refresh) |
| Combo tiles | ~260 px | every combo of the hovered class at once (Strategy: bands + per-action frequency; Strategy+EV: per-action EV; value views: heat): suited 2x2, pairs 3x2, offsuit 3x4 (3 wide, 4 high, as Pio; Browser follow-up) from the app core, tiles shrink to fit (no paging; user decision at the L2 + L4 integration); ⌥ freezes (ours) |
| Action boxes + bar | right column x 74–100%, ~110 px | three-line boxes (action, combos, %); click filters the grid, ⌘-click adds (ours) |
| Right column | rest | tabs `Range Explorer | Combos` (Combos = today's per-combo table) |
| Status bar | 22 px | §3.1 |

Removed from the browser: the NODE and VIEW columns (their content is redistributed above), the dock and its
Log (the log lives on the tree tab, as in Pio; Solver ▸ Show Log opens it there), the units / frequency /
folded-hands controls (View menu; Space still toggles units; Settings ▸ Data presentation), the grid-player
segment (decision 4). Keyboard and mouse unchanged: 1–9, ⌫, Esc levels, Space, ⌘ arrows, ⌘K card picker, ⌘L
node id, ⇧⌘R refresh, hover / click / pin, ⌥ freeze.

### 3.3 Tree-building tab (L3)

| # | Difference | Rank |
|---|---|---|
| T1 | Bet sizes as a five-column table, OOP first, vs Pio's six street boxes (IP row on top, copy button, OOP row), each with its own add-all-in flag, don't-3-bet on the IP boxes | H |
| T2 | Build / Go / Stop in the toolbar and the right column vs Pio's bottom row with Estimate tree size and Calculate Results and the large exploitability readout | H |
| T3 | Options: our names (Add all-in SPR, Merging 0.1, Raise cap + Limit cap, Force flop ▾, After a raise: bet / raise, Min bet in bb) vs Pio's order and controls (all-in threshold, add-all-in limit, minimum bet in chips, two one-size-after-a-raise rows with checkbox + formula, merging threshold in %, a `Betting cap` group with three fields and an NL / LHE choice, two force-flop checkboxes) | H |
| T4 | Field order: Pio ranges → board → starting pot → effective stacks → clear all → change-only-betting-structure; ours template / config first, two stacks, big blind, rake | M |
| T5 | Stop conditions: Pio's accuracy and time checkboxes (right column) vs our accuracy / max iterations fields | M |
| T6 | Saved configurations: Pio's save button over a folder list (centre column) vs our Template combo + Use and Load / Save overlays | M |
| T7 | Log: Pio's right column vs our full-width bottom pane | M |
| T8 | `Preview Tree` and the line editor window missing (U9 was planned as an outline sheet) | M |
| T9 | Extras: config Copy JSON, state chips, rake, big blind, per-seat stacks, SPR thresholds, sparkline, live estimate, backend / threads / profile / isomorphism | L (keep, regroup) |

**Target**, three columns as Pio:

* **Left, x 0–52%: tree-building parameters** (scrolls), in Pio's order: (1) one range row per seat from the
  model (13×13 thumbnail opening the range editor, the text field, Edit… / Load ▾ / Save…, combos), Swap (two
  seats); Copy to clipboard (Tree ▸ Copy Config, Pio text), Paste, Copy JSON (ours); the board field with the
  cards and `select…`. (2) Starting pot; effective stacks (one field; per-seat stacks under More when they
  differ); Clear all; the change-only-betting-structure option (= the importer's `tree_only`, honoured when a
  configuration is loaded from the centre column too); a link to the size-syntax help. (3) The six boxes in
  Pio's order with Pio's short labels: IP row (bet sizes, raise sizes, add all-in, don't 3-bet), copy IP → OOP
  (+ our OOP → IP), OOP row (flop: bet, raise, add all-in; turn and river: bet, donk, raise, add all-in). Each
  field validates as today and its tooltip shows the resolved sizes; the boxes are generated from the game's
  street and seat lists (§1.3). (4) The options in the documented order, worded in our own sentences (§1.2):
  `Preview Tree` (opens U9); all-in threshold (% of the initial effective stack); the add-all-in limit (% of
  pot); minimum bet in chips (the spot field is chips already); one bet size and one raise size after an earlier
  raise (each a checkbox + a size formula); the merging threshold in % with a help popover (m2.md's rule; % ↔
  our fraction); the `Betting cap` group (a cap checkbox, three per-street fields shown as Pio's bet count and
  stored as `raise_cap` = N − 1, an NL / LHE choice); the two force-flop checkboxes (mutually exclusive); a
  line-edits summary row (`2 added, 1 removed [Edit…]`, opening U9; Pio's raw text fields are not offered
  because their syntax is undocumented). Maximum spread is left out (spread-limit games are not supported).
  (5) `▸ More (iSolver)`, collapsed: big blind, rake % / cap, add-all-in SPR, force-all-in SPR, per-seat stacks.
* **Bottom of the left column:** Build tree, Estimate tree size (Pio's memory message box, filled from our
  live estimate), Go, Stop, Calculate Results (= the value pass, ⇧⌘R), then the exploitability in % of the pot
  in large type with iterations and time muted. "Build tree OK!" stays the log line Go waits for (D34).
* **Centre, x 52–72%:** Save current parameters over the `Trees` folder list (Library/Trees, Pio's
  TreeBuilding folder) with the bundled sample configurations as a `Templates` folder; a click loads (honouring
  change-only-betting-structure). Replaces the Template combo + Use.
* **Right, x 72–100%:** stop conditions (accuracy in % pot; time in seconds → `targets.max_seconds`; Max
  iterations, ours; with locks, U11 adds a stop-on choice of exploitability or a seat's gain →
  `Targets::target_seat`); our engine group (backend, threads, profile, suit isomorphism, live estimate, GPU
  check; per game variant); the sparkline; the Log with clear and Copy. The bottom log pane goes.

### 3.4 Range editor (L4 frame, U6 contents)

| # | Difference | Rank |
|---|---|---|
| R1 | No Ranges library inside the editor (save button + folder tree) | H |
| R2 | No suit toggles and no 2x2 tiles for per-combo weights | M |
| R3 | Weight entry: slider + presets vs Pio's weight field with +/− and a slider | M |
| R4 | No select presets, no range arithmetic (+ − Max Min), no hand orders / top-X % slider, no clipboard import | M |
| R5 | Cells show no weight number | L |
| R6 | Ours adds Undo / Redo, Invert and paint gestures (keep) | – |

**Target.** Pio's structure: the dialog's menu bar becomes a row of pull-down buttons with Pio's short names;
the select-presets and arithmetic row; the grid at the left, about 62% (yellow, weight number); right column:
suit toggles, the weight entry (+ our presets), Save current range + Ranges tree, the hand-orders tree, 2x2
tiles; bottom: clipboard import, a top-X % slider, the range text, combos and %, our Invert / Swap with IP,
then Cancel / OK (macOS order). A sheet on macOS, a dialog on Linux. L4 builds the frame with today's functions;
U6 fills the tagged parts.

### 3.5 Card pickers (L4)

Keep our 4×13 pickers (no public Pio picker to copy); rename `Pick…` to `select…`; open the browser picker from
the Board button and the card chips. U10's runout windows use Pio's orientation (ranks 2 → A, rows ♣ ♦ ♥ ♠).

### 3.6 Node locking (U11)

Differences from the earlier sketch (gui.md §2.11):

| # | Difference | Rank |
|---|---|---|
| N1 | No presentation choice (adjusted / original strategy, equity, EV, EV mistakes) and no highlight checkboxes | H |
| N2 | Slider rows without the per-row value box in %, the action-colour rows and a disable checkbox | H |
| N3 | Selection block: no locked / unlocked criterion, mini range grid, expression box with help, clear, Range Explorer selection, filtered count | H |
| N4 | No action boxes, no preview of the strategy to be set, no combo tiles (click selects one combo) | M |
| N5 | Bottom row: Pio's Lock All / Unlock All … Save and Close / Cancel; our "lock on", Compare… and mixing threshold are extras to place | M |
| N6 | Pio's first function, changing the strategy without locking it, was not in the sketch | M |

**Target:** Pio 2.0's window one to one (menus as pull-down buttons on macOS), with our extras placed: lock on
this card or all runouts in the preview group, the mixing threshold under a Settings button (default 1% of the
pot, as Pio), Compare… in the bottom row, the EV cost of the change under the preview. The window edits the
acting seat of the node; titles and gain rows come from the model's seat list.

**Mapping onto the engine** (E10 and E10b, gui_contracts.md §4.13; both merged):

| Pio control / behaviour | Engine / app mapping | Status |
|---|---|---|
| Open the window on a node | node path from the browser; the node's locks from `Job::get_locks()` (gs.locks/1) | OK |
| Adjusted / original strategy | a local edit buffer (k × 1326) vs the node's strategy query (C5) | OK (UI) |
| Equity / EV | node value queries (C5; equity on request) | OK |
| EV mistakes | per combo max_a EV_a − Σ_a s_a EV_a of the adjusted strategy, from per-action EVs | OK (app core computes) |
| Highlight hands, selection criterion | the lock mask = the node's `combos` rows in gs.locks/1 | OK (UI) |
| Grid / tile / mini-grid / expression / Range Explorer selection, clear | selection = a 1326 mask; expressions through the `FilterSet` codec; Range Explorer after U7 | OK (expression and Range Explorer need U7) |
| Slider, value box, per-action checkbox | `adjust_lock_strategy(LockAdjust{…})`; 1% of the pot → `mixing_threshold` = 0.01 × the node's pot in chips | OK; matches the documented rule |
| Preview of the strategy to be set | `LockAdjustResult.achieved`; EV cost from `ev_loss` / `ev_gain` | OK |
| Action boxes, bars with "real" frequency | combo frequencies; "real" from E2b's `action_freq_real` | OK (E2b merged; wired in U15) |
| Lock / Unlock (selection), Lock All / Unlock All | the node's gs.locks/1 entry: `actions`, `strategy`, `combos` (Lock All = every combo in range = `lock_node`; selection = `combo_lock_node`) | OK |
| Revert Strategy | restore the original rows of the selection in the buffer | OK (UI) |
| Save and Close | `check_locks(doc)`; conflicts with `rebuild_offer` → a sheet offering the whole isomorphism class (`apply_to_class`) or a rebuild without isomorphism (`bytes` → `bytes_without_isomorphism`); then `apply_locks(doc)`; Go re-solves. Values are re-measured at once, so the EVs of earlier actions update without a re-solve | OK |
| Save and Close while solving | `apply_locks` returns `kBusy` while Building / Running / Stopping | ours: button disabled with a "stop the solve to apply" note |
| Lock on all runouts (`lock_line`) | gs.locks/1 `all_runouts: true` (canonical paths; deal steps D*) | OK; no "these turns, all rivers" form; the invariance check is conservative, so the conflict sheet says "may differ" |
| Isomorphic runouts | `isomorphism: reject` first; the sheet offers `apply_to_class` or a rebuild; accepted locks are symmetrized exactly (E10b, `max_symmetry_adjustment`) | ours |
| **Change strategy without locking** | per-lock `"lock": false` (E10b): the rows are written once and then train freely; not stored in `get_locks()` or the file (`LockResult::unlocked_rows`) | **OK (E10b)**; one round trip |
| Stop rule with locks | `Targets::target_seat` and `gain_pct_seat<i>`: the tree tab's stop-on choice; log and status show the gains | OK (U11 adds the control) |
| Locks after a rebuild or tree edit | a rebuild drops the locks (v02_e10_integration.md §6 item 2) | U11 keeps the document with the spot; after Build, `check_locks` and offer to re-apply N locks (vanished paths listed) |
| Views after an applied lock | `values_iteration` does not move on a lock change (v02_e10_integration.md §6 item 12) | U11 / U15 re-query visible views after an applied `LockResult` |
| Small saves / opened Standard files | Pio: small saves cannot be locked; ours: a loaded `Solution` without a job is read-only (`node_locking` false) | same rule; the window opens read-only with a note that locking needs a live solve or a Full save |
| Copy / Paste strategy | the node's gs.locks/1 entry (or Pio `set_strategy` text) on the clipboard | OK (UI) |
| View options | C6 cell-weight modes | OK |
| Alt freezes the displayed group | our ⌥ freeze (gui.md §2.14 checklist item 7) | OK |
| Menus (util, select, settings) | item lists not public; ours: util = set the selection to an action, invert, select locked / unlocked; select = Range Explorer; settings = mixing threshold | proposal |
| `eliminate_path`, `round_up_to`, `set_mes` | not in E10 (Round Strategies is E13, v0.3) | out of U11 |
| Interface 1.0 (proportional / fixed modes) | not planned | out |

**Locked nodes in the browser** (not documented by Pio; proposal): a padlock on the line chip of a locked node
and on chips whose subtree holds locks; the node info box says whether all hands or how many of the range's
combos are locked; locked cells use C6's locked state (padlock + dashed border); Analysis ▸ Node Locking…
(⇧⌘L) and the grid's context menu open the window. Compare Nodes is our extra: before / after the last apply,
from a snapshot of the node's strategy and EVs taken at Save and Close.

### 3.7 Other windows and dialogs (L4)

| Screen | Today | Pio | Target |
|---|---|---|---|
| Settings | tabs Appearance, Data, Solver, Files, Shortcuts | 3.12: Appearance (browser layout first), Data presentation, …, Legacy | tabs Appearance (theme, browser layout Auto / Large / Small (U8) first, then colours), Data presentation (renamed), Solver, Files, Shortcuts |
| Save Solution sheet | "what to save" choices | File menu save types (full / small / very small) | keep; modes named by content: Standard, Full, No rivers (small), No turns (very small), no other product's name (Browser follow-up) |
| Open-solution panel, browse banner | ours | none | keep, restyle |
| Numbers, Keyboard Shortcuts, About, path dialog | ours | About dialog | restyle only; the shortcuts list names no other product: the reference keys where ours differ are in gui.md §2.12, not in the app (Browser follow-up) |

## 4. Effect on the v0.2 UI packages (gui.md §6.3)

| WP | Spec before | Change | Size |
|---|---|---|---|
| U5 library | Save Full; Library window; favorites; links | The Trees folder list on the tree tab and the Ranges tree in the range editor are Pio structure and move to L3 / L4. U5 keeps the Library window, favorites (Pio 3.12 has a Favorites menu) and links | 0.75 → **0.6** |
| U6 range editor | library tree, suit sub-grid with pins and locks, From–To slider, Swap, paste importer | fills L4's frame (§3.4): select presets, range arithmetic, the preflop-orders menu and hand-orders tree, the top-X % slider (From–To as an option), suit toggles + 2x2 tiles as the suit sub-grid, clipboard importer (GTO+ too) | **1.0** (unchanged) |
| U7 Range Explorer | dock panel with Made / Draws / Breakdown tabs, Combos table, Ranges panel with EquityChart | the browser's right column (Pio 3.3): one scrolling list of groups (made, draws, equity buckets, EV buckets, custom), two-sided rows, clear / full bars / c-% controls, the filter expression with copy and customize, the filtered totals; the **graph** in the middle column (distribution curves, legend values, show checkboxes) replaces the Ranges panel; the Combos table is the right column's second tab; suit toggles wired to `FilterSet`. Breakdown becomes a group or an option | **1.25** (unchanged) |
| U8 layout | double grid (Both), per-grid view modes, adaptive layouts, splitters, panel toggles | double grid = Pio 3.5: two grids side by side, one data selection applied per player, View ▸ Double Grid (⌥⌘G); small layout = Pio 3.12's two main tabs; splitters between the three columns persist; the grid-player segment is dropped (the large layout is L2's) | 0.75 → **0.6** |
| U9 tree editor | outline + inspector sheet | Pio's line-editor window opened by `Preview Tree`: the browser's line-view component in a preview mode (sizes with % pot, chance placeholders, the selected path yellow, horizontal scroll), refresh, the size-sources line from **E8b**'s `OutlineNode::action_provenance`, remove the selected line, add a line, the added / removed lists mapped to E8's `tree.edits`. The tree tab shows only a summary row; the outline view is dropped; "Pio options in Tab 1" moves to L3 | 1.0 → **0.75** (+ E8b 0.25, done) |
| U10 runouts | Runouts dock panel + table, card-picker colouring, runout strip, line frequency overlay | Pio's runout windows (per player and metric, 13 × 4 heat cells with values, filters), the two top-right boxes of the browser (frames from L2), the line frequency overlay as a View option on the chips; the sortable table becomes a tab of the runout window | 0.5 → **0.6** |
| U11 node locking | gui.md §2.11 sketch | Pio 2.0's window per §3.6 with every control mapped onto E10 / E10b; added by the manual: the selection criterion, tile click-to-select, copy / paste strategy, change without locking, read-only mode for opened files, re-apply after a rebuild, locked-node marks in the browser, the stop-on-gain control on the tree tab | 1.5 → **1.75** (+ E10b 0.25, done) |
| U15 browser extras | EQR, Compare EV, real frequency, cell fills, line memory, NodeCache, auto-refresh | rename Compare EV → `Compare`; **add Strategy+React** (actor's action × the opponent's response, computed in the app core from the child node's strategy and the opponent's range with card removal; +0.25); the four Pio checkboxes are wired here if L2 ships them disabled; "real" frequency in the boxes' tooltip | 0.75 → **1.0** |

gui.md sections the layout packages revise, each package for its own screens (L1: §2.1, §2.12, §2.14; L3: the
tree-tab sections): §2.1 (tabs), §2.3, §2.4, §2.5, §2.6 (tiles), §2.8 (Board button), §2.10, §2.11 (U9, U11
sketches), §2.12 (menu order, tab shortcuts), §2.14 (deviation register rows for tab order, toolbar, view
controls and grid player). §2.14's verification checklist items 3, 5 and 10 (view-button set, tree view boxes,
tree-building tab) are now settled on the 3.x sources of §2; L1 records them with the deviation register.

## 5. Implementation plan (L1–L4)

Prerequisite: UX-2a (tokens, lint, data colours; ux_tokens.md) is merged (`530b5ba`). **UX step 2b (the
per-file token migration, ux_tokens.md §3) is folded into the L packages:** each package migrates the files it
rewrites, so every screen is touched once. In the token lint (`isolver_token_lint`) the colour, font-size and
weight counts (T1–T3) and the `Palette.color-scheme` entries (T5) of the legacy files drop per package and reach
zero with L4; raw layout `px` (T2 style lengths and T4 geometry) stays a per-file ratchet that each package
lowers (ux_tokens.md decision 15, §3 step 4). The light theme and the Warm / Red–green / four-colour defaults flip as the screens move
(ux_tokens.md, "Defaults until the layout packages").

| # | Package | Content | Files (main) | Size |
|---|---|---|---|---|
| L1 | Shell and chrome | tab strip (decision 1), toolbar removal (decision 2), status bar with the backend, readout and compact Go / Stop, menu order; revision of gui.md §2.1 / §2.12 / §2.14 | `document_window.slint`, `app_menu.slint`, `log_pane.slint`, `platform/*`, shell C++ | 0.25 |
| L2 | Browser layout | node info with Board button and cards; chip line view; three columns; data buttons; Pio checkboxes and suit rows (frames; the suit filter and cell modes may wait for U7 / U15); 2x2 tiles; action boxes; NODE values in the graph slot; Combos tab with today's table; empty U7 / U10 frames; NODE / VIEW / dock removed | `browser_tab.slint`, `browser/*`, `components/{line_view,action_summary,combo_detail,strategy_grid,strategy_cell,board,heat_map,weight_bar}.slint`, `browser_views.cpp`, view models | 1.25 |
| L3 | Tree-building tab | the six boxes with per-seat flags; options in the documented order (Betting cap group, two force-flop checkboxes, the two one-size-after-a-raise rows, minimum bet in chips, merging in % with its popover, change-only-betting-structure wired to `tree_only`, the syntax help, the line-edits summary row); More (iSolver); the bottom button row and exploitability readout; the Estimate tree size dialog; the Trees column with Save current parameters; the right column (stop conditions incl. `max_seconds`, engine group, sparkline, log); revision of the tree-tab sections of gui.md §2 | `tree_tab.slint`, `tree/*`, `tree_tab_model.cpp`, spot document bindings | 1.1 |
| L4 | Dialogs | the range editor frame (§3.4, today's functions), pickers renamed, Settings tabs, Save Solution, Numbers, Shortcuts, About, path dialog; end of the token migration (aliases deleted, lint T1–T3 and T5 at zero, layout `px` T4 ratcheted per decision 15) | `tree/tree_overlays.slint`, `components/{range_grid,card_picker}.slint`, `settings_window.slint`, `files/*`, `*_window.slint`, `path_dialog.slint`, `gallery.slint` | 0.5 |

**Order:** L1 first (small; it touches the shared window), then **L2 and L3 in parallel** (disjoint files), then
L4. Total ≈ 3.1 cycles; the token-only migration of the same files was estimated at 2–3 packages, so the
layout work adds about one cycle.

**After L4** the v0.2 UI packages run with the revised specs of §4: **U7 and U10 first** (they fill frames L2
leaves empty), then **U8, U6, U9, U11, U15, U5**. The two engine items the audit found, **E8b** (size
provenance for U9) and **E10b** (unlocked strategy rows for U11), are done (v02_e8b_e10b.md, merged
`a946dda`).

**Acceptance for each L package:** light and dark snapshots in the gallery and the gate; a side-by-side image
of the Pio source region and ours **in the PR only** (named by the §2.1 tags; never committed, §1.2); every
shortcut in gui.md §2.12 still works; the e2e scenario's screenshots regenerated; the token lint ratchet lower
than before; the results file says where preflop / PLO plug in (§1.3).

## 6. Follow-ups

* **Pio-config importer / exporter** (spot_adapter.md §6): map Pio's merging threshold and the per-street
  betting cap once a real 3.x configuration text is available (the importer sets merging to 0 today on the
  assumption that Pio has no merging, which the manual contradicts; the config key is unknown). No size yet.
* **Pio's `#ExtraLines` / `#RemovedLines`** stay warnings on import and export (v02_wave_b.md §7 item 5).
* Pio's runout-window filter syntax and the node-locking menus' item lists are not public; U10 and U11 propose
  their own.
* **Decided (user, Browser follow-up): no Pio name in any app label.** The node-id format is "r:0 form", the
  Save Solution types are named by content (Standard, Full, No rivers (small), No turns (very small)), the
  shortcuts list has no reference key column. Places that must name a file format are listed in
  ui_browser_followup.md.
