# JobCore: worker, state machine, queues, watermark, value pass, save hook (contract C8)

Status: **frozen in W0** (gui.md §6.1 C8). Code: `src/session/` (`job_state.hpp`, `job_core.{hpp,cpp}`,
`query_queue.{hpp,cpp}`, `progress_board.{hpp,cpp}`, `solve_backend.hpp`). Consumers: E1 (worker
internals), E2 (value pass), E3 (queries), E7a (save hook), E5 (facade glue), U3 (`JobModel` via the Swift
mirror `SuiteCore.JobStateMachine`). Additive since: E7b / E7c (continuing Full saves, typed build errors, the
second drain, save generations; §3, §7), E2b (automatic value refresh, §5) and E10 / E10b (the locks command,
§3.2).

JobCore is UI-agnostic: the facade (`gs::api::Job`, live `gs::api::Solution`), the CLI and the UPI
interpreter (v0.3) drive it. One worker thread per job owns the `SolveBackend` (tree, solver, arena).

## 1. Layering

```
gs::api::Job / Solution (facade, src/api)          Swift: CxxJob / CxxSolution (SolverKit)
        |  commands (never block)  queries (block the caller, not the worker)
        v
JobCore (src/session)  --- state machine (job_state.hpp)
   |  ProgressBoard: atomic snapshot + log ring (seq, cursor)
   |  QueryQueue: pending queries, cancellation watermark
   v
SolveBackend (abstract, src/session/solve_backend.hpp)
   W0: StubBackend (src/api/stub)   E1-E3, E7a: the HU engine backend (src/session, src/spot)
```

`SolveBackend` slices and owners: build / iterate / measure / set_performance (E1), value_pass /
values_iteration (E2), resolve / navigate / line / node / chance / canonical_path (E3), save (E7a).
Every backend method may throw `std::exception`; JobCore catches everything (a C++ exception must never
reach Swift) and turns it into a `Status` / the `Failed` state with the message logged.

## 2. State machine

States (gui.md §2.3, D34 "Build allocates", so there is no Allocating state): `empty`, `building`, `ready`,
`running`, `stopping`, `stopped`, `finished`, `failed`, `closed`.

Events: **commands** from any thread (build, go, stop, set_performance, save, close) and **worker events**
(built, build_failed, limit_reached, memory_pressure, stop_done, finish_done, error).

Table (cell = next state when accepted, `!code` = rejected with that `gs::api::Code`, state unchanged). The
same table is `tests/fixtures/jobstate/transitions.json`, checked by C++ `api_job_state_table_matches_fixture`
(`job_state.hpp transition()`) and Swift `JobStateMachineTests` (`JobStateMachine.transition`):

| state | build | go | stop | set_perf | save | close | built | build_failed | limit_reached | memory_pressure | stop_done | finish_done | error |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| empty | building | !invalid_argument | empty | empty | !invalid_argument | closed | !internal | !internal | !internal | !internal | !internal | !internal | !internal |
| building | !busy | !busy | !busy | building | !busy | closed | ready | failed | !internal | !internal | !internal | !internal | failed |
| ready | building | running | ready | ready | !invalid_argument | closed | !internal | !internal | !internal | !internal | !internal | !internal | !internal |
| running | !busy | running | stopping | running | !busy | closed | !internal | !internal | stopping | stopping | !internal | !internal | failed |
| stopping | !busy | !busy | stopping | stopping | !busy | closed | !internal | !internal | !internal | !internal | stopped | finished | failed |
| stopped | building | running | stopped | stopped | stopped | closed | !internal | !internal | !internal | !internal | !internal | !internal | !internal |
| finished | building | running | finished | finished | finished | closed | !internal | !internal | !internal | !internal | !internal | !internal | !internal |
| failed | building | !invalid_argument | failed | failed | !invalid_argument | closed | !internal | !internal | !internal | !internal | !internal | !internal | !internal |
| closed | !stale | !stale | !stale | !stale | !stale | closed | !internal | !internal | !internal | !internal | !internal | !internal | !internal |

Rules behind the table:
- `!busy`: a transient state (building, stopping) or a running solve that must stop first (build, save).
- `!invalid_argument`: the command makes no sense in this state (Go without a tree, Save without a solve).
- `!stale`: the job is closed. `!internal`: a worker event in the wrong state (a bug; logged, ignored).
- Stop is idempotent outside Running; Go in Running is a no-op that accepts new targets; Build from
  Ready / Stopped / Finished / Failed rebuilds (new generation, old live Solution answers `kStale`).
