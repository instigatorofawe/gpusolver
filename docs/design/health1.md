# Code-health sprint 1

## Flaky test and backend wrapper

Branch `health/flaky-wrapper`. Two fixes: a test that failed under load is now deterministic, and the
hand-written wrapper that forwarded every `SolveBackend` method for nlhe_mccfr is gone.

### A. `api_e2b_job_core_fix_round_fake_clock` (tests/api/test_api_e2b.cpp)

**Why it failed.** The JobCore under test already ran on a fake clock (`JobCoreOptions::clock_seconds`; the
fake backend advances it in `iterate`, `measure` and `value_pass`), so no result depended on real time. The
Minor #4 block failed because it depended on thread scheduling. It checks that a continuous stream of pending
queries does not starve automatic value refresh: once values are older than 2x `min_interval_s`, a pass runs
even with a query waiting. A free-running query thread raced the worker, which slept 250 us per iteration (80
iterations, about 20 ms of real time), and the test asserted at least 40 answered queries (`q_done >= 40`). On
a loaded machine the query thread got too few time slices, so it failed in 2 of 3 runs on a loaded box.
Whether a query was pending at each auto-pass decision was also a matter of luck, so the test did not reliably
cover the path it was named for.

**Fix: a query relay.** Two query threads take turns. While the worker runs one thread's query, the query gives
the turn to the other thread and returns only once that thread's query is queued
(`JobCore::queries_pending()`). Once the first query has been answered (the test waits for that before Go), a
query is pending whenever the worker is outside a drain. That includes every automatic-pass decision in
`run_batch`. The worker's 250 us sleep is gone. The outcome is now exact: 7 automatic passes, at iterations
14, 24, ..., 74 (the first one waits for the 10 % budget against the 1.5-iteration estimate), and at least two
queries answered per batch. The test now checks:

- at least 2 x 80 queries answered (one in the worker loop's drain and one in the drain after `iterate`, per
  batch);
- at least 5 automatic passes, with a share of at most 10 %;
- every automatic pass is at least 10 iterations (10 s of fake solve and refresh time, 2x `min_interval_s`)
  after the previous one. This is the new check: it proves a query was pending at each decision.

Mutation checks (run by hand, then reverted). With `query_pending` forced to false in
`JobCore::maybe_auto_value_pass`, passes run every 5 iterations (14 of them) and the spacing check fails. With
the 2x "overdue" escape removed from `ValueRefreshSchedule::should_refresh`, there are 0 passes and the count
check fails.

**Seam.** No new seam was needed: `clock_seconds` already existed. The one place in JobCore that still read
`steady_clock` with a clock injected was the build time in the `Allocated ... in x s` log line. It now uses
`now_seconds()` like everything else, so an injected clock covers all of JobCore's time. Production, where no
clock is injected, is unchanged.

**Same pattern, also fixed:**

| Test | Problem | Fix |
|---|---|---|
| e2b fix-round 6c (query-triggered pass counts toward `max_seconds`) | `on_iter` slept 5 ms "to give the query thread a moment"; the checks were loosened to `iteration <= 3`, `elapsed_s >= 7` to tolerate the race (and a query delayed past iteration 6 would still fail) | `on_iter` at iteration 2 waits until the query is queued, so the drain right after batch 2 runs it; the checks are now exact: iteration 2, elapsed 7.0 s |
| e2b `wait_core_state`, Nit 5's wait loop | 5000 x 1 ms polling; under load a run that takes longer than about 5 s failed | waits on `JobCore::wait_progress` with a 120 s deadline, which only guards against a hang |
| session `api_query_queue_watermark_cancels_waiting_and_new` | `CHECK(ms < 50)` on the time to wake a cancelled query | removed: nothing drains the queue, so `join()` returns only if the cancellation woke the query (a hang is the failure) |
| session `api_progress_board_log_cursor` | `wait(seq, 2000 ms)` while another thread updates after 20 ms; it failed if that thread was not scheduled within 2 s | timeout 120 s; `wait` returns as soon as `seq` moves |
| session `api_job_core_*` state waits (3 loops) | 5000 x 1 ms polling | a `wait_job_state` helper on `wait_progress` with a 120 s hang guard |

