# S2 integration: U3 + U4a + U4b + engine follow-ups

Branch `s2/integrate`, from main at 2699afc. It merges the four code packages of the wave, fixes what broke
between them, adds an end-to-end scenario with the real engine, and records how it was checked. The
packages' own records are [gui_s2_u3.md](gui_s2_u3.md), [gui_s2_u4a.md](gui_s2_u4a.md),
[gui_s2_u4b.md](gui_s2_u4b.md) and [eng_followups.md](eng_followups.md). docs/wave3 is not merged here.

## Merges

| Commit | Branch | Conflicts and how they were resolved |
|---|---|---|
| 36977b3 | s2/u3 (Tab 1) | none |
| e8489fe | s2/u4a (navigation, history, Save Solution sheet, browse mode, E5) | `document.hpp/.cpp` (U3's `tree_` and U4a's `nav_` / `files_`: both kept; U3's controller is built first, then U4a's), `gate.cpp` (both step blocks, U3's first), `app.slint` (both exports), `shell_catalog.cpp` (`kOwners` is U4a's `std::initializer_list<Owner>`, now empty: U3's `file.save_range_as` and U4a's nine ids are all live) |
| 1a739c8 | s2/u4b (browser views) | `browser_tab.slint` (U4a's `NavBar`, banner and picker on top, U4b's single `BrowserViews` below; the grid / summary geometry comes from `views`, the line geometry from `nav`; U4a's `OpenSolutionPanel` and the placeholder both cover only the grid row, `views.upper-height`), `app.slint`, `GpusolverGui.cmake` (all lines kept) |
| c068b22 | eng/followups | none (`hu_backend.cpp`: U4a's navigator lines and the automatic-backend lines are in different hunks) |

## Integration fixes

| Commit | Change |
|---|---|
| 47206e3 | **Grid dimming.** `views.slint`'s grid and its "loading…" note follow `BrowserNav.dim` (U4a's 150 ms progress-and-dim rule) instead of `ViewsBridge.loading` (the immediate rule), as gui_s2_u4a.md asked. **Line view scroll.** `LineView` exports its `shift`, and `NavBar.line-x` is box 0's origin with the shift applied. In a narrow window the line scrolls; the card picker and the gate's chance-box click aimed at the unscrolled position. On the merged gate the click missed the turn box (`u4a-picker-loaded` timed out), because U3's extra window made the tiling window manager narrow the windows. This also closes U4a's open issue about the picker sitting off its box |
| e14d5bd | **Estimate block shows the engine's choice.** `present_estimate` reads eng's detail keys (`gpu_device`, `gpu_resident`, `gpu {fraction, device_bytes, memory_available}`). A resident CUDA device shows "90% of the river boards, 180.0 MB of 11.00 GB free" instead of U3's "no GPU" (U3 read only `gpu_max_buffer`, which is 0 on CUDA). A new **backend** row says what runs: "hybrid (CPU + Apple M4 Pro)", or "cpu" when there is no GPU, the arena exceeds it, or the automatic rule picks cpu (the reason is in the notes). Test: `app_tree_estimate_view`. **Slint timer race.** `App::document_closed` destroys a closed document from the event loop's queue (`slint::invoke_from_event_loop`), not a 0 ms timer, as U3 suggested; with U3's `~Document` window release this covers U4b's report too. **Range library.** New `App::reload_library()`, called after Tab 1's Save Range, so File ▸ Load Range lists the new file (U3's open issue). `Document::load_range` (the S1 clipboard placeholder) is gone. **S1 view leftovers.** The grid / heat / summary / combo / node-info / action-rows properties and callbacks that U4b's `BrowserViews` replaced are removed from `DocumentWindow` and `BrowserTab`, with the Document code that still filled them every snapshot (U4b's open issue) |
| aeaa951 | **End-to-end scenario** (`iSolver --e2e DIR`, `apps/isolver/gate_e2e.cpp`), below. **NODE EV in every view.** The scenario found that the NODE panel had no EV in the Strategy view of a live solve: the live engine fills `seat_ev` only when `kValues` is asked for, and `BrowserModel::fields_for` asked for it only in the value views (loaded solutions always had it, so U4b did not see it). `fields_for` now includes `kValues` in every mode; stale values are allowed, so no value pass is forced. Two browser-model tests used the EV view as "the view that needs a new query"; they now use the Equity view |
| dc62c08 | **Review: nothing calls into a destroyed Document** (below) |
| 25a344d | The gate's default time limit is 300 s (was 150 s) and CI's `timeout` for it 420 s (was 240 s): the merged gate runs about 45 s on the M4 Pro |

