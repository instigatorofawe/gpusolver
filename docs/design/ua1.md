# UA1: the unified browser

Package UA1 of the unified app scope (unified_app.md §4), built in two stages on branch `wf/ua1` (2026-12-09).
Stage 1 is the engine and API contract (unified_app.md §3.2–§3.4); stage 2 builds the GUI on it.

## 1. Stage 1: contract

### 1.1 What was built

Every `NodeView` answered with status ok now says what the node allows and who still plays, and a flop root
says whether its flop can be dealt and, if not, why. Contract: gui_contracts.md §4.15; headers:
`include/gpusolver/api/types.hpp` (`PostflopState`, `NodeFlags`, `NodeView::flags` / `live_seats`,
`ChanceView::postflop` / `postflop_reason`) and `poker.hpp` (`live_seat_view`).

* **Flags per node** (`NodeFlags`): `abstracted`, `runouts`, `locks`, `tree_edit`, `postflop_available`,
  `postflop` and `postflop_reason`. Backends set what the node allows; `Solution::navigate` / `node` then clear
  anything the solution's `Capabilities` rule out (`bound_flags`, src/api/facade.cpp), so the capabilities stay
  the upper bound. The street is `NodeHeader::street` (already there; a chance node carries the street it ends).
  `values_estimated` already existed and is unchanged.
* **Backends.**
  * Heads-up engine and hybrid, live and opened (`nav::Navigator::fill_node`), and the W0 stub
    (`stub_backend.cpp`): `live_seats` {0, 1}. `runouts` where a turn or river deal is on the line or the node is
    before the river. `locks` / `tree_edit` at decisions; the capabilities remove locks on opened files and tree
    edits on the stub.
  * `nlhe_mccfr` (`preflop_backend.cpp`, M1, M2 and MC10 blueprints, live and loaded): at a flop root,
    `live_seats` = the seats still in and `postflop`:
    * `kMultiway` with three or more;
    * `kNoPostflop` without a blueprint or without a postflop tree at this root;
    * `kAbstractionMissing` when the file's abstraction was not found;
    * otherwise `kAvailable`.

    At blueprint postflop nodes: `abstracted`, `runouts`, `live_seats` = [OOP, IP] of the pot.
  * `pushfold_exact` (same backend): no flags (it has no flop roots).
  * `nlhe_mccfr_stub` (`mccfr_stub_backend.cpp`): flop roots are `kMultiway` or `kNoPostflop`.
* **`chance()` at a flop root** (`src/api/node_flags.hpp`, `flop_chance`): street kFlop, `cards_per_deal` 3, and
  52 dealt cards only when available. Otherwise it answers `kNotFound` (multiway, no postflop) or
  `kUnsupported` (abstraction missing), with the reason as its message and every card `kDead`. Navigating past
  such a root answers as before (MC6 / MC10 messages).
* **Values at blueprint postflop nodes** (`preflop_backend.cpp`, `fill`), for the two live seats:
  * `matchups` (kMatchups): the opponent's reach disjoint from combo and board, by inclusion–exclusion;
  * `equity` / `seat_equity` (kEquity): showdown equity over the remaining runouts, from the new
    `src/mccfr_engine/node_equity.{hpp,cpp}`. It is one sorted sweep over `BoardEval` ranks per runout, with
    per-card bins for card removal. A flop takes 1,176 sweeps (every two-card runout of the 49 unseen cards), a turn 48, the river one. It is computed on the query
    thread and cached per node path (`equity_cache_`: up to 1,024 nodes of about 10 KB each; it is emptied when the
    iteration changes or when it is full);
  * `action_freq_real` at decisions; `eqr` / `seat_eqr` when values are fresh;
  * `seat_ev`, `seat_equity` and `action_ev_avg` of the live seats, matchup-weighted as in heads-up.

  Other seats' rows stay 0. `kCategories` (`classify_into`) is filled at every node with a board.
* **`live_seat_view`** (src/api/live_seats.cpp): the two-seat form for hand math, runout reports and Compare
  Nodes. It keeps the rows and entries of the two live seats and the two `Seat`s with their solution indices, and
  maps the actor and action seats to rows. Anything else is returned unchanged. `runout_report`
  (src/api/v02_queries.cpp) uses it for the template node and every row. It refuses a 3-card deal
  (`kUnsupported`), so a blueprint's turn and river reports work and a flop "runout report" is not offered.
