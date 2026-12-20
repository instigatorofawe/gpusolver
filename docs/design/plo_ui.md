# PLO in iSolver: the UI design for PL7

Status: design, 2026-12-09, **accepted by the user the same day with every recommendation in §10.1; implementation deferred** (PL6x and PL7a-e are not scheduled). Nothing here is built. It refines PL7 of plo_scope.md (§7.1-§7.3 and the PL6 / PL7
rows of §8.2) and follows unified_app.md §3.7: the shell stays neutral, and the PLO views come with PL7. Where
this document and plo_scope.md §7.1 differ, this document is the newer decision. Data contracts named here go
into gui_contracts.md as a "PL7 additions" section when the packages land; they are not in it yet.

Inputs: three research notes (the app's design language; PLO data, engine and constraints from PL2 on wf/pl2 and
PL3 on wf/pl3; a survey of how PLO study tools present strategies, from public pages only) and two competing
proposals, one consistency-first ("A") and one study-workflow-first ("B"). §2 says what was taken from each.
Commercial tools are not named; "the reference solver" is the hold'em product the app was built to feel familiar
to (ui_layout_plan.md §1).

Notation: **[A]** an assumption to check early (§10.3); **[D-n]** an open decision for the user (§10.1).

## 1. Purpose and scope

**Purpose.** A user who knows the NLHE Browser should be able to study a PLO4 node without learning a new
window. The PLO views answer the same questions with the same layout, keys, colours, numbers and wording; only
the hand-level views change, because 13 × 13 cells cannot hold 211,876 hands on a flop.

**The study questions the design must answer** (from proposal B; they decide which views exist):

| # | Question at a node | Answering view | Existing frame it reuses |
|---|---|---|---|
| Q1 | What does the whole range do? | ActionSummary boxes, mix bar, LineView | unchanged (range-level `NodeView` fields) |
| Q2 | Which hand groups take which action? | **Classes** table (§4.3) | TableRow, StrategyCell bands, sort headers |
| Q3 | Where are the groups, at a glance? | **Top two** 13 × 13 grid; **Made × draw** grid (§4.4, §4.5) | StrategyGrid |
| Q4 | Where is the EV? | the same views in EV / Equity / EQR mode, sort by EV, DistributionGraph, explorer value rows | data buttons ⌥⌘1-7, HeatLegend |
| Q5 | Why? (blockers, nut potential) | HandDetail key chips (§4.6); later the **Key cards** grid (§4.7, PL7e) | Runouts 13 × 4 card matrix |
| Q6 | What does *this* hand do? | filter field (`AsKsQhJh`), Hands tab, "Frequencies vs one hand" | ComboDetail table, TopFreqBox |
| Q7 | How does a group play across runouts? | Runouts window with "Focus: <pinned row>" (PL7e) | Runouts window (U10) |
| Q8 | How does it play across flops? | out of PL7: the later across-flop reports (unified_app §4, "later") | – |

Design rule: views for Q2-Q5 are drawn from **groups** of hands (at most about 16k rows unless paged); a view of
single hands (Q6) is always paged.

**In scope (PL7a-d):** PLO4 heads-up postflop documents (exact solves on Engine B, `hu_postflop_omaha`), their
setup, the Browser at their nodes, filters and the range editor; the behaviour the same views need for 3-way
(PL12) and blueprint (PL11) nodes, so those packages add data, not layout. PLO5 / PLO6 (PL13) work through the
same paged views; their rankings and variants are hidden until PL13.