Checked and found clean:

* **ODR / duplicate names.** The app-header union (`gpusolver_app_include_check`, `isolver_headers_union.cpp`)
  compiles every `src/app` and `apps/isolver` header in one TU on the merged tree. A scan of the `.cpp` files
  for namespace-scope types found two `struct State`s (gate_nav.cpp, gate_tree.cpp); both are in anonymous
  namespaces.
* **Duplicate command ids.** `isolver_shell_tests::shell_catalog_matches_core` passes; no package added core ids.
* **U4b's views in U4a's frame.** One `BrowserViews` sits under U4a's `NavBar` in `browser_tab.slint`, fed by
  `BrowserModel` through `Document::apply_browser` → `views_.apply_snapshot()`.
* **Tab 1 in browse mode** (U4a's open issue): U3's `TreeTabModel::read_only()` is the Workspace's browse
  mode, and every editing control follows `TreeState.editable`, so an opened `.isol`'s Tab 1 stays read-only.
* **U3's Build / Go to a browsable solve** and **U4a's Navigator-based facade serving U4b's views**: the
  end-to-end scenario below goes from Tab 1's Build through card picking, the views and a reopened `.isol`.

## End-to-end scenario

`iSolver --e2e DIR [--engine ID]` writes a small flop spot to `DIR/docs/e2e_flop.ispot` and drives it with
the real `hu_postflop` engine through the window's input path, as the gate does: pointer clicks at measured
positions, number keys and menu shortcuts. The spot is QsJh2h (two-tone, so a diamond turn is solved as the
club), BB `AA,KK,QQ,JJ,TT,AQs,AJs,KQs,KJs,QJs,JTs,AKo,AQo` vs BTN
`AA,KK,QQ,TT,99,AKs,AQs,KQs,QJs,JTs,T9s,AKo,AQo,KQo`, pot 55, stacks 975, S3's sizes (flop 33, turn and river 75 / 3x),
target 0.1% pot. It takes about 11 s on the M4 Pro. Screenshots, its own config and library folders, and
`e2e_result.json` go to DIR.

| Step | Checks (macOS run) |
|---|---|
| `e2e-estimate` | Tab 1's Tree block: "294.3 MB, fits"; decisions F/T/R 4 / 30 / 146; boards 1 / 36 / 1,429; GPU buffer OK; backend "hybrid (CPU + Apple M4 Pro)" |
| `e2e-build`, `e2e-go` | Build Tree clicked → Ready; Go clicked → finished after 449 iterations, 0.093% pot (accuracy reached). If the target were not reached in about 15 s, the scenario clicks Stop |
| `e2e-root-strategy`, `e2e-root-values` | ⌘2 → Browser at the root: 169 cells, 13 in range, 2 actions, frequencies 0.101 / 0.899; root EV OOP 30.6864, IP 24.3136 (sum 55) |
| `e2e-actions`, `e2e-picker` | number keys Check, Check → X/X; click on the turn box → picker; click on 7d (marked isomorphic) → X/X/D7d, solved as X/X/D7c |
| `e2e-iso-compare` | X/X/D7d and X/X/D7c: range frequencies and seat EVs agree (max diff 1e-6) |
| `e2e-ev-view`, `e2e-equity-view` | ⌥⌘3 and ⌥⌘4: heat maps with 9 stops and a value in each of the 13 in-range cells |
| `e2e-combo`, `e2e-node-values` | click on AA → combo detail 'AA', 6 combos; NODE: both seats with combos, EV, equity, EQR |
| `e2e-save`, `e2e-reopen` | ⌥⌘S → sheet (Standard) → Save… → e2e_flop.isol (9.1 MB); ⌘O → browse-mode window, root EV equal to the live one (max diff 1e-6) |

**Root EV against bench/solve** on the same spot, `--targets 0.1`:

| Run | Iterations | Exploitability | EV OOP | EV IP |
|---|---|---|---|---|
| GUI, macOS, hybrid (Metal) | 449 | 0.093% pot | 30.6864 | 24.3136 |
| `bench/solve --backend hybrid`, macOS | 439 | 0.09995% | 30.686481 | 24.313519 |
| `bench/solve --backend cpu`, macOS | 389 | 0.09935% | 30.686351 | 24.313651 |
| GUI, Linux arm64 (Docker), cpu (no GPU) | 392 | 0.098% | 30.6863 | 24.3137 |
| `bench/solve --backend cpu`, Linux arm64 | 389 | 0.09935% | 30.686351 | 24.313651 |

All agree within 2e-4 chips (4e-4 % of the pot). The arena is the same, 294.3 MB, in the estimate and in
bench/solve's `mem_bytes`. `isolver info` on the saved file reports the same EVs.

```sh
bench/solve --board QsJh2h --pot 55 --stack 975 --flop-bet 33% --flop-raise "" --turn-bet 75% \
  --turn-raise 3x --river-bet 75% --river-raise 3x --oop-range "AA,KK,QQ,JJ,TT,AQs,AJs,KQs,KJs,QJs,JTs,AKo,AQo" \
  --ip-range "AA,KK,QQ,TT,99,AKs,AQs,KQs,QJs,JTs,T9s,AKo,AQo,KQo" --backend cpu --targets 0.1
```

Screenshots of both runs (macOS `e2e/`, Linux `linux/shots/`) are in the session's scratchpad
(`s2/integration/`); they are not committed.

## Review: races and lifetimes

* **Fixed (dc62c08): a destroyed Document's window.** U3's crash fix releases a closed Document's window from
  the event loop's queue, one turn after the Document. In between, a `changed` handler (the window's
  `text-focused`) or a late event could call into the freed Document or its controllers. `~Document` now
  points the window's own callbacks at nothing before posting the release. `NavController` and
  `SolutionFilesController` unbind their `BrowserNav` callbacks in new destructors. `TreeTabController`
  already checks a liveness flag, and `~BrowserViews` already unbinds the bridge.