- `Job::solution()` is non-null exactly in ready, running, stopping, stopped, finished
  (`solution_available()`; the same object for the life of a build generation).

## 3. Worker loop

```
loop:
  wait until: a command is pending, a query is pending, or state == running
  apply commands: build (-> do_build), performance (between batches), value-pass request
  drain ALL pending queries (each runs fn(backend) on the worker; results written by the caller's closure)
  if running:
     run one batch of k iterations, k = max(1, round(batch_ms / ms_per_iteration))   (batch_ms = 120;
       near the target with predict_checks, a time-sized batch ends at the predicted check)
     first batch of every build on a GPU backend (also a continuation): phase "warming GPU"
     drain ALL pending queries again (E7c: queries that arrived during the batch are answered before the check)
     measure the stop metric (the primary one, or seat N's gain with Targets::target_seat, E10) every check_every (10) iterations, and once the metric is
       <= fine_ratio (1.5) x target while measuring has used <= measure_budget (10%) of the run time
       and the predicted check is due (JobCoreOptions::predict_checks, default true, check_schedule.hpp;
       with predict_checks = false: after every batch); append to the trace (<= 4096 points)
     maybe run an automatic value pass (E2b, set_value_refresh; never on a warming, stopping or check batch, §5)
     targets: metric <= target -> limit_reached ("accuracy reached"); iteration >= max -> "max iterations";
       elapsed >= max_seconds -> "max seconds"; memory pressure -> "memory pressure" (stopped, resumable)
  stopping: run one value pass, then a final measurement (so it carries the pass's EVs), then stop_done
     ("Stopped: user.") or finish_done ("Finished: <reason>."), then a "Results: ..." line
  publish progress (seq += 1)
```

- **Build** (`do_build`): phases `tree` then `allocating`; logs `Allocated <n> MB` and `Build tree OK!`
  (Pio's wording) on success, publishes `Progress::iteration = backend->iteration()` at `kReady` (0 for a
  fresh tree, the saved iteration for a continued Full save; wave A integration `6114d2f`, `v02_wave_a.md
  §3.2`), and logs the exception text on failure (`build_failed`, `Progress.error`). Since E7c the error is
  typed: a `BuildError` carries its own code (file refusals `kIo` / `kFormat` / `kUnsupported`, an unknown
  engine `kNotFound`), `std::invalid_argument` (a wrong spot or option) is `kInvalidArgument`,
  `std::bad_alloc` is `kOutOfMemory` ("Build failed: out of memory"), anything else `kInternal`. A
  `BuildRequest` may carry a `prepare` step that runs on the worker before the backend is created:
  `Job::build_from_file` reads the file's header there, so its refusals arrive through `Progress::error`
  like any build error (gui_contracts.md §4.10). The backend the factory makes may route the build to
  another one (`SolveBackend::route`, asked once before `build`; nlhe_mccfr sends a three-way postflop spot to
  the MC14 backend): JobCore then builds, runs and queries only that one (health1.md).
- **Predicted checks** (`eng_gpu_br.md §5`): near the target, `CheckSchedule` (`src/session/check_schedule.hpp`)
  predicts the crossing from two power-law windows since DCFR's last average restart (4^k) and stops at
  iteration 4^k before the next restart. A time-sized batch (`batch_ms`) ends at the predicted check so it
  cannot overshoot a restart; `fixed_batch` (fixtures, tests) keeps exact batches. A new Go target measures at
  once.
- A query waits at most one batch (S3 ~0.12 s, S4 ~0.3 s) plus a value pass only if it asked for fresh
  values. Since E7c the second drain answers queries that arrived during a batch before that batch's check (a
  best response, ~220 ms on S4), so a check no longer adds to the wait; queries never change the solver
  state, so iterations and check numbers stay bitwise the same (gui_s3b.md, "Failures" 2; the S4 re-measure is
  v02_wave_b.md §7 item 1). Commands never wait for a batch.
- **Time** (E1, E2b): `elapsed_s` is the wall time of iterations **plus** measurements **plus** any value pass
  (automatic, manual `request_value_pass`, or query-triggered `allow_stale_values = false`) run by the worker
  while the job is `kRunning` (the UI's clock and the `max_seconds` limit); value passes while paused (`kReady`,
  `kStopped`, `kFinished`) do not count, and simulated mode counts iterations only. In-run value pass time is
  excluded from `measure_budget`'s denominator. `eta_s` comes from a power-law fit
  (log metric vs log iteration) over the last 6 trace points, times the measured s/iteration including the
  measurement share; −1 while unknown (< 3 points, not decreasing, or > 10^7 iterations away).