**Load loop.** 200 iterations of five filters (the fix-round test, the auto-refresh test, `api_job_core_`,
`api_query_queue`, `api_progress_board`), with 12 `yes > /dev/null` processes loading every core of the
12-core Mac, while other agents were also building (load average 30 to 42): 0 failures in 1000 runs. The
loop was run twice, once before and once after a formatting-only rebuild, with the same result.

**Not changed: real-time checks outside scope** (other files in tests/api):

- `test_spot.cpp:1013` asserts `ms < 500` for a spot operation ("generous for Debug and a loaded machine").
- `test_api_wave_b.cpp`, `test_api_e7c.cpp`, `test_api_e10_integration.cpp` and others poll with `sleep_for`
  and bounded loops (about 5 to 10 s). These are liveness bounds on real solves, not timing assertions. None is
  known to be flaky, but a heavily loaded machine could push some of them past the bound.

### B. The nlhe_mccfr backend wrapper (src/mccfr_engine/preflop_backend.cpp)

**Why the wrapper existed.** For nlhe_mccfr, which backend is right depends on the spot: the preflop backend
(`PreflopBackend`), or, for a standalone three-way postflop spot (MC14), the three-way postflop backend
(`Flop3Backend`). JobCore's factory sees only the engine id, so `make_mccfr_backend` returned `MccfrBackend`,
which picked the backend in `build()` and forwarded the other 30 methods by hand. Methods with a default
in `SolveBackend` that the wrapper did not forward fell back to the default ("unsupported") without any error.
This happened three times (`project()`, `abstract_policy()`, `lbr_runner()`), and each was found only by a later
package.

**Fix: the wrapper is removed.** `SolveBackend` gains one virtual:

```cpp
virtual std::unique_ptr<SolveBackend> route(const BuildRequest& req);  // default: nullptr (build this one)
```

