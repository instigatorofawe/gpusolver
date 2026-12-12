# v0.2 engine wave B: integration (results, 2026-12-07)

Branch `v02/integrate-b` from main 41186a3. It merges the three reviewed and fixed packages of wave B:

| Package | Branch (head) | Results | What |
|---|---|---|---|
| E7c | `v02/e7c` (154a0e3) | [v02_e7c.md](v02_e7c.md) | hybrid continuation of Full saves, `Solution::save` (Save As), typed build errors through `Progress::error`, queries answered before the check |
| E8 | `v02/e8` (52e0914) | [v02_e8.md](v02_e8.md) | `TreeEdit` ops, `describe_tree`, canonical edits in `spot_key` (note excluded), stored-tree load and validation, sparse edit builder |
| E2b | `v02/e2b` (3d2413b) | [v02_e2b.md](v02_e2b.md) | `kMatchups` real frequency, EQR fields (empty when stale), automatic in-run value refresh |

All three branched from main 41186a3. E10 (node locking, `v02/e10`, from `v02/e7c`) is in progress elsewhere and is
not part of this branch. Merged to main 2026-12-06 (e0c64879).

*Later (2026-12-07):* E10 was integrated on top of this wave in `v02/integrate-e10`; see
[v02_e10_integration.md](v02_e10_integration.md) (conflicts, E10 × E7c / E8 / E2b tests, results, combined open
issues).

## 1. What the packages delivered (short)

* **E7c** (closes v02_e7b.md open issues 1–3 and v02_wave_a.md open issues 3–6):
  `HybridSolver::state_arena()` / `set_iterations()`, so `HuBackend` restores a Full save into cpu **or** hybrid
  (bitwise on the same backend and board split, close across backends); `Solution::save(file, mode)` for opened
  files (Standard; Full by copying the `state` header object and `state/<street>` sections, with a "changed on
  disk" guard) and live views (`JobCore::save(..., generation)`, `kStale` after a rebuild); `build_from_file`
  is an ordinary Build (`BuildRequest::prepare` reads the header on the worker; every refusal is `kFailed` with a
  typed `Progress::error`); typed build codes (`kOutOfMemory`, `kInvalidArgument`, `kNotFound`, `kInternal`,
  file codes); warm-up on the first batch of every build; `run_batch` drains queries between `iterate()` and the
  check; `isolver solve --continue` no longer forces cpu. Contract: gui_contracts.md §4.10.
* **E8**: `TreeEdit` (`add_size`, `remove_action`, `replace_sizes`, `raise_cap`) in `TreeConfig`, applied by a
  sparse edit builder (only when `edits` is non-empty; the empty list takes the untouched builder bit for bit)
  with subtree replay; `check_spot` validates edits (`/tree/edits/<i>[/<field>]` diagnostics) and keeps them
  canonical in `normalized_json` and `spot_key` v1 / v2 (`note` trimmed and excluded); `describe_tree` (core and
  `gs::api`); `ActionTree::from_stored` with full structural validation, used by `solution_open` /
  `probe_solution`, and `Solution::outline` reuses the loaded tree; `Capabilities.tree_editing = true`
  (`engines.json` fixture regenerated: only that field changed); the Pio exporter warns on edits. Contract:
  gui_contracts.md §4.11.
* **E2b**: `kMatchups` from the display reach (live, opened, `Navigator` fallback, stub) and `action_freq_real`;
  `eqr` / `seat_eqr` only when `kValues | kEquity`, values fresh and `pot > 0` (empty when stale);
  `ValueRefreshOptions`, `Job::set_value_refresh`, `Progress::auto_value_pass*` counters, and the scheduler
  (`src/session/value_refresh.hpp`: interval / iteration triggers, `max_time_share` budget without banked credit,
  query-starvation escape, near-check guard, in-run value passes counted in `elapsed_s` / `max_seconds`).
  Contract: gui_contracts.md §4.12.

## 2. Commits

| Commit | What |
|---|---|
| e0ce415 | Merge v02/e7c (no conflict) |
| 5bf236c | Merge v02/e8 (1 conflict, §3) |
| a2e81df | Merge v02/e2b (4 conflicts, §3) |
| b2cd1d7 | JobCore: account a query's value pass in the batch drain (E7c × E2b, §4.1) |
| c4c72c7 | tests: `tests/api/test_api_wave_b.cpp` (§5); per-process temp folder in `test_api_e7c.cpp` (§4.3) |
| (last) | docs: this file; gui_contracts.md §4.12 cross-reference (§4.1) |

## 3. Textual conflicts

| File | Merge | Resolution |
|---|---|---|
| `docs/design/gui_contracts.md` | E8 into E7c | both new sections after "4.9 Verification (W1)": §4.10 (E7c) then §4.11 (E8). E8 had already renumbered itself from 4.10 to 4.11 for this order |
| `docs/design/gui_contracts.md` | E2b into E7c+E8 | §4.12 (E2b) after §4.11; E2b had already numbered itself 4.12. Cross-references checked: v02_e7c.md cites §4.10, v02_e8.md §4.11, v02_e2b.md and jobcore.md §4.12; no stale numbers |
| `src/session/job_core.hpp` | E2b | both declarations: E2b's `set_value_refresh`, then E7c's `save(file, mode, generation = 0)` with E7c's comment |
| `src/session/job_core.cpp` | E2b | E2b's `JobCore::set_value_refresh` definition kept, followed by E7c's three-argument `JobCore::save` signature (the body merged by itself) |
| `tests/api/CMakeLists.txt` | E2b | E7c's `test_api_e7c.cpp`, main's `test_canon_api.cpp`, E2b's `test_api_e2b.cpp` (then `test_api_wave_b.cpp`, §5) |

Auto-merged files checked by hand:

* `src/session/job_core.cpp` `run_batch`: the order is iterate → E7c's query drain → the check → E2b's
  automatic value pass (after the post-measure near-check recomputation). E7c's `first_batch_` warm-up and E2b's
  `now_seconds()` clock merged side by side; `do_build` resets both packages' state (`first_batch_`,
  `value_refresh_.reset_run()`, `external_pass_s_`). The drain needed a semantic fix (§4.1).
