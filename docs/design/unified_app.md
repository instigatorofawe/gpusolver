# One app for preflop, postflop and (later) PLO: scope

Status: **scoping document, 2026-12-08; UA1-UA7 built and merged 2026-12-09 to 2026-12-11 (package table in §4); reviewed once (adversarial review, findings folded in); the
user accepted the §8 recommendations the same day.**
Asked for by the user on 2026-12-08: "We would like some unified interface so that we can switch between preflop
and postflop (and perhaps later PLO) in a single app." Nothing here is built until the user lifts the hold on
new work (the user is reviewing the merged work).

It builds on:
- preflop_scope.md §5.6 (projection), §5.7 (re-solving and the browser), §7.6 (GUI), §8 (MC7b, MC11);
- gui.md decision D1 (one app, several scenes) and decisions 16 and 17 (layouts extend to preflop and PLO; IP
  rules);
- mc7.md, mc10.md and plo_scope.md §7.

The facts in §2 were checked in the code at main `18ea17d`.

## 1. Goal

One window takes a hand from preflop to the river:

1. Browse a preflop solution (charts, seat strip, spot list) as today.
2. Continue the same line into the flop, turn and river of a blueprint (MC10's abstracted heads-up postflop),
   in the same Browser, with the same grid and panels, and the board picked at the flop.
3. **Solve the flop exactly** (MC11) at any heads-up flop root of the blueprint. It uses the line's ranges,
   pot, stacks, rake and bet sizes. Turn and river nodes are then browsed inside that exact solve. The exact
   solution can be compared with the blueprint.
4. Start any kind of solve from one place: a preflop or blueprint spot, or a heads-up postflop spot.
5. Later, PLO in the same app, with its own range views (plo_scope.md §7), without rewriting the shell.

## 2. Where we are (code at `18ea17d`)

**Already shared by both kinds of window**
- **One Browser over one interface.** `SolutionRef` (`src/app/job_model.hpp:31`) is the same for live jobs and
  opened files. One `navigate` query per step returns the line and a `NodeView`:
  - per-combo (1,326) `present`, `reach` and `ev` for every seat;
  - `strategy` per action;
  - since MC10, `bucket` at blueprint postflop decisions.
- **The same controllers in both windows.** BrowserModel, the grid and panels, navigation, solution files,
  runouts, node locking and Compare Nodes are created for both kinds of window (`apps/isolver/document.cpp`,
  constructor).

**Fixed per window, when it opens**
- **Only one tab controller is created.** `window_->set_preflop(ws.preflop())` runs once in the Document's
  constructor (`document.cpp:115`). It then creates either a `PreflopTabController` or a `TreeTabController`.
- **The same flag decides several things:**
  - which setup tab is visible (`ui/document_window.slint:416, 431`);
  - the tab title;
  - lock gating (`document.cpp:530`);
  - the board and suit-row controls (`browser_views.cpp:701-704`, `set_postflop_controls(!preflop)`).
- **The "tab chosen at open" rule** (mc7.md §4 item 3) comes from this flag, and so does the MC7b bug.
- **Runouts follow the solution's Capabilities** (`caps.runouts`, false for preflop engines).

**Already served at a blueprint postflop node** (`src/mccfr_engine/preflop_backend.cpp`)
- `walk()` splits the path at its first `D` step (`DQsJh2h`).
- `fill()` returns, for **all N seats** (folded seats included):
  - per-combo `strategy` (bucket rows mapped to the hands on the board) and `bucket`;
  - `present` and `reach`;
  - sampled `ev` and `action_ev`. Each new path samples values over 65,536 deals (`values_at`).
- `chance()` offers 3 cards at every flop root, then 1 card at the turn and river. It does this **without
  checking that the root has postflop or that the abstraction is present**. A flop root of a multiway
  equity-leaf line, or of a preflop-only solution, fails only after the pick.
- `isolver chart --path` uses only `solution_open` + `navigate` (`tools/isolver/cmd_chart.cpp:96-152`). It
  averages over present combos without reach weighting.

**Missing for the GUI**
- **The Browser can't deal a flop.** Card picking handles one-card deals only: `deal_card` rejects anything
  but a 1-card step ("a multi-card deal is not a browsable chance node here", `src/app/card_nav.cpp:12`), and
  `BrowserModel::pick_card` takes one card. The node-field parser accepts multi-card `D` steps
  (`src/app/browser_model.cpp:666`), so typing `…/DQsJh2h` probably reaches the node already (not run).
- **Six seats where heads-up code expects two.** Equity, matchups, runouts and Compare all assume two seats:
  - hand_math computes matchups only for exactly two seats, otherwise it uses plain reach
    (`src/app/hand_math.cpp:22-25`);
  - it never computes equity, only reads `n.equity`;
  - `runout_report`'s `present_reach` needs exactly 2 × 1,326 reach (`src/api/v02_queries.cpp:43`), so with 6
    seats every weight is zero;
  - Compare Nodes applies one seat index to both nodes.
- **No hand categories at blueprint nodes.** `made_category` and `draw_flags` are empty. The shared function
  `classify_into` (`include/gpusolver/hand_categories.hpp:92`) exists; the preflop engine just doesn't call
  it.
- **No state for a missing abstraction.** `SolutionProbe::abstraction_available` exists, but the app shows
  no state for it. Postflop answers `kUnsupported` ("abstraction file not found").
- **The projection isn't in the API.** `spot::postflop_root_spot` builds a heads-up gs.spot/2 for a flop root
  (`src/spot/spot.hpp:127-138`, wrapped by `Blueprint::root_spot`), but nothing in `include/gpusolver/api`
  exposes it.
- **No link format between a re-solve and its blueprint.** `provenance.derived_from` appears only in
  preflop_scope.md §5.7 and §7.7. gsol_format.md has only `parent_solution_id`.
- **NLHE is hard-coded.**
  - gs.spot/2 accepts only `"nlhe"` (`schemas/gs.spot.v2.json:59`).
  - 48 files in `src/app` and `apps/isolver` use 1,326 combos or 169 classes.
  - API arrays are fixed at 1,326.

## 3. Design

### 3.1 The document keeps its kind; the Browser follows the node

- **Split today's single `preflop` flag in two:**
  - **The document's kind (per window, as today).** It decides:
    - the setup tab: "Preflop Setup and Calculations" for preflop and blueprint spots, Tree building for
      heads-up postflop spots;
    - the tab title, `pf_` or `tree_`, and template filtering.
  - **The node's street (per node, new).** It decides:
    - the seat strip at preflop nodes;
    - the board, suit rows and two-seat panels at postflop nodes (`set_postflop_controls`);
    - the "≈" badge where values are abstracted or sampled.
- **No other part of the shell changes.** The two tab controllers never coexist, and `TreeState` isn't split,
  because exact re-solves open in their own heads-up window (§3.5).
- **The seat strip after the flop.** It shows the two live seats prominently, folded seats dimmed. It labels
  the street correctly: today `build_seat_strip` prints "Flop:" at every chance node (`spot_selector.cpp:130`).
- **This keeps the user's 2026-12-08 choice** that the browser stays in the document window. The Study scene
  (gui.md §2.11, v0.4+) can later host the same components over the library.

### 3.2 Node flags and the two live seats

- **A contract addition** (gui_contracts.md §4.15 since UA1 stage 1, with fixtures for the real backends and the stubs).
  `NavResult`/`NodeView` carry:
  - the node's street;
  - `abstracted`: bucket strategies;
  - `values_estimated`: exists;
  - `runouts`, `locks`, `tree_edit`;
  - `postflop_available` at a flop chance node: this root has postflop and its abstraction is loaded.

  Solution-level `Capabilities` stay as the upper bound.
- **One place maps 6 seats to the 2 live ones.** Postflop, `NodeView` gains `live_seats` = [OOP seat, IP
  seat]. A small adapter turns it into a two-seat view, which is what hand_math, `runout_report` and Compare
  Nodes expect. Two alternatives were considered:
  - each consumer learns N seats: more files touched;
  - the engine returns a two-seat view: this loses the seat ids the strip needs.
- **Equity and matchups.**
  - The engine fills `matchups` for the two live seats (hand_math already uses engine matchups for any seat
    count).
  - Equity at a postflop node is new code: one evaluation per board against the opponent's reach. It's cheap
    on the river, and about 1,000 runouts for flop equity, so it's done on the query thread and cached per
    node.
- **Hand categories.** The engine calls `classify_into` for the board.

### 3.3 Flop picker and board navigation

- **A flop deal is a browsable chance node** when `postflop_available` is set. Otherwise the root shows why:
  - "multiway: ends at equity";
  - "this solution has no postflop";
  - "abstraction missing" (§3.4).
- **Picking a flop:**
  - `card_nav` and `pick_card` accept a 3-card step.
  - The picker shows the 52 cards and fills three slots.
  - The user's suits are kept. The engine accepts any flop, and the canonical form is used only for caching
    (§3.5).
  - Vertical browsing (⌘ arrows) moves one card of the flop at a time.
- **Shortcuts:**
  - a random flop, weighted over the 1,755 classes;
  - the last flop used;
  - a flop typed in the node field (already parsed).
- **Turn and river** use the existing one-card picker.
- **Not in scope:** "All flops" aggregate reports. They need 1,755 navigations per node, an engine batch query
  and a Study-style view, so they belong to Study.

### 3.4 Blueprint postflop in the grid

- **Same view, marked as abstracted.** It's the same grid, panels and line view as heads-up postflop, with
  the "≈ abstracted" badge, the bucket id in combo detail (preflop_scope.md §5.7(b)), and EV marked as
  estimated.
- **Runouts** through `runout_report` with the two-seat adapter. That's one `navigate` per row, about 49 per
  report, and each new path also samples values over 65,536 deals. Measure it on the box and the Mac. If it's
  too slow, add an engine-side batch query or skip the sampled values in runouts.
- **A missing abstraction file.** Preflop still browses. At a flop root the panel says the abstraction is
  missing and offers:
  - **Find abstraction file…** No API attaches an abstraction to an open solution, so this reopens the
    solution with the `abstraction` option.
  - **Build abstraction.** This runs the MC9 build in the background: about 513 s and 3.7 GB on the Mac for
    the default. It's deterministic, so it gives the same fingerprint, but identical builds across platforms
    are still pending (mc9.md §6.4).

  The wording avoids "Rebuild", which is the tree-build button's label.

### 3.5 Solve the flop exactly (moved from MC11's row into UA2)

*Built in UA2 (2026-12-09): ua2.md says what was built, the deviations and the open questions.*

- **API.** `Solution::project(path)` takes a flop root and returns a heads-up gs.spot/2:
  - seats [OOP, IP], effective stack, pot, the line's `tree.postflop` sizes, game and rake;
  - both ranges, from the live seats' `reach`.

  It reuses `spot::postflop_root_spot`. Projections to turn or river starts are a later package.
- **Label:** "exact for the heads-up projection". The cards of folded players are ignored, and unequal stacks
  play at the effective stack (preflop_scope.md §5.6, mc10.md §8 #6). It's **unsafe** re-solving, the right
  semantics for study (§5.7).
- **Where it opens:** a new heads-up window, linked to the blueprint line, that builds and solves to the
  document's default target. The result is **saved automatically** to the library, so it can be found again,
  with `provenance.derived_from` = {blueprint solution id, path}. The contract is defined in gsol_format.md §3.1
  (MC11, 2026-12-09; the engine writes it, UA2 builds the command on it).
  - The blueprint line shows "Exact solution available" at that flop, which opens it.
  - The re-solve shows "From blueprint…", which goes back.
- **Path translation.** A blueprint path is `<preflop prefix>/D<flop>/<postflop suffix>`. The exact solve's
  root is the flop decision. To translate:
  1. Strip the prefix and the flop step.
  2. Run `canonical_path` on both sides. The heads-up navigator folds isomorphic turn and river cards to a
     representative; the trees match node for node (tree-parity test, mc10.md §6).
- **Compare:**
  - root values side by side;
  - Compare Nodes across the two solutions, by hand class, with the translated path and the live-seat mapping
    (§3.2). Today it applies one seat index to both nodes.
  - A full two-solution Compare stays in v0.3 (ui_v02_integration.md §8 Q5).
- **Cache:** the library index finds a saved re-solve by `spot_key`.
  - spot_key v3 canonicalizes suits and leaves out engine options (`canon.hpp:175-186`). So a hit may be the
    same spot with suits permuted: apply its `suit_perm` to paths and combos. It may also have been solved to
    a different target: show its exploitability, and offer "solve further" (continue).
  - Re-solves that haven't been saved yet are found in an in-memory table for the session.
  - Precomputing common roots is a later option (§5.7: 86k solves for 6-max).

### 3.6 One way to start any solve

- **File ▸ New lists the game first:**
  - NLHE preflop or blueprint: seats, stacks, rake, postflop on or off;
  - NLHE heads-up postflop: board, ranges, tree;
  - later PLO.
- **The preflop setup tab gains a Postflop section** (MC7b's "with postflop" presets made editable):
  - on or off;
  - bet sizes per street, in the same `sizes` grammar as the heads-up tree tab, read only at first;
  - raise cap;
  - abstraction preset (bring-up, default, ladder rungs) with its build state.
- **No new file kinds.** gs.spot/2 and gs.sol/2 already cover all three, and `start.street` and `game` decide
  the kind.
- **The launch window starts from the game** (added by the user 2026-12-09). Today a launch with nothing to
  reopen opens an untitled heads-up postflop window (`app.cpp` `new_spot()`), so preflop is reachable only
  from File ▸ New from Template. Instead:
  - the untitled window opens on File ▸ New's game chooser (preflop / blueprint, heads-up postflop);
  - the chooser preselects the kind used last (a setting under Files, stored with the window state), so
    Return goes straight to it;
  - session restore and files passed on the command line or by a double-click are unchanged;
  - `--no-restore` and the gates keep a deterministic default (heads-up postflop) unless a flag names the
    kind.

### 3.8 Custom rake structures (added by the user 2026-12-09)

The user wants to enter their own rake structures in the app, not only the None / 50NL / 500NL presets.

**What exists.** The poker core's `RakeRule` already has a percentage, a cap, no-flop-no-drop and cap tiers by
player count (`players_gte`, counted as players dealt in or players who saw the flop), and `nlhe_mccfr`'s
settlement already calls `cap_for(dealt, saw_flop)`. The spot layer and the preflop backend refuse
`game.rake.cap_tiers` as "reserved" (spot_v2.md §4), and the app offers: the heads-up tree tab's Rake % and Rake
cap fields; the preflop tab's preset choice, whose "Custom" only shows a file's rake read-only.

**Design.**

* **Contract.** Un-reserve `cap_tiers {by: dealt | saw_flop, tiers: [{players_gte, cap}]}` with the core's
  semantics (the last tier whose `players_gte` is at most the count replaces `cap`; no tier: `cap`). Spot check,
  normalization (keys change only when tiers are present), `nlhe_mccfr` and `pushfold_exact` (if it rakes) accept
  it; amounts in chips of the spot, shown in bb.
* **A rake editor** (one sheet, used by both tabs): rake %, cap (or none), no flop no drop, and a tier table
  (players >= N -> cap, by dealt or saw-flop), with a live line in words ("5%, cap 1 bb heads-up, 2 bb for 3-4
  players, 3 bb for 5+, no flop no drop"). Validation as `RakeRule::validate`.
* **Named structures.** Users save structures by name in a rake library (app settings, a JSON file under the
  config directory), next to the built-in presets; the preflop tab's Rake choice lists them; Custom... opens the
  editor. A document keeps the rake itself (game.rake), not a reference, so files stay self-contained.
* **Heads-up postflop spots.** A heads-up pot's cap depends on how many were dealt in. The tree tab gets a
  "from structure" picker: choose a structure and the players dealt in, and it fills Rake % and cap. MC11's
  projection derives the cap of a blueprint's flop for the line; check it does so with tiers and records the
  structure in `derived_from`.
* **Not in scope:** rounding to the site's smallest unit, jackpot drops, rakeback; noted as later options.

### 3.9 Stable layout while solving (added by the user 2026-12-09)

The user: "when solving, the numbers changing often shift the UI layout. We should prevent that." Live numbers
(iteration, time, exploitability and the other metrics, EVs, frequencies, combo counts, progress text) change
width as their digits change, and layouts sized by their text move the controls around them.

**Rules.**

* **Reserved width.** Every live number sits in a box whose width does not depend on its current value: the
  width of a template string for its format ("-888.88 bb", "100.0%", "8,888,888", "88:88:88") in the same font,
  measured once per font and scale (an invisible template Text, or a token in the design system), not a literal
  pixel count. Numbers right-align (or align on the decimal point in tables).
* **Same-width digits.** Use the font's tabular figures where the renderer supports them; otherwise the reserved
  width above covers proportional digits. Signs and units take fixed slots ("+"/"-" always reserved when a value can
  be negative).
* **Stable formats.** A value keeps its number of decimals while it updates (no 9.5 -> 10 -> 9.98 changes in
  length); a unit switch (bb / chips / % pot) or a magnitude change (k, M) happens only on a user action or a
  threshold with hysteresis.
* **No text-driven layout in live areas.** Status bar, solve panel, metric rows, node panel, combo table and
  grid corners are laid out by fixed or stretch sizes, never by the preferred width of changing text. Elided
  text gets a tooltip.
* **Regression gate.** A gate step solves for a few seconds and samples the geometry of the window's main
  elements (panels, buttons, table columns) on every tick: no element may move or resize while only values
  change. Run on Linux (Xvfb) and macOS (different fonts).

### 3.10 Configure and build postflop abstractions in the app (added by the user 2026-12-09)

The user: "we also don't have any way to configure our postflop abstractions for solving preflop." Today the
abstraction is an engine option (`abstraction.fingerprint`, `buckets`) typed by hand or chosen in UA3's Postflop
section from fixed presets (bring-up, default, b500-b20000) with a read-only build state; building one means
running `gsabs build` in a terminal, and UA1's panel only finds an existing file.

**Design.**

* **Abstraction library** (a Settings / Library view): every abstraction in the cache directory with its name,
  fingerprint, buckets per street (flop / turn / river), build parameters, size on disk, date, and whether it is
  complete; rename, delete, reveal, import a `.gsabs` file.
* **Custom abstraction** from the Postflop section ("Custom..."): buckets per street, clustering iterations and
  seed (advanced), starting from a preset; the sheet shows the build's estimated time, memory and disk, and the
  blueprint's store size with these buckets (the engine's `estimate`), before building.
* **Build in the app**: a background task (the same code as `gsabs build`, in process or as a child process)
  with progress, an ETA, cancel, and a notification when done; one build at a time; a preflop document waiting on
  it shows Building and starts its solve when the build finishes (or on demand). Builds survive closing the
  window that started them.
* **Per-street choice in the solve**: a document stores the abstraction by fingerprint (as today); the picker
  lists presets and library entries; a mismatched or missing file keeps UA1's Missing state with Build and Find
  buttons.
* **Not in scope now:** new feature sets or clustering methods (MC9's pipeline is fixed), per-flop abstractions
  for standalone spots (an MC14 follow-up), and distributed builds.

### 3.7 PLO: keep the shell neutral, build PLO views later

- **No rewrite now.** The NLHE grid, combo arrays and 48 files stay. PL7 (plo_scope.md, 1.5 cycles) builds the
  PLO views: hand-class table, category grid, hand detail, PLO filter and range editor. PLO starts after
  preflop M5 (user, 2026-12-06).
- **Rules for code written under this scope:**
  - New Browser and picker code goes through `NodeView`, the line and the node flags, not through 169-cell
    arrays.
  - The flop picker and board strip take the variant's deck and hole-card count from the spot.
  - The live-seat adapter and node flags are variant-neutral.
- **What PLO will need beyond this scope:** `Capabilities.variants`, `HandSpace`, and paged `query_hands`
  (plo_scope.md §7.2), plus the `nlhe_mccfr` → `mccfr` engine id question (plo_scope.md §9.1 #6).

## 4. Packages

| ID | Content | Size | Depends |
|---|---|---:|---|
| MC7b | (done, merged 2026-12-09, 598fa91d; mc7b.md) Open saved preflop and blueprint solutions; reopen gate steps; postflop presets | 0.5 | MC7, MC10 |
| UA1 | **Unified browser.** **Done, merged 2026-12-09** (2586c98d; ua1.md). The flag split (§3.1). Node flags and the live-seat adapter: C1 contract, fixtures, the preflop backend and stubs (§3.2). Engine fills: `matchups`, categories, postflop equity. The 3-card flop picker and board navigation (§3.3). Blueprint postflop in the grid, runouts with a measured cost, and the missing-abstraction panel with the background build (§3.4). Gate steps (§5) | 2.0–2.5 | MC7b |
| MC11 | (done, merged 2026-12-09, 2f482f03; mc11.md) HU bridge: projection, T1/T2/T3 harness, `isolver eval`; plus `Solution::project` in the API (§3.5). "Solve this spot…" moves to UA2 | 1.0 | MC10 |
| UA2 | **Solve the flop exactly in the GUI.** **Done, merged 2026-12-09** (2f482f03, with MC11; ua2.md). The command; the linked heads-up window with auto-save; the `derived_from` contract and back links; path translation; root values side by side; Compare Nodes across the two solutions; the cache by `spot_key` with `suit_perm` and target check, plus the in-session table. Gate (§5) | 1.0–1.25 | UA1, MC11 |
| UA3 | **One way to start.** **Done, merged 2026-12-09** (145d9967; ua3.md). File ▸ New by game; the setup tab's Postflop section (§3.6); abstraction build state; the launch window opens on the game chooser with the last kind preselected (§3.6) | 0.6 | MC7b |
| UA4 | **3-way postflop in the app** (with MC14) **Done 2026-12-09, merged 2026-12-10** (823eeb08; ua4.md, gui_contracts §4.21). The Browser at nodes in a pot of three (three seat panels, exact 3-way equity and EV, the ≈ abstracted badge, heads-up-only views off with the reason); File ▸ New ▸ NLHE 3-way postflop with its setup tab on MC14's engine; gate steps for a 3-way blueprint pot and a standalone solve | 1.0 | MC14, UA1, UA3 |
| UA5 | **Custom rake structures** (§3.8, added by the user 2026-12-09). `cap_tiers` un-reserved in the spot layer and engines; the rake editor sheet (%, cap, no flop no drop, tiers by players); named structures in a rake library; the preflop tab's Rake choice lists them; the heads-up tree tab's "from structure" picker; projections carry the tiered cap; tests and gate steps **Done 2026-12-09** (ua5.md, gui_contracts.md §4.22; on branch `wf/ua5`, GUI gate 0 failures on Linux) | 0.75 | UA3, MC14 |
| UA6 | **Stable layout while solving** (§3.9, added by the user 2026-12-09). Audit every live number; reserved widths from template strings, tabular digits where available, fixed decimals, no text-driven layout in live areas; the geometry-sampling gate step on Linux and macOS **Done 2026-12-09** (ua6.md, gui_contracts §4.23; GUI gate passes on Linux, the macOS run is pending) | 0.5 | UA3, MC18 GUI (same files) |
| UA7 | **Configure and build abstractions in the app** (§3.10, added by the user 2026-12-09). Abstraction library view; Custom... sheet (buckets per street, iterations, seed) with time / memory / store-size estimates; in-app background build with progress, cancel and notification; the Postflop section's picker lists library entries; Build button on Missing **Done, merged 2026-12-11** (ddef5b48) (2026-12-10; ua7.md, gui_contracts §4.24): all parts built; bring-up bit-for-bit, UI poll 0.015 ms during a real build, GUI gate 0 failures on Linux and macOS; review fixes in (closing the last window asks before cancelling a build, a later choice wins over Use when built, no second build of a preset gsabs is building; ua7.md §8.5) | 0.75 | UA3 |
| (later) | Turn/river projections, Study with "All flops" reports, PLO views (PL7) | — | — |

**Total for the unified interface beyond MC7b and MC11: about 3.6–4.35 cycles** (UA1 2.0–2.5, UA2 1.0–1.25,
UA3 0.6).

**Order:** MC7b → UA1 → MC11 → UA2, with UA3 any time after MC7b.

UA1 and MC11 both touch `include/gpusolver/api` and `preflop_backend.cpp`. Run them in sequence, or in
parallel with the contract change landing first, and MC11 rebasing onto it.

## 5. Gates

**UA1**
- **Navigation:** open the 6-max blueprint from disk. Go UTG open, then BB call, then the flop QsJh2h
  (picked), a bet, the turn and the river, and back to preflop.
- **Accuracy:**
  - At the flop root, the grid matches `isolver chart --path` (per-class averages within 0.1 point).
  - Below it, it matches a reach-weighted reference: a test helper, because the chart's plain averages
    differ once bucket strategies spread reach within a class.
- **Display:**
  - the badge, bucket id, estimated EV, categories and equity are shown;
  - runouts are shown only where the node flags allow them.
- **Flop roots without postflop:**
  - a multiway equity-leaf root and a preflop-only solution show their reason, not a picker;
  - with the abstraction file missing, preflop browses and the flop root shows the missing-abstraction panel.

**UA2**
- **Setup:** from the flop root, Solve exactly. The heads-up spot's pot, stacks and sizes match the
  projection, and its ranges match the live seats' reach.
- **Solve and compare:** solve to 0.5% pot. Compare shows both root values and the strategy difference by
  hand class at a translated turn node.
- **Cache:**
  - Reopening the line finds the saved solution without solving again.
  - A suit-permuted flop finds it too, with its combos mapped correctly.
- **Links:** the back links work both ways.

**UA3**
- Each game in File ▸ New builds a valid spot.
- A launch with nothing to reopen shows the game chooser; after a preflop session the next launch preselects
  preflop, and Return opens a preflop window. Restore and opening a file skip the chooser.
- A blueprint preset solves for 60 s and browses into postflop.

**Timing**
- Navigation latency at a blueprint postflop node, including the 65,536-deal value sampling, on the Mac and
  the box, one run per configuration.

## 6. Risks

- **Sampled values and equity per navigation** may make postflop browsing feel slow. Measure in UA1, then
  cache per node, or turn the sampled values off while browsing.
- **The live-seat adapter has to be used everywhere.** If one consumer misses it, that consumer sees zero
  weights (runouts) or plain reach (hand_math). The gate covers each panel at a 6-max postflop node.
- **Values at blueprint postflop are estimates.** The badge and wording must keep users from reading them as
  exact. The exact re-solve is the answer, and it's on demand.
- **The projection isn't the full game.** Folded players' cards are ignored and stacks are made effective, so
  blueprint and exact can differ for reasons other than abstraction. The label says so.
- **Cache hits can be permuted or to a different target.** `suit_perm` and the target check are part of UA2,
  not optional.

## 7. Stale text found while scoping (fix with UA1's doc pass)

UA1 stage 1 (ua1.md §1.7) fixed gui.md §1.1, node_paths.md lines 141 and 149, and preflop_scope.md's E7b
mentions; the MC11 row had been fixed already. UA1 stage 2 (ua1.md §2.6) fixed gui.md §1.3 and §2.2 and
plo_scope.md §2.4, §7.2 and §7.3 (the rename is marked decided but not done; §9.1 #6 keeps its timing open).
MC11 then defined gsol_format.md's `derived_from` (§3.1) with the code that writes it, and UA2 builds the
command on it (ua2.md).

- **gui.md:**
  - §1.1 (line 343) still says "SwiftUI".
  - §1.3's non-goals still list preflop as v0.4+.
  - §2.2's scene sketch uses SwiftUI names.
- **node_paths.md:** §5 (line 149) shows `isolver://solve?spec=` with gs.spot/1, and line 141 describes
  gs.spot/1 tree edits. The code uses gs.spot/2.
- **plo_scope.md:** §7.2 speaks of gs.spot/1 changes, which MC0b overtook. §7.3 calls the `mccfr` rename
  resolved, while §9.1 #6 lists it as open.
- **preflop_scope.md:**
  - The MC13 row and lines 886 and 1111 describe E7b as unscheduled; E7b is done.
  - The MC11 row still lists "Solve this spot…", which this scope moves to UA2.
- **gsol_format.md:** `provenance.derived_from` is used in preflop_scope.md §5.7 and §7.7 but not defined here
  (UA2 defines it). *Done: MC11 defined it, gsol_format.md §3.1.*

## 8. Questions for the user, resolved

**Resolved 2026-12-08: the user accepted every recommendation below ("Do as recommended.").** The
scope is otherwise unchanged; building waits for the user to lift the hold on new work.

1. **Where the unified view lives.**
   - Recommended: in the document window, the Browser following the node, as §3.1 describes. This keeps
     2026-12-08's "browser in the document window".
   - Study (v0.4+) reuses the same components later.
   - The alternative is to build Study now.
2. **Where "Solve exactly" opens.**
   - Recommended: a new heads-up window, linked both ways and saved automatically.
   - The alternatives are a tab in the same window, or an inline overlay.
3. **Re-solve depth.**
   - Recommended: flop roots first, as preflop_scope.md §5.7 says. Turn and river are browsed inside the flop
     re-solve.
   - Turn and river starts in a later package.
4. **Default at postflop nodes** (preflop_scope.md §9.1 #11).
   - Recommended: the blueprint by default, with "≈" and Solve exactly on demand, cached.
   - Precomputing common flops is a later option.
5. **Compare.**
   - Recommended: root values plus Compare Nodes across the two solutions.
   - A full two-solution Compare stays in v0.3.
6. **Version slot.**
   - Recommended: v0.3, alongside Solve Subtree and Job Queue.
   - Study stays v0.4+.
7. **PLO now.**
   - Recommended: only the neutral-code rules of §3.7.
   - The PLO views stay in PL7, after preflop M5.
