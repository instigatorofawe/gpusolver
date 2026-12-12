# v0.2 E10 integration: node locking onto wave B (results, 2026-12-07)

Branch `v02/integrate-e10` from main e0c6487 (v0.2 wave B: E7c, E8, E2b; [v02_wave_b.md](v02_wave_b.md)). It merges
`v02/e10` (head eac6789, [v02_e10.md](v02_e10.md)), which was built from `v02/e7c` (154a0e3, the merge base) before
E8 and E2b, implemented, reviewed and fixed. Merged to main 2026-12-06 (61a53cce).

## 1. Commits

| Commit | What |
|---|---|
| 250f788 | Merge v02/e10 (2 textual conflicts, §2); contract section renumbered §4.11 → §4.13; `engines.json` regenerated |
| a89ad77 | tests: `tests/api/test_api_e10_integration.cpp` (§4); per-process temp folder in `test_api_e10.cpp` |
| 70696d3 | docs: this file; gui_contracts.md §4.13 test row and the known limitation of §3.7; a pointer in v02_wave_b.md |
| 28f3446 | fix (issue 11): check below-node suit-swap invariance of lock rows and combo masks; refuse under both `"reject"` and `"apply_to_class"`; test `api_e10_int_lock_above_isomorphic_deal_conflicts` |
| c09c7c9 | fix (issue 13): `LockError` / `LockResult::errors` reporting all failing locks in order with JSON pointers; tests `api_e10_check_locks_reports_all_failing_locks`, `api_e10_int_locks_resolve_on_edited_tree` |
| e2761be | fix (issue 14): `JobCore` seeds `last_metric_` from `target_seat` gain after stop or lock change (and on `target_seat` switch); test `api_job_core_target_seat_seeds_last_metric` |
| 837a299 | hygiene: shared `tests/temp_dir.hpp` (`ScopedTempDir`); per-process unique temp folders with cleanup in `test_api_wave_a.cpp`, `test_api_v02.cpp`, `test_api_facade.cpp`, `test_api_e9.cpp`, `test_gsol_e7a.cpp`, `tests/app/temp_dir.hpp`, `test_app_settings.cpp` |
| bfd42bb | docs: update this file and `gui_contracts.md` §4.13 for the fix round |
| (review) | fix (issue 11, review): the symmetry is the lock board's own, on every street (river locks were unchecked), with a 0.05 tolerance (a node locked to its own strategy was refused); test `api_e10_int_lock_symmetry_on_every_street` (§3.7) |

## 2. Textual conflicts and renumbering

| File | Resolution |
|---|---|
| `docs/design/gui_contracts.md` | E10 had added its contract as "§4.11 E10 additions: node locking" after §4.10 (E7c), where main has E8's §4.11 and E2b's §4.12. Both kept: §4.11 (E8), §4.12 (E2b), then E10's section renumbered **§4.13**. Every E10 reference to §4.11 now reads §4.13: `v02_e10.md` (intro, §9 finding 3), `engine.hpp`, `poker.hpp`, `types.hpp` (2), `facade.cpp`, `lock_adjust.cpp`, `hu_locks.cpp`, `job_core.hpp`, `solve_backend.hpp`, `test_api_e10.cpp`. No schema refers to it. The remaining "§4.11" mentions (gui_contracts.md's E8 heading, v02_e8.md, v02_e2b.md, v02_wave_b.md) are E8's and correct |
| `include/gpusolver/api/types.hpp` | adjacent additions at the end of the namespace: E2b's `ValueRefreshOptions`, then E10's `LockConflict`, `LockResult`, `LockAdjust`, `LockAdjustResult` |

Also in the merge commit: `v02_e10.md` lost a stray `EOF` line (a heredoc leftover between §8 and §9), and
`tests/fixtures/api/engines.json` was regenerated (§3.5).

Auto-merged files checked by hand:

* `src/session/job_core.cpp` **`run_batch`**: the order is iterate → E7c's query drain (with wave B's E2b
  accounting of a query's value pass, v02_wave_b.md §4.1) → the check → E2b's automatic value pass. E10 only
  changes which metric the check compares with the target (`gain_pct_seat<target_seat>` when
  `Targets::target_seat` is 0 / 1 and measured, else the primary metric) and appends ", seat N's gain" to the Go
  log line. `JobCore::locks` / `locks_json` (new) run on the worker as queries; after an applied change they
  re-measure, reset the check schedule (`checks_`, `next_fine_it_`, `next_fine_target_`, `last_metric_`),
  publish `values_iteration` and log a line.
