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