* `src/gsol/hu_solution.cpp`: E8's `load_stored_tree` / `verify_hands` in the `LoadedSolution` constructor and
  `loaded_outline`; E7c's `LoadedSolution::save` (Full copy, "changed on disk" guard, saving over itself) is
  independent of how the tree was loaded and writes the loaded (stored) tree (checked in §5 (b)).
* `src/api/facade.cpp`: E7c's `prepare` / `Solution::save` / capability refresh, E8's `describe_tree` and
  `loaded_outline`, E2b's `Job::set_value_refresh`. E8's `tree_editing = true` is set in
  `Solution::capabilities()` at query time, so E7c's refresh of the cached capabilities after a save does not
  drop it.
* `include/gpusolver/api/engine.hpp`, `types.hpp`: additive declarations from all three, no overlap.
* `tests/api/test_gsol_e7b.cpp`: E7c's asynchronous refusals and E8's per-process temp folder merged by themselves.

## 4. Semantic checks and fixes

### 4.1 A query's value pass in the batch drain (fixed)

E2b counts a value pass that a query forces (`allow_stale_values = false`) while the job is Running toward
`elapsed_s` and `max_seconds`, keeps it out of `measure_budget`'s base (`external_pass_s_`) and calls
`observe_external_pass` (the automatic refresh's staleness window restarts, its budget is not charged). E2b did
this in the worker loop's drain only. E7c added a second drain inside `run_batch` (between the batch and its
check), and a query that arrives during a batch is now answered there, so after the merge its pass was not
counted: the run went on past `max_seconds` (a fake-clock run with `max_seconds` 6.5 s and a 5 s query pass at
iteration 2 stopped at iteration 7 instead of 2), the refresh window was not reset, and `Progress::values_iteration`
waited for the next publication. E2b's own `api_e2b_job_core_fix_round_fake_clock` (6c) did not catch it
reliably: its query lands in either drain depending on thread timing.

`run_batch` now times its drain like the worker loop does (when `values_iteration` advanced: the drain's wall time
goes to `run_elapsed_s_` and `external_pass_s_`, then `observe_external_pass`), and publishes the new
`values_iteration` with the batch's progress (one board update, as before; the C7 fixtures are unchanged).
Regression test: `api_wave_b_query_pass_in_batch_drain_counts_elapsed` (fails without the fix: iteration 7 vs 2).
gui_contracts.md §4.12's accounting bullet now names this case.