* **Fixed (e14d5bd): document destruction inside a timer pass** (see above).
* **Looked at, no change:**
  * `EstimateWorker`: the posted result checks a shared `alive` / `latest` before touching the worker, and
    the destructor joins the query thread. A big tree's estimate blocks a closing window for its duration.
  * The browser views' starting-range cache holds a `weak_ptr` (U4b's review fix).
  * `SolutionFilesController::accept` goes through the S1 save path, whose dialog answer checks the
    Document's liveness.
  * On CUDA builds the estimate reads the device's free memory from Tab 1's worker thread without the
    ledger's setup gate. It only reads; at Build the gate decides.
  * `App::document_closed`'s posted clear runs after `quit_event_loop` only if the loop still turns;
    otherwise `~App` clears `closing_`.

## Verification

| Where | Result |
|---|---|
| macOS arm64, default preset (`cmake --preset macos -G Ninja`, build, `ctest --preset macos`) | 22/22 pass, 1 skipped (`gpusolver_schema_validate`, no python jsonschema); no compiler warnings |
| macOS arm64, `build/gui` (GUI on) | builds without compiler warnings; ctest 25/25 pass, 1 skipped |
| macOS gate (`--engine hu_postflop_stub --gate DIR`) | 96 PASS, 0 FAIL, 44 s, exit 0. In 9 runs during the integration, the S1 `tooltip` check (a pixel diff under the hovered Go button) failed once |
| macOS smoke | SMOKE PASS |
| macOS e2e (`--e2e DIR`) | 0 failures, 10.7 s |
| Linux arm64, Docker `gpusolver-gui:24.04` (clang 18, worktree read-only, GUI on) | build OK; ctest 25/25 pass, 1 skipped; `xvfb-run` smoke PASS; gate 94 PASS, 0 FAIL in 2 of 2 runs, 37-39 s (the macOS-only native-menu checks do not run there); e2e 0 failures (cpu backend, no GPU) |
| Linux x86-64 box (Zen 5, RTX 5070, clang 18, CUDA 13; `~/gpusolver/s2-int`, `nice -n 10`, `-j4`, `GPUSOLVER_PFS_REF_DIR` set) | CUDA on (`-DGPUSOLVER_ENABLE_CUDA=ON -DCMAKE_CUDA_ARCHITECTURES=120`): build OK, ctest 23/23 pass, 1 skipped (schema validator); `gpusolver_cuda_tests` 33/33 on the device, including the eng package's `cuda_hybrid_half_syncs` (17.28 MB of 34.57 MB per half sync) and `cuda_hybrid_device_memory_is_shared` (100% + 23.8% of 27.95 MB). `CUDA_VISIBLE_DEVICES=""`: `gpusolver_tests` 231/231. CUDA off: build OK, ctest 22/22 pass, 1 skipped. No compiler warnings |
| CUDA estimate on the box (`isolver check --json`, CUDA build) | e2e spot: resident device "NVIDIA GeForce RTX 5070", fraction 0.900, 1,286 boards, 298.5 MB of 11.41 GB free, no warnings; S3_QsJh2d: 0.900, 2.89 GB of 11.41 GB, no warnings (the details `present_estimate` turns into the `GPU memory` and `backend` rows) |
| No iSolver process left after any run; `~/Documents/iSolver` was not created | yes |