* **`Capabilities::runouts`** is true for MC10 blueprints (it was false for every preflop solution).
* **C7 fixtures** (`tools/dump_fixtures`): `flags` and `live_seats` in every node, `postflop` /
  `postflop_reason` in every chance view. New seeds from the mccfr stub: `nav_F_F_F_R250_F_C.json` (a heads-up
  flop root), and `nav_3way_F_F_F_R250_C_C.json` / `chance_3way_F_F_F_R250_C_C.json` (the default spot with
  `max_postflop_players` 3). `chance_F_F_F_R250_F_C.json` is now the `kNotFound` answer. The rest changed only
  by the new keys (checked key by key against the old files). The READMEs list them.

### 1.2 Files

* API: `include/gpusolver/api/types.hpp`, `include/gpusolver/api/poker.hpp`, `src/api/facade.cpp`,
  `src/api/live_seats.cpp` (new), `src/api/node_flags.hpp` (new), `src/api/v02_queries.cpp`,
  `src/api/stub/stub_backend.cpp`, `src/api/stub/mccfr_stub_backend.cpp`, `cmake/GpusolverAPI.cmake`.
* Engines: `src/nav/navigator.cpp`, `src/mccfr_engine/preflop_backend.cpp`,
  `src/mccfr_engine/node_equity.{hpp,cpp}` (new), `cmake/GpusolverMccfr.cmake`.
* Fixtures: `tools/dump_fixtures/{api_json,main}.cpp`, `tests/fixtures/api/*`, `tests/fixtures/mccfr/api/*`, both
  READMEs.
* Docs: gui_contracts.md §4.1 and §4.15, mccfr.md §7 (capabilities, values, flop roots, unsupported),
  unified_app.md §3.2 and §7, and the stale-text fixes of §1.7.
* No change in `src/app` or `apps/isolver` (they compile as they are).

### 1.3 Tests

| Test | File | Checks |
|---|---|---|
| `api_ua1_hu_engine_flags` | tests/api/test_api_ua1.cpp | HU engine live: root, turn deal, river node flags and live seats; opened file loses `locks` (bounded by capabilities) in `navigate` and `node`; a river spot has no `runouts`; an error answer carries no flags |
| `api_ua1_hu_stub_flags` | same | the W0 stub's flags equal its capabilities at the root, none at a chance node |
| `api_ua1_live_seat_view` | same | a hand-made three-seat node: rows, entries, stacks, actor and action seats; idempotence; three live seats, none, bad indices and errors come back unchanged |
| `api_ua1_fixtures` | same | the C7 seeds carry the new keys with the expected values |
| `api_mccfr_stub_facade` (extended) | tests/api/test_mccfr_stub.cpp | heads-up flop root: `kNoPostflop`, reason, `kNotFound` chance with 52 dead cards, `live_seats` {1, 5}, its two-seat view; decisions without flags |
| `api_mccfr_stub_multiway_flop_root` | same | three-way root: `kMultiway`, "multiway: ends at equity", `live_seats` {0, 1, 5}, no flop, no runouts |
| `ua1_blueprint_flags_and_live_values` | tests/mccfr_engine/test_blueprint_api.cpp | HU blueprint (synthetic:mod:8,8,8): `caps.runouts`; flop root `kAvailable` with 52 dealt cards; flop, turn and river nodes: flags, `live_seats`, matchups and equity against brute force (pair by pair over every runout), seat equities summing to 1, categories as `classify_board`, `action_freq_real` summing to 1, cached equity equal; turn runout report (49 rows, weights summing to 1, a row's seat equity equal to its node's); the flop template refused |
| `ua1_blueprint_abstraction_missing` | same | a Standard save with its header's fingerprint rewritten: preflop browses, flop root `kAbstractionMissing` / "abstraction missing", chance `kUnsupported` with dead cards; a PreflopOnly save: `kNoPostflop`, `caps.runouts` false |
| `ua1_blueprint_six_seats` | same | 6-max blueprint (one size a street): BTN-vs-BB flop `live_seats` {1, 5}, BB to act, live values against brute force, the two-seat view (ids, rows, actor), its runout report with two seats |
| `ua1_showdown_equity_brute_force` | same | `showdown_equity` / `board_matchups` on flop, turn, river and a royal board against brute force; overlapping board throws |
| `ua1_preflop_flop_roots_and_pushfold_flags` | tests/mccfr_engine/test_preflop_api.cpp | the real `nlhe_mccfr` (6-max, `max_postflop_players` 3): three-way root `kMultiway` with no values, heads-up root `kNoPostflop`; `pushfold_exact` nodes without flags |
| `ua1_blueprint_query_times` | test_blueprint_api.cpp | opt-in timing (§1.6); does nothing without `GPUSOLVER_UA1_BLUEPRINT` |

