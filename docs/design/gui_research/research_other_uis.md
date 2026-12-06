# Research: other solver and study UIs, and what they mean for the gpusolver GUI and suite browser

Date: 2026-12-05. Scope: GTO Wizard (most detail, because it is the model for the suite's study browser),
GTO+, Desktop Postflop / WASM Postflop, Simple Postflop, and briefly Jesolver, Deepsolver, TexasSolver,
HRC, MonkerViewer, QSolver and Poker Academy (a newer GTO-Wizard-style web product with well-documented
aggregate reports). PioSolver is the baseline throughout.

**Method and source quality.**
- GTO Wizard's help centre is detailed and first-party ([S1]–[S10]), so its descriptions below are reliable.
- PioSolver's public docs list the features but describe the viewer layout only briefly ([S20]–[S22]).
- GTO+, Simple Postflop and Deepsolver publish only marketing pages; the rest comes from third-party
  reviews, often affiliate sites. Treat those rows as "reported", not verified.
- Desktop Postflop and WASM Postflop (AGPL) were studied from their READMEs and release notes only
  ([S16]–[S18]). No code was read or copied.
- No usable source was found for QSolver, and none for MonkerViewer's UI.
- Everything is described in my own words. Bracketed tags such as [S4] refer to §6.

---

## 1. Product snapshots (short)

**GTO Wizard** (web, desktop wrapper, mobile; mainly a database of presolved spots, plus custom solving)
- **Modes:** Study (solution browser), Practice (trainer and Range Builder), Analyze (hand-history review)
  and custom solving with node locking ("GTO Wizard AI") [S10].
- **Study mode** [S1]:
  - a *spot selector* along the top. You click the actions in order (open, fold, 3-bet, call, …), and
    picking a later player's action folds everyone in between. A popup table of all players (hotkey J)
    sets up the preflop line in one step;
  - after preflop, a flop picker;
  - four tabs: Strategy, Ranges, Breakdown and Reports (keys 1–4).
- **Strategy tab** [S1]:
  - 13×13 matrix coloured by action mix. Hands not in range are black;
  - infobox with the actor, pot before and after, board and pot odds;
  - on hover, a per-combo panel showing each suit combo's mix;
  - *actions table*: the range-wide frequency and EV of each action. Clicking an action filters the
    matrix to the hands that take it. Sizes can be shown in % pot or bb (spacebar). Sizes can be grouped
    (S): All, Grouped (small / medium / large / overbet) or Simple (all bets as one "bet");
  - metric dropdown: Strategy, Strategy+EV, Strategy+EQ, EV, Compare EV, Equity, EQR, Range weights,
    All;
  - **Compare EV** colours the matrix by which of two chosen actions has the higher EV. "Best action"
    shows regret;
  - **Summary** sub-tab: a sortable per-hand table of strategy, weight, EV, EQ and EQR, plus
    "value removal" and "trash removal" blocker scores;
  - **Blockers** sub-tab: how each card you hold changes the opponent's frequencies;
  - **filters**:
    - hand-category bars, which also show each category's share of the range, with a range-length /
      full-length toggle;
    - suit filters for the high card and the low card;
    - action filters.
    Filters combine and are cleared with P;
  - **range display modes:** range height, full height, normalized, and horizontal (each combo shown
    separately);
  - colour themes are user-customizable.
- **Ranges tab** [S2]: OOP on the left and IP on the right, with:
  - combos, equity, EV and EQR for each range;
  - equity-bucket, hand-class and draw filters applied to both ranges;
  - an **equity distribution graph**: each combo is a point, x is its percentile within its own range, y
    is its equity against the opponent. The graph zooms by drag;
  - copy-range buttons in Pio/GTO+ text format, for the whole range or one action's range.
- **Breakdown tab** [S3]: for the selected action(s), each hand category's **Range%**, **Performed%**
  (how often the category takes the action) and **Represented%** (its share of the action's range), plus
  per-category equity-sorted "Manhattan" plots of strategy.
- **Aggregate reports** [S4]:
  - flop reports over all **1,755** strategically distinct flops, each weighted by its real probability;
    turn reports over every turn card of a flop;
  - chart view (stacked bars per flop) and table view (W toggles). The table has an "all flops" row and a
    "filtered" row;
  - **texture filters**, combinable and saveable as "my filters";
  - **grouping** by high card, suits, pairing or connectedness (disconnected / OESD possible /
    straight possible);
  - **subsets**: representative small flop sets;
  - sorting by any action, EV, EQ or EQR; above- and below-average highlighting;
  - an icon opens a flop in the browser or the trainer;
  - the report follows the current action line (for example "check, bet 33%");
  - in turn reports, hole-card filtering shows one exact hand across all turns.
- **Custom solving** [S7]:
  - Solution Builder: range editor (paint, a From/To width slider, per-hand weights, Pio/UPI text import
    and export, a ⇄ button that swaps ranges), stack and pot, per-street and per-player sizes (Automatic,
    Dynamic or Fixed), all-in threshold and merging, and Tree Edit for single nodes;
  - **"Prefill"**: takes ranges, stack and pot from an existing preflop solution by entering the preflop
    line;
  - solutions are named and **tagged** (many-to-many tags, not folders); parameter sets and ranges are
    saved separately;
  - EDIT reopens the builder from a solved spot.
- **Node locking** [S8]:
  - Set Strategy: paint per hand or per category;
  - Set Frequency: sliders, then "overwrite unlocked" or "overwrite all", with hands moved in EV-loss
    order;
  - Lock/Unlock per hand or category;
  - **Compare Nodes**: before and after side by side, also as EV, broken down by equity bucket, category
    or draw.
- **Range Builder** (trainer) [S9]:
  - paint mode, per-action frequency slider and presets, pinning a combo to paint single suits;
  - **lock icons** protect combos from category painting;
  - undo/redo, focus mode (F), suit-visibility selector;
  - a 0–100% score against GTO, broken down by category.
- **Analyze mode** [S5][S6]:
  - uploaded hands in a sortable, filterable table (spots, boards, hole cards, dates, EV loss);
  - colour-coded mistakes (red blunder, yellow inaccuracy, green correct);
  - a replayer, and a "go to solution" jump;
  - each real bet size is matched to the nearest solution size, with the difference shown in brackets;
  - hands without a matching solution get the status "Non-existing GTO spot".
- **Recent expansion** [S12]: multiway preflop solving (up to 9 players, asymmetric stacks, rake, antes,
  straddles, locked ranges and opponent "profiles"), and 3-way postflop. A 2026 restructuring merged its
  formats into Cash and Tournament [S29].

**GTO+** (Windows, desktop, one-time licence; from the makers of Flopzilla) [S14][S15]
- HU postflop solver with a "user-friendly tree editor".
- Internal analysis tools, with no need to export.
- **Recalculates runouts** without re-solving the whole tree.
- A one-button card-removal toggle.
- A **database of solved trees with comparison**, and scripting.
- Small save files (hundreds of KB), because data is recomputed on demand.
- A **graphing system that plots any property against any other** at any point of the solution.
- Reviews call the UI friendlier than Pio but dated [S15].

**Desktop Postflop / WASM Postflop** (Tauri/web UI, AGPL, development suspended at v0.2.7) [S16]–[S18]
- **Layout:** setup sections (ranges, board, tree configuration), run solver, then a Results tab that
  v0.2 moved to the top. The v0.2 rewrite enlarged the results viewer and made navigation "more
  intuitive".
- **Results features:**
  - turn and river reports (charts) that stay available after OOP acts;
  - stats at turn, river and terminal nodes;
  - a side-by-side tab comparing both players' ranges;
  - CSV export;
  - a "Graphs" tab;
  - import and export of saved ranges and tree configurations;
  - bunching effect support;
  - text input for the board.
- **Never shipped:** saving solved trees, node locking, aggregated multi-flop reports, a trainer.

**Simple Postflop** (Windows, Simple Poker suite) [S19]
- Tree building with add/remove actions, several algorithms (fast or low-memory), "fixed strategies"
  (node-lock-like) and exploit computation.
- Strategies, EV and equity at every decision.
- Reports made of "metric sets".
- Bulk solving across the 1,755 flops.
- A sister product does preflop (Simple Preflop Holdem), including cloud preflop solves.
- The UI is reported as a colour-coded matrix plus strategy editor, less customizable than Pio [S15].

**Poker Academy** (web, newer; its aggregate-report guide is unusually detailed) [S23]
- **Report scope:** flop subsets of 25, 49, 95 or 184 flops, all 1,755, a custom list, or all 49 turns.
- **Dry run:** shows the board count, how many boards are already in the library, how many are left to
  solve, and the estimated time.
- **Walking the line:** the action line is clickable, and each action **re-aggregates one node deeper**
  across all boards.
- **Class lens:** limits every number to one hand class. Boards without the class show "no data", not 0.
- **"Simplify" drawer:** the EV cost of forcing one action on every board.
- **Compare:** board-by-board diff of two reports, with a "largest divergences" strip and a delta column.
- **Heat-map tiles** per board.
- **Drill:** "Drill N scenarios" from the current filter.

**Others, briefly**
- **Jesolver:** a UPI engine that replaces Pio's solver inside PioViewer, sold on speed and memory. It has
  no GUI of its own [S24]. Lesson: Pio's text protocol let a third-party engine reuse Pio's whole UI.
- **Deepsolver:** cloud, browser-based. It solves one street at a time in real time, has a built-in
  preflop range library and a "Find exploit" mode [S25].
- **TexasSolver:** open-source C++ solver with a Qt GUI (range selector, board selector, settings editor,
  strategy explorer) and JSON strategy dumps; AGPL [S26].
- **HRC (HoldemResources Calculator):** preflop, including ICM/FGS; Monte Carlo with postflop equity
  realization, abstracted postflop buckets, and a range editor with bookmarked ranges [S27]. It is the
  closest existing analogue of our planned preflop MCCFR engine.
- **MonkerSolver / MonkerViewer:** the established multiway preflop and postflop tool. Its solutions are
  traded as viewer files and exported to Pio range format [S28]. I found no reliable UI documentation.
- **QSolver:** no usable sources found; omitted.

---

## 2. Comparison table: UX features vs PioSolver

Legend:
- **Y**: documented;
- **(r)**: reported by a third party only;
- **–**: not offered or not documented in the sources;
- **"Pio†"**: well known about PioViewer but not stated in the public pages fetched. Verify against a
  current PioViewer.

| Area | Feature | PioSolver | GTO Wizard | GTO+ | Desktop Postflop | Simple Postflop |
|---|---|---|---|---|---|---|
| **Setup** | Range editor: 13×13 grid, weights | Y; arbitrary weights, invert, saved ranges in folders [S20][S21] | Y; paint, From/To slider, weights, swap ⇄ [S7] | (r) | Y; saved ranges import/export [S17] | (r) [S15] |
|  | Range text import/export | Y (Pio format is the de-facto standard) | Y (copies Pio/GTO+ format, per action too) [S2][S7] | Y (GTO+ format) | Y | (r) |
|  | Board input | Y | Y (flop last; can change later) [S7] | Y | Y (picker, plus text from v0.2.7) [S17] | Y |
|  | Bet tree: sizes per street/player | Y; add/remove sizes, shows RAM change [S21] | Y; Automatic / Dynamic / Fixed, % pot, geometric, ×previous [S7] | Y; tree editor [S14] | Y | Y; add/remove actions [S19] |
|  | Per-node tree edit | Y (add/remove line) | Y (Tree Edit) [S7] | Y [S14] | – | Y [S19] |
|  | Prefill from a preflop solution | – (manual ranges) | **Y** [S7] | – | – | partly (Simple Preflop) |
|  | Tree size / memory preview | **Y** [S21] | – (cloud) | Y (low memory claim) | (r) | (r) |
| **Solve** | Run / stop, accuracy target | Y (Build tree → Go → Stop) [S20] | cloud, opaque | Y | Y | Y; algorithm choice [S19] |
|  | Live exploitability readout | Y | – | Y | Y | Y |
|  | Batch over many flops | Y (scheduler / scripts) [S21] | Y (credits) [S11] | Y (database, scripts) [S14] | – | Y [S19] |
|  | Scripting / text protocol | **Y (UPI)** [S20] | – | Y (scripting) [S14] | – | – |
|  | Node locking | Y [S21][S22] | Y; paint, frequency sliders, lock masks, compare [S8] | Y (reported "locking") | engine only, no UI [S16] | Y ("fixed strategies") [S19] |
| **Browse** | Strategy grid by action mix | Y | Y | Y | Y | Y |
|  | Per-suit combo values | **Y** [S21] | Y (hover combo panel; horizontal mode) [S1] | (r) | Y | (r) |
|  | Strategy / EV / equity / range views | Y [S20][S21] | Y + EQR, Range weights, All [S1] | Y | Y | Y |
|  | Range-wide action freq + EV table | Pio† | **Y**; click filters the grid [S1] | (r) | Y | (r) |
|  | Compare EV of two actions / regret | – | **Y** [S1] | – | – | – |
|  | Hand-category filters | Pio† (filters panel) | **Y**; category bars, suits, actions; combinable [S1] | Y ("hand filters", reported) | added in a later release per one source, not in release notes [S16][S17] | (r) |
|  | Blocker analysis | – | **Y** (Blockers tab, removal scores) [S1] | card-removal toggle [S14] | – | – |
|  | Side-by-side ranges, equity graph | Range Explorer [S21] | **Y** (Ranges tab, equity distribution) [S2] | graphs [S14] | Y (compare tab) [S17] | – |
|  | Range construction per action | – | **Y** (Breakdown) [S3] | – | – | – |
|  | Turn/river card navigation | **Y**; vertical browsing, Ctrl+arrows change rank/suit [S21] | Y; board picker, turn report [S4] | Y | Y | Y |
|  | Runout report (all next cards) | Y (aggregation over runouts) [S21] | Y (turn report) [S4] | recalc runouts [S14] | Y (turn/river charts) [S17] | (r) |
|  | Units: % pot vs bb | Y [S21] | Y (spacebar) [S1] | – | – | – |
|  | Customizable colours | Y [S21] | Y (themes) [S1] | – | revised palette [S17] | – |
|  | Strategy rounding / simplification | Y (0/25/50/75/100) [S21] | Automatic sizing; size grouping [S1][S7] | – | – | – |
|  | Graphs (any property vs any) | – | equity distribution [S2] | **Y** [S14] | Graphs tab [S17] | – |
|  | Export (CSV / clipboard) | Y | copy ranges [S2] | – | **CSV** [S17] | – |
|  | Trainer | Y [S21] | Y (Practice, Range Builder) [S9] | – | – | – |
|  | Deep links into a spot | Y ("PioViewer URI links", manual section) [S22] | URL per spot (web) | – | – | – |
| **Reports** | Aggregate over flops | Y (scripts / batch) [S21] | **Y**; 1,755 flops, subsets, filters, grouping, chart/table [S4] | DB comparison [S14] | – (roadmap) [S16] | bulk flops, metric sets [S19] |
|  | Report follows the action line | Pio† | Y [S4] | – | – | – |
|  | Texture filters / grouping | Pio† (script-side) | **Y** [S4] | – | – | – |
| **Database** | Saved solutions | Y; full or small saves, recalculated on browse [S21] | Y (cloud; tags) [S7] | Y; tiny saves [S14] | ranges/configs only [S17] | Y |
|  | Presolved library | community packs | **Y** (core product) | – | – | – |
|  | Preflop → postflop drill-down | – (separate preflop tools) | **Y** (spot selector → flop) [S1] | – | – | via Simple Preflop |
|  | Hand-history analysis | – | **Y** [S5] | – | – | – |
|  | Multiway | – | Y (preflop up to 9; postflop 3-way) [S12] | – | – | – |

**Takeaways**
- **Pio** wins on control and transparency: tree and memory preview, a text protocol, per-suit detail,
  vertical runout browsing, and saves that are partly recalculated.
- **GTO Wizard** wins on reading a solution: the action table that filters the grid, Compare EV, category
  bars, Breakdown, Blockers, the equity graph and aggregate reports.
- **The useful combination for us:** Pio's workflow and density, plus GTO Wizard's reading aids placed in
  Pio-style panels.

---

## 3. Ideas worth adopting in the PioSolver-like solve app

Guardrails, so the app keeps its Pio feel:
- (a) Keep Pio's top-level flow: **tree building → calculation → browser** as document-window tabs, with a
  tree/line view on top and the grid as the main pane.
- (b) Add new things as **view modes, inspector panes or popovers**, never as a different navigation
  model.
- (c) Every addition must work with the keyboard. Pio users browse by keyboard (vertical browsing).
- (d) Defaults look like Pio; the GTO-Wizard-like extras are switched on per window.

Each idea is tagged with the release we'd put it in (v0.1 / v0.2 / v0.3, as in gui_scope.md).

### 3.1 Browsing and reading the solution

1. **Action table that filters the grid (v0.1).**
   - Below or beside the grid, list one row per action: label ("Bet 18 · 33%"), range-wide frequency,
     combos and EV [S1].
   - Clicking a row (Cmd-click for several) dims the hands that don't take that action.
   - This is the single most useful GTO Wizard idea, and it fits Pio's "strategy + EV" panel.
   - Needs only `NodeView` data the session already plans (gui_scope §4).
2. **Line breadcrumb with click-to-jump (v0.1, already scoped).**
   - Show sizes as both % pot and chips; one key toggles units, like GTO Wizard's spacebar [S1] and Pio's
     "% pot or absolute" option [S21].
   - Render dealt cards as card glyphs inside the breadcrumb.
   - Each crumb gets a context menu: "copy path" (our `find()`/`path()` token syntax), "copy range here",
     "open runout report".
3. **Quick runout switching (v0.1).** Combine:
   - **Pio's vertical browsing**: arrow keys step to the next or previous rank or suit of the turn/river
     card and keep the same action line below it [S21];
   - a **runout strip**: 52 small card tiles under the board. Each tile is coloured by a chosen stat at
     the equivalent node (bet frequency, EV, …). Dead cards are greyed, and isomorphic cards show their
     representative's value. This is GTO Wizard's turn report and Desktop Postflop's turn/river charts in
     miniature [S4][S17];
   - clicking a tile switches card and keeps the line.
   - Engine need: evaluating the node across all instantiated cards in one query. `decision_instances()`
     and the isomorphism map make this cheap.
4. **Metric modes for the grid (v0.1 to v0.2).**
   - Strategy (default), Strategy+EV, EV, Equity, **EQR**, Range weight, and **Compare EV (A vs B)**,
     which colours by the EV difference between two actions and also gives regret per combo [S1].
   - Pio already has strategy, EV, equity and range [S20]. Compare EV and EQR are cheap additions on top
     of node values (gap 2 in gui_scope §4).
5. **Range display modes (v0.1 to v0.2).**
   - Cell height proportional to reach (range height, Pio's default look), full height, or normalized.
   - A "horizontal" mode that draws each suit combo separately [S1].
   - Pio's "dead hand display" and "averaging" options [S21] are the same family of options.
6. **Hover combo panel (v0.1, scoped).** A 4×4 suit matrix (pairs: 6 combos; suited: 4; offsuit: 12)
   with each combo's mix, EV, equity and weight. Blocked combos are black.
7. **Category bars as filters (v0.2).**
   - Bars for made-hand and draw categories, each showing its share of the range and the action mix
     inside it [S1][S3].
   - Clicking one filters the grid and the action table.
   - Combine with suit filters and action filters; one key clears everything (GTO Wizard uses P).
8. **Breakdown pane (v0.2).**
   - For the selected action(s): each category's Range%, Performed% and Represented% [S3].
   - This answers "what is this bet made of?" faster than reading 169 cells.
9. **Ranges pane with equity distribution (v0.2).**
   - OOP and IP ranges side by side at the node, with combos, equity, EV and EQR [S2]; Desktop Postflop
     has an equivalent compare tab [S17].
   - An equity-distribution plot (combo percentile vs equity), drawn with Swift Charts.
   - Pio's Range Explorer [S21] is the in-app equivalent; ours opens at the current node.
10. **Blockers pane (v0.3).** How each hole card the actor holds changes the opponent's response
    frequencies [S1]. Moderate engine cost: a per-card reweighting of the opponent's strategy.
11. **Bet-size grouping toggle (v0.2).** All / Grouped (small, medium, large, overbet) / Simple (bet vs
    check) [S1][S4]. This is useful when the tree has many sizes, and it is the same grouping the suite's
    aggregate reports need (§4.4).
12. **Copy and export (v0.2, scoped).**
    - Copy the range at a node or for one action in Pio text format [S2].
    - Export the node's per-combo table to CSV [S17].
    - Copy a deep link (§4.1). Pio has URI links [S22].
13. **Graph builder (later).** Plot any per-combo property against any other at the node, as GTO+
    offers [S14]. Swift Charts makes this cheap once `NodeView` exists.

### 3.2 Setup and range painting

14. **Better range painting (v0.2):**
    - a drag brush with a weight slider and preset weights (0/25/50/75/100);
    - a From/To width slider: top x% by a preflop ordering [S7];
    - **pin a cell** to paint single suit combos [S9];
    - **lock cells** so that category or slider painting does not change them [S9];
    - undo and redo (native macOS UndoManager);
    - a **swap ranges** button [S7];
    - an invert range command, which Pio has [S21];
    - paste and copy in Pio text, round-tripping with M1's formatter.
15. **Prefill from a preflop source (later; it connects the suite).** "Import ranges, pot and stacks from a
    preflop line" [S7]. In the solve app this is a sheet. In the suite, the browser opens the solve app
    already prefilled (§4.2).
16. **Dry run before solving (v0.1, scoped as "Build tree").**
    - Pio shows RAM per tree [S21]; Poker Academy also shows the board count, reuse and estimated
      time [S23].
    - We show nodes per street, memory, and **estimated time to the target exploitability**, using
      measured iterations/s for the backend.
17. **Tree-size feedback inside the size editor.** Pio shows how RAM changes as sizes are added [S21].
    Recompute `estimate_memory()` live (it is cheap) and show the change next to each size string.

### 3.3 Solving and later analysis

18. **Exploitability sparkline (v0.1, scoped).** It is our main advantage over Pio, since we are faster;
    make convergence visible.
19. **Compare nodes / compare solutions (v0.3, with node locking).** Two strategy grids side by side
    (before and after a lock, or two tree configurations), with an EV-difference mode [S8].
20. **Rounding / simplify view (later).**
    - Pio rounds strategies to 0/25/50/75/100 [S21].
    - Poker Academy shows the EV cost of forcing one action [S23].
    - We can compute the cost exactly: `set_average_strategy()` plus `best_response_values()` already
      exist.
21. **Colour scheme.**
    - Keep Pio-like semantics: fold blue, check/call green, bets warm, getting darker with size; this is
      also roughly GTO Wizard's convention.
    - Derive the colour from **(action kind, size as a fraction of pot)**, not from the action's position
      in the list. Then the same size always has the same colour, across nodes, solutions and both apps.
    - Offer presets (Pio-like, colour-blind-safe), as Pio [S21] and GTO Wizard [S1] both let users
      customize colours.
22. **Saved spots: folders plus tags.**
    - Pio uses folders [S20]; GTO Wizard uses tags [S7].
    - On macOS, use **Finder tags on solution files**: both models come free and Spotlight finds them.

**Not worth adopting in the solve app:** the trainer and the hand-history analyzer. They belong to the
browser or a later study app, and they depend on the database.

---

## 4. What the GTO-Wizard-style database browser needs

### 4.1 Spot identity and naming

Separate three things. GTO Wizard blurs them, and our database cannot.

| Concept | Definition | Example key parts |
|---|---|---|
| **Game** | Rules shared by many spots | variant (NLHE), format (cash / MTT chipEV / ICM), seats, blinds, antes, straddle, rake profile, starting stacks (bb, per seat) |
| **Spot** | A public state where a solution starts | game + **canonical preflop line** (who acted and how, with sizes) + **canonical board** (Waugh-canonical flop or flop+turn+river) + derived pot, stacks and players in the pot |
| **Solution** | One engine's answer for a spot | spot + ranges (exact, or "derived from preflop solution X at node Y") + tree configuration + engine, version and settings + accuracy (exploitability % pot) + created date |

- **Stable ids:** a content hash of the canonical serialization (for example a short BLAKE3 or SHA-256
  prefix) for game, spot and solution. Several solutions per spot are allowed (different trees, engines,
  accuracies). The browser picks a **default solution per spot** by a policy (the preferred tree config,
  then the best accuracy).
- **Human-readable name,** generated rather than stored, so naming cannot drift:
  `Cash 6max 100bb · BTN open 2.5 / BB call · SRP · K♠7♦2♣ · tree "Pio S3"`.
  GTO Wizard similarly names spots by format, seats, depth and preflop line [S1][S29].
- **Canonical vs displayed suits:**
  - the database stores the canonical board plus the user's **suit permutation**;
  - the UI always shows the board the user entered and applies the permutation to every per-hand vector;
  - this is the same mechanism as gui_scope gap 3 (`HandPermutations`), so build it once in the shared
    core.
- **Node path:**
  - Postflop, reuse the existing token syntax (`-` root, `/`-joined `F X C B<amt> R<amt> A<amt> D<card>`,
    `solver.hpp`).
  - Preflop and multiway need seat-qualified tokens, for example `UTG:R2.5/HJ:F/…/BB:C`, with amounts in
    bb so they are independent of stack size.
  - Full address = preflop line + board + postflop path.
  - Normalize amounts to "bet-to in chips" internally and render % pot in the UI, as Pio and GTO Wizard
    both allow [S1][S21].
- **Deep links:** a `gpusolver://` URL scheme encoding (solution id or spot key) + path + board + view
  state (tab, metric, filters). Both apps register it, so "open this node in the solver" and "open this
  spot in the browser" are just links. Pio's URI links feature shows the demand [S22].
- **Missing solutions:**
  - GTO Wizard's analyzer reports "Non-existing GTO spot" [S5];
  - our browser should instead offer **"Solve this spot…"**, which opens the solve app prefilled
    (§4.2).

### 4.2 Preflop-to-postflop navigation

- **Spot selector** (GTO Wizard pattern [S1]):
  - a horizontal row of seats with action chips;
  - clicking a later seat's action auto-folds the seats in between;
  - a popup shows the whole table (hotkey);
  - the strategy grid shows the acting seat's preflop strategy (a stacked-bar grid identical to the
    postflop one).
- **Rule layer, made visible:**
  - once a line gives a 3-way+ pot preflop, only all-in or fold is legal (PLAN §10), so those branches
    end in showdown nodes and the selector shows them as terminal;
  - lines that leave a **heads-up pot** end with a **board picker** with two choices:
    1. **A specific flop:** open the postflop solution, or offer "Solve this spot" in the solve app.
       Ranges come from the preflop solution's reach at that node, and pot and stacks from the line
       (GTO Wizard's "Prefill" [S7]);
    2. **"All flops":** open the aggregate report for that preflop node [S4].
- **Back-navigation:** the breadcrumb covers the whole hand: preflop line → board → postflop line. Clicking
  a preflop crumb leaves the postflop solution and returns to the chart.
- **The solve app needs from this:** a launch API taking a spot plus ranges (or a solution plus node),
  with "open read-only" or "solve with config X" modes, and a way to **publish a finished solve into the
  database** (export to the common schema; PLAN §10).

### 4.3 Solution summaries

Aggregate reports and library listings must never decompress full strategies. At export time, each
solution writes a **summary record**:

- **Header:**
  - spot key, solution id and provenance (engine, version, config hash, iterations, exploitability %
    pot, solve time, hardware);
  - tree configuration (size strings), starting pot and stacks;
  - each player's range, combo count, EV, equity and EQR at the root.
- **Node summaries** for the top **K levels** of the tree (default: the flop decisions up to and
  including the first raise, plus the first turn decision for every turn card). Per node:
  - actor, pot, actions;
  - each action as (kind, chips, % pot, size bucket);
  - range-wide frequency per action, EV per action, and each player's EV / equity / EQR;
  - optionally per **hand category**: frequency per action and the category's range share. These feed
    class lenses and Breakdown across flops [S3][S23].
- **Per-hand payload** (separate blob, compressed to 8–16 bits): strategies, EVs and equities at every
  stored node. This is PLAN §10's schema; summaries are derived from it.
- **Turn summary:** every instantiated turn card at the flop's first decisions, which feeds turn reports
  [S4] and the solve app's runout strip.

The solve app must therefore compute **node values at arbitrary nodes** (gui_scope gap 2) and **category
aggregation** (gap 4) in the core, not in UI code, because the exporter reuses them.

### 4.4 Aggregate reports across flops

- **Flop set:**
  - the 1,755 canonical flops with **multiplicity weights** (raw deals per canonical flop), so filtered
    averages stay probability-correct [S4][S23];
  - plus named **subsets** (for example 25/49/95/184 flops [S23]);
  - plus user lists.
  - Subsets need their own weights: each representative flop stands for a cluster.
- **Texture tags,** precomputed per canonical flop in the shared core:
  - high card;
  - pairing (unpaired / paired / trips);
  - suits (rainbow / two-tone / monotone);
  - connectedness (no straight possible / OESD possible / straight possible) [S4];
  - "wetness" and broadway count as extras.
  - Saved user filters are boolean expressions over these tags.
- **Following the action line:**
  - the report re-aggregates at the browsed node across all flops, using the same path [S4][S23];
  - trees can differ between solutions, so match actions by **(kind, size bucket)** rather than exact
    size. Default bucket edges are ours to pick; GTO Wizard documents the buckets (small, medium, large,
    overbet) but not their edges;
  - flops without the node show "no data", not zero [S23].
- **Views:**
  - chart: stacked bars per flop with an average line;
  - table: an "all" row, a "filtered" row and per-flop rows; sortable, with above- or below-average
    highlighting [S4];
  - grouped: one row per texture group;
  - a heat-map of tiles [S23].
- **Drill-down:** a row opens that flop at the same node. Run the report itself in the browser, with a
  "Solve missing flops…" dry run that shows how many flops are already solved, how many are missing, the
  estimated time and memory [S23]. The batch pipeline (PLAN §10) runs that job.
- **Compare two reports:** a per-flop delta column and a "largest divergences" list [S23]. Its main uses
  are tree A vs tree B and engine A vs engine B, which also give us a cross-engine validation view.

### 4.5 Filters used by both apps

One `FilterSet` value type, serializable into deep links:
- hand categories (made hands, draws), using one **shared hand classifier** in the C++ core;
- suit filters (high card and low card);
- action filters (selected action rows);
- equity buckets ("simple" or "advanced" [S2]);
- an exact combo (the turn-report hole-card lens [S4]);
- board texture tags (reports only).

The solve app uses everything except board textures; the browser uses everything.

### 4.6 Shared UI components (Swift package, for example `PokerUI`)

Both apps draw **plain value types** and never the engine directly. A `StrategySource` protocol has two
implementations: `LiveSessionSource` (wraps the C++ `SolveSession` through Swift–C++ interop) and
`DatabaseSource` (reads summaries and payloads). Preflop and multiway sources add seats; the components
take an `actor` and an `actions` list and do not assume two players.

| Component | Used by | Inputs (value types) | Notes |
|---|---|---|---|
| `CardView`, `BoardView` | both | cards, suit permutation for display | four-colour deck option; isomorphic and dead styles |
| **`BoardPicker`** | both | dead cards, iso classes, mode (flop / turn / river / "all flops") | 52-card grid; isomorphic cards selectable; also used for the runout strip |
| **`RunoutStrip`** | both | per-card stat values, selected card | card tiles coloured by a stat; keyboard rank/suit stepping (Pio vertical browsing) |
| **`RangeGrid`** | both (editor in solve app and preflop builder; read-only elsewhere) | 1326 weights, editable flag, locks | brush, weight slider, From/To slider, pin-to-suits, locks, undo; Pio-text round trip |
| **`StrategyGrid`** | both | 169 cells × per-action freq, reach, metric values, `FilterSet` | stacked bars; metric modes (strategy/EV/EQ/EQR/compare-EV); height modes; draw with one SwiftUI `Canvas` (169 cells × ≤ 8 segments) instead of 1,000+ views |
| **`ComboDetail`** (suit matrix) | both | per-combo mix, EV, EQ, weight | hover panel; 6 / 4 / 12 combos |
| **`ActionTable`** | both | actions (kind, chips, % pot, bucket), freq, EV, combos | click to filter; unit toggle; size grouping |
| **`LineBreadcrumb` / `SpotSelector`** | both (seats only in the browser) | full address (preflop line + board + postflop path) | click-to-jump, copy path / link; preflop seats row in the browser |
| **`EVTable` / `HandSummaryTable`** | both | per-combo rows (strategy, weight, EV, EQ, EQR, blocker scores) | sortable `Table`; CSV and clipboard export |
| `CategoryBars` | both | per-category share, mix | filter control; range-length / full-length toggle |
| `EquityDistributionChart` | both | per-combo (percentile, equity) per player | Swift Charts; zoom by drag |
| `BreakdownTable` | both | per-category Range% / Performed% / Represented% | |
| `ReportTable` / `ReportChart` | browser (solve app for runout reports) | rows = flops or turns, weights, per-action stats | the same component serves a runout report in the solve app and a flop report in the browser |
| `ActionPalette` (theme) | both | (action kind, size % pot) → colour | presets; one source of colour truth |
| `NumberFormat` | both | units (bb / chips / % pot), precision | one formatter avoids mismatches |
| `KeyCommands` | both | | one hotkey map: arrows for runouts, unit toggle, clear filters, metric cycle |

**Shared non-UI modules** these components rely on:
- the C++ shared poker core, already planned (PLAN §10): cards, ranges, isomorphism / canonicalization
  with permutations, the hand classifier, texture tags and flop weights;
- Swift model types: `SpotKey`, `SolutionID`, `NodeAddress`, `ActionDescriptor`, `NodeView`,
  `FilterSet`, `SolutionSummary`;
- a common engine-job protocol (submit, progress, query, export), so the browser can start solves without
  knowing which engine runs them.

### 4.7 Requirements the solve app should meet now, so the suite costs little later

1. Put `NodeView`, `ActionDescriptor` (with size in % pot and a bucket) and `FilterSet` in a shared Swift
   module from day one, even while there is only one app.
2. Make node-value, category-aggregation and runout queries **core APIs** (session/C++), because the
   exporter and batch pipeline reuse them.
3. Make the save format the first version of the solution schema: header, summaries and payload, with a
   **summary section** even when the app does not need it yet.
4. Use `gpusolver://` deep links and the full-address syntax for "copy link" in v0.2, so the browser later
   just uses them.
5. Base action colours and size grouping on % pot, not list order.
6. Keep everything multi-player-ready in types, but not in UI: seats are `[Seat]`, not `oop/ip` fields.
   The HU solve app displays two seats.

---

## 5. Summary of recommendations (ranked)

1. Add GTO Wizard's **action table that filters the grid** and **Compare EV / EQR** modes to the
   Pio-style browser (v0.1 to v0.2).
2. Combine Pio's **keyboard vertical browsing** with a **runout strip** coloured by stat for quick
   turn/river switching (v0.1).
3. **Range painting:** brush, weights, From/To slider, pin-to-suits, lock cells, undo, swap, invert, Pio
   text round trip (v0.2).
4. **Category bars, suit filters and action filters** as one combinable `FilterSet`, plus Breakdown and a
   Ranges/equity-graph pane (v0.2).
5. **Pio-like colour semantics** keyed to (action kind, % pot), with presets including a colour-blind-safe
   one.
6. **Spot identity:** separate game / spot / solution with content-hash ids; generate names; store
   canonical boards plus a display permutation; seat-qualified paths for preflop; a `gpusolver://` deep-link
   scheme.
7. **Solution summaries** (top K levels, per-category, turn runouts) written at export, so aggregate
   reports never touch full payloads.
8. **Aggregate reports:** weighted 1,755 flops, subsets, texture tags, re-aggregation along the line
   matched by size bucket, chart/table/grouped views, compare, and a "solve missing flops" dry run.
9. **Shared `PokerUI` package** (`StrategyGrid`, `RangeGrid`, `ActionTable`, `BoardPicker`/`RunoutStrip`,
   `LineBreadcrumb`, `EVTable`, `ComboDetail`, `CategoryBars`, `ReportTable`, `ActionPalette`) over a
   `StrategySource` protocol, with live-session and database implementations.
10. **Preflop → postflop:** a GTO-Wizard-style spot selector with auto-fold; HU lines end in a board picker
    (specific flop or all flops); "Solve this spot…" hands off to the solve app prefilled from the
    preflop node's ranges.

---

## 6. Sources

- [S1] GTO Wizard Help, Study Mode: https://help.gtowizard.com/study-mode/
- [S2] GTO Wizard Help, Ranges Tab: https://help.gtowizard.com/ranges-tab/
- [S3] GTO Wizard Help, Breakdown Tab: https://help.gtowizard.com/breakdown-tab/
- [S4] GTO Wizard Help, Aggregate Reports: https://help.gtowizard.com/aggregate-reports-guide/
- [S5] GTO Wizard Help, How To Work With Analyze Mode: https://help.gtowizard.com/how-to-use-the-hand-history-analyzer/
- [S6] GTO Wizard Help, Analyze Mode Overview: https://help.gtowizard.com/analyze-mode-guide/
- [S7] GTO Wizard Help, How To Build Custom Solutions: https://help.gtowizard.com/how-to-build-custom-solutions/
- [S8] GTO Wizard Help, How To Use Nodelocking: https://help.gtowizard.com/how-to-use-nodelocking/
- [S9] GTO Wizard Help, How To Use The Range Builder: https://help.gtowizard.com/how-to-use-the-range-builder/
- [S10] GTO Wizard Help Center index: https://help.gtowizard.com/
- [S11] PokerNews, GTO Wizard customizable aggregated reports (2025-06): https://www.pokernews.com/news/2025/06/gto-wizard-customizable-aggregated-reports-48758.htm
- [S12] PokerNews, GTO Wizard multiway preflop solver (2026-02): https://www.pokernews.com/news/2026/02/gto-wizard-launches-multiway-preflop-solver-50550.htm
- [S14] GTO+ official site: https://www.gtoplus.com/
- [S15] VIP-Grinders poker tools reviews (GTO+, Simple Postflop; third-party, affiliate): https://www.vip-grinders.com/?p=144505 and https://www.vip-grinders.com/poker-tools/
- [S16] Desktop Postflop README (AGPL; read for behaviour only): https://github.com/b-inary/desktop-postflop
- [S17] Desktop Postflop release notes: https://github.com/b-inary/desktop-postflop/releases
- [S18] WASM Postflop README (AGPL): https://github.com/b-inary/wasm-postflop
- [S19] Simple Postflop product page: https://www.simplepoker.com/en/Solutions/Simple_Postflop
- [S20] PioSolver Quick Start Guide: https://piosolver.com/docs/
- [S21] PioSolver Feature Overview: https://piosolver.com/docs/feature_overview
- [S22] PioSolver 3 User Manual index (lists "PioViewer URI Links Feature", "Node Locking interface"): https://piosolver.com/docs/viewer/
- [S23] Poker Academy, "Aggregated Reports: Stop studying one flop at a time": https://poker.academy/blog/post/aggregated-reports-guide
- [S24] Jesolver beta page: https://jeskola.net/jesolver_beta/
- [S25] Deepsolver (third-party descriptions): https://alternativeto.net/software/deepsolver and https://pokerfuse.com/learn-poker/tools/poker-solvers/
- [S26] TexasSolver (AGPL): https://github.com/bupticybee/TexasSolver
- [S27] HoldemResources Calculator support thread and comparison: https://www.pokerstrategy.com/forum/poker-tools-1361/official-support-thread-holdemresources-calculator-213128/paged/24/ and https://www.pokernews.com/strategy/holdemresources-calculator-simple-preflop-holdem-39096.htm
- [S28] MonkerViewer range packs (third-party page; minimal UI info): https://sites.google.com/view/fedorholzcheap/rangeconverter-solutions-ranges-cheap
- [S29] PokerNews, GTO Wizard plan restructuring (2026-03): https://www.pokernews.com/news/2026/03/gto-wizard-subscription-plans-new-features-pricing-50908.htm

Project context read: docs/PLAN.md §9–§10, docs/design/gui_scope.md, include/gpusolver/solver.hpp
(navigation path syntax), include/gpusolver/tree_config.hpp.
