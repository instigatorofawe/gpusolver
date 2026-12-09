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
