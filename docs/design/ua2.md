# UA2: solve the flop exactly in the GUI

Package UA2 of the unified app scope (unified_app.md §3.5, §4 and §5), built on branch `wf/ua2` from `wf/mc11`
(2026-12-09). It builds the command on MC11's API: `Solution::project`, `to_projected_path` / `to_blueprint_path`,
`spot_suit_map` and `provenance.derived_from` (gsol_format.md §3.1).

## 1. What was built

* **The command.** At a heads-up postflop node of a blueprint (the flop decision or any node below it on the
  same flop), Analysis ▸ Solve This Flop Exactly or the link bar's button projects the flop decision
  (`Solution::project`). The projection runs on a helper thread of the app model, so the UI thread never blocks.
  The model then looks for a solve of the projection:
  1. in the session (an open window, then a saved file of this session);
  2. in the library by `spot_key` (`gs.store.query/1`, heads-up engine, file present; least exploitable first).

  When it finds nothing, a new heads-up window opens on the Browser tab, at the projected node of the command.
  The window gets:
  * the projection as its spot (named `<flop> exact (<preflop line>)`, e.g. `QsJh2h exact (C/X)`);
  * the app's heads-up engine, with `{"derived_from": …}` in its engine options;
  * a Build, then Go (to the Settings target), with no further clicks.

  On finishing, the window saves itself to the library's Solutions folder, in the Settings save mode, also when
  the general auto-save setting is off. The engine writes `provenance.derived_from` into the job and every save.
  The MC11 engine already did this; the W0 stub now does too, so the gate can follow the link.
* **A hit opens the saved solve** at the translated node, or brings its window forward. Nothing is solved again.
  * For a suit-isomorphic flop (Q♦J♣2♣ against a solve of Q♠J♥2♥), the suit map comes from
    `spot_suit_map(projection, saved spot)`.
  * `derived_from` is relinked to the asking node: its `path` and `board` become the blueprint's flop, its
    `translation.prefix` follows, and `translation.suit_map` takes the map (`relink`, exact_solves.cpp).
  * From then on, MC11's `to_projected_path` / `to_blueprint_path` translate every path of that window both ways
    with the right suits.
