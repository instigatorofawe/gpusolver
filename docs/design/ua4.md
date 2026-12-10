# UA4: 3-way postflop in the app

Package UA4 of the unified app (unified_app.md §3.1-§3.6 and §4's UA4 row; preflop_scope.md's UA4 row; built
2026-12-09 on MC14 and UA3). Three parts: the Browser at nodes in a pot of three (a blueprint's three-handed flop,
turn and river, and standalone 3-way solves), the engine data those panels need (three-way equity), and File ▸ New's
third game, "NLHE 3-way postflop", with its setup tab. Contract: gui_contracts.md §4.21.

## 1. What was built

### 1.1 Three-way equity in the engine

MC14 left `matchups`, `equity`, `eqr`, `seat_equity` and `action_freq_real` empty in pots of three (they were
defined against one opponent). The seat panels need equity, so the engine now fills them.

* `pot_equity3()` (`src/mccfr_engine/node_equity.{hpp,cpp}`) computes, for each live seat and combo, the exact pot
  share at showdown against the other two seats' ranges, and the joint weight of those ranges after card removal.
  * Each full board is one sorted sweep over the three seats' combos, with hand strength classes "less", "equal"
    and "all" per opponent. Card removal between the two opponents is handled by inclusion-exclusion:
    P(F, G; h) = T_F T_G − (Σ_z F_z G_z − D_FG), with a per-card correction and the shared-combo term.
  * Two live opponents: share = P(lt, lt) + ½(P(eq, lt) + P(lt, eq)) + ⅓P(eq, eq). One opponent folded (a dead
    hand, its cards still removed): share = P(lt, all) + ½P(eq, all). Shares and weights are summed over the
    completions of the board: C(49,2) = 1,176 on a flop, 48 on a turn, one on a river (of which 1,081 and 46 are
    consistent with any one hand).
  * The runouts are spread over a `gs::ThreadPool` when one is given (per-worker sums, the same result as one
    thread up to float rounding).
* Only where two or more seats still contest the pot: at a fold terminal with one seat left there is no showdown,
  and the node keeps MC14's empty fields (review fix, §7). Runouts are swept only for `kEquity`.
* **Blueprints** (`preflop_backend.cpp` `fill()`): in a pot of three the node gets `pot_seats` (the root's seats in
  postflop order), `matchups` (reach times the joint weight), `equity`, `seat_equity` (weighted by the joint
  weights; the live seats' shares add up to 1) and `action_freq_real`. The result is cached per node path for the
  current iteration (256 entries; a new iteration clears it) and computed on the value pool.
* **Standalone 3-way spots** (`flop_backend.cpp` `fill()`): the same, plus `eqr` and `seat_eqr` (EV over equity
  times the pot), on the job's pool (or, for an opened file, a lazily made pool of up to 8 threads).
* `NodeView::pot_seats` (types.hpp, at the end): the seats that saw the flop in this pot, unchanged after a postflop
  fold. A 6-max blueprint's three-handed pot lists those three seats, so panels never show six.

### 1.2 The Browser at three seats (the live-seat adapter)

UA1's adapter mapped a heads-up pot of an N-seat solution to two rows. UA4 generalises it (`src/app/live_seats.hpp`):

* `three_way_pot(n)`, `pot_seat_list(n)` and `folded_in_pot(n, s)`. `panel_seats(n)` lists the pot's three seats in
  a three-way pot, so the node panel, the line view and the graph show three seats; a seat that folded postflop
  stays listed with " (folded)" and 0% equity.
* The node panel's strategy note starts with the node badge in a three-way pot ("≈ abstracted · 3-way pot", plus
  "≈ estimates (sampled)" where values are sampled). Preflop documents also show it in the seat strip, as before.
* **Heads-up-only views** say why they are off: Runouts, the runout strip, Solve This Flop Exactly and Node
  Locking add " (heads-up pots only)" to their menu titles at such nodes (`heads_up_only_suffix`). Invoked while
  off (a shortcut, or a button sending the command), they put `heads_up_only_reason`'s sentence on the status line
  ("Runouts is for heads-up pots: this node is in a 3-way pot."; `Document::command`). The engine already refuses
  runout reports in pots of three (MC14).
* **Compare Nodes** works per seat: when either node is in a three-way pot, neither is mapped to `[OOP, IP]`, so a
  seat index means the same solution seat on both sides (`CompareNodesModel::map_pair`). When a new after node
  switches the pair between the two forms, the chosen seat is carried over as the same solution seat (review fix).