* `src/session/job_core.hpp`: E2b's `set_value_refresh`, E7c's `save(file, mode, generation)`, E10's `locks` /
  `locks_json`, side by side.
* `include/gpusolver/api/engine.hpp`: E2b's `Job::set_value_refresh`, E10's `Job::check_locks` /
  `apply_locks` / `clear_locks` / `get_locks` (and `set_locks` implemented), E10's `Solution::locks_json` next to
  E7c's `Solution::save`.
* `src/api/facade.cpp`: E7c's `Solution::save`, E8's `describe_tree` and capability rule, E2b's
  `set_value_refresh`, E10's lock calls; no overlap.
* `src/gsol/hu_solution.cpp`: `LoadedSolution` loads E8's stored tree, then (E10) reads the optional `locks`
  section (must be a JSON object, else `FormatError`); E7c's `LoadedSolution::save` appends the `locks` section
  to the optional sections of Standard and Full Save As. Independent of how the tree was loaded.
* `src/session/hu_backend*`, `src/session/solve_backend.hpp`, `src/session/hu_locks.cpp`: changed by E10 only
  (relative to the merge base). `HuBackend::save` writes `spot_key_v1(spot_json)` (E8: includes the canonical
  edits) and appends `locks`; `build` re-applies a resumed file's `locks` after E7c's state restore.
* `tests/CMakeLists.txt`, `tests/api/CMakeLists.txt`: E10's `test_node_lock.cpp` and `test_api_e10.cpp` next
  to wave B's files.

## 3. Semantic checks

### 3.1 Lock commands and the batch drain (E10 × E7c)

`apply_locks` / `clear_locks` are refused with `kBusy` while Building, Running or Stopping, before anything is
queued, and again on the worker if a Go was accepted after posting. So E7c's batch drain (between a batch and
its check) only ever runs `check_locks` (no state change: it resolves and reports) and ordinary queries; the
solver state of a locked run with queries and checks posted during batches is bitwise the quiet run's (§4 (d)).

### 3.2 Lock changes and E2b's value refresh

* Automatic passes and query-forced passes read the average strategy, which holds the locks; they never change
  the solver state, locked or not (§4 (b), cpu and hybrid).
* An applied lock change at Ready / Stopped / Finished runs a value pass if values existed (`HuBackend::set_locks`)
  and republishes `values_iteration`, which stays the same number (the iteration did not change). A view that
  re-queries only when `Progress::values_iteration` changes would keep the pre-lock values: the UI must re-query
  after an applied `LockResult` (open issue 12, §6).
* The pass is not counted in `elapsed_s` (no run) and the refresh scheduler is not told about it; harmless,
  since the next Go's first automatic pass is due by iterations anyway.

### 3.3 Locks and tree edits (E10 × E8)

* Lock paths are resolved by the navigator on the built (edited) tree: added actions (root `B40`), replaced
  turn sizes (`X/X/D*` → `X, B40`), a removed action (`X/B20`: `kNotFound` at `/locks/i/path`), isomorphic cards
  of an edited subtree (`X/X/D8d` conflicts with 8c). `actions` must name the edited node's actions.
* A rebuild (for example after a later edit) drops the locks (E10 open issue 2); `check_locks` of the old
  document on the new tree reports every lock that no longer fits in `LockResult::errors` (in document order,
  each with its lock index and JSON pointer: a removed node at `/locks/i/path`, a node whose action count
  changed at `/locks/i/strategy`, changed actions at `/locks/i/actions`, or parse-time errors), while `status`
  holds the first error (issue 13, fixed).
* `describe_tree` is spot-only and unaffected; the live outline of a locked job equals it.

### 3.4 Files (E10 × E7c × E8)

The `locks` section, E8's stored `tree` section, the header's `spot_key` (with the canonical edits) and E7c's
copied `state` travel together through Save As (Standard and Full, default and browse-only opens), and a Full
copy continues bitwise on cpu and hybrid with its locks restored (§4 (c)). `build_from_file` compiles the
header spot (E8 open issue 6 still applies) and re-applies the locks to it.