- **Metrics** keep the `at_iteration` the backend set (the HU backend's `ev_seat<s>` carry the value pass's
  iteration); JobCore fills it only when 0. The log uses Pio's wording when the backend reports
  `exploitability_chips` and `exploitability_pct`: `Go: target 0.3, max 1000 iterations`,
  `Warming GPU... done in 1.2 s`, `t=  12.3 s  it   120   exploitable for 0.412 chips (0.75% pot)   EV a / b @
  it n`, and after Stop / Finish `Results: <s> | EV seat0 | EV seat1 | MES seat0 | MES seat1 | exploitable
  for ...`. Other engines keep the generic `<primary metric> <value>` line.
- **Performance** (`set_performance`, between batches; at Build from `EngineOptions.perf` / `threads`): the
  HU backend maps Default (`kBalanced`) to all cores at user-initiated, `kBackground` to all cores at
  utility, `kMax` to user-interactive (bench's setting); `threads` > 0 caps the count. The worker thread is
  the pool's participant 0 and sets its own QoS to the same class. Changing either never changes results
  (`api_solver_runtime_threads_deterministic`).
- **Deterministic mode** (fixture dumps and tests only; the app never sets it): `JobCoreOptions::fixed_batch`
  > 0 makes every batch exactly that many iterations, and `simulated_ms_per_iteration` > 0 replaces the clock
  (elapsed = iterations × it, build time 0 s), so progress, traces and log lines are byte-reproducible. The
  internal engine id `hu_postflop_fixtures` (stub, batches of 10, 8 ms) is what `dump_fixtures` uses.
- **Lifetime**: the facade holds one `shared_ptr<JobCore>`, the worker thread another. Releasing the last
  facade reference calls `shutdown()`: the worker frees the backend and exits on its own thread; nothing
  ever joins from the releasing thread (Swift may release on any thread). `close()` frees the arena now.

### 3.1 The HU engine backend (E1 / E2)

`src/session/hu_backend.{hpp,cpp}` (`HuBackend`, library `gpusolver_hu`) implements `SolveBackend` for the
heads-up postflop engine; E5 registers it in the facade.
- **Build** (D34: Build allocates): `tree` = compile the spot (an injectable `HuSpotCompiler`; E1 ships an
  interim gs.spot/1 reader, `hu_spot.cpp`, that E4 replaces), the `ActionTree` and the hands; `allocating` =
  the solver (arena, tables, pool) and the `ValueEvaluator` (its flop / turn value rows included). Logs
  `Building tree... <decisions per street>; <n> river boards` before the allocation starts (the board count
  from `enumerate_river_boards`, equal to the layout's), then `Allocating (<backend>)...`; JobCore adds
  `Allocated <size> (...) in <s> s` when the solver exists. Engine options (`EngineOptions.engine_json`): `backend` `hybrid` (default) | `cpu`,
  `isomorphism`, `gpu_fraction`. A hybrid that cannot start (no Metal device, arena over the GPU's buffer
  limit, any `std::runtime_error`) falls back to `cpu` with the log line `hybrid unavailable (<why>); using
  cpu`; spot errors (`std::invalid_argument`) and out of memory fail the build. The fallback happens only at
  Build: a GPU error during iterations fails the job (`Progress.error`).
- **measure()**: one best response per iteration (cached), giving `exploitability_pct`,
  `exploitability_chips`, `mes_seat0/1`; `ev_seat0/1` come from the last value pass with that pass's
  `at_iteration` (a measurement does not pay for an average-profile traversal).
- **value_pass()**: `ValueEvaluator::value_pass()` (one average-profile traversal per player on cpu /
  hybrid, capturing every flop and turn node; nodeview.md §5) and the root seat EVs.
- **needs_warmup()** = the hybrid with the GPU enabled. **save()** writes Standard and Full files (E7a,
  E7b; §7). **build_from_file** continues a Full save on `cpu` or `hybrid` (E7c), restores the file's
  `tree_provenance` (E8b) and re-applies its `locks` section after restoring the state, logging
  `Restored <n> node lock(s): <m> locked rows` (E10; gsol_format.md §4.6). Any build drops the previous
  locks.
- **Queries** (interim, `hu_queries.cpp`): canonical engine paths only (no isomorphic remapping, no Pio-id
  parsing); headers, frequencies, strategy, reach and the C5 value fields. E3 replaces resolve / navigate /
  line / node / chance / canonical_path and keeps `fill_values()`.

The G-QoS harness (`tools/gqos`, gui.md §3.6) drives a `HuBackend` job: interleaved rounds over the
performance configurations, iterations/s per window, a simulated user-interactive 60 Hz thread (p95 frame
interval) and a 1 Hz navigation load (p95 latency). `api_gqos_harness_smoke` is its test hook. It runs
on macOS and Linux (Linux timers via clock_nanosleep, nice-based classes; gui_s3b.md, "Linux / CUDA results").

### 3.2 Node locks (E10, E10b)

`JobCore::locks(doc, apply)` serves `Job::check_locks` (apply = false) and `apply_locks` / `clear_locks`
(apply = true; gui_contracts.md §4.13). It runs on the worker through the query queue (epoch 0). Refused with
`kBusy` while Building, and for an apply while Running or Stopping (checked again on the worker, since a Go may
be accepted meanwhile); `kInvalidArgument` without a built tree; `kStale` after close. After an applied
change the locked game is another game: the worker clears the check schedule, measures the metrics at once
(when the iteration is > 0) and seeds the stop metric from them (the primary metric, or seat N's
`gain_pct_seat<N>` when `Targets::target_seat` is 0 / 1), publishes them, and logs one of:

- `Locks cleared` (no locks left, or nothing set);
- `Set strategy on <n> row(s) across <i> instance(s) (unlocked)` (only `"lock": false` entries, E10b);
- `Locked <l> node(s): <i> instance(s), <r> rows`;
- `Locked <r> row(s) and set <u> unlocked row(s) across <i> instance(s)` (both kinds).

A Go that changes `target_seat` re-seeds the stop metric from the last measured metrics and clears the check
schedule; the Go log line adds `, seat N's gain`. `values_iteration` does not move on a lock change, so
views re-query after an applied lock (v02_e10_integration.md §3.2, open issue 12 in §6).

## 4. Query queue and the cancellation watermark (D7)

`QueryQueue` (src/session/query_queue.hpp):
- `submit(epoch, work)` blocks the caller until the worker (or the inline executor for loaded solutions)
  ran `work`, or returns `kCancelled` / `kStale` without running it.
- `cancel_before(epoch)` raises the **watermark** monotonically (lower values are ignored). Every entry with
  `0 < epoch < watermark` is answered `kCancelled` at once: queued entries are woken and removed, later
  submissions are refused without queuing. Epoch 0 is never cancelled (internal queries, save).
- `drain()` runs every pending entry (called by the worker at each batch boundary).
- `set_inline(true)` (loaded / stopped solutions) runs work on the caller's thread, serialized.
- `close(code)` answers everything pending and refuses new work (`kStale` on rebuild / close).

Swift pattern (SolverKit `CxxSolution`): each query takes a fresh epoch from an atomic counter;
`navigate` first calls `cancel_before(epoch)` (latest wins: a ⌘↓ burst cancels the older navigations);
cancelling the calling Task calls `cancel_before(epoch + 1)`. Required latency: a query below the watermark
returns `kCancelled` in < 1 ms while a batch is running, queued or new (gui.md §3.10).

## 5. Value pass

`request_value_pass()` (Refresh, ⇧⌘R): one pass at the next batch boundary, or immediately when not
running. A query with `allow_stale_values = false` and stale values triggers the same pass before it is
answered. The pass is ~one iteration of work (E2); it sets `values_iteration`. Stop / Finish always run one
pass before `stopped` / `finished`, so a stopped solution has fresh values. After every drain the worker
republishes `Progress.values_iteration` when a query's pass changed it. Any value pass executed while the job is
`kRunning` (automatic refresh via `set_value_refresh`, manual `request_value_pass`, or a query with
`allow_stale_values = false`) counts toward `Progress::elapsed_s` and `Targets::max_seconds`; passes while not
running do not (`gui_contracts.md §4.12`). **Automatic refresh (E2b):** `Job::set_value_refresh` (validated
`ValueRefreshOptions`, applied at the next batch boundary) lets the worker run a pass on its own while
running, after a batch; never on the warming batch, while stopping, or just before a predicted check.
`Progress::auto_value_pass*` report its time and share; the rules are in gui_contracts.md §4.12.
Note: C1's `gs::api::Job` does not expose `request_value_pass` yet (gui.md Appendix B, W0 deviations);
SolverKit uses the `allow_stale_values = false` route until E5 adds it.

## 6. Progress board

`ProgressBoard::update(fn)` mutates the snapshot under a lock and bumps `seq`; `append_log(line)` keeps the
last 10,000 lines with absolute cursors. `progress(cursor)` copies the snapshot with the log lines after
`cursor` and the new cursor (µs; Swift polls at 10 Hz, D5). `wait_progress(after_seq, timeout)` (v0.3 CLI)
blocks until `seq > after_seq`.

**State order (fix, 2026-12-09).** The state reaches the board in the order of the transitions: `publish_state`
reads `state_` and updates the board under the job's lock (lock order: the job's lock, then the board's; the
board never calls back). It used to read the state under the lock and update the board after releasing it, so
two publishers could cross: a Build's command thread, preempted after reading `kBuilding`, published it after the
worker had already failed the build and published `kFailed`, and `Progress` showed `kBuilding` with no phase
until the next command, while `state()` said `kFailed`. A build refused at once on a loaded machine hit it: the
first job of `gpusolver_mccfr_tests mc14_api_three_way_flop` (no abstraction: refused at once) stalled
in 21 of 200 runs at load 25-30 on 16 threads (0 of 80 with the fix), which looked like a lost wakeup at job
start (worker and launcher asleep; both were idle, the worker after the failed build). The kernel's private
futex hash was ruled out (8 of 60 stalled with the process on the global hash). The window needs the command
thread delayed for the whole failed build, which the cold first job of a fresh process on a loaded machine gives
and back-to-back jobs in one warm process did not (0 stalls in 11,000 failing builds before the fix), so the
test holds it there: `api_job_core_state_reaches_progress_in_order` (`JobCoreOptions::on_publish_state`, a test
hook, keeps the command thread 200 ms between reading the state and publishing it; fails before the fix).

## 7. Save hook (E7a)

`save(file, mode, generation)` is accepted in stopped / finished only (table column `save`). Since E7c a
non-zero `generation` (the build generation of the live `Solution` that saves) is refused with `kStale` when
the job was rebuilt or closed since, so a stale document never saves another build's solve. It runs on the worker
through the query queue with epoch 0 (never cancelled), blocking the caller, and calls
`SolveBackend::save(file, mode, SaveContext{progress, solution_id})` with a fresh UUIDv7 `solution_id`.
The backend writes `gs.sol/1` (docs/design/gsol_format.md) atomically (temp file + rename). v0.1 supported
`kStandard` only; v0.2 (E7b, `v02_e7b.md`) added `kFull` (regrets + cumulative strategies in f32 with CRC-32)
and optional summary/value sections, E8b / E10 the `tree_provenance` and `locks` sections, while `no-rivers`
and `no-turns` still return `kUnsupported`. Save As of an opened file is `Solution::save` (E7c), which needs no
job (gsol_format.md §5 rule 5). E7a's
implementation for the HU engine is
`solfile::save_solve(file, mode, solver, isomorphism, spot_json, spot_key, ctx, backend, options_json)`
(`src/gsol/hu_solution.hpp`): the live backend (E1) calls it from `SolveBackend::save`; the provenance comes
from `ctx.progress` (metrics, trace, elapsed). `tests/api/engine_test_backend.hpp` shows the wiring and
`api_gsol_e7a_save_on_worker` runs it through the worker.

## 8. Iso resolver

`SolveBackend::resolve(path)` returns `PathResolution{status, display_path, resolved_path, suit_perm}`
(node_paths.md §2): the composition of suit swaps along the path, display suit -> solved suit. Queries use
it to read the solved instance and to scatter per-hand data back to display suits. E3's implementation is
`nav::Navigator` (`src/nav/navigator.hpp`): the HU backend constructs one over its solver
(`Navigator(solver, root_board, isomorphism, meta)`, plus `set_value_source` for values) and forwards
`resolve`, `navigate`, `line`, `node`, `chance` and `canonical_path` to it (`node` / `navigate` take the current
iteration).

## 9. Sampled engines (MCCFR addendum, MC0)

The N-seat MCCFR engines (docs/design/mccfr.md) run behind JobCore unchanged; the state table and its
fixture stay. What changes is in mccfr.md §8: `iterate(n)` runs n **rounds** of `traversals_per_iteration`
MCCFR iterations; `iterate()` is bitwise deterministic in the engine's `deterministic` mode (and at one
thread) and **statistical** in its `hogwild` mode (user decision 2026-12-07, preflop_scope.md §9.1 #7), which
amends §3's "changing the thread count never changes results" for that mode only; `measure()` returns the
cheap estimates (`avg_pos_regret_mbb`, `samples`, `ev_seat<s>`); and MC6 adds an autosave hook
(`SolveBackend::checkpoint`, a Full gs.sol/2 written between batches while Running, without a state change).
The internal engine id `nlhe_mccfr_fixtures` (the stub with batches of 10 and 8 ms per iteration) is what
`dump_fixtures --mccfr` uses.