### 4.2 Other interactions checked

* **E8 × E7c continuation.** `HuBackend`'s resume check (`verify_tree_and_hands` against the header's spot)
  accepts edited Full saves because `normalized_json` keeps the canonical edits (E8 open issue, §6 item 6):
  continuing an edited tree on cpu and hybrid is bitwise (§5 (a)).
* **E8 × E7c Save As.** The copy keeps the stored `tree` section byte for byte, the header `spot_key`, the
  edits in the header spot and, for Full, the state; a file whose header spot has no edits but whose stored tree
  is edited (E8's "stored-tree truth" case) keeps its stored tree through Save As (§5 (b)).
* **E2b × E7c.** Automatic passes never change the solver state, also with E7c's drain and a query-forced pass in
  the same run (§5 (c), cpu and hybrid). E7c's side effect (a pass a query forces at iteration i is reported by
  the check at i) holds unchanged. After a continuation the refresh schedule starts fresh (`reset_run` in
  `do_build`) and the first batch (warm-up) never refreshes.
* **E2b × E8.** `kMatchups`, real frequency and EQR on the edited, isomorphic tree of an opened, continued Full
  file satisfy E2b's identities, and equal the never-stopped run's bit for bit (§5 (d)).
* **Fixtures.** E8 intentionally regenerated `tests/fixtures/api/engines.json` (`tree_editing: false → true`);
  nothing else changed, and `dump_fixtures` reproduces the directory byte for byte (§6).

### 4.3 Test hygiene

`test_api_e7c.cpp` wrote to a fixed `$TMPDIR/gpusolver_e7c` folder; E10 (branched from E7c) runs the same tests
in another worktree on the same machine. It now uses a per-process folder removed at exit, like E8's fix for
`test_gsol_e7b.cpp` / `test_store.cpp`. `test_api_wave_a.cpp` still uses fixed `gpusolver_wave_a_*` names (§7).

## 5. Cross-package tests

`tests/api/test_api_wave_b.cpp` (5 tests, about 4 s on the M4 Pro). The spot is E8's two-tone flop QsJh2h
(8c / 8d isomorphic on the turn) with all four edit ops: a pot lead added at the root (`B40`), `B20` removed after
a check, turn bets replaced by pot at `X/X/D*`, `raise_cap 0` after `B40`, and a `note`. Temp files live in a
per-process folder. Not timing-sensitive: batches are fixed-size where order matters, a batch is held until the
query is queued (bounded wait), and the elapsed-time test uses an injected clock.

| Test | Packages | Checks |
|---|---|---|
| `api_wave_b_edited_full_continue_cpu_and_hybrid` (a) | E8 × E7c | for cpu and hybrid: Full save at 5, continued in a new job (other thread count) to 11 = the same job going on = never stopped (`state/<street>` and `strategy/<street>` bytes, `summary/root`); Ready at 5, "Restored the solver state at iteration 5 (cpu\|hybrid)"; the continued solution answers the edited shape (root `X, B20, B40`; `X/B20` not found; `X/X/D8d` → `X/X/D8c` with `B40`; `B40` fold / call); every file carries the same `tree` section, `spot_key` = `check_spot`'s, 4 edits in the header spot, the parent id; a hybrid save of the edited tree continues on cpu |
| `api_wave_b_save_as_edited_keeps_tree_and_key` (b) | E7c × E8 | edits change `spot_key`, the note does not; Full (default and browse-only opens: Standard and Full Save As) and Standard sources: the copy's `tree` section, `spot_key`, edits, strategies and parent id; Full copies' state; each copy reopens with the edited shape; a Full copy continued 6 → 10 = the original continued; the stored-tree file (spot without edits) keeps its edited tree and its own key through Save As |
| `api_wave_b_auto_refresh_edited_bitwise_queries_before_check` (c) | E2b × E7c × E8 | `JobCore` with the real HU backend behind a recording wrapper, fixed batches of 1, a check every batch, for cpu and hybrid: refresh after every batch (`min_interval_s` 0, `min_iteration_fraction` 1e-4, `max_time_share` 1) and one query (edited isomorphic turn node, `allow_stale_values = false`) posted while batch 4 runs, against a quiet run without refresh: Full-save state and strategies bitwise equal; automatic passes ran (cpu 10, hybrid 9 on Metal); the query was answered after batch 4's iterations and before its check; its answer is the edited node with fresh values at iteration 4, EQR and matchups filled |
| `api_wave_b_query_pass_in_batch_drain_counts_elapsed` | E2b × E7c | §4.1's regression test (fake backend and clock): the query's 5 s pass in batch 2's drain ends the run at iteration 2 with `elapsed_s` 7.0 and "max seconds" |
| `api_wave_b_real_freq_eqr_opened_continued_edited` (d) | E2b × E8 × E7c | Full save at 5, continued to 12, opened (default and browse-only) next to the never-stopped run's file: at 8 nodes (root, `X`, `B40`, the turn chance node, both isomorphic turn cards, a turn facing-bet node, a river node) values are fresh, `matchups` and `eqr` are 2 × 1326, `Σ seat_equity × seat_eqr = 1`; at decisions `action_freq_real` equals the UI's `reach × matchups × strategy` recomputation (1e-5), sums to 1 and recombines `action_ev_avg` into the actor's `seat_ev`; the continued file, its browse-only open and the never-stopped file answer `matchups`, `action_freq_real`, `eqr`, `seat_eqr`, `seat_ev` exactly alike |