* Equity is asked for as before: the Equity and EQR views ask for it, and in the GUI the equity graph and the range
  explorer's equity column ask for it in every view (their default). A three-way flop node computes it once per
  iteration (the cache above); flop prefetch still leaves equity out (browser_model.cpp).
* A pot of three whose `pot_seats` the engine left empty (files from before UA4) lists the three seats of a
  three-seat view, and every seat of a larger one (MC14's behaviour).

### 1.3 File ▸ New ▸ NLHE 3-way postflop

* **The game** (`src/app/three_way.{hpp,cpp}`). `Feature::kThreeWayPostflop` is on, and `new_game_document()` returns
  `three_way_document()`: SB, BB and the button after an open and two calls (pot 9bb, 90bb behind), board QsJh2h,
  the ranges of MC14's flop3 fixture, one bet of 50% pot per street with all-in raises (preflop_scope.md §2.5's
  coarse three-way menu), `nlhe_mccfr` on the default abstraction preset, stop after 120 s.
* **Spot helpers.** `is_three_way_spot()`, `read_three_way_spot()` (board, pot, ids, stacks, ranges, and the menu:
  one bet and raise list per street and the betting cap) and `patch_three_way_*()` for board, pot, stack, range and
  menu. The patches keep every other key and the key order. A fourth or fifth board card moves `start.street`.
  The menu is editable only when every entry of a street has the same sizes and only role / bet / raise keys, and
  the tree has no key the tab cannot keep (donk sizes, edits, another cap mode). Otherwise it is shown with a note
  and kept as the file has it.
* **The setup tab** "3-way Postflop Setup and Calculations" (`ThreeWayTabModel`, `apps/isolver/threeway_tab.*`,
  `ui/threeway_tab.slint`). It follows the preflop tab's workflow:
  * left column: board, pot, each seat's stack and range (labelled "OOP (SB)", "MID (BB)", "IP (BTN)"), the bet
    menu, the card abstraction (MC9 presets, else the document's own, e.g. "Synthetic (testing)") with its cache
    state, check_spot's first diagnostic, then Build tree / Go / Stop, the state strip and the sampled exploitability;
  * right column: stop after, max iterations, stop at (% pot), engine line, mode, threads, profile, the tree's
    estimate (decisions per street, store), the capability notes, the trace, run details and the log.
  * An invalid field keeps its draft with the message and blocks Build ("Fix: MID (BB) range: ..."); each commit
    is one undo step ("Undo Edit IP (BTN) range").
* **The workspace** (`Workspace::three_way()`): such a document runs on `nlhe_mccfr` whatever `--engine` forces (no
  stub or heads-up engine solves three seats), with the document's engine options only (as preflop documents), a
  120 s time stop by default, and `exploitability_pct` as the job's primary metric (`JobModel::primary_metric()`;
  status line "it 2 | 3.41% pot | 4.1 s"). Node locking is read-only there with the reason.
* **The window** (`Document`): a `ThreeWayTabController` takes the place of the HU tree tab
  (`DocumentWindow.three-way`), and `game_kind()` reports the 3-way kind (the chooser remembers it).

## 2. Files

| File | Change |
|---|---|
| `include/gpusolver/api/types.hpp` | `NodeView::pot_seats` |
| `src/mccfr_engine/node_equity.{hpp,cpp}` | `pot_equity3()` |
| `src/mccfr_engine/preflop_backend.cpp`, `flop_backend.cpp` | three-way node data, per-node cache |
| `src/app/three_way.{hpp,cpp}` (new) | the 3-way game: spot helpers, default document, `ThreeWayTabModel` |
| `src/app/live_seats.{hpp,cpp}` | three-seat panels, folded marker, heads-up-only reasons |
| `src/app/views.cpp` | folded marker in the node panel, badge in the strategy note |
| `src/app/compare_nodes.{hpp,cpp}` | no two-seat mapping when a three-way pot is involved |
| `src/app/workspace.{hpp,cpp}` | `three_way()`, engine routing, options, targets, `new_job()`, lock reason, runouts off |
| `src/app/job_model.{hpp,cpp}` | `primary_metric()` / `set_primary_metric()` |
| `src/app/game_chooser.cpp`, `features.hpp` | the third game on, its document |
| `apps/isolver/threeway_tab.{hpp,cpp}`, `ui/threeway_tab.slint`, `ui/threeway/threeway_state.slint` (new) | the setup tab |
| `apps/isolver/document.{hpp,cpp}`, `ui/document_window.slint`, `ui/app.slint` | the tab's wiring, menu titles |
| `apps/isolver/gate_ua4.{hpp,cpp}` (new), `gate.cpp` (one line), `gate_ua3.cpp` | gate steps; UA3's chooser has three rows |
| `cmake/GpusolverGui.cmake` | the new sources and test (one line each) |
| `tests/mccfr_engine/test_ua4_equity.cpp` (new), `test_mc14_blueprint.cpp`, `test_mc14_flop.cpp` | engine tests |
| `tests/app/test_app_ua4.cpp` (new), `test_app_ua3.cpp`, `test_app_commands.cpp` | app-core tests |
| `docs/design/gui_contracts.md` §4.21 (+ a note in §4.18), `mc14.md` (notes) | the contract |