**Out of scope:** across-flop reports; node locking for PLO; range-language import from commercial tools' files
(plo_scope §9.1 #7, undecided); a PLO preflop / blueprint document before PL11 (its chooser row stays hidden).

## 2. How the two proposals compared, and what this design takes

Both proposals keep the window, the three Browser columns, the tokens and the keys, and both add exactly one new
visual component (the tree table). They differ in the details below. **Base: proposal A** (consistency-first). It
maps more precisely onto code that exists (the `FilterSet` grammar, the game chooser's `GameKind` API, the
setup tab's field states) and its contracts and frame-budget table are more complete. Grafted from B: the study
questions (§1), the postflop leaf level, frozen sort while solving, the three-count live readout, byte-safe error
spans cut in the app core, the "NLHE unchanged" gate, the Key cards view (deferred to PL7e), the river handling,
and the early start of the entry and setup package.

| Topic | A | B | Taken, and why |
|---|---|---|---|
| Chooser model | new `GameKind` values | `GameEntry.variant`, kinds structural | **A.** `GameChooser::select(GameKind)`, `find_game(kind)`, `last_game()` and `LaunchPlan.kind` all use the kind as the row identity (src/app/game_chooser.hpp); two rows sharing a kind would break them. B's point is kept as structural helpers (`is_preflop(kind)`, `variant_family(kind)`) so the tree-tab controller is shared. |
| Hand view tabs | Classes, Top two, Categories | + Card removal | **Three tabs in PL7, Key cards in PL7e.** Key cards is the most useful blocker view in the survey (three tools converge on it) but it needs a multi-membership group key and pushes PL7 further over budget. |
| Postflop leaves | Made › Draw › preflop class › Hand | Made › Draw › board class › Hand | **B's correction, simplified.** A preflop class mixes hands that differ on the board. The board class (`iso_board`) is strategically exact but on boards without suit symmetry (K♥7♦2♣, AsKh7d) it *is* the hand, so the default chain ends at Hand (= `iso_board`, labelled by a representative with "×N"). Preflop class stays available as an optional level. |
| Preflop chain | Pairs › High card › Suits › Class | Pairs › Suits › Top two › Class | **B.** Pair × suitedness is the top level in every tool surveyed; top two ranks is more informative than the top rank alone. |
| Top two drill-down | to the table | second 13 × 13 of side cards | **A.** Side cards are 2 / 3 / 4 cards for PLO4 / 5 / 6, so a second matrix does not generalize; the table does. [D-4] |
| Top two density | fill and corner value | "Weighted" fill | **Both, through what exists:** U15's weight modes ("Square size by weight", "Normalize squares", "Bar width by weight") already give the proportional view; the corner value shows % of range. No new mode. |
| Category grid | `LabelledGrid` wrapper | optional label strips on StrategyGrid | **B.** The header strips must line up with cell geometry computed inside StrategyGrid; empty label arrays leave every NLHE use pixel-identical (gallery diff). |
| River in Made × draw | one column | tab hidden | **A.** Hiding a tab the user is on when stepping to the river is jarring; one column (made only, header "No draws on the river") is still a correct view. |
| Hand detail | ComboTiles, generalized | new HandDetail list | **A with B's header.** `ComboTileData.cards` is already a list "as many as the hand space has"; a leaf holds ≤ 24 hands (a suit orbit). B's single-hand key chips go into a header line. The paged per-hand list is the Hands tab, as B also has. |
| Filter grammar | outer `&&`/`||` grammar, PL2 inside `{…}` | PL2 only; picks and chips as separate clauses | **A.** The NLHE filter field already prints row clicks as `(top_pair || set) && (flush_draw)` and accepts range text as a term (filter_set.hpp). PLO keeps that and lets a PL2 expression be a term. B's caption that says what is applied is kept. |
| Filter on error | clause dropped | last valid kept | **B, in both games** [D-8]. A PLO filter costs up to 55 ms, so dropping and re-adding it on every half-typed character is wasted work and flicker. |
| Live updates while solving | 10 Hz top-level rows | 2 Hz, sort frozen | **Existing cadence, B's frozen sort.** Rows that jump under the pointer break hover study (UA6's stable-layout rule). |
| Graph data | `eqq:<n>` group key | separate `range_curve` API | **A**, with bins fixed on the unfiltered range so a filtered query gives the markers (§7.2). One query entry point, not two. |
| Explorer custom groups | the same NLHE list | – | **Corrected:** NLHE custom expressions are hold'em text and do not parse as PLO. Custom groups are kept per game family (§6.1). |
| Compare data mode | carried over | disabled | **A.** U15's Compare view is action-EV A − B (`kEv | kActionEv`), which `query_hands` rows carry. |
| Node Locking, Compare Nodes | locks disabled; Compare Nodes on the table later | both disabled with a reason | **Disabled with a reason in PL7; Compare Nodes on the table in PL7e.** |
| Stored range text | normalized in the spot | user's text in the spot, key from normalized | **B.** The user sees what they wrote; two spellings share a cache key. [D-10] |
| Setup field "info" state | "new state 1" | caption | **Corrected:** `TreeFieldData.state` is 0 ok, 1 empty, 2 warning, 3 error; info is a new **state 4**. |
| Early start | after PL6x | PL7a before PL4 | **B's ordering, as a decision** [D-1]: PL7a needs only PL2, PL3 and a stub engine. |

Scored against the four criteria: (1) **consistency**: A, because it changes fewer names, shortcuts and models;
(2) **study usefulness**: B, because of the question list, the board-correct leaves, the Key cards view and the
three counts; (3) **feasibility in the budgets**: both fit; A's per-interaction budget table is kept (§7.5) with
B's frozen sort and hover debounce; (4) **cost**: both about 1.7 cycles against 1.5; this design lands at 1.7
for PL7a-d plus 0.35 for PL6x by moving Key cards and the Runouts focus to PL7e.

## 3. Entry points and setup

### 3.1 File ▸ New (UA3's game chooser)

```
┌ New ─────────────────────────────────────────────────────────────────┐
│ Choose a game. You can change the details in the setup tab.          │
│                                                                      │
│   NLHE preflop / blueprint       Seats, stacks, rake; postflop on/off │
│   NLHE heads-up postflop         Board, ranges, tree                 │
│ ▌ PLO heads-up postflop          Board, four-card ranges, pot-limit  │  Feature::kPloHeadsUp
│                                  tree. Opens the tree tab            │
│   (PLO preflop / blueprint: hidden behind Feature::kPloPreflop)      │
│                                                [Cancel]  [Open]      │
└──────────────────────────────────────────────────────────────────────┘
```

- `GameKind` gains `kPloHeadsUpPostflop = 3` and `kPloPreflop = 4`; keys `plo_hu_postflop` and `plo_preflop`;
  `--new-game plo_hu_postflop` for the gates. Both rows sit behind Feature switches (the hide-unbuilt rule, like
  `kThreeWayPostflop`): `kPloHeadsUp` flips in PL7a, `kPloPreflop` with PL11. `last_game()` already falls back
  when a stored kind is hidden.
- Structural helpers `is_preflop(kind)` and `variant_family(kind)` ("nlhe" / "omaha") keep one tree-tab
  controller for both heads-up postflop games and one preflop controller later.
- `game_kind_of_spot()` reads `game.variant` first (missing means `nlhe`, so old files open unchanged), then
  preflop-rooted, then seat count, as today.
- `new_game_document(kPloHeadsUpPostflop)` builds the default PLO4 spot: `limit` pot-limit (the variant default,
  so not written), 100bb, blinds 0.5/1, preset "Pot-limit: bet 75%, raise pot". Street and board **[A]**: a
  single-raised-pot **turn** root (K♥7♦2♣ 9♠), because single-raised-pot flops are not offered for exact solves
  (§3.3) and a turn root solves in minutes. Ranges: `15%` and `25%` **[A]**.
- One row per game family, not per variant: PLO5 / PLO6 are chosen in setup (§3.2) once PL13 lands.

### 3.2 Setup tab: "Postflop Tree Building and Calculations", plus a Game row

The tab keeps its three columns. Its header already says "a preflop or PLO tab adds rows and boxes without a new
layout"; this is how.

```
┌ Parameters ─────────────────────────────────────────────┬ Saved configurations ───┬ Stop / engine / log ──────┐
│ Game    [PLO4 ▾]    Limit (•) Pot-limit  ( ) No-limit    │ Pot-limit: bet 75%,     │ Stop at 0.5% pot, 400 it  │
│ OOP range [15%                       ] 40,590 hands · 32,1xx live      [Edit…] │   raise pot      │ Engine: exact (Omaha)     │
│ IP range  [AA**:$ds, KK**:$ds, 25%    ] 71,5xx hands · …   [Edit…] │ Pot-limit: two    │ Turn root: about 2-5 min, │
│ Board [K♥ 7♦ 2♣ 9♠]   Pot [12]   Stacks [94] [94]        │   sizes                 │   0.6-6.6 GB              │
│ Turn   Bet [75%, pot ]  Raise [pot ]                     │ Pot-limit: blueprint    │ [Build tree]  [Go]        │
│ River  Bet [75%, 150%]  Raise [pot ]                     │   menu                  │ ──────── log ──────────── │
│         ⚠ 150% plays as pot                              │ Pot-limit 3-way: pot    │                           │
│ Pot-limit at the root: a pot bet is 12; a pot raise      │   only (3-seat docs)    │                           │
│ over it goes to 48.                       (muted Caption)│                         │                           │
│ ┌ Betting cap ──────────────────────────────────────┐    │                         │                           │
│ │ ☑ Limit the bets and raises on each street         │    │                         │                           │
│ │ Flop [3] Turn [3] River [3] bets                   │    │                         │                           │
│ │ (•) The last allowed raise is the pot-limit maximum (PL)  → cap_mode "max"        │                           │
│ │ ( ) After the last allowed bet, only a call (LHE)         → cap_mode "limit"      │                           │
│ └────────────────────────────────────────────────────┘    │                         │                           │
│ More (iSolver) ▸   all-in options: "only where all-in is legal under pot-limit"     │                           │
```

- **Game row** (`ChoiceBox`, tree_widgets). Lists the variants of the document's family that the chosen engine
  supports (`Capabilities.variants`). Unbuilt variants (PLO5 / PLO6 before PL13) are hidden, not disabled. With
  one choice the box becomes a muted caption "PLO4". Hold'em ↔ Omaha never switches here: the range syntax,
  hand space and engine all change, so that is a new document (File ▸ New) [D-12]. PLO4 → PLO5 keeps range text
  that still parses; text that no longer parses (`$r` for PLO5) gets the field's error state with PL2's message.
- **Limit row** (`TreeRadio` × 2, writes `game.limit`). If the engine lists one limit in `Capabilities.limits`,
  the other radio stays visible and disabled, tooltip "This engine solves pot-limit only" (built feature ruled out
  by the engine: rule 2 of the design language). NLHE documents show no Game or Limit row, so the NLHE tab is
  pixel-identical (gate step `pl7-nlhe-unchanged`) [D-13].
- **Betting cap.** It stays the `cap_mode` choice; it is not the limit selector (`cap_mode` and `limit` are
  separate fields, plo.md §5). Under `pl` the first radio reads "The last allowed raise is the pot-limit maximum
  (PL)" and writes `max`; the LHE radio writes `limit` as today. `nl` cannot be chosen under `pl`, so the
  `/tree/cap_mode` error only comes from imported files, and then it shows on the cap group.
- **Size fields.** Same `SetupField`s, PL3's grammar (`pot` = `100%`, `max`, `a` = max under `pl`). Diagnostics
  reach a field by JSON pointer (`/tree/sizes/<street>/<i>/bet|raise/<j>`, donk, `one_size_after_raise`):
  error = state 3 (red, existing); warning = state 2 (amber, existing: "150% plays as pot", "e clamped");
  **info = new state 4**, a muted Caption under the field ("all-in plays as the pot-limit maximum"). The tooltip
  keeps the normalized form. There is no provenance field, so "plays as pot" always comes from the diagnostic.
- **Pot-limit preview.** Under `pl` only: one muted Caption with the pot bet and the pot raise at the root, from
  a new `gs::api::pot_limit_max()` (§8.3). Deeper amounts are in the Tree Editor, whose chips already show
  `B<amt>` / `R<amt>` (a non-all-in maximum stays `R804`, not `A`, per PL3).
- **All-in options** keep their FlagBoxes; under `pl` their info diagnostics ("fires only where all-in is legal")
  show as state-4 captions.
- **Presets.** The plo_scope §2.5 menus become rows of the saved-configurations list, named descriptively (never
  internal ids): "Pot-limit: bet 75%, raise pot" (exact default), "Pot-limit: two sizes" (flop 33% / pot, turn and
  river 50% / pot, raise pot), "Pot-limit: blueprint menu" (bet 33% / pot, raise pot), "Pot-limit 3-way: pot
  only" (3-seat documents). Templates are filtered by (kind, variant), as template filtering already follows the
  document kind (unified_app §3.1).
- **Range rows.** Same field with the PL2 grammar (§6.3 for the count, §6.2 for diagnostics); placeholder "e.g.
  AA**:$ds, 15%"; [Edit…] opens the PLO range sheet (§6.4).
- **Preflop `pl`** (the later `kPloPreflop` document) is refused by the engine until PL3r: the `/game/limit` error
  "pot-limit rules trees are not supported yet" shows on the Limit row. The row is hidden until PL11 anyway.

### 3.3 Solve and re-solve availability

The link bar (UA2) and the Solver menu keep their commands; availability follows plo_scope §4.2.6. Gating is by
capability and the engine's estimate, never by engine id.

| Spot (PLO4) | Go / "Solve This Spot Exactly" |
|---|---|
| River root | enabled |
| Turn root, one bet size | enabled; the calculation column shows "about 2-5 min, 0.6-6.6 GB" |
| Turn root, two bet sizes | enabled when the estimate ≤ 0.8 × machine memory **[A]**; else disabled: "Needs about 18 GB; this machine has 16 GB." |
| 4-bet-pot flop | enabled |
| 3-bet-pot flop | memory check as above; note "6-35 min" [D-14] |
| Single-raised-pot flop | disabled: "Single-raised-pot flops are too large to solve exactly. Solve a turn root, or study it in the blueprint." LinkButtons: "Make this a turn root…" (opens the BoardPicker on the turn slot) and "Open blueprint…" (only when one exists) |
| PLO5 river / PLO6 river (PL13) | enabled; PLO6 notes "slow: 9-18 min" |

Heavy-but-allowed spots show the estimate in `Status.warning`. Wording: short, sentence case, no version text.

## 4. The Browser at a PLO node

### 4.1 Layout (Large, 1600 × 1000, PLO4 turn, OOP to act)

```
┌ NodeInfo ─────────────────────────────┐┌ LineView ─────────────────────────────┐┌Freq vs one hand─┐┌Freq across runouts┐
│ OOP (BB) Decision    PLO4 · pot-limit  ││ Root │ OOP   │ IP    │K♥7♦2♣│ OOP │9♠││ A♥K♥K♣7♦        ││ (U10, unchanged)  │
│ [Board] K♥ 7♦ 2♣ 9♠  Pot 20 (0 · 0)    ││      │Check ▌│Check ▌│      │     │  ││ Chk 2  B15 10   ││                   │
│ Stacks OOP 90 · IP 90                  ││                                       ││ B20 88          ││                   │
│ strategy @ it 400 · values @ it 400 [⟳]│└───────────────────────────────────────┘└─────────────────┘└───────────────────┘
└────────────────────────────────────────┘
──────────────────── thin progress bar; > 150 ms pending dims the hand view ────────────────────────────────────────────────
┌ Hand view ──────────────────────────────────────────────┬ Select data to display ──────┬ All | Bucket | Simple ────────┐
│ OOP hands  [Classes] Top two  Made × draw               │ [Strategy][S+EV][S+R][Compare]│ ┌Check ───┐┌Bet 15 (75%)┐┌Bet│
│ Group by [Made ▾] › [Draw ▾] › Hand          [Chains ▾] │ OOP (BB): [Range][Eq][EV]     │ │ 61.2%   ││ 22.1%      ││20 │
│ All ▸ Top set                               (breadcrumb)│ IP (BTN): [Range][Eq][EV]     │ │ 119,0xx ││ 43,0xx     ││(p)│
│ Filter: {AA**:$ds} && (nuts) · 612 hands at this node   │ Options ▾                     │ └─────────┘└────────────┘└───┘│
│ ┌ Hand        Mix        %Rng  Hands  Chk  B15  B20  EV  Eq ┐ │ Suits [ds][ss][r][3s][m]      │ ██████████▓▓▓▓▒▒ (mix bar)    │
│ │▾ Top set    ██▓▓▓▒▒▒▒  1.9%   412   12   30   58 31.4 88│ │ ┌ Distribution ────────────┐  │ [Range Explorer] Hands         │
│ │  ▸ Nut FD   █▓▒▒▒▒▒▒▒  0.6%   130    2   10   88 38.0 93│ │ │ ▁▂▃▅▆▇█ OOP   · markers │  │ Made hands      OOP │ IP       │
│ │  ▸ Wrap     ██▓▓▒▒▒▒▒  0.4%    88    8   25   67 35.2 91│ │ │ ▁▂▃▄▆▇█ IP              │  │  Top set   ▐█ 1.9%│█▌ 0.4%    │
│ │  ▸ No draw  ███▓▓▓▒▒▒  0.9%   194   20   41   39 27.9 84│ │ └──────────────────────────┘  │  Set       ▐██3.0%│█▌ 1.1%    │
│ │▸ Set        ████▓▓▒▒▒  3.0%   640   …                   │ │ ═════════ splitter ═════════  │  Top two pair …               │
│ │▸ Top two pair █████▓▒▒ …                                │ │ Top set · Nut FD  130 hands   │ Draws                          │
│ │▸ Nut straight ███▓▓▒▒▒ …                                │ │ ┌A♥K♥K♣7♦┐┌K♦K♣A♦7♠┐┌…┐ +118 │  Wrap · Nut FD · …            │
│ │▸ Top pair   …                                           │ │ │█████▒▒▒││████▓▒▒▒││  │     │ Flags  The nuts · NF blocker   │
│ │  …                     (rows ≤ 16k; leaves paged)       │ │ └────────┘└────────┘└──┘     │ Equity 75+ / 50-75 / …        │
│ └─────────────────────────────────────────────────────────┘ │                               │ Filtered OOP 612 (0.3%) …     │
│ HeatLegend (value modes only)                            │                               │ [Copy] [Customize…] [?]       │
└──────────────────────────────────────────────────────────┴───────────────────────────────┴───────────────────────────────┘
 Connected: hu_postflop_omaha, 12 threads · Balanced            …            it 400 · 0.31% pot · 2m 10s · Finished ▁▂▃ [Go][Stop]
```

**Unchanged:** NodeInfo, LineView, the stale stamp and Refresh, the TopFreqBoxes, the data buttons and seat rows,
size grouping, ActionSummary and the mix bar, the splitters with their saved ratios (0.47 / 0.74), the progress
rule, the status bar and the link bar.

**Changed, each for a stated reason:**
- **Game caption.** NodeInfo shows a muted "PLO4 · pot-limit" after the heading from a `game_label` string that
  is empty for NLHE no-limit, so NLHE is unchanged. The node badge (`node_badge()`: "≈ abstracted", "3-way pot")
  is untouched and keeps its SpotSelector slot.
- **`GridRegion` becomes the hand view** with a `PkTab` strip: **Classes | Top two | Made × draw** (Made × draw at
  postflop nodes only; on the river it has one column, §4.5). Each tab is also a View ▸ Hand Layout command, ⌃⌘1-3
  (free in the command catalog today; re-check at build time), listed in the ⌘/ sheet. For NLHE documents the
  strip is hidden and the region is today's grid.
- **Group-by strip, breadcrumb and filter line** above the table (§4.3, §6.1). In NLHE the filter field lives in
  the Range Explorer; for PLO it is also shown here, both bound to one `FilterSet`, because the explorer is
  often on its other tab [D-7].
- **Suit rows become suit-class chips.** The NLHE rows mean "first card's suit, second card's suit"; over 4-card
  hands in canonical order that means nothing, so `suit_filter_rows(4)` is *not* used. One row of `ToggleChip`s
  from the variant's suit classes: `ds ss r 3s m` (`ts` for PLO6; `r` hidden for PLO5/6). They stay a separate
  clause of the filter, never part of the expression, as the NLHE suit rows are.
- **"Combos" tab becomes "Hands"**, and "Frequencies vs one combo" becomes "…vs one hand", titles from data
  (`hand_noun`): NLHE keeps "Combos". Tab ids, menus and probe slots stay [D-9].
- **Small layout:** the header's [Grid | Explorer] reads [Hands | Explorer] (title from data); the Hands pane
  shows the hand-view tabs as a compact segmented control. Everything else follows gui.md §2.10.
- **Double Grid (⌥⌘G)** keeps its meaning, two hand views side by side, each with its own tab and seat. The
  typical pair is Top two (navigator) beside Classes; a pin in one scopes the other's `within`.

### 4.2 Data buttons in table form

The data buttons map onto table rows as they map onto grid cells, so the grid's muscle memory carries over:

| Mode | Mix cell | Extra columns after Hand · %Rng · Hands |
|---|---|---|
| Strategy | action bands (StrategyCell) | per-action freq; headers are `ActionChip`s in the action colour, labelled by `sized_action_label` and grouped by All / Bucket / Simple |
| S+EV | bands | + EV (emphasised), per-action EV (collapsible) |
| S+R | 2-D sub-bands as in the grid | as Strategy |
| EV / Equity / EQR | heat cell on the same ramp, with its number; HeatLegend under the table | EV, Eq, EQR |
| Range (a seat's) | yellow fill by mean weight (combos / hands) | Weight |
| Compare (U15) | diverging heat of action-EV A − B | the Compare bar above, as today |
| Blueprint nodes | unchanged | + Bucket ("≈ b123", or "mixed") |

"Bar width by weight" (U15 weight modes) scales the Mix bar by the row's reach share; off, bars are full width.
EVs with a large standard error keep the "~" prefix and greyed heat (grid_model rule). Eq / EQR columns hide in
Strategy mode (column chooser ⚙).

### 4.3 Classes: the HandClassTable

**Why new.** StrategyGrid draws one fixed cell per class. A PLO node has 16,432 preflop classes or up to 211,876
hands on a flop, in a user-chosen hierarchy: that needs indentation, expand / collapse, sorting and paging.
RangeExplorerPanel has flat two-sided bars; ComboDetail is a flat combo table. Neither has hierarchy or paging.

**Built from existing parts:** `TableRow` rows (row-h 20, `Accent.base` selection, no zebra), the Mix column from
StrategyCell's band code through **one flat band repeater** over the visible rows (rule §3.1.1), `Numeric` with
UA6 reserved widths (template strings such as "888,888"), `PanelHeader` / `Caption` headers. Fixed row height,
so scrolling needs no measurement. Accessible role `table`; each row's label reads "Top set, 1.9% of range,
check 12%, bet 15 30%, bet 20 58%".

**Group-by chain.** "Group by [Made ▾] › [Draw ▾] › Hand [Chains ▾]": one `ChoiceBox` per level from the keys
valid at this street; the last level is Class (preflop) or Hand (postflop).

| Street | Chain (default first) | Leaves |
|---|---|---|
| Preflop | **Pairs › Suits › Top two › Class** | 16,432 classes |
| Preflop | Top two › Suits › Class | |
| Preflop | Suits › Pairs › Class | |
| Flop, turn | **Made › Draw › Hand** | ≤ 211,876 (paged) |
| Flop, turn | Draw › Made › Hand | |
| Flop, turn | Made › Draw › Preflop class › Hand | |
| Any postflop | Equity bucket › Made › Hand | |
| Any postflop | Custom groups › Hand | |
| River | **Made › Hand** (the draw level is dropped; every draw value is 0) | ≤ 178,365 |
| Blueprint postflop | Bucket › Hand | |

- **Hand** = the board-isomorphism class (`iso_board`): hands that are the same up to suits the board does not
  tell apart. On boards without suit symmetry it is the single hand; the label is the representative in
  canonical order, in deck colours ("A♥K♥K♣7♦"), with "×N" when the class holds more than one hand.
- **Class** (preflop) leaves are labelled by the PL2 pattern that matches exactly that suit orbit, with suit
  variables: `AxAyKxKy`, `AxKxQyJz` (variables muted, ranks in Ink). Every label is valid filter text, so
  right-click ▸ "Filter to this row" and "Copy as range text" round-trip.
- The chain is remembered per (variant family, street kind) in Settings ▸ Data presentation, not per document.
  Named user chains are saved there too.
- **Draw level = the exclusive draw class** (8 values, precedence combo > nut flush draw > flush draw > wrap >
  open-ended > gutshot > backdoor > none). Draw *flags* (the nuts, nut-flush blocker, single draw bits) are
  filters, explorer rows and Key chips, never group levels: a hand cannot sit in two tree rows [D-6].

**Sorting.** A header click sorts *within siblings*; the tree stays intact. Defaults: made categories strongest
first (`CategoryDef.order`); preflop chain order (pairs: quads → no pair; suits: ds → monotone; top two: AA →
32); leaves by reach. With an action filter on (an action box clicked), siblings re-sort by reach × that
action's frequency (a pattern from the survey that fits the existing action-filter state). **While a solve runs
the order is frozen:** values update in place, rows re-sort only on Refresh (⇧⌘R) or a header click.

**Interaction** (the `GridInteraction` contract, plus the treegrid keys):

| Input | Effect | Today? |
|---|---|---|
| hover row | drives the tiles, Hands tab, "vs one hand", the box hover line, graph markers | yes |
| click / second click | pin / unpin | yes |
| ⇧ / ⌘-click | multi-select; feeds the boxes' selection totals | yes |
| ↑ / ↓ | move focus | yes |
| → / ← | expand / collapse; ← on a child goes to its parent | new, local to the table (in grids the arrows still move focus) |
| ⌥→ / ⌥← | expand all below (capped, §7.4) / collapse all | new |
| Return | toggle expand (activate) | yes |
| ⌥ held | freeze the detail | yes |
| Esc | pin and focus → selection → action filter → hand filter | yes |
| ⌫ | breadcrumb up one level | existing "up" key, now also for the breadcrumb |
| right-click | Filter to this row · Copy as range text · Show in Runouts (PL7e) · Copy rows (TSV) | the cell menu's shape |

No silent hiding of low-frequency hands (some tools hide ≤ 0.1% takers); the action filter already dims them
to 25%. A group with more than 5,000 children shows its first page and a footer row "Showing 200 of 114,096 ·
scroll for more"; rows not yet loaded draw a muted "…" placeholder.

### 4.4 Top two: StrategyGrid as a navigator

```
 Top two ranks · OOP              upper right: top card suited · lower left: top card unsuited
      A      K      Q      J      T   …     cell: bands; corner: % of range
 A [ AA  ][ AK  ][ AQ  ][ AJ  ][ AT  ] …    "Square size by weight" (U15) = the proportional view
 K [ AK  ][ KK  ][ KQ  ] …
 Q [ AQ  ][ KQ  ][ QQ  ] …
 …
 All ▸ AK, top card suited ✕                (breadcrumb after a drill)
```

- **Unchanged component**, 169 cells in the NLHE layout; only the feed is new (`build_grid()` takes 169 group
  rows instead of 1,326 combo arrays). Hover, pin, outlines, `light_backdrop` on the diagonal, Double Grid, image
  export and the label / number clamps all work as they are.
- **Cells = group key `top2s`:** row = highest rank, column = second rank (`HandShape.second`, which equals the
  top rank when the hand holds two of it). Diagonal = two or more of the top rank (AA cell = `AA**`, 6,961
  hands). Upper half = the highest card has a suit-mate in the hand; lower half = it has none [D-3]. It is the
  PLO analogue of suited / offsuit (nut-flush potential) and is defined for PLO5/6. Labels are "AK" in both
  halves with the tooltip "AK, top card suited / unsuited": "AKs" is a hold'em token the PL2 parser warns about.
  Every PLO4 cell is non-empty **[A]**; a cell empty for a variant (PLO5's "32 unsuited") uses the existing
  "not in range" state.
- **Density** (1 to 16,208 hands per cell): the corner value shows % of range, and U15's "Square size by weight"
  sizes the fill by the cell's weight. No proportional cell geometry (it would break the shape-generic geometry
  and keyboard model).
- **Drill-down:** click pins the cell and scopes the Classes tab (`within`); Return or double-click switches to
  Classes with "Suits › Class" (preflop) or "Made › Hand" (postflop) under the cell, with the breadcrumb; ⌫ or ✕
  goes back. No second-level side-card matrix [D-4].
- Preflop and postflop: it groups by hand shape, not board strength; on a flop it answers "which of my AKxx keep
  betting".

### 4.5 Made × draw: the CategoryGrid

```
                No draw  Backdoor  Gutshot  Open-ended  Wrap  Flush d.  Nut FD  Combo
 Top set        [███▓ ]  [██▓  ]  [█▓▒  ]  [ ··  ]    [█▓ ] [▓▒   ]  [▒▒  ]  [▒▒  ]
 Set            …
 Top two pair   …
 Two pair       …
 Top pair       …
 High card      …        (empty pairs hatched; empty rows and columns dropped)
```

- StrategyGrid with `columns` = draw classes present (≤ 8) and rows = made categories present (≤ 22),
  strongest at the top. StrategyGrid gains optional `row-labels` / `column-labels` (Caption strips outside the
  cells, `Border` lines); empty arrays keep every NLHE use pixel-identical. Labels move out of the cells because
  a (made, draw) pair cannot be named inside a cell; cells show % of range as their label plus the action numbers.
- (made, draw) pairs with no hands are hatched on `GridColors.blocked`. At most 176 cells, so the clamp rules
  apply unchanged.
- **River:** one column, header "No draws on the river" (made categories only); the tab is not hidden.
- Click pins and scopes Classes `within` (made, draw); Return switches to Classes at that cell ("Hand").

### 4.6 Hand detail (middle column) and the Hands tab (right column)

| Slot | PLO content | Component |
|---|---|---|
| ComboTiles (middle) | Header line: row label, hands, % of range; for a single hand its **Key chips** (made · draw class, "Nut flush blocker", "Nuts", "Nut rank 3", "8 straight outs") and "Removes 6.1% of IP's range". Hovered or pinned **leaf** (≤ 24 hands): one tile per hand, cards in deck colours, strategy bar or heat fill, existing step-down to short label / swatch / "+N". Hovered **group**: its top 12 hands by reach, then "+N hands · Hands tab" | ComboTiles unchanged (`ComboTileData.cards` is already a K-card list; `tile_grid(count)` is neutral) + a header line |
| "Hands" tab (right) | Paged, sortable per-hand table of the hovered or pinned row under the current filter: Hand (chips) · strategy bar · per-action freq · EV · per-action EV · Eq · EQR · Weight · Key (≤ 3 chips) · Nut rank · Outs · Bucket ("≈ b123") | ComboDetail generalized: K-card hand column, paging, the 4×4 suit matrix hidden when the hand has more than 2 cards |
| "Frequencies vs one hand" (top right) | the hovered or pinned leaf; for a group row its mix with "group of 130 hands" | unchanged |

Copy (TSV) copies the loaded page; "Copy all" pages through with progress. A blueprint leaf adds the caption
"Hands in a bucket share a strategy (≈)", the existing capability-note wording.

### 4.7 Key cards (PL7e; built variant-neutral)

```
         A     K     Q     J     T     9    8    7    6    5    4    3    2
   ♠  [██▓▒][██▓ ][█▓▒ ] …                                   (board cards: dead, card glyph)
   ♥  [▓▓▒ ][ K♥ ] …        corner: change of the chosen action vs the whole range ("+12")
   ♦  …
   ♣  …
```

A fourth hand-view tab using the Runouts window's 13 × 4 card matrix on StrategyCell. Each cell is "hands
holding this card" (group key `holds`, multi-membership). Bands show the action mix; the corner shows the change
of the selected action (or the most aggressive one) against the whole range. Hover lists those hands in the
tiles; click adds `Ah` to the filter. This is the "key cards" study three surveyed tools converge on, in the
app's own visual language. It is built variant-neutral so the planned NLHE Blockers view (`kBlockersView`,
gui.md §2.9) can reuse the component. Deferred to PL7e to keep PL7 near budget [D-15].

### 4.8 Middle and right columns

- **Seat rows** choose which seat the hand view shows (`HandTableQuery.seat`); default the actor.
- **DistributionGraph:** the component is unchanged. Its model reads per-seat curves from `query_hands`
  `group_by=["eqq:256"]` (§7.2) instead of looping over 1,326 combos. Hovered or selected rows are drawn as
  markers: the same query with the row as filter returns how many of its hands fall in each quantile bin.
- **ActionSummary, mix bar, size grouping:** unchanged (range-level `action_freq` / `action_combos` /
  `action_ev_avg`). Counts read "119,0xx hands" in PLO [D-9].
- **Range Explorer:** the same panel, row form, click / right-click / hover semantics and footer. Groups come
  from `category_defs("plo/1")`: *Made hands* (22 rows, empty rows hidden); *Draws* (8 exclusive draw classes);
  *Flags* (the nuts, nut-flush blocker; multi-membership, as NLHE flags); *Shape* at preflop nodes (pair class,
  suit class); *Equity*, *EV*, *Custom* as today. Row ids keep `made:<key>` / `draw:<key>` / `flag:<key>` /
  `eq:<lo>-<hi>`, so `FilterSet` and its canonical print are shared. Rows come from per-seat `query_hands`
  calls (§7.2), not 1,326 masks. Everything keys on the `scheme`, never on NLHE ids.
- **Runout strip and Runouts window (⇧⌘H):** the 13 × 4 card matrix is deck-based and stays. Range-level metrics
  per next card come from child `NodeView`s as today. "Focus: <pinned row>" (one `query_hands` per next card with
  the row's filter, about 48 × ≤ 16 ms, filled progressively under the progress bar) is PL7e; until then the
  focus control is disabled with the reason "Focus on a hand group is not available for this game" (no version
  text).
- **Node Locking (⇧⌘L):** disabled for PLO documents with the capability reason "This engine does not support
  node locks." (built, ruled out by the engine: rule 2). Blueprint bucket nodes keep `NodeLockAccess`'s existing
  read-only reason.
- **Compare Nodes:** disabled with "Compare Nodes is not available for this game" in PL7; PL7e rebuilds it on
  HandClassTable (before / after / diff columns per group row). As built (PL7e-3, pl7e.md §4): Compare with
  Blueprint opens the compare table for a PLO exact solve with a blueprint link; Compare Nodes stays off with
  "Compare Nodes compares a node before and after node locks; this engine does not support node locks."
- **Node CSV export (⇧⌘E):** exports the hand view's current chain and filter; "All hands" pages through
  `group_by=[]` in a background job with progress.
- **Action-box right-click "copy the range taking it":** copies class-weighted PL2 text, weights rounded to 1%,
  with a status-bar note when rounding was needed.

## 5. Components: reuse, generalize, new

| Component | Decision | Reason |
|---|---|---|
| Document window, menu bar, tab strip, link bar, status bar | **reuse** | variant-neutral; commands from the catalog |
| Game chooser | **extend**: two rows behind switches | UA3's extension point |
| Tree tab | **extend**: Game / Limit rows, PL cap wording, info state, PL preview, presets, solve classes | its header plans exactly this |
| SetupField | **generalize**: state 4 (info), error span | pot-limit info diagnostics; PL2's one error with a span |
| Preflop tab | **reuse later** (PL11) | – |
| NodeInfo | **reuse** + `game_label` | NLHE label empty |
| SpotSelector, node badge | **reuse** | N seats from data |
| LineView, NavCardPicker, CardPicker, BoardSlots, RunoutStrip | **reuse** | 52-card deck; paths are chips |
| TopFreqBox | **reuse**, title from data | fed by the leaf row |
| StrategyGrid | **generalize**: optional row / column label strips | Top two (169), Made × draw (R × ≤ 8) |
| GridModel / `build_grid()` | **generalize**: a group-row feed beside the combo-array feed | output already display-ready |
| StrategyCell | **reuse** in the table's Mix column and Key cards | one band language |
| **HandClassTable** | **new**, from TableRow, StrategyCell, ActionChip | the only component with hierarchy and paging (§4.3) |
| ComboTiles | **reuse** + header line | K-card tiles already supported |
| ComboDetail | **generalize** into the Hands tab: K-card column, paging, suit matrix hidden | table part already sortable and copyable |
| ActionSummary, mix bar, size grouping | **reuse** | range-level fields |
| Data buttons, seat rows | **reuse**; table mapping §4.2 | same muscle memory |
| Suit rows | **replace** with suit-class chips (PLO only) | per-position suits mean nothing for 4 canonical cards |
| RangeExplorerPanel | **reuse** component; **generalize** model (scheme, query rows) | E6's engine-defined categories |
| FilterSet / HandFilter | **generalize**: PL2 terms, suit-class clause, compiled engine-side for PLO | same state and semantics; 1,326-byte masks cannot hold 212k hands |
| DistributionGraph | **reuse** component, quantile model | ≤ 512 points, not 212k |
| HeatLegend, Sparkline, WeightBar, tokens/controls, browser and tree widgets | **reuse** | neutral |
| RangeGrid | **reuse** for `top2s` (geometry hard-wired to 13 is right here); feed of 169 cell values | – |
| RangeSheet | **generalize**: class tree instead of hand orders, ranking picker, suit-class chips | frame and flows identical |
| hand_orders (169 preflop orders) | **replace** for PLO with `rankings(variant)` | – |
| Runouts window | **reuse**; group focus in PL7e | card matrix neutral |
| Key cards grid | **new tab, existing matrix** (PL7e) | also serves NLHE Blockers later |
| Compare Nodes | **disabled with reason** in PL7; on HandClassTable in PL7e | builds its own 169 grid from combos |
| Node Locking | **disabled with reason** | fully 1,326-bound; no PLO lock API |
| Node CSV export, copy range | **generalize** (§4.8) | no single per-combo array |
| Tree Editor, Library, Favorites, Settings | **reuse** | – |
| `hand_math`, `grid_model` (169), `pk_range`, filter masks | **untouched for NLHE**; PLO goes through `HandTableModel` / the filter spec | unified_app §3.7: no rewrite |
| Component gallery | **extend**: page 8 "PLO hand views" | gallery and testbed rule |

Net new visual components: **one** (HandClassTable). The CategoryGrid of plo_scope §7.1 #2 is StrategyGrid with
label strips; HandDetail (#3) is ComboTiles with a header plus the generalized Hands table.

**Tokens and conventions.** Tokens only (`isolver_token_lint --strict`; the px baseline must not grow); a table
indent token, if needed, goes in tokens/*.slint with `isolver_token_tests`. Action colours stay a function of
(action kind, pot fraction): a pot-sized PL bet lands in `bet.le125`. The four-colour deck is already the
app-wide default; no PLO-only override, and the canonical card order is kept [D-16]. Numbers through
`NumberFormat` (units cycle with Space). Wording: short, sentence case, our own words, no version text.

## 6. Filters and the range editor

### 6.1 One filter model

`FilterSet` stays the single hand filter. For PLO it holds (1) explorer picks (same ids; OR within a group, AND
across groups; right-click negates), (2) a typed expression, (3) suit-class chips, (4) the action filter — the
same four parts as NLHE.

**The typed expression keeps the NLHE outer grammar** (`&&`, `||`, `!`, `( )`, `made:` / `draw:` / `flag:` keys,
`eq >= N`, `ev < N`, `"custom group"`, filter_set.hpp). Where NLHE accepts hold'em range text as a term, PLO
accepts a **PL2 hand expression** [D-5]:
- **the whole box is PL2** when it contains none of `&&`, `||`, `{`, `"`, a `made:` / `draw:` / `flag:` prefix,
  an `eq` / `ev` comparison or a bare category key: typing `AA**:$ds` just works (the common case);
- **inside braces as one term** otherwise: `{AA**,KK**}:$ds && made:top_set`. Braces because `[ ]` is taken by
  PL2 rank sets and `" "` by custom groups.

Row clicks print the same canonical form as NLHE (`(top_set || set) && (wrap)`), so the field never has two
grammars depending on the game. A muted caption under the field says what is applied: "Filter: {AA**:$ds} ·
ds · Made: Set, Top set". Postflop category tokens inside PL2 text (`#top_set`) are deferred [D-17].

**Custom groups** (Customize…, "Name; expression" lines) are kept **per game family**: NLHE expressions are
hold'em text and do not parse as PLO. PLO ships editable defaults: "AAxx; AA", "KKxx; KK", "Rundowns; $0g",
"Double-suited aces; AA:$ds", "Broadways; [A-T][A-T][A-T][A-T]" **[A: check each against PL2]**. They cover the
plo_scope §7.1 chips (AAxx, KKxx, rundowns, broadways); ds / ss are suit chips; wraps, nut flush draw, sets and
top two pair are explorer rows. No separate chip bar.

**On error** the filter keeps its last valid clause and the count reads "(last valid filter)", so the tables do
not flash while the user types; committing (Return or leaving the field) with an error drops the clause, as
NLHE does today. Recommended for NLHE too, as a small follow-up [D-8].

### 6.2 Diagnostics wherever PL2 text is typed

- PL2 stops at the **first** error, so the UI shows at most one error plus warnings, never "1 of N".
- **Error:** the field's error state (red), an underline under the error's span only, and one `Status.error`
  line ("AKs is a hold'em hand; did you mean AK**?") under the setup field, or in the Browser filter line's
  tooltip and status line. **Warnings** ("KKKK* matches no hands", "@0.5 means 0.5%") in amber; they do not block.
- **Spans without byte arithmetic in Slint.** The app core normalizes pasted ♠♥♦♣ / ♤♡♢♧ to `s h d c` before
  parsing (status note "converted suit symbols"), so the text is ASCII and byte offsets equal characters. It
  then hands the field two strings, the text before the span and the span itself; the field measures them with
  hidden `Text` elements in the same font and draws the underline. No byte ↔ character conversion in Slint, and
  it works with proportional fonts. A defensive `byte_to_char_offset` helper covers any non-ASCII that remains.
- **"Interpreted as"**: the tooltip shows the normalized form (the existing `SetupField` convention), e.g.
  "Interpreted as AA**:$ds, 15%plo4_eq_v1", and the Browser caption shows it only when it differs.
- **"?" help** lists the grammar and every macro with its exact expansion from a table in the app core
  (`$ds`: "exactly two suits, two cards each"…), because macro meanings differ between tools. It describes rank
  variables honestly, including PL2's open point that a rank variable may equal a member of a rank set.

### 6.3 Counts: three numbers, off the UI thread

"How many" has three answers, and each place shows the ones that matter there:

| Count | Source | Where |
|---|---|---|
| Pre-board ("40,590 hands, 15.0% of all") | `count_hands(variant, expr)` | setup summary (first) and tooltip; range sheet |
| Live on the board ("32,1xx live") | `count_hands(variant, expr, dead_cards)` (§8.3) | setup summary (second); range sheet |
| At this node (weighted, present) | the current `query_hands` page total | Browser filter line ("612 hands at this node") |

- The parse (≤ 0.05 ms) runs on every keystroke, so diagnostics are instant. Counts are debounced 150 ms (the
  navigation-pending threshold) and run on a serial `QueryWorker` with epoch superseding (D7); `ManualPoster` in
  tests. PLO4 counts cost 6-54 ms.
- While a count is pending the old one dims (`Opacity.dimmed`) rather than blanking; after 300 ms it reads
  "counting…". Count strings are laid out from template widths (UA6: no layout jumps). PLO5/6 (about 10× and 75×
  slower, extrapolated) stay usable this way.
- An empty result shows "0 hands" with the parser's diagnostic; `count_hands` returns ok with 0.

### 6.4 The PLO range sheet (RangeSheet frame, new body)

```
┌ OOP range ─────────────────────────────────────────────────────────────────────────────────────────┐
│ Select ▾  Range arithmetic ▾  Ranges ▾  From clipboard  Copy  Simplify   Undo  Redo  Invert  Swap   │
│ ┌ Top two (RangeGrid, 13×13) ───────────────┐ ┌ Classes (HandClassTable, Range mode) ─────────────┐ │
│ │ AA  AK  AQ …     upper: top card suited    │ │ Group by: Pairs › Suits › Top two › Class         │ │
│ │ AK  KK  KQ …     yellow = weight share     │ │ ▾ One pair            34.0%  ███████  [ 80 ]      │ │
│ │ …                                          │ │   ▸ Double-suited      …     ███      [100 ]      │ │
│ └────────────────────────────────────────────┘ │   ▸ Single-suited      …     █        [ 50 ]      │ │
│ Suits [ds][ss][r][3s][m]   (limits what a stroke writes)                                           │ │
│ Weight ▕████████▏ 100   [100][75][50][25][0]                              (WeightBar)              │
│ Top ▕██▏ 15%   Ranking [Equity vs a random hand (PLO4) ▾]   Classes near the cut are ordered by     │
│                                                              sampling noise (±0.2%).  (muted)       │
│ ┌ Range text ───────────────────────────────────────────────────────────────────────────────────┐  │
│ │ 15%, AK**:$ds@100, (KQ**)@50                                                                    │  │
│ │ ~~~~ (span underline on error)                                                                  │  │
│ └─────────────────────────────────────────────────────────────────────────────────────────────────┘  │
│ 41,2xx hands (15.2%) · 33,0xx live on K♥7♦2♣ 9♠          Interpreted as … (tooltip)        [?]      │
│                                                                              [Cancel]   [OK]       │
└─────────────────────────────────────────────────────────────────────────────────────────────────────┘
```

- **Kept from the frame:** menu row, Select presets, Range Arithmetic, Ranges list, From clipboard, Top-X slider,
  weight brush, Undo / Redo, Invert / Swap, count line, Cancel / OK.
- **The text is the source of truth.** A stroke, rectangle or erase over Top two cells at brush weight *w*
  appends one term per touched cell (cell pattern, then the active suit-chip clause, then `@w`); setting a class
  row's weight appends `(<row pattern>)@w`. PL2's rule "in a union the last matching term sets the weight" makes
  appending exactly paint-over. Undo / redo is text undo; copy and paste are text; the key is stable. Every
  preflop group key has a pattern: pair → `$np` / `$1p` / `$2p` / …, suits → `$ds` / …, top two → ranks with `*`,
  class → its suit-variable pattern.
- **Simplify** replaces the text with the parser's normalized form; offered, never automatic. Past 50 terms or
  2,000 characters the sheet offers "Store as weights" (`iso_f32_b64`, 65,728 B for PLO4); the text field then
  shows a read-only summary "Custom weights over 16,432 classes · type to replace" [D-11]. Cost guard: 200 terms
  must evaluate in ≤ 150 ms with per-class matching of suit-symmetric terms **[A]**.
- **Top-X** writes `X%` or `A%-B%`; the stored text always names the ranking (normalized `15%plo4_eq_v1`). The
  picker lists `rankings(variant)` by description, never by id. With no ranking for the variant (PLO5/6 until
  PL13) the slider and picker are disabled with "No hand ranking is available for this variant." The noise note
  stays visible [D-18]; the ? help adds that percentages take whole classes, so a count can fall a little short.
- **Class tree:** HandClassTable in Range mode (yellow fill, a `PkField` weight per row) replaces the NLHE
  preflop hand orders. Tiles: ComboTiles for the hovered class (≤ 24 hands). No per-hand locks.
- **Ranges from a solved node** (a Browser seat's Range row, or "copy the range taking it" as weights) are dense
  `hands_u16_zstd_b64` weights: the sheet opens read-only with the reason "Weights from a solved node; type a
  range to replace them." Conversion to text is deferred.
- **What is stored:** the document keeps the user's text exactly as typed; the spot key is computed from the
  normalized form, so two spellings of one range share cached solves [D-10]. This needs spot-key normalization
  to call the parser **[A: check how the NLHE path keys raw text today]**.

## 7. Engine data contracts (for gui_contracts.md "PL7 additions" later)

All additive (C1). Each field the UI reads gets a C7 fixture in tests/fixtures/api/.

### 7.1 `query_hands` (plo.md §6.3, built by PL6) as the views use it

| View | Query |
|---|---|
| Classes, level n | `group_by = chain[n..]`, `within = parent key`, filter spec, `sort_key`, `offset / limit = 200`, fields per data mode |
| Top two | `group_by=["top2s"]`, `limit=169` |
| Made × draw | `group_by=["made","draw"]`, `flatten=true` (≤ 176 rows) |
| Range Explorer | per seat: `["made"]`, `["draw"]`, `["flag"]`, `["eq:<edges>"]`, `["ev:<edges>"]`, `["custom"]` |
| Hands tab | `within = pinned / hovered key`, `group_by=[]`, page 200 |
| Tiles | `within = leaf key`, `limit = 24`; group hover `sort_key = "reach"`, `limit = 12` |
| Graph | `group_by=["eqq:256"]` per seat; markers: the same with the hovered row as filter |
| Key cards (PL7e) | `group_by=["holds"]` (52 − board rows) |
| Counts at the node | `total_rows` and summed `hands` of the current query |

### 7.2 Additions asked of PL6 (or a small PL6x)

| Addition | Shape | Used by | Cost note |
|---|---|---|---|
| group key `top2s` | 169 values in the NLHE grid layout (§4.4) | Top two, RangeGrid | board-free; cached with the features |
| group key `flag` (multi-membership) | one row per set flag; `page.overlapping = true` (totals do not sum) | explorer Flags | one pass, about 0.1 ms **[A]** |
| group keys `eq:<e1,e2,…>`, `ev:<…>` | the explorer's bucket edges | explorer value rows, a chain level | per-hand values exist |
| group key `eqq:<n>` | n reach-weighted equity quantile bins, **edges from the unfiltered present range**; each row carries its mean equity | DistributionGraph and its markers | one sort, 11 ms; cached per (node, iteration) |
| group keys `custom` / `custom1` | with `HandTableQuery.custom_groups = [{name, expr}]`: `custom` one row per group (overlapping, explorer), `custom1` first match then "Other" (a chain level) | explorer, chains | one filter pass per group, cached |
| group key `bucket` | blueprint nodes (`Capabilities.card_abstraction`) | Bucket chain, column | – |
| group key `holds` (PL7e, multi-membership) | one row per live card | Key cards | 4 adds per hand, about 1 ms on 211k **[A]** |
| `HandTableQuery.flatten` | rows of the innermost level of a 2-key chain in one page | grids | one aggregation |
| `HandFilterSpec` | `{expr (PL2 text), picks[{id, negated}], suit_classes (bit mask), action_filter, custom_groups}` instead of the bare `filter` string | every query | compiled on the worker to a per-(board, seat, spec) bitset (211,876 bits = 26 KB), per-board LRU of 32 **[A]**; a repeat pass is the measured 0.054 ms, a heavy expression (35-55 ms) is paid once per edit |
| leaf fields `kFeatures`, `kNutRank`, `kStraightOuts`, `kBlocks` | made, draw class, draw flags; nut rank; straight outs; share of the opponent's range sharing a card (summed over opponents, per seat in the tooltip) | Key chips, Hands tab columns | per-board cache; `kBlocks` about 0.2 ms per leaf **[A]** |
| row labels | iso leaves: the exact-class pattern (`AxAyKxKy`); `iso_board` leaves: canonical representative + multiplicity; groups: category labels | all views | – |
| partial sort | for `offset + limit ≤ 5,000`; full sort only for deep pages | sorting | 0.12 ms vs 11.2 ms measured |

### 7.3 Other API additions

- `category_defs("plo/1")` returning `{id, key, label, group, kind, order}`, the NLHE `CategoryDefs` shape with
  `kind` and `order` filled. PLO keys and draw groups stay as PL2 has them (`full_house`, "draw" / "flag",
  out-rank wording "Gutshot (one out rank)"): every component keys on `scheme` [D-19].
- `rankings(variant)` → `[{name, label, approx_stderr}]`; a macros table `{macro, expansion}` for the help.
- `count_hands(variant, expr, dead_cards)` also returning `live`.
- `pot_limit_max(limit, pot_start, stack, prev)` in poker.hpp: a pass-through of core `max_bet_to`.
- `Capabilities.variants`, `Capabilities.limits`, `Capabilities.node_locking` (if not already expressible);
  `HandSpace` on `Solution` and `NodeView`.
- An engine stub **`hu_postflop_omaha_stub`** that answers `query_hands` with PL2's real taxonomy and classifier
  over all hands and deterministic fake strategies, so CI drives every gate step without PL4 and the sizes are
  realistic. Fixtures: `query_hands_plo4_flop.json`, `…_turn.json`, `…_river.json`, `category_defs_plo1.json`,
  `capabilities_omaha.json`, plus a blueprint-node fixture.

### 7.4 App-core `HandTableModel` (PL6 names it; PL7b binds it)

- **State:** expanded keys, chain, sort, filter spec, seat, values stamp.
- **Flat model of visible rows.** A `slint::Model` whose `row_count` is the visible rows, returning placeholders
  for rows not loaded; created once per window, updated in place (`set_row_data` on value refresh; insert /
  remove notifications on expand and collapse). No nested repeaters per cell (C10′).
- **Fetching:** pages of 200 per level, one page prefetched ahead of the viewport. Cache key (solution, path,
  seat, chain, within, filter, sort, fields, `values_iteration`); LRU of 64 pages.
- **Expand-all cap:** at most 20,000 visible rows; beyond that it expands to the last group level and says so in
  the status line.
- **Hover never queries for the row itself**: it reads cached rows. Tiles and the Hands tab query `within` after
  the hover rests 60 ms; the last 32 results are cached, so sweeping 30 rows sends no 30 queries.
- **Stale keys:** `kNotFound` on a stale `within` collapses to the parent, keeps the pin if the key still exists,
  and leaves "Group no longer present" in the status line.
- **While solving:** visible pages refresh at the existing cadence, one query per visible page, sort frozen
  (§4.3). A refresh round that outlasts its period skips the next one (epoch superseding).

### 7.5 Frame budgets (one PLO4 flop node; measured costs from plo_scope §7.1 and pl2.md §6)

| Interaction | Work | Check |
|---|---|---|
| Hover a row or cell | 0 queries for the row; tiles 1 query (≤ 16 ms warm), after 60 ms rest | tiles lag a few frames, the row never |
| Expand a row | filter pass 0.054 ms + aggregate 0.24 ms + top-200 0.12 ms | ≪ 16 ms |
| Change sort | partial sort; full sort (11.2 ms) only for deep pages | OK |
| Type a filter | parse every key; compile 6-55 ms once after 150 ms debounce, then cached | off the UI thread; count within about 0.2 s |
| Navigate to a new board | classifier 12.8 ms + features 2.4 ms + first queries | about 20-30 ms; the 150 ms pending dim rarely shows |
| Refresh while solving | visible pages only (169 grid rows or about 40 table rows × levels) | each query ≤ 16 ms; skip a round if late |
| Range count | 6-54 ms PLO4, off-thread | "counting…" after 300 ms |
| Payload | rows only; never a dense per-hand `NodeView` (17.9 MB PLO4, 172 MB PLO5) | paged |

Nothing above depends on the 211,876-row Slint gate: defaults keep visible rows ≤ 16,432 and hand levels are
paged. The gate is still run (§9.3).

## 8. 3-way and blueprint behaviour

**3-way (PL12).** Nothing assumes two seats. The hand view shows the seat chosen in the data rows (default the
actor); the explorer columns, footer ("S0: … S1: …"), graph and ActionSummary are N-seat already; the node badge
reads "3-way pot". Equity is against both opponents; the header reads "Eq (vs 2)" from data, and `kBlocks` sums
over opponents with a per-seat tooltip. "Solve exactly" is disabled with "Exact solves are heads-up only." The
"Pot-limit 3-way: pot only" preset appears only in 3-seat documents. No 3-way PLO document is offered before
PL12 flips its switch.

**Blueprint / abstracted (PL11; a preflop-rooted document, so the SpotSelector badge slot exists).**
- Badge "≈ abstracted" beside the game label "PLO4 · pot-limit"; sampled values → "≈ values @ it N (estimated)".
- EV cells keep the "~" prefix and greyed heat; sorting by estimated EV adds the caption "Sorted by estimates;
  close rows may swap."
- A Bucket column appears only when `caps.card_abstraction && node.flags.abstracted`: the id, or "mixed" when the
  row spans buckets. "Bucket › Hand" is offered as a chain: it is the honest view of what the strategy depends on.
- Hand detail: "≈ b1,204" per hand and the caption "Hands in a bucket share a strategy (≈)".
- If PL1m's flush-dead merged index is used, the bucket tooltip adds "suits merged where no flush is possible"
  [D-20].
- The flop root's missing-abstraction panel and LinkButtons are reused unchanged; the UA2 link bar offers PLO
  exact re-solves per §3.3.
- Gating is by capability and node flags, never by engine id.

## 9. Tests and gate steps

### 9.1 App core (`tests/app/test_app_pl7_*.cpp`, `TEST(app_pl7_<what>)`; built by the tests/app glob, gui_contracts.md §3.5)

- `app_pl7_game_chooser`: PLO rows hidden with the switch off, offered on; `game_kind_of_spot` reads
  `game.variant` (missing = nlhe); `--new-game plo_hu_postflop`; last-kind fallback.
- `app_pl7_setup`: variant list from `Capabilities.variants`; family never switches; limit radio states and
  reason; cap radio text and `cap_mode` under `nl` / `pl`; pointer → field mapping incl. state 4; the PL preview
  against PL3's ladder (open 3.5 / 3-bet 11 / 4-bet about 33.5 at 100bb); SRP-flop Go reason; presets by variant.
- `app_pl7_range_field`: debounce and epoch superseding (`ManualPoster`); the three counts; span strings from
  byte offsets; suit-symbol normalization; "interpreted as".
- `app_pl7_top2s`: 169-cell feed; cell hands sum to `seat_combos` (the invariant); diagonal backdrop; every cell
  pattern round-trips through the parser on the fixture.
- `app_pl7_hand_table`: flatten / expand / collapse / expand-all cap; page prefetch; placeholders; sort within
  siblings; frozen sort while solving; stale `within` → parent; pin survives refresh; refreshes produce
  `set_row_data` only; data-button → Mix rendering; top-level totals equal the range-level fields.
- `app_pl7_category_grid`: axis order from `CategoryDef.order`; empty rows / columns dropped; river one column.
- `app_pl7_filter`: picks → spec → canonical text; whole-box PL2 vs `{…}` terms; suit-class clause; last valid
  while editing, dropped on commit; explorer counts equal table totals; per-family custom groups.
- `app_pl7_range_sheet`: stroke → appended term → expected weights via `parse_hand_range`; undo / redo; Simplify
  round trip; store-as-weights threshold; top-% names the ranking; PLO5 disabled reason; read-only node weights.
- `app_pl7_labels`: class patterns, `iso_board` representative + "×N", "Hands" wording, game label, Key chips.
- `app_pl7_palette`: a pot-sized PL bet maps to `bet.le125`; a non-all-in max reads "B20", not "A".
- C7 fixtures for every engine field read (§7.3).

### 9.2 Components and gallery

Gallery page 8 "PLO hand views": HandClassTable (3 levels, a placeholder row, a blueprint variant), Top two,
Made × draw with label strips, K-card tiles with the header line, the Hands table, the range-sheet class tree;
light and dark. `ComponentTestbed` instances drive the treegrid keys and pointer input
(`isolver_components_input`). Constant `accessible-role`; one `ThemeSync`; generated structs value-initialised.

### 9.3 GUI gate (`apps/isolver/gate_pl7.cpp`, `add_pl7_steps(const GateHooks&)`, self-registered: gui_contracts.md §3.5)

Runs with `--engine hu_postflop_omaha_stub --gate` under Xvfb at 1600 × 1000 in CI. Probe slots: claim
`views_slot` 211-260 for the hand-view tabs, table rows, breadcrumb, group-by boxes, suit-class chips, detail
header and count, move `kCount`, keep the static_asserts; tree-tab slots for the Game / Limit rows from the free
tree range; range-sheet slots after 518. Checked at build time.

| Step | What it proves |
|---|---|
| `pl7-new-game` | File ▸ New shows the PLO row (real pointer clicks); Open lands on the tree tab with PLO defaults and "PLO4" |
| `pl7-setup-pl` | limit and cap radios; `150%` → amber "plays as pot"; `a` → info caption; preview text; SRP flop → Go disabled with its reason |
| `pl7-range-count` | `AA**:$ds` → "864 hands"; `AKs` → red span under `AKs` + message; screenshot |
| `pl7-browser-classes` | expand Top set › Nut FD; pin; tiles and Hands tab follow; scroll loads a page; Esc ladder; light / dark shots |
| `pl7-top-two` | hover AK → tiles; Return → Classes within AK with breadcrumb; ⌫ back |
| `pl7-made-draw` | label strips present; hatching on empty pairs; river shows one column |
| `pl7-filter` | explorer click `made:top_set` + `{AA**}` → count; `ds` chip; table and explorer totals agree |
| `pl7-range-editor` | paint 3 cells at 50% → 3 terms appended; OK → document keeps the text; Undo |
| `pl7-blueprint` | stub blueprint node: badge, ≈ Bucket column, Node Locking reason |
| `pl7-nlhe-unchanged` | an NLHE document's Browser and tree tab match their baseline geometry (no Game row, no tab strip, no label strips) |
| `pl7-scale` | a 211,876-row lazy model scrolled 5 s: `INFO` p50 / p95 frame time under Xvfb; `PASS` ≤ 16.7 ms p95 only in the Linux box's `--perf` run (one run per config) |
| `uihide-hidden-inert` (existing) | the PLO preflop row and its commands hidden and inert |

`isolver_shell_tests` check the new View ▸ Hand Layout commands for duplicates and their ⌘/ entries. Real-engine
`--e2e` ("PLO4 river root solve → Classes → Hands tab → save / open") follows PL4 and PL5.

### 9.4 Package docs

docs/design/pl7{a..d}.md results files in the ua3.md form; gui_contracts.md "§4.N PL7 additions: PLO hand views
(C1, C7; date)"; gui.md §2.5 updated in place with light and dark snapshots, naming the behaviour emulated
("commercial PLO study tools' category table and top-two matrix") and recording each deviation with its reason
(no side-card matrix, no proportional cell geometry, no silent low-frequency hiding).

## 10. Packages, and open decisions

### 10.1 Decisions (each recommendation accepted by the user, 2026-12-09)

The user accepted the design and every recommendation below on 2026-12-09 and deferred implementation. The
rows keep their original wording; read each recommendation as the decision.

1. **[D-1] Start PL7a before PL4.** Entry and setup need only PL2 + PL3 merged and the stub; useful for building
   PLO trees early, though "PLO starts after preflop M5" stands. *Recommended:* yes, once M5 is done or when a
   lane is idle.
2. **[D-2] Default preflop chain.** *Recommended:* Pairs › Suits › Top two › Class (the common top level in the
   tools surveyed). Alternative: plo_scope's Pairs › High card › Suits › Class.
3. **[D-3] Top two split.** *Recommended:* top card suited (upper) vs unsuited (lower): simple and PLO5/6-proof.
   Alternatives: double-suited vs not, or a setting.
4. **[D-4] Second-level side-card matrix.** *Recommended:* no; drill-down goes to the table.
5. **[D-5] PL2 text in the filter field.** *Recommended:* whole box = PL2 when it has no outer-grammar tokens,
   `{…}` inside compound filters. Alternatives: another delimiter, or a separate "Hands:" field.
6. **[D-6] Draw grouping.** *Recommended:* the exclusive draw class as the group level; flags only as filters,
   explorer rows and Key chips.
7. **[D-7] Filter line in the hand view** as well as in the explorer, one `FilterSet`. *Recommended:* yes for
   PLO; consider it for NLHE later.
8. **[D-8] Filter on error.** *Recommended:* keep the last valid clause while editing, drop it on commit, in
   both games (a small NLHE change).
9. **[D-9] "Hands" vs "combos"** in PLO labels. *Recommended:* "hands"; NLHE keeps "combos".
10. **[D-10] Stored range text.** *Recommended:* the user's text in the document, the spot key from the
    normalized form.
11. **[D-11] Weights vs text.** *Recommended:* text always; offer "Store as weights" past 50 terms / 2,000
    characters; never write weights silently.
12. **[D-12] Variant selector scope.** *Recommended:* within the Omaha family; hold'em ↔ Omaha is File ▸ New.
13. **[D-13] Limit row in NLHE documents.** *Recommended:* hidden (NLHE tab pixel-identical).
14. **[D-14] Solve limits.** Offer 3-bet-pot flops (20-66 GB) at all, and the memory threshold. *Recommended:*
    offer with the check at 0.8 × RAM; opt-in 16-bit storage later.
15. **[D-15] Key cards in PL7 or PL7e.** *Recommended:* PL7e, built variant-neutral; pull it into PL7c (+0.2)
    if blocker study is the priority.
16. **[D-16] Four-colour deck.** *Recommended:* no PLO-only default; the app-wide default already covers it.
17. **[D-17] Category tokens in the filter text** (`#top_set`). *Recommended:* defer; rows and chips cover it.
18. **[D-18] Ranking noise note** under the top-% slider. *Recommended:* show it.
19. **[D-19] Category vocabulary.** *Recommended:* keep `plo/1` keys and groups separate, add `kind` and `order`,
    key every component on `scheme`.
20. **[D-20] Merged flush-dead buckets** (PL1m). *Recommended:* say "merged" in the bucket tooltip only.
21. **Scale gate on CI.** *Recommended:* `INFO` under Xvfb; `PASS` / `FAIL` only in the box's `--perf` run.
22. **Default new-document street.** *Recommended:* an SRP turn root (§3.1), since SRP flops are not offered
    for exact solves.

### 10.2 Packages (refining PL7; sizes in agent-cycles)

| Package | Content | Size | Depends |
|---|---|---:|---|
| **PL6x** (inside PL6 if it fits) | §7.2-§7.3: `top2s`, `flag`, `eq` / `ev` edges, `eqq`, `custom` / `custom1`, `bucket` keys; `flatten`; `HandFilterSpec` with the bitset cache; leaf feature fields; `category_defs("plo/1")` with kind / order; `rankings`; macros table; `count_hands(…, dead)`; `pot_limit_max`; `Capabilities.variants` / `limits`; `HandSpace` fields; `hu_postflop_omaha_stub`; C7 fixtures | 0.35 | PL2, PL3, PL6 core |
| **PL7a** Entry and setup | chooser rows and switches; structural kind helpers; Game / Limit rows; PL cap wording; `SetupField` state 4 and error span; PL preview; presets; solve classes and refusals; PLO range fields with counts and diagnostics; tests; gate `pl7-new-game`, `pl7-setup-pl`, `pl7-range-count`, `pl7-nlhe-unchanged` (tree tab) | 0.35 | PL2, PL3; the PL6x API parts (`count_hands` with dead cards, `pot_limit_max`, capabilities); UA3 |
| **PL7b** Browser hand views | `HandTableModel` binding; HandClassTable; chain strip, presets and breadcrumb; Top two (`top2s` feed into `build_grid`); StrategyGrid label strips and Made × draw; ComboTiles header; Hands tab (ComboDetail generalized); game label; data-button mapping; blueprint and sampled behaviour; Node Locking / Compare Nodes reasons; gallery page 8; scale gate | 0.65 | PL6x, S2 |
| **PL7c** Filters, explorer, graph | `FilterSet` PLO compile path, whole-box PL2 and `{…}` terms, last-valid rule; suit-class chips; Range Explorer on `plo/1`; per-family custom groups with PLO defaults; DistributionGraph quantiles and markers; CSV export and copy range | 0.35 | PL7b |
| **PL7d** Range editor | PLO RangeSheet: `top2s` RangeGrid painting into text, class tree in Range mode, ranking picker and noise note, Simplify, store-as-weights, read-only node weights, ? help | 0.35 | PL7a, PL7b |
| **PL7e** (done 2026-12-19; pl7e.md: estimates and group locks moved to engine follow-ups, Compare Nodes became Compare with Blueprint) | Key cards tab (variant-neutral, shared with NLHE Blockers); Runouts group focus; Compare Nodes on HandClassTable; solve-dialog estimates from the real engine; PLO group locks if an engine adds them | 0.6 | PL4, PL5, PL7c |

PL7a-d total **1.7 cycles** against plo_scope's 1.5, plus 0.35 in PL6x. The extra 0.2 is the range-editor
painting and the filter integration; dropping the Made × draw label strips to PL7e brings PL7b to about 0.55.
Order: PL7a early (D-1), then PL7b, then PL7c and PL7d in parallel. Everything runs against the stub; real-engine
e2e follows PL4 and PL5.

### 10.3 Assumptions to verify early (PL6x / PL7b spikes)

- every PLO4 `top2s` cell is non-empty, and every preflop class has an exact suit-variable pattern;
- the `HandFilterSpec` bitset cache size and hit rate on a flop;
- 200-term range text evaluates in ≤ 150 ms with per-class matching;
- `flag`, `holds` and `kBlocks` costs on 211,876 hands;
- the visible-page refresh stays ≤ 16 ms per query on the real engine while it solves;
- the 211,876-row lazy `slint::Model` (report only; nothing depends on it);
- the default PLO document (board, ranges) solves in the stated time on the stub's real successor;
- how the NLHE path stores and keys range text today (for D-10).