## 6. Verification

All runs on the final code (c4c72c7; only docs follow). One run per configuration; the e2e run was repeated
once because of the flake below.

### 6.1 macOS (M4 Pro, shared; `-j6`; `xcrun metal` worked without the toolchain override)

| Run | Result |
|---|---|
| `cmake --preset macos -G Ninja -B build/intb && cmake --build build/intb -j6` | builds; no new warnings (only the pre-existing `ld: ignoring duplicate libraries` on `gpusolver_tests`) |
| `ctest --test-dir build/intb` | 24 / 24 pass (`gpusolver_schema_validate` skipped: no jsonschema in the system Python); also 24 / 24 on the merge alone before the fix and tests |
| `build/intb/tests/gpusolver_tests` | 365 / 365 (Metal and hybrid tests included; `api_e7c` 7, `api_e8` 8, `tree_edits` 16, `api_e2b` 8, `api_wave_b` 5) |
| `tools/schemas/validate.py`, `check_index.py` in a venv with jsonschema 4.26 | schema checks: ok; index schema: ok (E8's `gs.spot.v1.json` change included) |
| `dump_fixtures`, `dump_fixtures --composed` | identical to `tests/fixtures/api` (which holds E8's intentional `engines.json` change, `tree_editing: true`; nothing else changed) |
| `api_wave_b_*` | 5 / 5, about 4 s; Metal hybrid: 9 automatic passes in (c) |
| `api_wave_b_query_pass_in_batch_drain_counts_elapsed` with the §4.1 fix reverted | fails (iteration 7 vs 2), as intended |
| GUI: `cmake --preset macos -G Ninja -B build/intb-gui -DGPUSOLVER_BUILD_GUI=ON`, build `-j6` | builds; warnings only the pre-existing `ld: ignoring duplicate libraries` (`-lSystem` on `isolver-components` / `iSolver`, the library list on `gpusolver_tests`) |
| `ctest --test-dir build/intb-gui -R "gpusolver_app\|isolver"` | 15 / 15 |
| `iSolver --engine hu_postflop_stub --gate DIR --auto-quit 120` | exit 0, 96 PASS, 0 failures |
| `iSolver --e2e DIR` | first run: exit 1, 13 PASS, 1 FAIL (`e2e-combo`: the click on AA showed the combo detail of `86s`, a cell not in the actor's range); second run: exit 0, 14 PASS. Go finished after 439 iterations at 0.100% pot on hybrid both times. Wave B changes no file under `apps/` or `src/app`; the wrong title is the shape of a hover over another cell (the desktop is shared, the real pointer can sit over the window), so this is recorded as a GUI-test flake (§7 item 12), not a wave B failure |

The GUI runs used scratch folders; no iSolver process was left and `~/Documents/iSolver` was not created.

### 6.2 Linux arm64 (Docker `gpusolver-dev:24.04`)

Worktree mounted read-only, container-local build (`/tmp/b`), clang 18, Release, Unix Makefiles (the image has no
Ninja), `-j4`, container removed after the run (`--rm`).

| Run | Result |
|---|---|
| configure and build | ok; no compiler or linker warnings |
| `ctest` | 24 / 24 pass, `gpusolver_schema_validate` skipped |
| `gpusolver_tests` | 339 / 339 (no Metal tests; the hybrid cases run on cpu and say so) |
| `api_wave_b_*` | 5 / 5 |
| `dump_fixtures` | identical to `tests/fixtures/api` |

### 6.3 Linux box (RTX 5070, CUDA 13, Zen 5)

`git archive HEAD` into `~/gpusolver/intb/src`; `cmake --preset linux-clang-cuda -B build -G Ninja
-DCMAKE_CUDA_ARCHITECTURES=120 -DCMAKE_CUDA_COMPILER=/usr/local/cuda/bin/nvcc`, `-j16`. The GPU had no compute
process before the run.

| Run | Result |
|---|---|
| configure and build | ok; no warnings |
| `ctest` | 25 / 25 pass (`gpusolver_cuda_tests` included), `gpusolver_schema_validate` skipped |
| `gpusolver_tests` | 343 / 343 |
| `gpusolver_cuda_tests` | 37 / 37 (`cuda_hybrid_continuation_is_bitwise`, `cuda_hybrid_continuation_across_backends` included) |
| `api_wave_b_*` | 5 / 5 with CUDA hybrid (the edited tree continues bitwise on CUDA hybrid; 9 automatic passes in (c), state bitwise equal) |
| `api_e7c` / `api_e8` / `api_e2b` / `tree_edits` | 7 / 7, 8 / 8, 8 / 8, 16 / 16; `api_e7c_continue_hybrid_bitwise` at 11: hybrid 22.763978%, hybrid then cpu 22.767185%, cpu then hybrid 22.663202% pot (as E7c measured) |
| `dump_fixtures` | identical to `tests/fixtures/api` |

Not run: the CUDA compile-only CI job (all five architectures) and the Linux GUI job (no GUI file changed).

## 7. Open issues (combined)

From the three results files (numbers are theirs), deduplicated, plus the integration's own (*new*):

1. **Query latency not measured** (E7c 1): the batch drain removes the check from a query's wait; on S4 cpu one
   iteration is 315–340 ms against the 0.4 s limit (gui_s3b.md). Re-measure in the next S3b / perf run, with
   automatic refresh on (an automatic pass still follows the check, and a query arriving during it waits for it;
   E2b defers refresh while a query is pending only when it is already queued).
2. **CUDA board split and bitwise continuations** (E7c 2): the split depends on the device memory budget (free
   memory at construction); record the effective `gpu_fraction` in the provenance and request it on continue if
   exact reproducibility on a busy GPU matters.
3. **Full saves and Full Save As held in memory** (E7c 3, E7b 4): a streaming writer / f16 state, unscheduled.
4. **`_resume_file`** (E7c 5): internal engine-option channel; a typed `BuildRequest` field if another engine
   continues files.
5. **Pio `#RemovedLines` / `#ExtraLines`** (E8 m6): still warnings at `/tree/edits` on import and export; mapping
   sketch in v02_e8.md §5, needs pinned Pio samples.
6. **Continuing a file whose stored tree differs from its header spot** (E8): `HuBackend`'s resume compiles the
   header spot and verifies the stored tree against it, so such a file (only crafted ones today; every
   engine-written file keeps its edits in the spot) opens and saves but cannot continue (`kFormat`). Switching
   the resume to `load_stored_tree` + `verify_hands` would accept it.
7. **`describe_tree` latency** (E8): ~0.2 s on ~490k-node flop trees; U9 calls it off the UI thread with debounce
   and epochs.
8. **U15 wiring** (E2b 1): `Job::set_value_refresh` from Settings ▸ Auto-refresh while a value view is visible;
   "–" plus Refresh when `eqr` / `seat_eqr` are empty; re-query on `Progress::values_iteration`.
9. **`gpusolver_schema_validate` skipped locally** (E8; every run here): no `jsonschema` in the system Python or
   the Docker image; CI runs it. E8's schema change (`raise_cap.cap` maximum 1000) is checked there.
10. *new*: `test_api_wave_a.cpp` uses fixed temp names (`gpusolver_wave_a_*`); move it to a per-process folder
    like the others (§4.3).
11. Still open from wave A (v02_wave_a.md §5, not touched by wave B): 1 `summary/categories`, 2 Store and
    `spot_key` v2, 7 (= 3 here), 8 browse-only accounted memory, 10 Store search scale, 11 native runout query,
    12 `compose_v02.cpp`, 13 `spot_outline` cache, 14 `kOutlineMaxNodes`, 15 category definitions, 18
    `unsupported_list.json`, 19 a test comment. Closed by wave B: 3, 4, 5, 6 (E7c), 16, 17 (E8: canonical
    `tree.edits`, `tree_editing` true).
12. *new*: the e2e self-check's `e2e-combo` failed once on the shared Mac (§6.1: the combo detail showed a cell
    other than the clicked AA, as a hover would) and passed on the re-run. If it recurs, make the check
    independent of the real pointer (e.g. compare the pinned combo, not the title, or move the pointer away).

## 8. Document changes needed elsewhere

Collected from the three results files and this integration; not made here (README.md, PLAN.md and gui.md are
not this branch's to edit; gui_contracts.md got only the §4.12 cross-reference, §4.1).

* **README.md**: status (wave B: hybrid continuation, Save As, typed build errors, queries before the check;
  tree edits and `describe_tree`; real frequency, EQR, automatic value refresh); CLI line
  `isolver solve --continue full.isol -o out.isol` "(runs on cpu)" → "(same backend options as a fresh solve)".
* **docs/PLAN.md**: E7c, E8, E2b done (wave B integrated); the open issues of §7.
* **gui.md**: §4 / §6.3 E7c, E8, E2b done; the v0.2 acceptance "continue solving after reopening" is met on
  hybrid too; U9 unblocked by E8 + E9, U15 by E2b; §3.3 / Appendix B: `ValueRefreshOptions`,
  `Job::set_value_refresh`, the `Progress` counters, `Solution::save`, `describe_tree` (additive C1).
* **gui_contracts.md §4 status pass**: §4.1 table rows (`build_from_file` on the requested backend; a
  `Solution::save` row; `tree.edits` / `describe_tree` implemented, `tree_editing` true; `kMatchups`, EQR,
  value refresh implemented); §4.5's "E7b behaviour (until E7c)" bullet superseded by §4.10; §4.7 drop "Until E8"
  and point to §4.11; the §4 heading's status line (wave B status pass).
* **jobcore.md**: the loop's second drain (after the batch, before the check; already in `job_core.hpp`'s
  header comment) in §2 and §3, and that its query passes count like the first drain's (§4.1); warm-up on the
  first batch of a build; typed build codes and `BuildRequest::prepare`; `JobCore::save(..., generation)`.
  (E2b's elapsed-time notes are already in.)
* **gsol_format.md**: `solution_open` / `probe_solution` build the tree from the stored `tree` section
  (`ActionTree::from_stored`, full validation); Save As (`Solution::save`) copies the `state` object and
  `state/<street>` sections raw for Full, with `parent_solution_id`.
* **spot_adapter.md**: `tree.edits` compilation, canonical emission in `normalized_json`, `note` excluded from
  `spot_key`, `po.cap_allin` for `raise_cap` edits (NL cap 0 turns opening bets into all-in).
* **schemas/diagnostics.md**: `/tree/edits/<i>` and `/tree/edits/<i>/<field>` pointers from `check_spot`
  (prefixed `/spot` for `gs.spotdoc/1`), the `/tree/edits` Pio export warning.
* **nodeview.md** §4–§5: `kMatchups` from the display reach on every backend; EQR gated on fresh values,
  `kValues | kEquity` and `pot > 0`.
* **multiplatform.md** (~line 548): continuations run on the requested backend, not cpu.
* **v02_wave_a.md / v02_e7b.md**: their open issues closed by E7c / E8 (§7 item 11), for PLAN.md's follow-up
  list. **gui_s3b.md** (branch `s3/b`): Failures item 2's engine fix is E7c's drain.