## 3. Tests

Engine (`build/tests/mccfr_engine/gpusolver_mccfr_tests`):
* `ua4_pot_equity3_brute_force`: sparse random ranges on flop, turn and river boards, three live seats and one
  folded, against a brute-force enumeration of every deal; a royal board (1/3 and 1/2 splits); pool and single
  thread agree; the invalid-argument cases.
* `mc14_api_three_way_browse_save_open` (extended): a blueprint's 3-way flop has `pot_seats`, three-way equity
  adding up to 1 and real action frequencies; after a postflop fold the two live equities add up to 1 and the folded
  seat's is 0; after a second fold (one seat left) the fold terminal browses for any fields with no showdown data.
* `mc14_api_three_way_flop_solve_save_open` (extended): a standalone solve's root equities add up to 1; the fold
  terminal `X/B450/F/F` browses live and from the opened files.
* `ua4_pot_equity3_timing`: the deferred measurement of §6; returns at once unless `GS_UA4_TIMING=1`.

App core (`build/gpusolver_app_tests ua4`, plus `ua3` and `app_features_switch` updated):
* `app_ua4_three_way_spot_helpers`: the default document (valid, nlhe_mccfr, abstraction, time stop), reads,
  patches (turn card, stacks, pot, ranges, menu with a cap), menus shown only, wrong types never throw.
* `app_ua4_workspace_routes_three_way`: nlhe_mccfr under a forced stub, the document's options, targets, the
  job's primary metric in % pot; heads-up documents unchanged.
* `app_ua4_tab_model`: fields and labels, invalid drafts block Build, commits and undo titles, board / stacks / pot /
  menu / cap edits, targets and threads, abstraction and mode choices, a pasted non-3-way spot.
* `app_ua4_live_seat_adapter_three_seats`: a 6-seat view of a three-handed pot (three panels, badge, reasons,
  equity, folded marker, fallback without `pot_seats`, heads-up pots unchanged, Compare Nodes mapping and its seat
  carried over between the forms).
* `app_ua4_standalone_solve_browse`: Build and Go on the real engine (synthetic buckets, two iterations); status
  line in % pot; the root's three panels with equity adding up to 1; runouts and locking off; check, bet, fold
  keeps three panels with the folder marked; a second fold reaches the fold terminal with one seat left (browser
  and direct queries with no fields, strategy, and equity + matchups + values); saved Standard and reopened in a
  browse window.
* `app_ua4_blueprint_three_way_pot`: a three-handed blueprint (20bb, synthetic buckets, two iterations) saved,
  opened, and browsed to its 3-way flop and to the fold terminal after two folds there.

Gate (`gate_ua4.cpp`): `ua4-make`, `ua4-open-blueprint`, `ua4-bp-preflop`, `ua4-bp-flop` (three panels with equity,
the badge, heads-up-only titles, the status line's reason), `ua4-new`, `ua4-new-window` (the chooser's third row), `ua4-setup` (an invalid
range blocks Build, three range edits, the synthetic abstraction, two iterations), `ua4-solve`, `ua4-browse-root`,
`ua4-browse-bet`, `ua4-browse-fold`, `ua4-browse-fold-node`, `ua4-browse-fold-fold` (review fix: the second fold's
terminal shows three panels). Screenshots: `ua4_blueprint_3way_flop.png`, `ua4_setup_tab.png`,
`ua4_setup_solved.png`, `ua4_3way_root.png`, `ua4_3way_after_fold.png`, `ua4_3way_fold_fold.png`.