* **The link bar** sits under the tab strip (`ui/chrome/link_bar.slint`). Its text and buttons come from
  `AppModel::link_bar`. Each command is also in the Analysis menu.
  * Blueprint window, at a heads-up postflop node:
    * nothing found: "Heads-up flop: no exact solution yet (the values here are blueprint estimates)" with
      **Solve This Flop Exactly**;
    * a solve found: "Exact solution available for this flop" (or "… is running") with **Open Exact Solution**,
      and the hit's exploitability.

    The lookup runs once per flop as the user browses. Its answer is cached per window, and open windows are
    checked again on each tick.
  * Exact window: "Exact for the heads-up projection of `<blueprint node>` in `<blueprint window>`", with buttons
    **From Blueprint**, **Compare with Blueprint…**, and **Solve Further** when offered.
    * Its tooltip says what the projection leaves out (folded players' cards, unequal stacks), and that the
      blueprint values are estimates.
    * The detail line shows the root values side by side, in the window's units: "Root EV, blueprint (≈) →
      exact: BB x → y · SB …".
* **Back link (From Blueprint).** The exact window's node is translated (`to_blueprint_path`). The blueprint is
  found in this order:
  1. the window the command came from;
  2. any window showing the blueprint's solution id;
  3. a file closed this session with that id;
  4. the library, by solution id (`DeepLinkRouter::resolve_solution_file_off_thread`).

  It opens at the translated node. A window that opened a saved exact solve by itself reads the link from its
  file's provenance (`Workspace::exact_link`), so the back link also works for solves opened from the library
  or from Recent.
* **Root values.**
  * The blueprint half is the flop decision's `seat_ev` (two-seat view), read with the projection.
  * The exact half is the solve's root, read again whenever the job's values iteration moves, and once for an
    opened file.
  * Both are chips won from the current pot (Pio convention), so they compare directly.
* **Compare with Blueprint…** opens Compare Nodes (U11's window) with:
  * Before: the blueprint node at the translated path, in its two-seat view;
  * After: the exact node at the window's path, with every combo row, the bucket and the board moved back to the
    blueprint's suits (`permute_node_suits` with the inverse map).

  Both nodes have seats [OOP, IP]. CompareNodesModel then compares them by hand class and per combo, in the
  blueprint's suits. The blueprint must be open: the status line says so otherwise.
* **Target check and Solve Further.**
  * A hit saved above the Settings target (exploitability % pot, as Go uses it) gets "Saved solve at x% pot
    (target y% pot)" and **Solve Further**.
  * A Full save continues in its window (Continue Solving, then Go). On finishing it saves itself again.
  * A Standard save cannot continue, so a new linked window solves the same spot from scratch.
* **The session table** (`AppModel::exact_session`). Each exact solve of the session is tracked by window while
  it is open, and by file, solution id, save mode and exploitability once it is closed.

## 2. Files

| File | What |
|---|---|
| `src/app/exact_solves.{hpp,cpp}` | Window-free helpers: `flop_decision_of`, `exact_solve_applies`, `derived_from_of`, `parse_exact_link`, `relink`, suit permutations and `permute_node_suits`, `library_exact_solves`, `RootValues` and `root_values_text`, `ExactLink`, `LinkBar` |
| `src/app/app_model_exact.cpp` | AppModel's UA2 part: the lookup on its helper thread, the command, From Blueprint, Solve Further, availability, the link bar, root values, Compare across solutions |
| `src/app/app_model.{hpp,cpp}` | The declarations; `close_window` updates the session table and the links; `closed_files_` |
| `src/app/workspace.{hpp,cpp}` | `ExactLink` per window (or read from the file's provenance), `exact_autosave`, `build_and_go` / `continue_and_go` (Go once Ready) |
| `src/api/stub/stub_backend.{hpp,cpp}`, `src/api/registry.cpp` | The stub carries `derived_from` from its engine options into provenance and keeps it across resume and open |
| `apps/isolver/ui/chrome/link_bar.slint`, `ui/document_window.slint` | The link bar (button geometry reported for the gate) |
| `apps/isolver/document.{hpp,cpp}` | The bar each tick, the lookup per flop, root-value refreshes, menu state, Compare with Blueprint… |
| `apps/isolver/app.{hpp,cpp}` | `exact_command` / `exact_result`: a document for each window the model opens, the memory question when Build asks, status messages; `library_store` hook |
| `apps/isolver/shell_catalog.cpp`, `tests/test_shell.cpp` | Analysis ▸ Solve This Flop Exactly, From Blueprint, Compare with Blueprint..., Solve Further |
| `apps/isolver/gate_ua2.cpp`, `gate_mc7.{hpp,cpp}`, `gate.cpp` | The gate steps; `make_gate_solution` exported from the MC7b helper |
| `tests/app/test_app_ua2.cpp`, `cmake/GpusolverGui.cmake` | The tests; the new sources |

## 3. Tests

App core (`build/gpusolver_app_tests app_ua2`, 3 tests). The blueprint is a heads-up 20 bb solve made once per
run with the real engine: the HU example's preflop rules, one size a street, synthetic buckets, 4 iterations.

* `app_ua2_helpers`:
  * flop decisions of paths;
  * where the command applies;
  * `derived_from` read back, relinked to Q♦J♣2♣ and translated both ways (`C/X/DQdJc2c/X/X/D3c` ↔ `X/X/D3h`);
  * suit permutations and `permute_node_suits` (rows, board, bucket; a round trip);
  * `root_values_text`.
* `app_ua2_solve_flop_exactly` (the gate's stub engine):
  * not at preflop nodes; the bar and the lookup at the flop;
  * the command opens a window with the projection's spot and `derived_from` in its options. It builds, solves
    and saves itself to `<library>/Solutions`, with `derived_from` in the file's header;
  * the session table answers the blueprint's bar while the window is open;
  * the exact bar and both root values;
  * From Blueprint from `X/X/D3c` → `C/X/DQsJh2h/X/X/D3c`;
  * Compare across the solutions (two seats, grid);
  * closed, the command opens the saved file at the translated node (`X`);
  * Q♦J♣2♣/X/X/3♦ finds the same solve, with its suit map. The path and the combo rows map correctly (A♠K♦ in
    the blueprint's suits is the solve's A♦K♠ row), and From Blueprint comes back in the blueprint's suits;
  * Solve Further from a Standard save opens a new linked window that solves;
  * the blueprint closed: From Blueprint reopens it by solution id.
* `app_ua2_real_engine` (`hu_postflop`, Full saves, three iterations so the save stays above the target):
  * the saved file's `derived_from` and `spot_key` equal the projection's;
  * the solve's pot, stacks, seat ids and ranges come from the projection;
  * at the translated turn node both trees have the same actions (tokens), and Compare Nodes has more than 20
    hand classes in range;
  * root values;
  * a new session finds the save in the library by `spot_key` (the model's own store, scanned), with
    **Solve Further** offered (3 iterations > 0.3%). It continues the Full save past its saved iteration and
    saves again.

Shell: `test_shell.cpp` lists the four commands as available.

Gate (`--engine hu_postflop_stub`, after UA1). On the box: **0 failures**, every `ua2-*` step passes.

| Step | Checks |
|---|---|
| `ua2-make` | The HU 20 bb blueprint above, made in-process (1 iteration) |
| `ua2-open`, `ua2-go-flop` | File ▸ Open; the browser to `C/X/DQsJh2h` |
| `ua2-blueprint-bar` | Bar, lookup (nothing yet), one button, menu item enabled. Then **a pointer click** on Solve This Flop Exactly |
| `ua2-exact-window` | A new heads-up window, auto-save on, linked to the blueprint |
| `ua2-exact-solved` | Finished at the target (363 stub iterations); saved to `library/Solutions` with `derived_from.path` |
| `ua2-exact-bar` | Names the blueprint node; both root values ("blueprint (≈) → exact"); the two buttons |
| `ua2-back-link` | At `X/X/D3c`, **a click** on From Blueprint brings the blueprint to `C/X/DQsJh2h/X/X/D3c` |
| `ua2-compare` | Compare with Blueprint… opens Compare Nodes on the two nodes |
| `ua2-close-exact`, `ua2-reopen` | The saved solve closes without a question; at `C/X/DQdJc2c` the bar says "Exact solution available", and the menu says Open Exact Solution |
| `ua2-reopened` | **A click** opens the saved file read-only, with no new solve and a non-identity suit map |

Screenshots: `ua2_blueprint_flop.png`, `ua2_exact_window.png`, `ua2_blueprint_turn.png`, `ua2_compare.png`,
`ua2_blueprint_available.png`, `ua2_exact_reopened.png`.

## 4. Deviations and choices

* **Where the command applies.** unified_app.md §5 says "from the flop root". UA1 uses "flop root" for the node
  before the flop is dealt, and `Solution::project` needs a flop. So the command applies at the flop decision and
  at every node below it on that flop: their flop decision is projected and the window opens at the projected
  node.
* **Target.** The window solves to the Settings target (exploitability, default 0.3% pot), which Go uses
  everywhere. §5's "0.5% pot" is a gate figure. The gate's stub solves to the Settings target.
* **Button title.** The scope's "From blueprint…" is **From Blueprint** without the ellipsis, because no dialog
  follows (the app's menu convention).
* **The stub's saves are not in the library index.** They are header-only files with no tree section, and the
  index refuses them. With the stub, the session table finds saves by file; the lookup by `spot_key` in a new
  session is tested with the real engine (`app_ua2_real_engine`).
* **With the stub, the trees differ.** The stub engine solves its own fixed tree (flop 33%, turn and river 75%),
  not the projection's sizes. Under the gate, Compare compares by action index across different trees. Matching
  trees are tested with the real engine.
* **Compare needs the blueprint open.** The status line says to use From Blueprint first, rather than opening
  the blueprint silently.
* **The cache by spot key** uses the library window's store when it exists. Before that (and in tests), the
  model opens its own store on the library root and scans it once. A save this session is found through the
  session table before the index has it.

## 5. Open questions

1. **Save mode of exact solves.** They save in the Settings default mode (Standard), so Solve Further on a
   hit re-solves instead of continuing. Should exact solves always save Full (larger files)?
2. **Blueprint without a solution id.** A live blueprint that was never saved has an empty `solution_id` in
   `derived_from`. Its exact solve links back only while that window is open. Should the command ask to save the
   blueprint first?
3. **Editing an exact window's spot.** After Edit Spot as New or tree edits, the window keeps
   `derived_from`, though the spot no longer is the projection. Should edits drop the link?
4. **Several saves of one projection.** The lookup prefers an open window, then the least exploitable save.
   Should the bar list them all?
5. **Gate target.** Should the gate set 0.5% pot (§5) instead of the Settings default?

## 6. Deferred long runs (exact commands)

Nothing over ten minutes was run. To time the command on a full-size heads-up blueprint (MC11 §7 step 1 makes
`hu_bp.isol` on the default abstraction), on the box under `~/gpusolver/wf/ua2`, one run, under the measure lock:

```sh
cd ~/gpusolver/wf/ua2
# The blueprint (hours), as MC11 §7 step 1, if ~/gpusolver/wf/mc11/hu_bp.isol does not exist yet.
# Then the GUI on the real engine, the blueprint opened at launch; in the window: Browser ▸ C/X ▸ Q♠J♥2♥,
# Analysis ▸ Solve This Flop Exactly; note the exact window's Build time, time to the target, and the save.
flock ~/gpusolver/.measure.lock env GPUSOLVER_ABS_DIR=~/gpusolver/mc9/abs \
  build-gui/isolver-gui --engine hu_postflop ~/gpusolver/wf/mc11/hu_bp.isol
# The same projection's exact solve without the GUI (MC11's harness: exact.solve_s, projection.memory_bytes):
flock ~/gpusolver/.measure.lock env GPUSOLVER_ABS_DIR=~/gpusolver/mc9/abs build/isolver eval \
  ~/gpusolver/wf/mc11/hu_bp.isol --path C/X/DQsJh2h --threads 16 --t2 none --format json -o eval_ua2.json
```

## 7. Full suite

`ctest -j4 --output-on-failure` was run in the box's `build/` (Release, CPU). The code was the same as this
branch's head; only docs changed after it. **102 of 102 passed**; the usual 20 tests skipped (schema
validation, the v5 ES compatibility runs, the v6 reductions, the full equity and abstraction builds).
* `gpusolver_app_tests` took 64 s of its 120 s limit. The UA2 tests account for about 34 s of that: the
  real-engine blueprint, two real exact solves and four stub solves.
* `build/gpusolver_app_tests app_ua2`: 3 of 3 passed.
* The GUI gate (`build-gui/isolver-gui --engine hu_postflop_stub --gate gate`, Xvfb 1600x1000) reported
  **0 failures**, with 266 PASS lines, all 10 `ua2-*` steps among them.
