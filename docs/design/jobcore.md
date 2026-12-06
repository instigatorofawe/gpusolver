# JobCore: worker, state machine, queues, watermark, value pass, save hook (contract C8)

Status: **frozen in W0** (gui.md §6.1 C8). Code: `src/session/` (`job_state.hpp`, `job_core.{hpp,cpp}`,
`query_queue.{hpp,cpp}`, `progress_board.{hpp,cpp}`, `solve_backend.hpp`). Consumers: E1 (worker
internals), E2 (value pass), E3 (queries), E7a (save hook), E5 (facade glue), U3 (`JobModel` via the Swift
mirror `SuiteCore.JobStateMachine`).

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
     run one batch of k iterations, k = max(1, round(batch_ms / ms_per_iteration))   (batch_ms = 120)
     first batch on a GPU backend: phase "warming GPU"
     measure the primary metric every check_every (10) iterations, after every batch once the metric is
       <= fine_ratio (1.5) x target; append to the trace (<= 4096 points)
     targets: metric <= target -> limit_reached ("accuracy reached"); iteration >= max -> "max iterations";
       elapsed >= max_seconds -> "max seconds"; memory pressure -> "memory pressure" (stopped, resumable)
  stopping: run one value pass, then stop_done ("Stopped: user.") or finish_done ("Finished: <reason>.")
  publish progress (seq += 1)
```

- **Build** (`do_build`): phases `tree` then `allocating`; logs `Allocated <n> MB` and `Build tree OK!`
  (Pio's wording) on success, the exception text on failure (`build_failed`, `Progress.error`).
- A query waits at most one batch (S3 ~0.12 s, S4 ~0.3 s) plus a value pass only if it asked for fresh
  values. Commands never wait for a batch.
- **Deterministic mode** (fixture dumps and tests only; the app never sets it): `JobCoreOptions::fixed_batch`
  > 0 makes every batch exactly that many iterations, and `simulated_ms_per_iteration` > 0 replaces the clock
  (elapsed = iterations × it, build time 0 s), so progress, traces and log lines are byte-reproducible. The
  internal engine id `hu_postflop_fixtures` (stub, batches of 10, 8 ms) is what `dump_fixtures` uses.
- **Lifetime**: the facade holds one `shared_ptr<JobCore>`, the worker thread another. Releasing the last
  facade reference calls `shutdown()`: the worker frees the backend and exits on its own thread; nothing
  ever joins from the releasing thread (Swift may release on any thread). `close()` frees the arena now.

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
pass before `stopped` / `finished`, so a stopped solution has fresh values.
Note: C1's `gs::api::Job` does not expose `request_value_pass` yet (gui.md Appendix B, W0 deviations);
SolverKit uses the `allow_stale_values = false` route until E5 adds it.

## 6. Progress board

`ProgressBoard::update(fn)` mutates the snapshot under a lock and bumps `seq`; `append_log(line)` keeps the
last 10,000 lines with absolute cursors. `progress(cursor)` copies the snapshot with the log lines after
`cursor` and the new cursor (µs; Swift polls at 10 Hz, D5). `wait_progress(after_seq, timeout)` (v0.3 CLI)
blocks until `seq > after_seq`.

## 7. Save hook (E7a)

`save(file, mode)` is accepted in stopped / finished only (table column `save`). It runs on the worker
through the query queue with epoch 0 (never cancelled), blocking the caller, and calls
`SolveBackend::save(file, mode, SaveContext{progress, solution_id})` with a fresh UUIDv7 `solution_id`.
The backend writes `gs.sol/1` (docs/design/gsol_format.md) atomically (temp file + rename). v0.1 supports
`kStandard` only; other modes return `kUnsupported`. E7a's implementation for the HU engine is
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