### 3.1 Results

All on the box (ran@192.168.0.168, `~/gpusolver/wf/ua4`, Release, load average 28-40 from other agents' builds):

* `gpusolver_mccfr_tests ua4_`: 2/2 passed (195 combos checked against brute force; the timing test returns at
  once without `GS_UA4_TIMING=1`). `gpusolver_mccfr_tests mc14_`: 21/21 passed (12 s).
* `gpusolver_app_tests`: 293/293 passed (44 s), `ua4` 6/6.
* `ctest -j4 --output-on-failure` in `build/`: 100% passed, 0 failed out of 106 (20 skipped by their own
  conditions: full-table, GPU and long-run tests), 442 s.
* Gate (`xvfb-run -a -s "-screen 0 1600x1000x24" ./build-gui/isolver-gui --engine hu_postflop_stub --gate DIR
  --report FILE`): **0 failure(s)**, 302 PASS lines. The UA4 steps:
  * `ua4-bp-preflop`: `R250/C/C/DQsJh2h`; `ua4-bp-flop`: SB 31.8%, BB 31.3%, BTN 36.8% (sums to 1).
  * `ua4-setup`: "SB 90bb · BB 90bb · BTN 90bb · pot 9bb · QsJh2h (flop)"; `ua4-solve`: 2 iterations, 85.93% pot
    (two iterations of synthetic buckets: the number only shows the metric's unit and path).
  * `ua4-browse-root`: OOP (SB) 41.7%, MID (BB) 31.5%, IP (BTN) 26.9%; `ua4-browse-fold-node` (`X/B450/F`): OOP
    (SB) 56.5%, MID (BB) 43.5%, IP (BTN) (folded) 0.0%.
  * The first gate run had 3 failures, all the heads-up-only titles: Runouts, Node Locking and Solve This Flop
    Exactly are shell catalog items, not core commands, so the title lookup now uses `find_shell_command()`.

## 4. Deviations and choices

1. **Exact equity in the engine, not sampled in the app.** The panels need equity at every node, and a sampled
   estimate would flicker between queries. The exact computation costs one sweep per runout and is cached per node
   and iteration. Conservative alternative not taken: leaving equity empty in 3-way pots (MC14's state).
2. **Heads-up-only views are off with a reason, not run "per seat pair".** Runout reports, exact flop solves and
   node locks are defined on heads-up pots; a pair of seats inside a pot of three is no heads-up game (the third
   hand's cards and chips are in it). Compare Nodes is the exception: it compares one seat's strategy between two
   nodes, which works at any seat count, so it stays on and keeps the solution's seat numbers.
3. **One bet menu for every player** in the setup tab (the spot can hold per-role sizes; such a spot shows its menu
   read-only with a note and keeps it). The default is preflop_scope.md §2.5's coarse three-way menu.
4. **The 3-way document always runs on `nlhe_mccfr`**, also under `--engine hu_postflop_stub` (the gate's engine):
   no stub solves three seats. The engine is cheap with synthetic buckets, so the gate solves for real.
5. **Primary metric per job.** `primary_metric_display()` is keyed by engine, and `nlhe_mccfr` lists
   `avg_pos_regret_mbb`; a 3-way job's metric is `exploitability_pct` (mc14.md §6), so `JobModel` takes an
   override that the workspace sets for 3-way spots.
6. **The tabs' size syntax in the default document** ("50" bets, "a" raises, `"syntax": "pio"`), as the heads-up
   and preflop tabs edit sizes; MC14's fixture uses engine syntax ("50%"). The tab edits either.

## 5. Decisions and open questions

Decided after review (2026-12-10; not to be reopened in this package):

* **Heads-up-only views stay disabled in 3-way pots, with the reason shown** (the menu titles' suffix, the status
  line's sentence when invoked). Runouts for a seat pair (conditioning on the third seat's range) would need an
  engine report of their own; not planned.
* **The seat strip in a 6-max blueprint's 3-way pot stays as it is** (all six seats, the preflop folders greyed);
  whether it should collapse to the pot's seats at postflop nodes is noted for UX review.
* **File ▸ New's 3-way default keeps the Default preset**: the tab shows Missing with Build, as UA3's Postflop
  section does (Build is not blocked on it).
* **The default document keeps the tabs' size syntax** (§4 item 6).

Still open:

1. Equity cost on wide flop ranges at real abstractions: measured only on the tests' ranges (§6). If a flop node
   with full ranges takes too long on the UI's query thread, the engine could sample runouts (it already sweeps
   none when the query does not ask for equity).
2. Compare Nodes between a heads-up node and a 3-way node keeps solution seat numbers on both sides; between two
   heads-up nodes of different pots it maps both (UA1). A mixed pair where only one side is heads-up and the other
   preflop is still UA1's behaviour (unchanged here).
3. The GUI gate ran on Linux (xvfb) only; the macOS gate (Metal, the native menu bar, where the heads-up-only titles
   show) was not run in this package. A solve with the Default preset missing, and a real-abstraction 3-way solve,
   were not exercised (the tests and gate use synthetic buckets).

## 6. Deferred long runs (exact commands)

Equity timing at a flop node with full-width ranges (well under a minute; on the box, under the measurement lock;
not run here because the box was loaded by other builds, load average near 40):

```
cd ~/gpusolver/wf/ua4
GS_UA4_TIMING=1 flock ~/gpusolver/.measure.lock build/tests/mccfr_engine/gpusolver_mccfr_tests ua4_pot_equity3_timing
```

It prints milliseconds per call for 1, 4 and 12 threads (`ua4_pot_equity3_timing` returns at once without
`GS_UA4_TIMING=1`, so the suite skips it). A real-abstraction 3-way solve through the app:
File ▸ New ▸ NLHE 3-way postflop with the Default preset cached (`gsabs build --preset default`, about 9 min,
3.7 GB), Build, Go for the default 120 s, then browse the flop root and a turn node.

## 7. Review fixes (2026-12-10)

After merging main (PL2, PL3, MC11c step 1). Findings of the independent review and what changed:

1. **Major: a fold terminal with one seat left could not be queried** (regression from MC14). Both backends' `fill()`
   called `pot_equity3()` at every node of a pot of three, and it refuses fewer than two live seats, so every
   `navigate` / `node` of e.g. `X/B450/F/F` returned `kInternal`. Now the joint weights and equity are computed only
   where two or more seats contest the pot, and only when the query reads them (`kMatchups`, `kEquity`, a decision's
   `action_freq_real`; on blueprints also the values' range averages, which they weight); runouts only for
   `kEquity`. At such a terminal `matchups`, `equity`, `seat_equity` and `eqr` stay empty, as in MC14. Tests:
   `mc14_api_three_way_flop_solve_save_open` and `mc14_api_three_way_browse_save_open` query the terminal with no
   fields, strategy, and every field (live and opened); `app_ua4_standalone_solve_browse` and
   `app_ua4_blueprint_three_way_pot` browse to it; gate step `ua4-browse-fold-fold`.
2. **Minor: `heads_up_only_reason()` was not shown anywhere.** `Document::command` now puts it on the status line
   when a heads-up-only view is invoked while off (its shortcut or a button); the menus have no tooltips, so the
   title suffix stays the menu's form (gui_contracts.md §4.21 says so). Gate: `heads_up_only_off` invokes Runouts
   and reads the status line (in `ua4-bp-flop`, `ua4-browse-root`, `ua4-browse-fold-node`).
3. **Minor: Compare Nodes' seat across forms.** `update_after()` switching between `[OOP, IP]` and the solution's
   seat numbers now carries the chosen seat over as the same solution seat (the actor when it has no row in the new
   form). Test: `app_ua4_live_seat_adapter_three_seats` (BTN stays BTN both ways; CO falls back to the actor).
4. **Nit: runout counts.** A flop node sweeps C(49,2) = 1,176 completions (a turn 48), not 1,081 (46): fixed here
   and in gui_contracts.md §4.21. preflop_scope.md's UA4 row now says what was built (no runouts per seat pair).

Results on the box (Release, after the merge): `gpusolver_mccfr_tests ua4_` 2/2, `mc14_` 21/21;
`gpusolver_app_tests` 293/293; `ctest -j4 --output-on-failure` 100% passed, 0 failed out of 115 (353 s); GUI gate
**0 failure(s)**, 303 PASS lines (`ua4-browse-fold-fold`: `X/B450/F/F`, three panels, SB and BTN folded).