### 3.5 Capabilities and fixtures

* `engines()` (`hu_postflop`): `tree_editing` (E8, `spot/engine.cpp`) and `node_locking` (E10, `registry.cpp`)
  both true; E10's two metric definitions `gain_pct_seat0` / `gain_pct_seat1` are listed.
* Live HU solutions: both true (`HuBackend::capabilities` sets `node_locking`; `Solution::capabilities` adds
  `tree_editing`). Opened files: `tree_editing` true, `node_locking` false (their locks are read-only through
  `locks_json`, E10 open issue 5).
* **E10 had not regenerated `tests/fixtures/api/engines.json`**: CI's "C7 fixtures reproduce" step
  (`dump_fixtures tests/fixtures/api` + `git diff --exit-code`) would have failed on `v02/e10`. Regenerated in the
  merge: `caps.node_locking` false → true and the two `gain_pct_seat*` metric definitions appended; nothing else
  in the file, and no other fixture, changed. `dump_fixtures` and `dump_fixtures --composed` now reproduce
  `tests/fixtures/api` byte for byte (§5).

### 3.6 Test hygiene

`test_api_e10.cpp` and `test_api_e10_integration.cpp` use per-process temp folders removed at exit. In the fix
round, the remaining tests with fixed or second-granularity temp names (`test_api_wave_a.cpp`,
`test_api_v02.cpp`, `test_api_facade.cpp`, `test_api_e9.cpp`, `test_gsol_e7a.cpp`, and `test_app_settings.cpp`)
were moved to the shared `tests/temp_dir.hpp` (`gs::test::ScopedTempDir`, also wrapped by `tests/app/temp_dir.hpp`),
using PID + steady-clock + sequence counter with RAII cleanup.

### 3.7 Found and fixed: a lock above an isomorphic deal can break isomorphism silently (E10, issue 11)

E10 originally reported isomorphism conflicts only for (1) a specific lock whose path deals a card solved together
with others, and (2) an all-runouts lock whose rows differ under the suit swaps of the deals **above** its node.
It did not check a lock whose node lies **above** an isomorphic deal: if its rows or combo mask are not invariant
under the swaps of the isomorphic deals below it, the reach into isomorphic runouts becomes asymmetric, and the
solver's premise for sharing their subtrees (isomorphism.hpp, condition 3: symmetric hands and weights, hence
symmetric strategies) no longer holds. The solve then quietly solved another game.

Probe (original, before the fix, macOS, cpu): the edited flop QsJh2h (8c / 8d isomorphic), OOP's root locked
with suit-asymmetric rows (combos with a club and no diamond lead B40, with a diamond and no club check, others
check / B20 half and half), 400 iterations:

| | iso on (before fix) | iso off |
|---|---|---|
| `check_locks` | ok, 0 conflicts | ok, 0 conflicts |
| OOP EV (chips, pot 40) | 15.920 | 15.469 |
| `exploitability_pct` | 0.464 | 0.005 |
| `gain_pct_seat0` / `seat1` | 0.006 / 0.004 | 0.006 / 0.004 |
| OOP's turn strategy, hand H at X/X/D8c vs its c↔d image at X/X/D8d | equal (shared) | differ by up to 0.64 |