The Linux runs above are on 25a344d's tree (the last code change); a first Docker run on dc62c08's tree gave
the same results (gate 94 PASS in 3 of 3 runs). Linux gate time: 37-39 s in Docker on the M4 Pro.

## Box GUI run

The first GUI runs on the Linux x86-64 box (CUDA build, `xvfb-run -a -s "-screen 0 1600x1000x24"`, over ssh)
failed twice, 3 of 3 runs each, while macOS and Docker arm64 passed. Both were faults of the tests, not of
the app; the fixes are in the gate and the e2e scenario (5a27d2c, 21afbed).

* **Gate `u3-sizes`: the click missed the field.** The box's default sans font is Noto Sans (a desktop
  install); Docker has only DejaVu Sans. Noto's taller lines push Tab 1's bet-size rows down, and in the
  1280 x 840 window the flop OOP bet field's centre was at y 821: below the spot editor's scroll area, under
  the status bar. The click focused nothing, so neither '33, 75' nor ', zz' reached a field (the step's
  message printed its expected values, not the real ones, which hid this; `u3-tab`'s "on screen" check only
  compares with the window size). **Fix:** `TreeTab.probe` 66-69 is the spot editor's visible area; before
  typing, the gate turns the wheel over the editor if the field is outside it (on the box it scrolls about
  37 px; on macOS it does not scroll). The record now shows the actual OOP / IP values and field text.
* **e2e: Build was clicked before the window existed.** Slint 1.19 on Linux holds the first windows back
  until the XDG desktop portal answers its appearance query, or for 500 ms if it does not answer. Over ssh,
  the box has a user session bus but no working portal (`busctl --user call org.freedesktop.portal.Desktop
  … ReadOne` times out). Docker has no session bus, so the query fails at once. strace showed the UI thread
  idle until libGL loaded about 500 ms after the event loop started. The fast box finished Tab 1's estimate
  at the scenario's third tick (300 ms), before the window existed. `e2e-estimate` then clicked Build on the
  pre-show layout (960 x 640, the minimum size, where `take_snapshot` failed). The window then appeared at
  1280 x 840 and the click had no effect, so `e2e-build` waited for Ready until it timed out. With
  `DBUS_SESSION_BUS_ADDRESS` pointed at nothing, the old binary passed. The cpu backend hung the same way
  because the hang was not in the solver. **Fix:** a first step, `e2e-window`, waits for the spot window's
  first frame (a rendering notifier; up to 9 s, then it continues with a note; renderers without a notifier
  are not waited for). The gate's first step waits for the stub solve, which outlasts the 500 ms.

Results on 21afbed:

| Where | Result |
|---|---|
| Box, `build-gui` (CUDA on) | builds, no compiler warnings; ctest 26/26 pass, 1 skipped (schema validator) |
| Box smoke / gate / e2e | smoke PASS; gate 94 PASS, 0 FAIL in 3 of 3 runs (37.6 s each); e2e 0 failures in 3 of 3 runs (9.1-9.5 s; hybrid, 385 / 393 / 400 iterations, root EV OOP 30.6863-30.6864); first frame after about 660 ms |
| Box e2e, `CUDA_VISIBLE_DEVICES=""` | 0 failures, 13.0 s; backend cpu, 390 iterations, 0.099% pot, root EV OOP 30.6863, IP 24.3137 |
| macOS | `ctest --preset macos` 22/22, 1 skipped; `build/gui` ctest 25/25, 1 skipped; smoke PASS; gate 96 PASS, 0 FAIL, 45.6 s; e2e 0 failures, 10.9 s (first frame after about 320 ms) |
| Docker arm64 (`gpusolver-gui:24.04`, GUI on) | builds, no compiler warnings; ctest 25/25, 1 skipped; smoke PASS; gate 94 PASS, 0 FAIL in 2 of 2 runs (38 s); e2e 0 failures in 2 of 2 runs (17-19 s; cpu, 392 / 391 iterations, root EV OOP 30.6863); first frame after about 165 ms |
| No iSolver process left (box, macOS) | yes |

## Open issues