Box (Release, CPU build, `-j6`): `gpusolver_tests api_` and `gpusolver_mccfr_tests` pass; the full suite is in
§1.8. Measured once inside `ua1_blueprint_flags_and_live_values`
(synthetic 8/8/8 buckets, HU 20bb):
* the first all-fields query of a flop node takes 111 ms (equity plus the sampled values of a new path);
* the same node with equity cached takes 3.6 ms;
* a turn runout report with kEquity (49 rows) takes 217 ms.

### 1.4 Deviations from the plan

* **The flag list is a struct** (`NodeView::flags`), not loose fields, and gains `postflop` / `postflop_reason`
  beside `postflop_available`, so the root can say why (unified_app.md §3.3).
* **`live_seats` at flop roots** lists every seat still in (two or more), so a three-way root shows who sees the
  flop. Only nodes with exactly two live seats are mapped by `live_seat_view`. The heads-up engines fill {0, 1}
  everywhere (not only "postflop") so consumers need no special case.
* **Aggregates change at blueprint postflop nodes**: `seat_ev`, `seat_equity` and `action_ev_avg` of the live
  seats were weighted by reach alone and are now matchup-weighted (as heads-up). Preflop nodes are unchanged.
* **`Capabilities::runouts` is true for blueprints**, because the solution can serve turn and river reports. The
  current app gates Analysis ▸ Runouts on the capability only. On a blueprint at a preflop node it now opens and
  shows the engine's error instead of "This engine does not support runout reports". Stage 2 gates by
  `flags.runouts`.
* **A flop is never a runout report**: `runout_report` refuses 3-card deals. "All flops" reports stay in Study
  (unified_app.md §3.3).
* **No engine change for the abstraction-missing actions** (find / build): reopening with the `abstraction`
  option already works. Stage 2 adds the panel.

### 1.5 Open questions

1. Should `Capabilities::runouts` stay true for blueprints (the per-node flag is the real gate), or go back to
   false until stage 2 gates by node? Chosen: true, and noted for stage 2.
2. The reasons are short English strings fixed in the engine. Should the UI map `PostflopState` to its own
   wording (and translations) instead? The enum is there for that.
3. The equity cache keeps up to 1,024 nodes per solution (about 10 MB) and is cleared when the iteration
   changes. Should it be tied to the app's own caches (e.g. cleared on memory pressure)?
4. Equity at a postflop node of a multiway N-seat line is not defined (blueprints are heads-up postflop). If a
   future engine plays three-way flops, `live_seats` would hold three seats and the two-seat view would not
   apply.
5. `tests/app/fixtures.cpp` (the app's lenient fixture reader) does not read `flags` / `live_seats` yet. Stage 2
   adds them when the views use them.

### 1.6 Deferred long runs

None of these were run: the default abstraction takes about 513 s and 3.7 GB to build on the Mac, and a 6-max
blueprint on it is large. Box (one at a time, CPU, under the measure lock):

```
cd ~/gpusolver/wf/ua1
flock ~/gpusolver/.measure.lock build/gsabs build --preset default        # once; writes the cache file
flock ~/gpusolver/.measure.lock build/isolver solve schemas/examples/v2/6max_100bb_blueprint.ispot \
  -o ~/gpusolver/wf/ua1/bp6.isol --max-iters 1 --threads 6
GPUSOLVER_UA1_BLUEPRINT=$HOME/gpusolver/wf/ua1/bp6.isol \
  flock ~/gpusolver/.measure.lock build/tests/mccfr_engine/gpusolver_mccfr_tests ua1_blueprint_query_times
```

On the Mac, the same three commands with the Mac's build directory and a scratch output path. The last command
prints:
* the open time;
* the first and the repeated all-fields query of `F/F/F/R250/F/C/DQsJh2h` and of a river node below it;
* the turn runout report.

unified_app.md §3.4's question is whether the runout report (about 49 navigations, each sampling values over
65,536 deals) is fast enough. If it is not, the options are an engine-side batch query or runouts without
sampled values.