`JobCore::do_build` calls it once, after `prepare` and before `build`, and replaces the factory's backend with
the one it returns. From then on JobCore builds, runs and queries only that backend, and does not ask it to
route again. `PreflopBackend` (kind nlhe_mccfr) returns `make_flop3_backend()` for a three-way postflop spot
(the old wrapper's test, `is_three_way_postflop_spot`), and `make_mccfr_backend` returns the `PreflopBackend`
directly. Nothing forwards any more, so a method that is added to the interface later reaches the real backend
with no extra code.

Behaviour is the same as before:

- the same backend is chosen for the same spot;
- errors from the check propagate the same way (they were raised inside `build`, and are now raised inside
  `do_build`'s try block, which handles them identically);
- every method reaches the same object that the wrapper forwarded to.

The only other `SolveBackend` implementations are direct ones (HU, stub, loaded solutions, Flop3, test
doubles), so no forwarding code is left.

**Test.** `api_job_core_route_serves_the_routed_backend` (tests/api/test_session.cpp) uses a probe backend
that records every call. It builds without routing and with routing, runs 2 iterations, and queries `node`,
`project`, `abstract_policy` and `lbr_runner`. It checks the exact sequence of calls: `route` once on the
factory's backend, then everything (the defaulted methods included) on the backend that serves the job, and
never `route` on the routed one. The nlhe_mccfr suites (MC11 project and bridge, MC12a LBR, MC14 three-way
postflop) cover the real routing end to end.

## Sanitizers

Branch `health/sanitizers`. AddressSanitizer + UndefinedBehaviorSanitizer over the test suite and
ThreadSanitizer over the concurrency tests, as a CMake option, presets and a CI workflow; everything they
found is fixed, each fix with a test.

### 1. Building with sanitizers

`-DGPUSOLVER_SANITIZE=<list>` (`cmake/GpusolverSanitize.cmake`), empty by default:

| value | sanitizers |
|---|---|
| `address,undefined` | ASan + UBSan (+ LeakSanitizer on Linux, which ASan enables there by default) |
| `address`, `undefined` | one of them |
| `thread` | TSan (cannot be combined with ASan) |

* The flags (`-fsanitize=<list> -fno-omit-frame-pointer -g`, plus `-fno-sanitize-recover=undefined` with UBSan,
  so a UBSan report aborts the test whatever `UBSAN_OPTIONS` says) go on every C, C++ and Objective-C++ compile
  and link, third-party code included (OMPEval, zstd, SQLite, Eigen's headers). ASan's container-overflow
  annotations and TSan's happens-before tracking need the whole program instrumented, or they report false
  positives at the boundary.
* Not instrumented, and refused at configure time: CUDA (`GPUSOLVER_ENABLE_CUDA`; nvcc code and the CUDA runtime
  are not instrumented) and the Slint GUI (`GPUSOLVER_BUILD_GUI`). The GUI is excluded because its Slint and
  Corrosion crates are Rust: sanitizing them needs a nightly toolchain with `-Zsanitizer`, and a sanitized C++
  shell over an uninstrumented Rust event loop would give TSan false positives at every callback. What the GUI
  drives, the app core (`src/app`, `gpusolver_app_tests`, which needs no Rust), is instrumented and tested.
  Metal shaders are compiled by `xcrun metal` outside these flags; the Metal host code (`.mm`) is instrumented
  and the Metal tests run in the macOS ASan build.
* Linux TSan links the shared runtime (`-shared-libsan`, its directory in the run path). The test binaries
  replace `operator new` / `delete` (`tests/alloc_counter.cpp`, the allocation-count tests), and Clang links the
  static TSan runtime as a whole archive, whose own operators then clash with them (finding L1 below). macOS
  uses the shared runtimes anyway; Linux ASan's static runtime accepts the replacement.

Presets (`CMakePresets.json`), build type `RelWithDebInfo` (`-O2 -g`), build directories `build/<preset>`:
`macos-asan`, `macos-tsan`, `linux-clang-asan`, `linux-clang-tsan`. Their test presets set the runtime options:

* ASan: `ASAN_OPTIONS=abort_on_error=1:detect_stack_use_after_return=1:strict_string_checks=1:check_initialization_order=1:strict_init_order=1`,
  `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`, `LSAN_OPTIONS=suppressions=tools/sanitizers/lsan.supp`,
  `GPUSOLVER_TEST_TIME_SCALE=4`.
* TSan: `TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1:suppressions=tools/sanitizers/tsan.supp`,
  `GPUSOLVER_TEST_TIME_SCALE=10`.

`GPUSOLVER_TEST_TIME_SCALE` widens the timing windows and polling deadlines of the tests that have them
(`tests/test_framework.hpp`); without it, `app_ua2_real_engine` timed out under TSan (346 s of solving for a
120 s window) while finding nothing.

Both suppression files are empty: there is nothing to suppress. They take third-party entries only, each with a
comment; races and leaks in our code are fixed, not suppressed.

The test runner (`tests/test_main.cpp`, shared by every self-registering test binary) gained what the sanitizer
runs need: several filters (a case runs when its name contains any of them), `-name` exclusions, `--list`,
`GPUSOLVER_TEST_SKIP=a,b,...` (more exclusions, from the environment, so ctest entries stay as they are) and
`GPUSOLVER_TEST_TIMES=1` (each case's wall time after its line).

```
cmake --preset macos-asan -G Ninja && cmake --build build/macos-asan -j6 && ctest --preset macos-asan -j3
cmake --preset macos-tsan -G Ninja && cmake --build build/macos-tsan -j6 && ctest --preset macos-tsan -L tsan -j2
```

### 2. What runs where

`.github/workflows/sanitizers.yml`, separate from `ci.yml` (a sanitizer report never hides the plain build's
result, and the jobs re-run alone). Linux x86-64, Ubuntu 24.04's clang 18, CPU build, portable baseline
(`-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto`, as `ci.yml`), ccache. Triggers: push to `main`, pull
requests, nightly (09:30 UTC) and manual dispatch. Both jobs set `vm.mmap_rnd_bits=28` first: the runners'
kernels randomize mmap with more bits than clang 18's sanitizer runtimes expect.

| job | push to main, pull request | nightly, manual (`full`, default on) |
|---|---|---|
| `asan-ubsan` | the fast subset: `ctest -j3 -E <slow entries>` with `GPUSOLVER_TEST_SKIP=<slow cases>`, both from `tools/sanitizers/fast_skip.txt` | the full suite, `ctest -j3` (per-test timeout 1 h) |
| `tsan` | `ctest -L tsan` | the same |

**Why a fast subset.** On a hosted x86-64 runner (4 vCPU) the plain Release `ctest` already takes 16 min
(`gpusolver_tests` 228 s, `gpusolver_mccfr_tests` 212 s; run 48527752306). ASan costs 3-5x on this code (on the
Mac: `gpusolver_tests` about 790 s of case time under ASan), so the full suite needs roughly an hour on the
runner, over the ~35 min a push should wait. `fast_skip.txt` leaves out six ctest entries (validation runs of
30 s and more under ASan: `isolver_eval`, the MC19 and MC8 gates, two V6 reductions, the heads-up equity
regeneration) and the 41 test cases of 8 s and more (measured under ASan on the Mac, listed with their times);
together about three quarters of the time. Every one of them still runs nightly. The case names are substrings;
`--list` with and without `GPUSOLVER_TEST_SKIP` confirmed that the list removes exactly those 41 cases.

**The TSan selection** (`tests/CMakeLists.txt`, entries added only in a `GPUSOLVER_SANITIZE=thread` build,
label `tsan`). TSan costs 5-15x, and a full `gpusolver_tests` under it would take hours (the first 99 cases,
mostly the numeric solver references, took 105 CPU-minutes on the Mac without a report), so the label runs the
cases that exercise threads:

| entry | what |
|---|---|
| `tsan_gpusolver_tests` | 72 cases: the thread pool (all 19), JobCore, the query queue, progress board and check schedule, the facade's jobs and live solutions (build / go / stop / release while running, value refresh, queries during a solve, saves), the HU backend's job lifecycle, `set_performance` at run time, `api_values_memory_bytes_while_querying` (T1), and 16 hybrid host backend cases (concurrent strategy reads, reads between iterations, half syncs, shards, continuation, failures, PCS) |
| `tsan_gs_mccfr_tests` | all 24 MCCFR core cases: the trainers in Hogwild and deterministic mode, `set_pool` between rounds, checkpoints, locks |
| `tsan_gpusolver_mccfr_tests` | 86 of 101 cases: the nlhe_mccfr, flop and three-way engines, their jobs, save / open / continue, locks, values; without the 15 long numeric references (LBR, flop-set evaluation, brute-force checks; over 10 s each under TSan) |
| `tsan_gpusolver_app_tests` | 309 of 310 app core cases (JobModel, the query worker, the solution loader, the solver registry, workspaces), without `app_ua2_real_engine` (a real exact flop solve: 346 s under TSan) |
| `tsan_mc6_invariants` | `mc6_validate invariants --seats 6 --rounds 4`: the ES trainer's deterministic mode on several threads |

The cases left out of the label (the long numeric ones) run in the ASan job; `ctest -LE tsan` in a TSan build
runs every plain entry when there is time.

### 3. Results

macOS: M4 Pro (8 P + 4 E cores), Apple clang 21, Xcode 26, shared with other agents' builds (load 7-13).
Linux: Docker Desktop on the same Mac (Ubuntu 24.04 arm64 image `gpusolver-dev:24.04` plus `libclang-rt-18-dev`
and `llvm-18`; 4 CPUs; clang 18.1.3; `--security-opt seccomp=unconfined`, which TSan needs for `personality`).
The Linux box was not used.

| run | result | time |
|---|---|---|
| macOS ASan+UBSan build (`macos-asan`, Metal + bench, all targets) | no warnings | 3 m 41 s at `-j6` (1055 s CPU) |
| macOS ASan+UBSan full `ctest -j3`, before the fixes | 114 of 116 passed (19 of them skips: 18 data-gated, the schema test without jsonschema): `gpusolver_app_tests` (A1) and `gpusolver_tests` (A2) aborted | 18 m 20 s (5264 s CPU) |
| macOS ASan+UBSan full `ctest -j3`, after A1, A2, T1, L1 | 115 of 116 passed, no sanitizer report; `gpusolver_app_tests` failed one timing check (F1, fixed after); every other entry passed | 12 m 36 s (4849 s CPU) |
| macOS TSan build (`macos-tsan`) | no warnings | 3 m 36 s at `-j4` |
| macOS TSan exploration (beyond the label): `gpusolver_tests thread_pool` 19 cases, `hybrid_host` 33 cases, the first 99 other `gpusolver_tests` cases, `gs_mccfr_tests` 24, `gpusolver_mccfr_tests` 101 (all but 5 multi-minute ones), `gpusolver_app_tests` 310 | one report, T1 (2 warnings, `app_u5_solver_registry_parking`); everything else clean | hybrid 16.5 min, mccfr 17.4 min, app 7.6 min |
| macOS TSan, `ctest -L tsan -j2`, after the fixes | 5 of 5 passed, no report | 3 m 51 s |
| After rebasing on `main` 25f40f91 (the flaky-wrapper merge) and F1: macOS ASan+UBSan fast subset (as CI) | 110 of 110 passed (19 of them skips, as before), no report; `--list` confirms the 41 skipped cases | 4 m 56 s |
| After the rebase: macOS TSan, `ctest -L tsan -j2` | 5 of 5 passed, no report | 3 m 22 s |
| After the rebase: Linux arm64 ASan+UBSan+LSan fast subset (Docker, as CI) | 109 of 109 passed (20 skips), no report | 5 m 52 s |
| After the rebase: Linux arm64 TSan, `ctest -L tsan` (Docker, serial) | 5 of 5 passed, no report | 3 m 50 s |
| Linux arm64 ASan+UBSan+LSan build (`linux-clang-asan`, Docker) | no warnings | 5 m 3 s at `-j4` (18.5 min CPU) |
| Linux arm64 ASan+UBSan+LSan fast subset (`ctest -j3`, as CI) | 109 of 109 passed (20 skips: 19 data-gated, the schema test without `referencing`), no leak report | 6 m 29 s |
| Linux arm64 TSan build (`linux-clang-tsan`, Docker, the five binaries as CI) | links with `-shared-libsan` (L1), no warnings | 2 m 54 s at `-j4` |
| Linux arm64 TSan, `ctest -L tsan` (serial, as CI) | 5 of 5 passed, no report (`tsan_gpusolver_tests` 91 s, `tsan_gs_mccfr_tests` 20 s, `tsan_gpusolver_mccfr_tests` 68 s, `tsan_gpusolver_app_tests` 127 s, `tsan_mc6_invariants` 5 s) | 5 m 10 s |

Per-case times under ASan on the Mac (`GPUSOLVER_TEST_TIMES=1`, binaries run alone): `gpusolver_tests` 551 cases
789 s, `gpusolver_mccfr_tests` 107 cases 490 s, `gs_mccfr_hu_tests` 4 cases 258 s (one case 257 s),
`gs_equity_tests` 7 cases 102 s, `gpusolver_app_tests` 310 cases 93 s. The CI timings themselves are open until
the workflow has run on GitHub (§5).

### 4. Findings

Three sanitizer reports (A1, A2, T1), one Linux link failure (L1) and one timing flake (F1), all fixed. No UBSan
report, no leak, no third-party report, no false positive.

**A1 (ASan, heap-use-after-free; test bug).** `app_ua4_standalone_solve_browse` kept `const NodeView& n` from the
root's `BrowserSnapshot`, switched the view to Equity and settled, which replaces the snapshot (the old one is
freed when the new answer is posted on the UI thread), then read `n.header.path`. A `snapshot()` pointer lives
until the next answer replaces it; the test kept it across one. Fix: the test copies the path before the view change
(`tests/app/test_app_ua4.cpp`). The test itself is the regression test: it aborts under ASan without the fix.

**A2 (ASan, stack-use-after-scope; test framework bug).** `CHECK_EQ(a, b)` bound `const auto& gs_a_ = (a);`.
When `a` reaches into a temporary through a function returning a reference, as in
`CHECK_EQ(stub::McTree(spot).counts().decisions, 522)` (`api_mccfr_stub_rejects_other_spots`), no lifetime
extension applies: the temporary died at the end of the declaration and the comparison read a dead object (here
still holding the right value, so the check passed by luck). ASan found this one use; the pattern is legal
anywhere in the suite, so the macro is fixed rather than the call. Fix:
`tests/test_framework.hpp` passes both operands to one function call, `gs::test::check_eq`, so their temporaries
live until the comparison and the report are done. Regression test: `test_framework_check_eq_keeps_temporaries_alive`
(`tests/test_smoke.cpp`), a temporary whose destructor overwrites its storage, compared through a
reference-returning accessor. With the old macro it is a heap-use-after-free under ASan (checked with a
standalone build of the old header).

**T1 (TSan, data race; product bug).** `gs::api::Solution::memory_bytes()` of an opened file calls the backend
directly on the caller's thread (the app's `SolverRegistry::enforce_budget`, on the UI thread), while queries
run on the query worker's thread through the solution's queue. `LoadedSolution::memory_bytes()` added
`ValueEvaluator::memory_bytes()`, which read `rix_[p]` (a `unique_ptr`) and the index's vectors while
`ValueEvaluator::index()` built them lazily for a river query: a torn or stale read of a pointer being reset
(`app_u5_solver_registry_parking`; 2 warnings, the `unique_ptr` and the vector sizes). Fix: the evaluator keeps
the count in an `std::atomic<size_t>`, published after `reserve()` and after each lazily built index;
`memory_bytes()` loads it and touches no container (`include/gpusolver/node_values.hpp`,
`src/core/node_values.cpp`). The reported numbers are the same as before. Regression test:
`api_values_memory_bytes_while_querying` (`tests/api/test_node_values.cpp`): one thread queries every node
instance (building both river indexes), the main thread reads `memory_bytes()` meanwhile; the count never
decreases, ends above the rows-only count and stays there. With the old code, TSan reports the same two races
on this test (checked); the test is in the `tsan` label.

**L1 (Linux TSan link failure; build).** Found before CI, in Docker: `tests/alloc_counter.cpp` replaced six
forms of `operator new` / `delete` and relied on the library forwarding the others. Clang links the static TSan
runtime with `--whole-archive`, so its `tsan_new_delete.o`, which defines all of them, is always linked, and
every form defined in both places is a multiple definition. Defining all twenty forms does not help (they all
clash then). Fix: Linux TSan builds link `-shared-libsan` with the runtime directory in the run path
(`cmake/GpusolverSanitize.cmake`); the shared runtime is interposed, as on macOS. `alloc_counter.cpp` now replaces
every form anyway (array, aligned, nothrow), so the counting no longer depends on how a standard library
forwards them. Checked in Docker: the replaced allocator links under both runtimes, counts three allocations
(scalar, array, through a container) and TSan still reports a planted race. The previous TSan runs on the box
(`eng_hybrid_query_copy.md`) used `-shared-libsan` for the same reason.

**F1 (flaky under sanitizer load; test timing, no sanitizer report).** In the second full macOS ASan run,
`app_u15_node_cache_and_prefetch` failed `CHECK(b.prefetched_count() >= pf0 + 2)`: it waited a fixed 0.5 s
(100 x 5 ms, not scaled) for two background prefetches, and the query worker was slower than that under ASan with
three test binaries running. The same test's first wait had already been widened to 5 s for a loaded VM. Fix:
both waits use `test::wait_until(5, ...)`, which scales with `GPUSOLVER_TEST_TIME_SCALE` and returns as soon as
the prefetches are in (`tests/app/test_app_u15.cpp`). The check itself is unchanged; a failing run is its test.

### 5. What only Linux CI can confirm

* x86-64 at all: the local Linux runs are arm64 (Docker); the runner is x86-64 with Ubuntu's clang 18.
* LeakSanitizer over the full suite: macOS has no LSan; the Linux fast subset ran leak-free in Docker, the slow
  entries and cases only under macOS ASan (no leak checking) so far.
* The run times: whether the fast subset and the TSan label fit their windows on a 4-vCPU runner (estimates:
  ASan build about 12 min cold, a few with ccache; fast subset about 15 min; TSan label about 15-25 min; full ASan
  about an hour), and whether `GPUSOLVER_TEST_TIME_SCALE` 4 / 10 is enough for the timing tests there.
* `vm.mmap_rnd_bits=28` on the hosted runners (not testable in Docker Desktop, whose kernel already allows TSan
  with seccomp relaxed).

Note on triggering: the workflow runs on pull requests and on push to `main` only, and `workflow_dispatch` works
once the file is on the default branch; a pushed branch runs it through a (draft) pull request.