* **Box timing not measured.** The eng package's S3 best-response timing before / after the per-half syncs
  is a GPU benchmark; it was not run (benchmarks wait for the user's OK). The box was back on Linux for this
  integration (its SSH host key matched again), after being unreachable for the U3 and eng packages.
* **Automatic backend unreachable from the GUI and isolver.** Both always send `"backend"`, so eng's
  automatic cpu choice never applies. An "Automatic" choice (Settings ▸ Solver, Solver ▸ Backend and Tab 1's
  Backend combo, omitting the key) is a UX decision for gui.md.
* **NODE equity in the Strategy view.** The live engine computes `seat_equity` only when `kEquity` is asked
  for, so the NODE panel's Eq and EQR show "–" in the Strategy view of a live solve and appear in the Equity
  view. Equity at a flop node is expensive for the live engine, so `fields_for` does not ask for it in every
  mode. gui.md §2.5 should say which NODE columns need which view, or the engine could cache range equity.
* **`ViewsBridge.loading`** is still set (immediate rule) but no longer drawn; remove it or bind it to
  `BrowserNav.dim` in the next wave.
* **The e2e scenario is not in CI.** It runs in about 11 s on the M4 Pro and does not depend on reaching the
  target (it clicks Stop after about 15 s). Adding it to the gui job's Linux step (`xvfb-run … isolver-gui --e2e
  "$RUNNER_TEMP/e2e"`) would cover the real engine in the GUI. It needs a CI run to see the time on a
  runner.
* **Slint 1.19.1 timer bug.** `TimerList::activate_expired` runs a timer that an earlier callback of the same
  pass removed. It is worked around twice (window release in `~Document`, document destruction from the
  event queue). Worth an upstream report with a reduced repro. The window's own LogPane still has its 30 ms
  scroll timer (U4b dropped it from the dock's LogPane).
* **Linker note.** macOS `ld` prints "ignoring duplicate libraries" for some executables (static libraries
  listed twice through the target graph). It is a linker note, not a compiler warning; not investigated.
* Package issues carried over unchanged:
  * U3: no time-to-target line (`est_ms_per_iteration` is 0); the bad-token underline covers the whole
    field; the ⇧⌘N template window and §2.4's v0.2 parts; the bundled examples' `bb 2` with 975 stacks
    named "100bb".
  * U4a: D9's ⌃ option for vertical browsing; the Full / No rivers save modes (v0.2 / v0.3); the reach of an
    isomorphic display combo differs from the solved instance by about 6e-4 on the flop (E7a / I1
    comparisons should allow for it).
  * U4b: `GridAppearance` should carry its own heat palette, and `BrowserModel` should expose the starting
    ranges; the Settings window needs a heat-palette control; "Both" grid player (v0.2); folded-hands
    outlines are not checked with the real engine.
  * eng: Linux threads cannot raise their priority again (the GUI's performance readout should show the
    effective class); CUDA automatic-backend thresholds and the narrow-range rule need box measurements.
* No new third-party dependency.

## Doc changes needed elsewhere

For the docs package (I did not edit these files). The four packages' own lists stand
(gui_s2_u3.md §4, gui_s2_u4a.md "Needed edits", gui_s2_u4b.md "Edits needed", eng_followups.md); in addition:

* **README.md:** GUI status: S2 merged (Tab 1, navigation, browse mode, views). `iSolver --e2e DIR` in the
  GUI section. CI paragraph: the gate's limits (300 s default, 420 s timeout).
* **gui.md:**
  * §2.3 Tree block: the `backend` row and, on CUDA, the `GPU memory` row.
  * §2.5 NODE: EV is shown in every view; equity and EQR in the Equity / EQR views on a live solve (open
    issue above).
  * §6.2: S2's U3, U4a and U4b done.
* **gui_contracts.md:**
  * `BrowserModel::fields_for` always includes `kValues`.
  * `LineView.shift` (out) and `NavBar.line-x` = box 0's origin with the scroll applied.
  * `App::reload_library()`.
  * `DocumentWindow` / `BrowserTab` no longer carry the S1 view properties (`grid-*`, `heat-*`, `actions`,
    `mix-bands`, `chip-*`, `combo-*`, `node-info`, `view-mode`, `pinned-cell`, `action-rows`,
    `show-node-panel`, `show-combo-detail`, and the cell / filter / combo callbacks); the views' contract is
    `ViewsBridge`.
  * A closed Document's window is released from the event loop's queue; `App::document_closed` destroys
    documents from the queue, not a timer.
* **gui_s1_integration.md:** the gate's default limit (150 → 300 s).
* **PLAN.md:** S2 integrated; the CUDA follow-ups pass on the box (the S3 best-response timing is still open).