### 1.7 Stale text (unified_app.md §7)

Fixed: gui.md §1.1 (Slint, not SwiftUI), node_paths.md lines 141 and 149 (gs.spot/2), preflop_scope.md's three
E7b mentions (done). Already fixed: the MC11 row. Left: gui.md §1.3 and §2.2, plo_scope.md §7.2 / §7.3 vs
§9.1 #6, and gsol_format.md's `derived_from` (UA2 defines it).

### 1.8 Full suite

`ctest -j4 --output-on-failure` in the box's `build/` (Release, CPU, at `a06a8e0`; the box was shared with other
16-thread jobs, load average 28–41): **92 of 94 passed**, 4 skipped as usual (schema validation, the three v5 ES
compatibility runs). The two failures are not UA1's:

* `gpusolver_app_tests`: `app_error_corrupt_and_unsupported_isol` (tests/app/test_app_errors.cpp:516–517, the
  status line lacks "Cannot open" after a corrupt `.isol` fails to open). It fails the same way on the base
  `172889b`, built separately (`~/gpusolver/wf/ua1/base`). This is likely MC7b's header-first open
  (`2431517`), and it is left for its owner.
* `gpusolver_tests`: `api_e2b_job_core_fix_round_fake_clock` (`q_done >= 40`, a query-thread throughput floor
  in a fake-clock test that never reaches UA1's code). Alternating runs under the same load failed 1 of 3 on
  this branch and 3 of 3 on the base: a flake under load.

Every other test in `gpusolver_tests`, `gpusolver_app_tests` and `gpusolver_mccfr_tests` passed, the UA1 ones
included.

## 2. Stage 2: app

Branch `wf/ua1-app` (from `wf/ua1` at `3bee510`; `wf/ua1` itself was checked out in another worktree). The app
and GUI side of unified_app.md §3.1–§3.4 on the stage 1 contract.

### 2.1 What was built

* **The flag split (§3.1).** `Workspace::preflop()` stays the document's kind: setup tab, tab title, template
  filtering, the spot selector. The Browser follows the node: `postflop_node(node)` (a node whose street is
  past preflop) turns on the board, the suit rows and the two-seat panels (`set_postflop_controls`), runouts
  follow `flags.runouts` in preflop documents (heads-up documents keep the capability gate), node locking follows
  `flags.locks` in preflop documents, and the badge is per node (`node_badge`: "≈ abstracted" where
  `flags.abstracted`, "≈ estimates (sampled)" where `values_estimated`, else the capability's sampled badge).
  The seat strip names the street: postflop decisions read "Flop: BB to act", a chance node names the street it
  deals ("Turn: BB vs BTN"; the old strip said "Flop:" at every chance node), a postflop showdown
  "River: Showdown: BB vs BTN"; after the flop the two live seats' chips are drawn with the accent border.
* **One live-seat adapter (§3.2)**, `src/app/live_seats.{hpp,cpp}`: `postflop_node`, `flop_root_node`,
  `has_live_pair`, `panel_seats` (the seats a panel lists: the two live ones at a postflop node of an N-seat
  solution, else all), `live_row`, `two_seat_view` (`gs::api::live_seat_view` when the node has a live pair),
  `node_badge`, `street_word`. Its users: the node panel (`node_values`: pot chips, stacks line and seat rows),
  the data buttons (one row per live seat, ids keep the solution's seat numbers), the line view's node panel
  and stacks, the vs-frequency box (`combo_vs_frequencies`: folded seats' reach no longer counts as an
  opponent), Compare Nodes (`set_nodes`, `update_after`), the Range Explorer and the range graph (their seat
  columns and curves; per-seat filter masks are narrowed to the live seats; found from the first gate
  screenshot, where they still listed all six seats). Runout reports were already two-seat in the engine;
  the app's runout template refuses a flop deal (the engine does too). The grid, the line view and the seat
  strip keep N-seat indices.
* **Flop picker and board navigation (§3.3).**
  * `card_nav`: a deal step carries one card or three (`DealStep::cards`, `flop()`); `flop_step()` writes a flop
    in the engine's canonical order (descending card index, the user's suits kept: "DQsJh2h"); `deal_flop_path`
    replaces a flop (a later deal that reuses one of its cards is cut); vertical browsing moves one flop card
    (`vertical_path(..., flop_slot)`: the other two are dead, the flop is re-sorted); `flop_classes()` lists the
    1,755 classes with their sizes (22,100 flops); `random_flop(seed, dead)` draws a class by size, as dealt.
  * `BrowserModel`: the chance pick of a flop root has three slots (`ChancePick::slots`, `cards_per_deal` 3);
    a card picked again leaves its slot; the third deals the flop. A click on a flop card of the board strip
    opens the pick with that card's slot free (the other two kept) and makes it the card ⌘ arrows move.
    `flop_root()`, `at_flop_root()`, `deal_flop`, `deal_random_flop`, `last_flop` / `deal_last_flop`
    (remembered per window), `flop_slot` / `set_flop_slot`. Typed cards at a flop root fill the slots
    ("Qs" "Jh" "2h"). A flop typed into the node field ("C/X/D2c3c4c") is written in canonical order, so the
    asked path is the answered one.
  * Commands: Navigate ▸ Random Flop (⌥⌘K) and Last Flop (no key), enabled below a flop root whose flop can be
    dealt (and Last Flop once a flop was dealt in the window).
  * The line view: a flop box reads "FLOP" with its three cards ("Choose three cards" before one is dealt);
    the board strip maps each flop card to it.
  * GUI: the card picker's title shows the slots ("Flop: Q♠ J♥ _"), the picked cards are drawn as chosen, and a
    row under the cards offers "Random flop" and "Last flop: K♦ J♥ 4♥". The spot selector gains a flop root row
    (`flop_root_panel`): "Deal the flop: pick three cards, or a random flop" with Choose flop… and Random flop;
    "Multiway: ends at equity" or "This solution has no postflop"; or the missing abstraction (below).
* **Blueprint postflop in the grid (§3.4).** The "≈ abstracted" badge per node; the combo detail's table gains
  a Bucket column and the tiles a "Bucket" line where the node has buckets; EV is marked estimated by the
  existing `ValuesState::kEstimated` (the engine's `values_estimated`); runouts through the engine's two-seat
  reports, gated by `flags.runouts`.
* **The missing abstraction (§3.4).** The flop root row says "Abstraction missing: postflop needs this
  solution's card abstraction file" and offers **Find abstraction file…** (also File ▸ Find Abstraction File…,
  enabled in browse mode while the probe or the node says the abstraction is missing). The chosen file reopens
  the solution (`Workspace::reopen_with_abstraction` → `SolutionLoader::start(file, probe, abstraction_file)` →
  the new `gs::api::OpenOptions{load_mode, abstraction_file}`), back at the node shown. A wrong file leaves the
  state as it was, and navigating past the root names the file. **Build abstraction** is not built (§2.4).
* **API:** `OpenOptions` and `solution_open(file, OpenOptions, out)` (engine.hpp; gui_contracts.md §4.15);
  `nlhe_mccfr` loads the given file instead of the header's hint (`open_preflop_solution(path, out, file)`).

### 2.2 Files

* API and engine: `include/gpusolver/api/engine.hpp`, `src/api/{facade.cpp,internal.hpp,registry.cpp}`,
  `src/mccfr_engine/preflop_backend.{hpp,cpp}`.
* App core: `src/app/live_seats.{hpp,cpp}` (new), `card_nav`, `browser_model`, `spot_selector`, `views`,
  `line_view`, `compare_nodes.cpp`, `pk_combo.cpp`, `range_explorer.cpp`, `range_graph.cpp`, `runouts_model.cpp`,
  `node_path.cpp`, `workspace`, `solution_loader`, `commands.cpp`; `cmake/GpusolverGui.cmake`.
* GUI: `apps/isolver/{browser_views,browser_nav,document,preflop_tab,runouts_controller,shell_catalog}`,
  `ui/browser/{nav_state,nav_card_picker,node_info,views_state}.slint`,
  `ui/preflop/{preflop_state,spot_selector}.slint`; gate: `apps/isolver/{gate.cpp,gate_mc7.{hpp,cpp}}`.
* Tests: `tests/app/test_app_ua1.cpp` (new), `tests/app/test_app_card_nav.cpp`, `tests/app/fixtures.cpp` (reads
  `flags` / `live_seats`), `tests/app/test_app_range_explorer.cpp` (its three-seat node keeps three live seats),
  `tests/mccfr_engine/test_blueprint_api.cpp`.
* Docs: this section, gui_contracts.md §4.15 (open options), unified_app.md §7, gui.md §1.3 and §2.2,
  plo_scope.md §2.4, §7.2 and §7.3.

### 2.3 Tests

| Test | File | Checks |
|---|---|---|
| `app_ua1_node_street_and_badge` | tests/app/test_app_ua1.cpp | postflop node vs flop root vs preflop decision; badge text; error nodes |
| `app_ua1_live_seat_adapter` | same | a hand-made 6-seat flop: panel seats {1, 5}, rows, two-seat view; node panel, stacks, data buttons, vs-frequency box (equal to the two-seat view's), Compare Nodes with two seats; Range Explorer and graph seats; a HU node unmapped |
| `app_ua1_combo_table_bucket` | same | the Bucket column and values; none without buckets |
| `app_ua1_seat_strip_streets` | same | "Flop: BB to act", two live chips, four folded; "Turn: " / "River: " at chance nodes; "Flop: BB vs BTN" at the flop root |
| `app_ua1_flop_root_panel` | same | the four panel kinds and texts |
| `app_ua1_flop_classes_and_random_flop` | same | 1,755 classes, 22,100 flops, canonical steps; random flop deterministic per seed, varied, respecting dead cards |
| `app_ua1_blueprint_flop_picking` | same | a real HU blueprint (1 iteration, synthetic 8/8/8): no runouts preflop; the flop root; three picks (one undone) deal "C/X/DQsJh2h"; flags, badge, runouts; the FLOP line box and board chips; ⌘↑ moves the same flop card twice; a flop card's slot re-picked; Last Flop; Random Flop deterministic per seed; typed cards at the root; a typed flop path in canonical order; a turn pick and the outer (flop) card move |
| `app_ua1_six_max_blueprint_panels` | same | a real 6-max blueprint (one size a street): the flop root, the BB-vs-BTN flop with two panel seats with equity, Compare Nodes, a two-seat turn runout report |
| `app_ua1_missing_abstraction` | same | a header-rewritten file: probe, Find enabled, preflop browses, the root's panel, the picker refuses with "Flop: abstraction missing" (not an error); reopen with a wrong file comes back at C/X, still missing, the flop's error names the file; refused outside browse mode |
| `app_ua1_fixture_flags` | same | the C7 HU fixture's flags and live seats through the app's reader |
| `app_card_nav_flop_steps` | tests/app/test_app_card_nav.cpp | flop deal steps, `flop_step`, `deal_flop_path` (a turn reusing a card is cut), vertical moves per slot, the outer flop move |
| `ua1_blueprint_abstraction_missing` (extended) | tests/mccfr_engine/test_blueprint_api.cpp | `OpenOptions` with a wrong and a missing file: still `kAbstractionMissing`, the error names the file |

Gate (`add_ua1_steps` in apps/isolver/gate_mc7.cpp, after the MC7b steps; 13 steps, all by the window's own
input path where a control exists): `ua1-make` saves a 6-max blueprint (one size a street), a HU blueprint and
its missing-abstraction copy on a helper thread; `ua1-6max-preflop` (no board, suit rows, runouts or abstracted
badge preflop); `ua1-flop-root` ("Flop: BB vs BTN", the strip's flop row, a pointer click on Choose flop…);
`ua1-flop-picker` (three empty slots, 52 cards); three picker clicks deal Q♠J♥2♥; `ua1-flop-node` (board and
suit rows, runouts, two seat panels BB and BTN, two data rows, "≈ abstracted", "Flop: BB to act", two live
chips); `ua1-random-flop`, `ua1-last-flop` (from the flop root), `ua1-turn-deal` ("Turn: BB vs BTN");
`ua1-open-missing`, `ua1-missing-preflop`, `ua1-missing-flop-root` (the row and its text), `ua1-find-abstraction`
(a pointer click, the scripted dialog answering the HU blueprint: reopened at C/X, still missing).
Screenshots: `ua1_flop_root.png`, `ua1_flop_picker.png`, `ua1_6max_flop.png`, `ua1_missing_abstraction.png`.

The whole gate on the box under Xvfb (`xvfb-run -a -s '-screen 0 1600x1000x24' timeout 960
./build-gui/isolver-gui --engine hu_postflop_stub --gate gate --report gate.txt`, at `f3db12b`): **0 failures**,
256 PASS lines. The first run found `mc7-preset` failing (§2.4) and, on the
flop screenshot, the Range Explorer and the graph still listing six seats; both were fixed before this run.

### 2.4 Deviations and not done

* **Build abstraction is not built.** The MC9 builder (`cardabs::build_abstraction`) is not linked into the app
  and the default preset takes about 513 s and 3.7 GB; a background build with progress, cancel and a cache
  write is a package of its own. The button is hidden (the hide-unbuilt policy); only Find is offered.
* **Find abstraction file reopens** the solution (as §3.4 planned): the window shows "opening" for a moment and
  comes back at the node it showed.
* **Runouts in heads-up documents** keep the capability gate; preflop documents gate by `flags.runouts`.
  Locking likewise. (Both agree for the HU engines; the capability gate keeps every older gate step unchanged.)
* **The canonical flop order** is the engine's (descending card index), not "high card first by rank then suit
  as typed": "D2c3c4c" becomes "D4c3c2c". Suits are never changed.
* **Vertical browsing of a flop** moves one card (the last moved or clicked; the lowest by default); ⇧⌘ arrows
  move the flop's card from a turn or river node.
* **Random flop** draws from the 1,755 classes by size, then deals the class's representative (the high card
  a spade); a flop with the user's own suits comes from the picker or typing.
* **An older gate step fixed:** `mc7-preset` clicked preset row 3, which MC7b's two postflop presets turned
  into "6-max 100bb, with postflop"; it failed on the base too. It now finds the push / fold preset's row by
  its key.
* **The graph's seat boxes** (`hidden_seats`) index the graph's rows, so at a 6-max postflop node the first
  box is BB (the first live seat), not UTG. Settings persist across nodes as before.

### 2.5 Runout report latency

Measured once on the box by `ua1_blueprint_flags_and_live_values` (HU blueprint, synthetic 8/8/8, Release CPU,
the box shared): a turn runout report (49 rows) **175 ms** (stage 1 measured 217 ms); the first all-fields flop
node 81 ms, 3.3 ms with equity cached. The app adds one query-thread hop. At these sizes no batch query is
needed. A default-abstraction 6-max blueprint is the open measurement (§1.6's commands; not run here).

### 2.6 Stale text (unified_app.md §7)

Fixed: gui.md §1.3 (preflop is no longer a non-goal; Linux builds exist) and §2.2 (Slint window names);
plo_scope.md §2.4 and §7.2 (gs.spot/2) and §7.3 (the `mccfr` rename is decided but not done; §9.1 #6 keeps it
open). Left: gsol_format.md's `derived_from` (UA2 defines it with the code that writes it).

### 2.7 Open questions

1. Should Find abstraction file… also remember the chosen file per solution (UI state), so the next open finds
   it without asking? Not done: the file is used for this window only (its reloads after parking and Continue
   Solving included, §2.9).
2. Random Flop deals class representatives (spade-high). Should it deal a uniformly random actual flop instead
   (same distribution over classes, random suits)?
3. Heads-up documents gate runouts and locks by capabilities, preflop documents by node flags; tree editing
   follows the capability everywhere. Should every document switch to the node flags? They differ for a heads-up
   river-start spot (Runouts offered, no node with `flags.runouts`) and an opened heads-up file (no `flags.locks`).
4. Should the flop picker (like the turn picker) colour cards by a runout metric? A flop "runout report" is out
   of scope (Study), so the colouring is off for flops.
5. Build abstraction (§2.4): a background MC9 build from the app, or a command-line step the panel explains?

### 2.8 Full suite

`ctest -j4 --output-on-failure` in the box's `build/` (Release, CPU, at `f3db12b`; load average 21–24 from other
jobs): **92 of 94 passed**, the usual skips. The two failures are stage 1's (§1.8): `gpusolver_app_tests` fails
only `app_error_corrupt_and_unsupported_isol` (also on the base), and `gpusolver_tests` only
`api_e2b_job_core_fix_round_fake_clock` (the fake-clock throughput floor under load; of two separate
`gpusolver_tests api_` runs on this branch, the first failed it, 174 of 175, and the second passed all). Every UA1 test passed: `gpusolver_app_tests app_ua1` 10 of 10,
`gpusolver_mccfr_tests ua1_` 6 of 6.

### 2.9 Review fixes

Rebased onto main at `7c38a48` (MC7b and its follow-up `fa786df`): the only conflict was `gate_mc7.cpp`'s
`pushfold_row()`, which both sides had added; main's copy is kept and the branch's commit for it dropped.

* **The found abstraction file is kept (major).** `Workspace::abstraction_file_` was passed to the loader once.
  Now `unpark()` passes it as well, so a parked blueprint window reloads with its postflop. Continue Solving
  names it in the engine options too: the file header's `abstraction` block (id, fingerprint) with the found file
  as `file_hint`. A new `open_solution`, or a Build, forgets it. Continuing also exposed an older bug. The
  continue kept the window's job, which was made for the spot shown before (for a window opened from disk, the
  HU engine), so a saved preflop or blueprint Full file was restored on the wrong engine. `continue_from_file`
  now switches the job as Build does when the file's spot is known.
* **The reopen frees the old arena first (minor).** `reopen_with_abstraction` detaches the browser
  (`set_source(nullptr)`) before `loader_.unload()`, like every other reload path. The loader's memory check
  therefore counts that arena as free, and the stale source cannot be browsed while the reopen runs. It also
  refuses (`kBusy`) while the window is parked.
* **The card picker's seat metrics before the report (minor).** `runout_seat_choices(node)` (runouts_model)
  gives the seat metrics a report on the node will have: the report's rows (the live pair [OOP, IP] at a
  blueprint's postflop node), with the ids and labels of `runout_metric_choices`. `apply_picker` uses it, so
  `ev:0` chosen before the report arrives stays the same seat after.
* **§4.15's UI rules (nit).** gui_contracts.md §4.15 now says what the app does. Preflop documents gate runouts
  and locks by node flags. Heads-up documents keep the capability gate (a river-start spot still offers Runouts).
  Tree editing follows `Capabilities.tree_editing`, and `flags.tree_edit` is not read. §2.7 question 3 notes
  where the two gates differ.

| Test | Checks |
|---|---|
| `app_ua1_missing_abstraction` (extended) | the browser has no source right after the reopen; park and unpark keep the found file (the loader gets it, and the flop's error names it again) |
| `app_ua1_found_abstraction_continues` (new) | a Full HU blueprint with the abstraction rewritten away, reopened with a found file: Continue Solving runs on `nlhe_mccfr` and fails reading the found file ("not a gs.abs file"). Without the fix it failed on the saved options' synthetic abstraction |
| `app_ua1_runout_seat_choices_before_report` (new) | a 6-seat flop: six choices (BB, BTN as rows 0, 1) equal to `runout_metric_choices` of a report with `live_seat_view` seats; a heads-up node unchanged |

With each fix reverted on the box copy, the new checks fail.

Box results after the fixes (Release, CPU, load average about 20 from other jobs): `ctest -j4
--output-on-failure` passed **93 of 94** (18 skipped, as usual). The only failure is
`api_e2b_job_core_fix_round_fake_clock` in `gpusolver_tests` (435 of 436), the known fake-clock flake under load.
It also failed when run alone at that load. `app_error_corrupt_and_unsupported_isol` passes now that MC7b is
underneath. `gpusolver_app_tests app_ua1` passed 12 of 12. The GUI gate under Xvfb (same command as §2.3) had
**0 failures**, with 256 PASS lines, all 14 UA1 steps and `mc7-preset` among them.