**Fix (`src/session/hu_locks.cpp`, `28f3446`, revised in review):** for every lock (specific and all-runouts)
under isomorphism, `HuBackend::set_locks` takes the suit transpositions the solve treats as symmetries on each
resolved instance's board (`board_swaps`: the pairs of interchangeable suits in the board's own chance outcomes;
on the river, the turn board's without the river card's suit). Each of them is used by isomorphic deals (at the
latest at the root board's chance node), and the lock's values reach those deals' reach through the strategies
above, so the lock must be invariant under all of them, wherever the node lies. For each swap, in the instance's
solved-to-display suit frame, it checks that the locked combo set (`locked_combo`, including any `combos` mask)
matches exactly and that the normalized action frequencies differ by at most `kSymmetryTolerance` = 0.05 for
every unblocked in-range hand pair. Any asymmetry is reported as a `LockConflict` (empty `runouts`, display suit
names in `reason`) with `rebuild_offer = true` and both arena byte counts. Because `"apply_to_class"` cannot make
such a lock exact (and symmetrizing would silently alter the user's locked strategy), these conflicts are
**refused under both `"reject"` and `"apply_to_class"`** (`gui_contracts.md` §4.13). The all-runouts check of
case (2) uses the same tolerance.

Review of `28f3446` (two holes, both fixed): (a) it compared rows within `1e-6`, but a solve's own strategy is
not bitwise suit-symmetric: on this spot the largest c↔d difference at OOP's root was 0.04 / 0.005 / 4e-4 after
7 / 60 / 400 iterations with isomorphism, 0.06 / 0.006 / 2e-4 without (1e-7 after 2 iterations, then float
rounding grows through regret matching). So a node locked to its own current strategy (Pio's usual first step)
was refused on every isomorphic solve, at `-`, `B40`, `B20`, `X/X/D8s`, `X/X/D8s/X` and `B20/C/D3h`. (b) It
skipped river locks and looked only at chance nodes below the node; a river lock on a board where c and d are
still interchangeable (`X/X/D8s/X/X/D7h`) changes the turn and flop strategies above it, hence the reach into the
shared runouts, and passed without a conflict (the effect on this spot was small: OOP EV 16.962 vs 16.961 without
isomorphism with 40 suit-asymmetric river locks). Regression test: `api_e10_int_lock_symmetry_on_every_street`.
The check costs a few milliseconds: on S4 QsJh2h, `check_locks` with a root lock, an all-runouts turn lock (36
instances) and an all-runouts river lock (1429 instances) took 4 ms, `apply_locks` 11 ms (one run, M-series Mac).

## 4. Interaction tests

`tests/api/test_api_e10_integration.cpp` (4 tests, about 3.3 s on the M4 Pro). Spot: wave B's edited flop
QsJh2h (all four edit ops). Lock document (`edited_lock_doc`): OOP's root (`X, B20, B40`) and, all runouts,
OOP's edited turn decision `X/X/D*` (`X, B40`), both with mixed rows that depend on the combo's ranks only
(suit-symmetric, see §3.7) and dyadic frequencies. Temp files in a per-process folder; not timing-sensitive
(fixed batches; batches hold, bounded, until a query is queued).

| Test | Packages | Checks | macOS |
|---|---|---|---|
| `api_e10_int_locks_resolve_on_edited_tree` (a) | E10 × E8 | live solution: `tree_editing` and `node_locking`; `check_locks` resolves the added root lead, the replaced turn bet on `X/X/D8s`, IP's response to `B20` (3 instances, no conflict); the unedited shape is refused (`/locks/0/strategy`, `/locks/0/actions`, replaced turn actions); `X/B20` (removed) is `kNotFound` at `/locks/1/path`; `X/X/D8d` conflicts with 8c (rebuild offer, bytes grow); `X/X/D*` all runouts (36 instances); applied, 10 iterations: the three nodes read back exactly; `describe_tree` unchanged and equal to the locked job's outline; rebuild with a later edit removing root `B20`: locks dropped, `check_locks` reports `B20` at `/locks/1/path` and the root lock at `/locks/0/strategy`, `X/X/D8s` still fits | pass |
| `api_e10_int_auto_refresh_locked_bitwise_real_freq` (b) | E10 × E2b × E7c | `JobCore` with the real HU backend behind a recording wrapper, batches of 1, a check every batch, locks applied at Ready, cpu and hybrid: refresh after every batch plus a query (`X/X/D8d`, `allow_stale_values = false`) during batch 4 vs refresh off: Full-save state, strategies and `locks` section bitwise equal; automatic passes ran (cpu 10, hybrid 9 on Metal); the query was answered between batch 4's iterations and its check, values fresh at 4; at `-`, `X/X/D8d`, `X/X/D8s` (mid-run and final): strategy = lock, `action_freq_real` = the lock's reach × matchups mix (0 difference), sums to 1, recombines `action_ev_avg` into the actor's EV, EQR filled and Σ equity × EQR = 1 | pass |
| `api_e10_int_locked_edited_save_as_and_continue` (c) | E10 × E7c × E8 | cpu and hybrid: locked edited solve, Full save at 5, on to 11; Save As from default and browse-only opens, Full and Standard: `tree` section, `spot_key`, 4 edits, `locks` section, strategies, parent id, `locks_json` of the opened file and the reopened copy, state (Full); opened files report `tree_editing` and not `node_locking`; each Full copy continued (another thread count): Ready at 5 on the same backend, "Restored the solver state at iteration 5 (…)", "Restored 2 node lock(s)", `get_locks` = the document; at 11 state and strategies bitwise = the uninterrupted locked solve; tree, key, locks and parent id in the result | pass |
| `api_e10_int_queries_and_lock_commands_during_locked_solve` (d) | E10 × E7c | `JobCore`, cpu, locks applied at Ready: while batch 4 is held (Running) `apply_locks` and clear are `kBusy` and never reach the backend; a node query at the locked root is answered between batch 4's iterations and its check (iteration 4, strategy = lock); `check_locks` during batch 7 is answered between its iterations and its check (rows and instances as applied, not applied); the document is unchanged; Full save bitwise = the quiet locked run | pass |
| `api_e10_int_lock_above_isomorphic_deal_conflicts` (e) | E10 × E8 (issue 11) | edited flop QsJh2h: suit-asymmetric OOP root lock (the §3.7 probe), asymmetric combo mask, non-isomorphic turn `X/X/D8s`, and all-runouts `X/X/D*` conflict with `rebuild_offer = true` and are refused under both `"reject"` and `"apply_to_class"`; `X/X/D8d` (c, d no longer interchangeable there) still accepts `"apply_to_class"`; symmetric root lock and symmetric combo mask have no conflict; after rebuilding without isomorphism the probe lock applies and at 400 iterations `exploitability_pct` (0.0050%) equals the mean of `gain_pct_seat0/1` (0.0060% / 0.0041%) | pass |
| `api_e10_int_lock_symmetry_on_every_street` (f) | E10 × E8 (issue 11, review) | after 200 iterations with isomorphism, nodes locked to their own strategy (`-`, `X`, `B40`, `X/X/D8s`, `X/X/D8s/X`, river `X/X/D8s/X/X/D7h` and IP's node after it) pass `check_locks` one by one and together, apply, and the normalized document re-checks clean; club / diamond asymmetric rows conflict on every street incl. the river under both policies (with the rebuild offer) while a 1% asymmetry does not; river `X/X/D8s/X/X/D7c` has only the dealt-card conflict (`7d`) and applies under `"apply_to_class"` | pass |

Fix-round unit regression tests:
* `api_e10_check_locks_reports_all_failing_locks` (`tests/api/test_api_e10.cpp`, issue 13): mixed parse-time and
  tree-resolution errors alongside valid locks; `check_locks` and `apply_locks` report every failing lock in
  `LockResult::errors` in document order with its JSON pointer.
* `api_job_core_target_seat_seeds_last_metric` (`tests/api/test_session.cpp`, issue 14): fake backend verifying
  `JobCore` seeds `last_metric_` from `gain_pct_seat<target_seat>` after a stop, after a lock change (including
  when `target_seat` switches from `-1` to `1`), and avoids spurious fine checks when the primary metric is low
  but the target seat's gain is high.

## 5. Verification

All runs on a89ad77 (only docs follow). One run per configuration.

### 5.1 macOS (M4 Pro, shared; `-j6`; `xcrun metal` worked without the toolchain override)

| Run | Result |
|---|---|
| `cmake --preset macos -G Ninja -B build/inte10`, build `-j6` | builds; warnings only the pre-existing `ld: ignoring duplicate libraries` on `gpusolver_tests` |
| `ctest --test-dir build/inte10` | 24 / 24 pass (`gpusolver_schema_validate` skipped: no jsonschema in the system Python); also 24 / 24 on the merge commit before the new tests |
| `build/inte10/tests/gpusolver_tests` | 390 / 390 (wave B's 365 + E10's node-lock, hybrid, Metal and `api_e10` tests + the 4 `api_e10_int` tests); `api_e10` 8 / 8, `api_e10_int` 4 / 4 (Metal hybrid: 9 automatic passes in (b)), `api_wave_b` 5 / 5 |
| `dump_fixtures`, `dump_fixtures --composed` | identical to `tests/fixtures/api` (with the regenerated `engines.json`, §3.5) |
| GUI: `cmake --preset macos -G Ninja -B build/inte10-gui -DGPUSOLVER_BUILD_GUI=ON`, build `-j6` | builds; warnings only the pre-existing `ld: ignoring duplicate libraries` (`-lSystem` on the GUI targets, the library list on `gpusolver_tests`) |
| `ctest --test-dir build/inte10-gui -R "gpusolver_app\|isolver"` | 15 / 15 |

The `iSolver --gate` / `--e2e` self-checks were not run: E10 and this integration change no file under `apps/`
or `src/app`, and the brief asked for the GUI ctest only.

### 5.2 Linux arm64 (Docker `gpusolver-dev:24.04`)

Worktree mounted read-only, container-local build (`/tmp/b`), clang 18, Release, Unix Makefiles (no Ninja in the
image), `-j6`, unique container name, removed after the run (`--rm`).

| Run | Result |
|---|---|
| configure and build | ok; no compiler or linker warnings |
| `ctest` | 24 / 24 pass, `gpusolver_schema_validate` skipped |
| `gpusolver_tests` | 363 / 363 (no Metal tests; the hybrid cases run on cpu and say so) |
| `api_e10*` | 12 / 12 (`api_e10` 8 + `api_e10_int` 4) |
| `api_wave_b_*` | 5 / 5 |
| `dump_fixtures` | identical to `tests/fixtures/api` |

### 5.3 Linux box (RTX 5070, CUDA 13, Zen 5)

`git archive HEAD` into `~/gpusolver/inte10/src`; `cmake --preset linux-clang-cuda -B build -G Ninja
-DCMAKE_CUDA_ARCHITECTURES=120 -DCMAKE_CUDA_COMPILER=/usr/local/cuda/bin/nvcc`, `-j16`;
`GPUSOLVER_PFS_REF_DIR=~/gpusolver/data`. `nvidia-smi` showed no compute process before the runs.

| Run | Result |
|---|---|
| configure and build | ok; no warnings |
| `ctest` | 25 / 25 pass (`gpusolver_cuda_tests` included), `gpusolver_schema_validate` skipped |
| `gpusolver_tests` | 368 / 368 (S2 lock exploit check included) |
| `gpusolver_cuda_tests` | 39 / 39 (`cuda_hybrid_locked_solve_matches_cpu`, `cuda_hybrid_refused_locks_change_nothing`, `cuda_hybrid_continuation_is_bitwise`, `cuda_hybrid_continuation_across_backends` included) |
| `api_e10_int_*` | 4 / 4 with CUDA hybrid: (b) 9 automatic passes, state bitwise; (c) both Full copies continue bitwise on CUDA hybrid with the locks restored |
| lock tests | `node_lock_*`, `hybrid_host_lock*` / `refused`, `api_hu_cuda_lock_allocation_failure_changes_nothing`, `api_e10_*`, `api_wave_b_*`: 30 / 30 in `gpusolver_tests`; `cuda_hybrid_locked_solve_matches_cpu`: iteration-1 regret differences ≤ 5.67e-7 (cumulative 0), locked rows bitwise after 6 iterations, expl 12.442339 vs cpu 12.500928 on Ks7s2s5h iso 100% (as E10 measured), device and CPU best-response paths bitwise |
| `dump_fixtures` | identical to `tests/fixtures/api` |

Not run: the CUDA compile-only CI job (all architectures), the Linux GUI job, `iSolver --gate` / `--e2e`.

### 5.4 Fix-round verification (`837a299`)

No hybrid or CUDA files changed, so verification ran on macOS and Linux arm64 Docker:

| Platform | Build | Result |
|---|---|---|
| macOS arm64 (Metal) | `cmake --preset macos -G Ninja -B build/inte10-fix`, `-j6` | `ctest`: 24 / 24 pass (`gpusolver_schema_validate` skipped); `gpusolver_tests`: 393 / 393 (Metal included); `dump_fixtures` byte-identical to `tests/fixtures/api` |
| Linux arm64 (Docker `gpusolver-dev:24.04`, read-only mount, `/tmp/b`, `--rm`) | Clang 18.1.3, Release, Unix Makefiles, `-j6` | `ctest`: 24 / 24 pass (`gpusolver_schema_validate` skipped); zero warnings; `api_e10*`: 14 / 14; `api_job_core_target_seat_seeds_last_metric`: 1 / 1 |

### 5.5 Review round and merge of main (`2f66b14`, eng/cpu-x86)

The review fix (§3.7) and the merge of main (the cpu path's zero-reach skip in the opponent push meets the lock
fix-up and constrained best responses in `solver_cpu.cpp`; no textual conflict) were verified on all three
platforms:

| Platform | Build | Result |
|---|---|---|
| macOS arm64 (Metal, GUI on) | Ninja, Release, `-j6` | `ctest`: 27 / 27 pass (`gpusolver_schema_validate` skipped); `gpusolver_tests`: 394 / 394; `ctest -R "gpusolver_app\|isolver"`: 15 / 15; `dump_fixtures` identical to `tests/fixtures/api` |
| Linux arm64 (Docker `gpusolver-dev:24.04`, read-only mount, container-local build, `--rm`) | Clang, Release, Unix Makefiles, `-j6` | `ctest`: 24 / 24 pass (schema validation skipped); zero warnings; `gpusolver_tests`: 367 / 367 |
| Linux x86-64 + RTX 5070 (CUDA 13.0) | `linux-clang-cuda` preset, Ninja, `-j16`, `GPUSOLVER_PFS_REF_DIR` set | `ctest`: 25 / 25 pass (schema validation skipped); zero warnings; `gpusolver_tests`: 372 / 372; `gpusolver_cuda_tests`: 39 / 39 |

## 6. Open issues (combined)

From v02_e10.md §8 (E10's numbers in brackets), v02_wave_b.md §7 (still open; wave B's numbers), and this
integration (*new*).

1. **Best responses with locked rows on CUDA boards run on the CPU path** [E10 1]: correct, slower per check on
   large spots; a lock-aware device best-response kernel would keep it on the GPU.
2. **A rebuild drops the locks** [E10 2]: only `build_from_file` restores them. After a tree edit or "Rebuild
   without isomorphism" the GUI (U11) re-applies the document, and `check_locks` reports what no longer fits
   (§3.3).
3. **All-runouts paths accept canonical tokens only** [E10 3]: no Pio ids, every deal step reads as D*.
4. **The all-runouts invariance check is conservative** [E10 4].
5. **Locks on an opened `Solution` are read-only** [E10 5]: `node_locking` is false on opened files (§3.5);
   editing needs `build_from_file`.
6. **PoC numbers not re-benchmarked with E10** [E10 6]: the unlocked path adds one `empty()` check per traversal
   and one bounds check per best-response decision node. Not measured here either.
7. **CUDA lock table not compact** [E10 7]: scattered combo masks cost up to 7× the locked bytes; such sets on a
   budget-limited offload are refused with `kOutOfMemory`.
8. **`CudaDevice::upload_tables` pageable `cudaMemcpy` then non-blocking streams** [E10 8]: same pattern as the
   fixed lock-upload race; a `cudaDeviceSynchronize` at the end would make it safe by construction.
9. **No `schemas/gs.locks.v1.json`** [E10 §7]: `gpusolver_schema_validate` cannot check lock documents.
10. **Query latency not measured** [wave B 1]; **CUDA board split and bitwise continuations** [wave B 2]; **Full
    saves held in memory** [wave B 3]; **`_resume_file`** [wave B 4]; **Pio `#RemovedLines` / `#ExtraLines`**
    [wave B 5]; **continuing a file whose stored tree differs from its header spot** [wave B 6: the locks are
    re-applied to the header spot's tree, so such a file also restores its locks against that tree];
    **`describe_tree` latency** [wave B 7]; **U15 wiring** [wave B 8]; **`gpusolver_schema_validate` skipped
    locally** [wave B 9, every local run here too]; **fixed temp names** [wave B 10] — **fixed** in the fix
    round (§3.6, `tests/temp_dir.hpp`); wave A leftovers [wave B 11]; the e2e `e2e-combo` flake [wave B 12, see §5.1].
11. **Fixed** (`28f3446`, revised in review, §3.7): **a lock with suit-asymmetric rows or combo mask breaks
    isomorphism without a conflict.** `HuBackend::set_locks` now checks every lock's rows (within 0.05) and
    locked combo mask (exactly) under the suit swaps the solve treats as symmetries on the lock's board, on
    every street, reports a `LockConflict` with `rebuild_offer = true`, and refuses such locks under both
    `"reject"` and `"apply_to_class"` (`gui_contracts.md` §4.13). Regression tests:
    `api_e10_int_lock_above_isomorphic_deal_conflicts`, `api_e10_int_lock_symmetry_on_every_street`.
12. *new*: **`values_iteration` does not move on a lock change** (§3.2): the values are recomputed for the locked
    strategy at the same iteration, so U11 / U15 must re-query visible views after an applied `LockResult`
    rather than wait for `Progress::values_iteration`. Alternatively the engine could bump a values epoch.
13. **Fixed** (`c09c7c9`, §3.3): **`check_locks` reported only the first failing lock.** `HuBackend::set_locks`
    now parses and validates every lock independently and returns all failing locks in document order in
    `LockResult::errors` (`LockError{lock, status}`, each with its JSON pointer; `status` holds the first error).
    Regression tests: `api_e10_check_locks_reports_all_failing_locks`, `api_e10_int_locks_resolve_on_edited_tree`.
14. **Fixed** (`e2761be`): **after a stop or a lock change, `JobCore` seeded `last_metric_` from the primary
    metric instead of the `target_seat` gain.** `JobCore` (`finish_stop`, `locks`, `run_batch`) now resolves
    `last_metric_` through `stop_metric(..., target_seat)` and keeps the latest `MetricVec` (`last_metrics_`) so
    changing `target_seat` on the next Go also re-seeds `last_metric_` and resets the check trend. Regression
    test: `api_job_core_target_seat_seeds_last_metric`.
15. *new*, process: **E10 left `engines.json` stale** (§3.5): fixed here; CI's fixture step would have caught it.

## 7. Document changes needed elsewhere

Not made here (README.md, PLAN.md and gui.md are not this branch's to edit). E10's own list (v02_e10.md §7 and
§9) is included, with the §4.13 number.

* **gui.md**: §4 E10 done (link v02_e10.md and this file); §2 Node Locking window "v0.3" → "v0.2", U11 now in
  v0.2 (with E10 done its dependency is met; acceptance as in §6.3); the stop rule with `target_seat` and
  per-seat gains; the rebuild offer's byte counts; a rebuild drops locks (re-apply after "Rebuild without
  isomorphism" or a tree edit, re-check with `check_locks`); the slider readout can show `ev_gain` beside "EV
  given up"; re-query views after an applied lock (open issue 12); the E11 row:
  UPI `lock_node` / `combo_lock_node` / `lock_line` / `set_strategy` map to `apply_locks` documents;
  Appendix B / §3.3: `Job::check_locks` / `apply_locks` / `clear_locks` / `get_locks`, `Solution::locks_json`,
  `adjust_lock_strategy`, `LockResult`, `LockError`, `Targets::target_seat` (additive C1). The isolver menu entry
  "Node Locking..." (`apps/isolver/shell_catalog.cpp`) is still tagged "v0.3" (U11's to change).
* **README.md**: status: node locking in v0.2 (engine and API; Node Locking window with U11); capability
  `node_locking`.
* **docs/PLAN.md**: E10 done and integrated; U11 in v0.2 unblocked; the open issues of §6.
* **gsol_format.md §4.6**: the optional `locks` section (codec json, the normalized gs.locks/1 document; written
  when locked, restored by `build_from_file` with a "Restored N node lock(s)" log line, `kFormat` if it does
  not apply, kept by Save As Standard and Full, read by `Solution::locks_json`).
* **jobcore.md**: the `JobCore::locks` command (a worker query; `kBusy` while Building, Running or Stopping,
  checked again on the worker; `check_locks` allowed while running and answered in either drain), the
  re-measure and check-schedule restart after an applied change, `Targets::target_seat` in the check rule; plus
  wave B's pending jobcore.md items (v02_wave_b.md §8).
* **gui_contracts.md §4 status pass**: §4.1 table: `Job::set_locks` implemented (was `kUnsupported` "v0.3"),
  `node_locking` true; the §4 heading's status line (wave B + E10); §4.13 updated for issues 11, 13, 14.
* **research_engine_api.md §2.8**: implemented; the constrained best response replaces "stop on the unlocked
  player's exploitability"; per-seat gains.
* **eng_followups.md / device memory notes**: node locking's device copies count in the ledger and against the
  budget.
* **A schema `schemas/gs.locks.v1.json`** (open issue 9).
