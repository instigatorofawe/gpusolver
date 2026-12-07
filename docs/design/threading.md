# Threading layer for M4 (multithreaded CPU backend) and M6 (hybrid)

Status: implemented 2026-12-05 on branch `threading`. Numbers were measured on the M4 Pro dev machine
(8 P + 4 E cores) while other agents were using it (load average 0.6–3.6 during the final run), so they
are **indicative**: backends were interleaved round by round and the minimum over rounds is reported. The
orchestrator should re-run `build/bench/thread_bench` (also with `--pool-qos utility`) and
`build/bench/gpu_completion_bench` on an idle machine. Review round 1 added: exception safety for team
bodies that catch an item's exception (§2), grain overflow fixes (§2), the master-only caveat on the
empty-call figure (§3.1), the narrow-level cost of 12 threads (§3.4), pool QoS (§3.6), and the GPU
completion path for M6 (§5.2).

## 1. What is here

| File | Contents |
|---|---|
| `include/gpusolver/thread_pool.hpp`, `src/core/thread_pool.cpp` | `gs::ThreadPool` (`parallel_for`, `team` with `Team::for_each` / `single` / `barrier`, per-worker scratch), `cpu_topology()`, `set_current_thread_qos()`, `set_current_thread_time_constraint()`, `default_thread_count()` |
| `tests/test_thread_pool.cpp` | 17 tests: coverage (every index once, several sizes / grains including `SIZE_MAX` / thread counts, spin and block modes), ranges ending at `SIZE_MAX`, repeated calls, scratch layout, team levels, late and randomly delayed participants, empty levels and `single`, barrier counts, nested calls, exceptions in `parallel_for` and in teams (including a body that catches its own item's exception and carries on), concurrent masters, no allocation per call |
| `bench/thread_bench.cpp` | overhead, regret-matching level, many small levels, terminal kernels, P vs E cores, M6 feeder thread; against GCD `dispatch_apply` and a mutex + condition-variable pool. `--pool-qos utility` runs everything with the pool (and master) at utility QoS |
| `bench/gpu_completion_bench.mm` | M6: how quickly a real-time feeder learns that a command buffer finished (completion handler, `waitUntilCompleted`, `status` polling, `MTLSharedEvent` polling / waiting, pre-committed buffers released by a CPU-signalled event) while the pool saturates the cores, at pool QoS user-interactive / user-initiated / utility (§5.2) |

The pool itself is core library only (no Metal). No solver, tree or kernel code was changed.

## 2. API

```cpp
gs::ThreadPool pool({.num_threads = 0 /* = 12 */, .scratch_bytes = 64 << 10});
// Participant 0 is the calling thread; workers 1..N-1 are created once, in the constructor.

pool.parallel_for(0, n, /*grain, 0 = auto*/ 0, [&](size_t i, int w) { ... });           // per index
pool.parallel_for(0, n, 0, [&](size_t b, size_t e, int w) { float* s = pool.scratch_as<float>(w); ... });

pool.team([&](gs::Team& t) {          // body runs once on each of the N participants
  for (const auto& lv : levels) t.for_each(0, items(lv), 0, [&](size_t i, int w) { ... });  // one level
  t.single([&] { ... });              // one item: serial code between levels
  t.barrier();                        // full barrier (rarely needed)
});
```

* **`parallel_for`** returns when every index has run. Chunks of `grain` indices are claimed with one
  `fetch_add` each (dynamic scheduling). Workers that are slow to wake simply miss the call; the master
  only waits for workers that actually joined.
* **`Team::for_each`** is one *level*: a dynamic loop shared by the participants, returning once every
  item of the level has finished. It is **not** a barrier between participants: a participant that arrives
  after the level finished skips it. Item writes of level `l` happen-before everything after
  `for_each(l)` on every participant. All participants must make the same sequence of `for_each` /
  `single` / `barrier` calls. Code outside them runs unsynchronized and should only touch
  participant-private data.
* **Scratch**: `scratch(w)` / `scratch_as<T>(w)` / `Team::scratch()`: one block per participant, sized
  at setup (`scratch_bytes`, or `resize_scratch()` before solving), 128-byte aligned and padded to whole
  128-byte lines (the M-series cache line), zero-filled and committed at setup.
* **Nested calls** (from inside any body, on any participant) run inline on that participant with the same
  worker index, so scratch indexing stays valid. A nested `team` is a team of one.
* **One master at a time**: `parallel_for` / `team` can be called from any thread, but a second concurrent
  caller gets `std::logic_error`. A body may drive a *different* pool.
* **Errors**: the first exception thrown by a body is captured and rethrown from the outer call on the
  master after every participant has left. In `parallel_for`, chunks not yet started are skipped. In a
  `team`, the region is broken as soon as an exception leaves an item of `for_each` / `single` (or leaves
  the team body): participants waiting in, or later reaching, `for_each` / `single` / `barrier` unwind
  with an internal exception, so nobody deadlocks; later exceptions are dropped. The item's exception
  still propagates out of `for_each` / `single` on the participant that ran it, and the body may catch
  it, but the region stays broken: that participant's next `for_each` / `single` / `barrier` unwinds as
  well, and `team` rethrows the item's exception on the master even if the body caught it. (Breaking at
  the item, not when the exception leaves the body, is what makes catch-and-continue safe: the thrower's
  claimed chunks are never reported done, so its level could otherwise never complete. Tested, for
  `for_each` and `single`.) The pool is usable afterwards (tested). A body must not swallow the internal
  unwind (`catch (...)` must rethrow).
* **Items must not use the enclosing `Team`**: an item body must not call `for_each` / `single` /
  `barrier` on the `Team` that is running it (it would desynchronize that participant's level count).
  Calling the pool from an item is fine: it runs inline (nested call).
* **Grain**: any grain is accepted; it is clamped to the range length (`SIZE_MAX` means "one chunk"), and
  chunk ends are computed without overflow, also for ranges ending at `SIZE_MAX` (tested).
* **No allocation per call** (tested with a counting `operator new` hook plus `malloc_zone_statistics`
  over 500 × (2 `parallel_for` + 1 team of 5 levels and a barrier), in spin and block modes). The
  only allocations happen at construction, in `resize_scratch()`, and on the exception path.

## 3. Decisions

### 3.1 Own pool, not GCD or a condition-variable pool

Same work and the same chunk-claiming code in all three; only the wake/wait machinery differs.

| µs, 12 threads (spinning pool) | own pool | GCD `dispatch_apply` (USER_INTERACTIVE) | mutex + condvar |
|---|---|---|---|
| empty call, n = 12 (master-only, see below) | 0.14 | 0.31 | 35 |
| first call after workers slept (median) | 23 | 33 | 59 |
| regret-matching level, 2,000 boards (serial 791) | **99** | 144 | 137 |
| 200 levels × 48 items, per level (serial 19.6) | **5.8** | 20.8 | 49 |
| 200 levels × 192 items, per level (serial 76) | **13.5** | 64 | 59 |
| terminal kernels (showdown ns/terminal) | 45.7 | 46.1 | 46.5 |

For big work units (terminal kernels: ~25 µs per board) every backend is the same. For the shapes CFR
levels actually have (hundreds of ~0.4 µs items, back to back), GCD and the condvar pool lose 1.4–5×: GCD
does not keep its threads hot between short applies (at W = 192 and 12 threads it reaches 10%
efficiency), and the condvar pool pays a futex wake and a mutex hand-off per worker per call. GCD's
empty-call number looks good only because the calling thread runs every empty iteration before any worker
wakes. The same is true of the pool's own empty-call figure (0.14 µs at 12 threads): with an empty body
the master runs all 12 chunks itself before any spinning worker joins (the review measured workers
running 0–0.1% of the chunks in such runs). **The cost of a fork-join that actually reaches the workers
is about 1 µs at 12 threads**: the team barrier and empty team level (0.8–1.0 µs, §4 section 1), and the
smallest levels of section 3 (2–3 µs for 12 items of 0.4 µs). GCD also cannot run a `team` (iterations
may not all run concurrently, so a barrier can deadlock), and its threads come and go, which re-triggers
lazy per-thread setup such as the `thread_local` buffer in `showdown_scan` (allocated by dyld on a
thread's first call). **GCD is kept only as a baseline in the bench.**

### 3.2 Waiting: spin, then block on the address

Idle workers spin for `spin_ns` (default 100 µs) on the job word with an `isb` pause, then block with
`std::atomic::wait` (libc++ → `__ulock_wait`). A sleeper count lets the master skip `notify_all` (a system
call) when nobody sleeps. Level waits and the barrier use the same scheme.

* Spinning matters for back-to-back levels: the regret-matching level takes 99 µs with spinning workers vs
  124 µs with `spin_ns = 0` (workers block between calls and are woken every time).
* 100 µs covers the gap between consecutive levels and between the passes of an iteration, but workers
  stop burning cores soon after a solve pauses. The cold-call cost (workers asleep) is ~7 / 16 / 23 µs at
  4 / 8 / 12 threads: the kernel wakes them one after another.

### 3.3 Team levels complete on items, not on arrivals

The first version of `Team::for_each` ended with a barrier. Under load (load average ~11 from other
agents) a 12-thread team then took **117 µs per level** for 12 one-board items, against 3.3 µs for
per-level `parallel_for`: every level waited for the most recently descheduled thread. Now a level ends
when its *items* are done (a done counter; the participant that completes the last chunk advances the
level), and a late participant skips finished levels. One straggler can still hold up the end of `team`
(which waits for all N to run the body once), but not every level.

Claiming must not let a late participant take a chunk index of a *later* level. A CAS on a
`(level, cursor)` word does that, but costs too much under contention: 85 µs vs 17 µs per level for 192
items of 0.4 µs at 12 threads (`fetch_add` is executed at the cache; a failed CAS retries the line
transfer). The final protocol keeps `fetch_add`:

* level `l` claims from cursor slot `l & 1`;
* a participant registers in the slot's in-flight counter, re-checks that `l` is still current
  (seq_cst on both sides), claims with `fetch_add` until the cursor passes the end, and unregisters;
* the participant that finishes level `l` resets the slot for `l + 1` (last used by `l − 1`) only once its
  in-flight count is zero, then publishes `l + 1`;
* done counts are added once per participant per level, not per chunk;
* an empty level is one no-op chunk, so it completes the same way.

Measured with 0.4 µs items (µs per level; `ideal` = items / threads × 0.4):

| threads × items | items-complete levels with CAS claims (intermediate) | final team | per-level `parallel_for` | ideal |
|---|---|---|---|---|
| 8 × 48 | 9.6 | 4.6 | 4.6 | 2.4 |
| 12 × 48 | 22.4 | 5.7 | 5.4 | 1.6 |
| 12 × 192 | 85.0 | 18.5 | 18.8 | 6.4 |

The remaining gap to ideal is the shared claim counter: at 12 threads every claim moves one cache line
between clusters (~60–90 ns, measured indirectly). Chunks should therefore be ≥ a few µs; see the grain
sweep in §4.

`team` and per-level `parallel_for` now cost the same (§4, section 3). The team saves the master's
publish/close round trip and lets participants run straight into the next level; `parallel_for` is simpler
to use. Both are fine for M4.

### 3.4 Thread count and core types: default all 12

macOS does not pin threads to cores; QoS steers them. Workers run at `QOS_CLASS_USER_INTERACTIVE`. With
four threads: user-interactive and utility both land on P-cores when they are free (384 ns per terminal
per thread); background (E-cores only) gives 770–1054 ns, i.e. an E-core is worth 0.36–0.5 of a P-core
here (it varied between runs). Dynamic scheduling absorbs the difference, so the E-cores add throughput:

| speedup over serial | 4 | 8 | 10 | 12 threads |
|---|---|---|---|---|
| regret-matching level (2,000 boards) | 3.7 | 7.0 | 7.6 | **8.0** |
| showdown_scan<8> (1,176 boards × 64) | 3.8 | 7.2 | 7.5 | **7.9** |
| fold_scan<8> | 3.7 | 6.6 | 6.6 | **6.7** |

8 → 12 threads: +13% regret matching, +10% showdown, +3% fold (fold is closer to memory-bound).
postflop-solver measured +13% for the same step (PLAN §3a). **`default_thread_count()` = all cores (12).**

The gain is for large levels and terminal passes. **Narrow levels do not gain from 12, and lose a little**
(§4 section 3, team `for_each`, µs per level at 8 vs 12 threads; review re-run in parentheses): W = 12:
2.1 vs 2.7 (2.1 vs 2.8); W = 48: 4.9 vs 5.8 (5.0 vs 6.0); W = 192: 13.2 vs 14.2 (13.4 vs 13.6); W = 768:
45.7 vs 44.8 (46.1 vs 44.1). The 4 extra claimers add contention on the claim counter and the E-cores
finish their last chunk late. Turn levels inside 4-turn-card chunks (tens of nodes × 4 boards, §5.1) fall
in that range. The cost is small (the ~2,100 levels per iteration add a few ms, against hundreds of ms of
node and terminal work that does gain from 12), so the default stays 12. A per-level participant cap
(e.g. `for_each(..., max_participants)`, where participants with a higher index skip the level) would
remove it; not implemented, because it makes a level's completion depend on specific participants
arriving, which gives up the straggler tolerance of §3.3, and the gain (~1 µs per narrow level) needs an
idle-machine measurement to be worth that. If M4 profiles show narrow levels, process the turn levels of
several chunks together first (§5.1).
The regret-matching level reaches ~280 GB/s at 12 threads, above the 211 GB/s STREAM figure, because the
28 MB working set is mostly served from the two 16 MB P-cluster L2s and the SLC.

**Other platforms (2026-12-07).** `default_thread_count()` is the platform layer's logical CPU count
(`cpu_topology().logical_cpus`: `hw.ncpu` on macOS; on Linux the CPUs the process may use, capped by a cgroup
quota), so on an SMT x86 machine it counts hardware threads, not cores. On the Linux box (Zen 5, 8 cores /
16 threads) the `cpu` backend on S3 is DRAM-bandwidth bound: the memory system saturates at 6–8 threads, and
8 threads give the 16-thread speed at half the CPU time; SMT adds nothing there (eng_cpu_x86.md §3.4). Smaller
spots whose state fits in L3 may still gain from SMT, so the default is unchanged. A default of physical cores
for `cpu` on x86 is a proposal for the user, not decided (eng_cpu_x86.md §8 item 2). The GUI's Default
profile keeps all cores (gui.md decisions 2 and 19).

### 3.5 The master participates

The calling thread is participant 0 and works like any worker; a pool of N runs N − 1 OS threads. The
caller should set its own QoS to match the pool's (`set_current_thread_qos(opts.qos)`); the pool does not
change the caller's QoS.

### 3.6 Pool QoS: user-interactive by default, utility next to Metal or a GUI

The workers' QoS (`ThreadPoolOptions::qos`) decides who else can run while the pool saturates the
machine. Twelve busy user-interactive workers starve every other user-interactive thread for milliseconds:
the review's `dispatch_async` probe, the user-interactive feeder of §5.2, and Metal's own submission and
completion threads (which run at user-interactive QoS: measured inside a completion handler). At
**utility** QoS the throughput is the same within noise (two interleaved process runs each,
`thread_bench --quick --pool-qos utility` vs default, 12 threads: regret-matching level 99.5 / 113.6 vs
99.8 / 99.5 µs; showdown 46.3 / 46.8 vs 46.6 / 46.1 ns per terminal; fold 31.9 / 31.7 vs 33.2 / 33.5;
section 3 levels within 0.4 µs; section 5 already showed utility = user-interactive at 4 threads), and
those threads are no longer starved (§5.2). Cold calls (workers asleep) are ~5–8 µs slower at utility
(12 threads: 34–36 vs 26–32 µs), which only matters after the pool was idle for over 100 µs.

The default stays user-interactive because that is what M4 was measured with and nothing else needs the
cores in a pure CPU solve. **M6 (and a future GUI process) should use `kUtility`** for the pool and the
master. If the idle-machine re-run confirms equal throughput, making utility the default is the simpler
rule (§6).

## 4. Measurements (`build/bench/thread_bench`, final run)

Section 1, empty-call overhead, µs per call (spinning pool, min over rounds; cold = median, workers asleep).
The `n = threads` column is **master-only**: with an empty body the master runs every chunk before a
spinning worker joins, so it measures the call path, not a fork-join. The team barrier and empty team
level columns (~1 µs at 12 threads) are the real cost of getting all participants through a sync point:

| threads | pool, n = threads | pool, n = 2,000 auto grain | pool cold | team barrier | team empty level |
|---|---|---|---|---|---|
| 4 | 0.06 | 0.53 | 6.9 | 0.15 | 0.20 |
| 8 | 0.13 | 1.53 | 16.4 | 0.49 | 0.61 |
| 12 | 0.14 | 4.58 | 23.3 | 0.88 | 0.94 |

(n = 2,000 with an empty body is the worst case for the claim counter: 100 claims by 12 spinning threads.)

Section 2, regret matching + reach × σ in Eigen, 500 hands × 3 actions, arena-like
`[board][action][512]` blocks, 2,000 boards (one level): serial 791 µs (395 ns per board); 12 threads
99 µs. Grain sweep at 12 threads, µs per level: grain 1: 174, 4: 115, 16: 104, auto (20): 99, 64: 133,
167: 202. Auto (about 8 chunks per participant) is the best; grain 1 loses 75% to claim contention.

Section 3, 200 levels of W one-board items (µs per level, efficiency vs serial in parentheses):

| threads | variant | W = 12 | W = 48 | W = 192 | W = 768 |
|---|---|---|---|---|---|
| 1 | serial | 4.8 | 19.6 | 75.8 | 305 |
| 8 | pool `parallel_for` per level | 2.4 (25%) | 5.2 (47%) | 13.4 (71%) | 43.9 (87%) |
| 8 | pool team `for_each` | 2.1 (29%) | 4.9 (50%) | 13.2 (72%) | 45.7 (83%) |
| 12 | pool `parallel_for` per level | 3.0 (13%) | 5.8 (28%) | 13.5 (47%) | 44.1 (58%) |
| 12 | pool team `for_each` | 2.7 (15%) | 5.8 (28%) | 14.2 (45%) | 44.8 (57%) |
| 12 | GCD per level | 5.5 (7%) | 20.8 (8%) | 64 (10%) | 135 (19%) |

Small levels do not scale (12 items of 0.4 µs cannot use 12 threads), but they cost only ~2–3 µs each.

Section 4, terminal kernels, ns per terminal, 1,176 boards × 64 terminals, grain one board (8 passes of
8 terminals): serial showdown 361 / fold 215; 12 threads 45.7 / 32.0. PLAN §3b quotes 46–55 / 33–35
for the same kernels under GCD at USER_INITIATED: same result.

Section 6, M6 feeder (next section): see the table in §5.2.

## 5. How the solver plugs in

### 5.1 M4: CFR levels × boards

One pool per solver, created at setup with `scratch_bytes` = the largest per-thread scratch any pass
needs (e.g. a staged reach row for CPU folds, `std::array<float, kNumCombos>`, per PLAN-M2 §4.2; a
regret-matching sum row; a showdown prefix buffer). Solver threads never allocate.

Work item = (template node, board) inside one `TreeLayout::levels()` range and one chunk. Within a chunk,
blocks are `[node][board_in_chunk][rows]`, so with `nb` boards in the chunk, item `i` of a level is
`node = range.begin + i / nb`, `board = chunk_begin + i % nb`: consecutive items are consecutive memory,
and chunks of items (auto grain) stream contiguous rows.

```cpp
pool.team([&](gs::Team& t) {                        // one team per traversal (or per iteration)
  for (int c = 0; c < layout.num_chunks(); ++c) {
    for (const NodeRange& lv : top_down_levels(c))   // forward over levels()
      t.for_each(0, size_t(lv.end - lv.begin) * nb(lv, c), 0, [&](size_t b, size_t e, int w) {
        float* tmp = pool.scratch_as<float>(w);
        for (size_t i = b; i < e; ++i) regret_match_and_propagate(lv, c, i, tmp);
      });
    // CPU terminals: one item = (board, group of 8 terminals) -> showdown_scan<8> / fold_scan<8>.
    t.for_each(0, n_terminal_items(c), 0, ...);
    for (const NodeRange& lv : bottom_up_levels(c))  // backward over levels()
      t.for_each(...);                               // aggregate cfv, DCFR update
  }
  t.single([&] { /* e.g. sum per-worker exploitability partials from scratch */ });
});
```

* Each level is one `for_each`; the ordering guarantee of §2 is exactly what the passes need (children
  read only what the previous level wrote). Do not put a `barrier()` after each level: it waits for every
  participant and is what §3.3 measured at 117 µs per level under load.
* Reductions: write per-worker partials into scratch *inside* items (participants that skipped a level
  wrote nothing), zero them before the team or in an earlier level, then combine them in a `single`.
* Level counts are small enough not to matter: the large §3a tree (chunks of 4 turn cards) has 53
  `levels()` ranges: 14 flop, 16 turn, 23 river, so 14 + 13 chunks × 39 = 521 per pass, about 2,100 per
  iteration (2 passes × 2 traversers). At a few µs each that is a few ms, against postflop-solver's 867 ms
  per iteration. Turn levels inside a chunk are narrow
  (tens of nodes × 4 boards); if profiles show them, process turn levels of several chunks together.
* Kernels: `showdown_scan` keeps its prefix buffer in a `thread_local static` array. With fixed pool
  threads it is set up once per worker; passing a scratch pointer instead (kernels branch) would make the
  "no allocation" property independent of the threading backend.

### 5.2 M6: reserving a GPU-feeding thread

The pipeline (PLAN §4.3): CPU top-down for chunk i+1 and bottom-up for chunk i−1 while the GPU evaluates
chunk i's terminals. Encoding a chunk is cheap (tens of µs) but must happen promptly when a chunk's reach
rows are ready, or the GPU idles.

Measured (section 6): a feeder thread wakes every 250 µs for 20 µs of work while the pool runs showdown
passes back to back.

| pool threads + feeder | pool ns/terminal | wake lateness p50 / p99 / max (µs) | work done p99 (µs) |
|---|---|---|---|
| 12, no feeder | 45.6 | – | – |
| 12 + QoS user-interactive feeder | 45.8 | 6,219 / 9,872 / 9,872 (6 wakeups instead of ~110) | 9,907 |
| 12 + **time-constraint feeder** | 46.5 | **1.9 / 7.8 / 9.2** | 30.9 |
| 11 + QoS user-interactive feeder | 46.4 | 78 / 579 / 644 | 614 |
| 11 + time-constraint feeder | 47.2 | 2.9 / 8.4 / 9.5 | 31.3 |
| 8 + QoS user-interactive feeder | 50.4 | 75 / 90 / 138 | 125 |
| 8 + time-constraint feeder | 51.6 | 4.7 / 10.3 / 11.7 | 33.8 |

* An ordinary high-QoS thread is **starved** by 12 busy pool threads (the scheduler does not preempt
  equal-QoS work for it; it ran 6 times in ~28 ms instead of ~110). Even with free cores it wakes ~80 µs
  late (probably timer leeway for non-real-time threads; not investigated).
* A Mach **time-constraint** thread (`set_current_thread_time_constraint(period, computation, constraint)`;
  Darwin requires computation ≥ 50 µs) preempts pool workers and wakes within ~2 µs (p99 < 11 µs) while all
  12 cores are busy, at no measurable throughput cost (the 20 µs it takes per 250 µs is ~0.7% of the
  machine). Dynamic scheduling absorbs the preempted worker's delay.

A worker preempted by the feeder costs nothing measurable, but the feeder is not the only thread M6
depends on: **Metal processes submission and completion on its own threads** (user-interactive QoS, not
real-time). `bench/gpu_completion_bench.mm` measures that path: a real-time feeder commits a one-blit
command buffer every 250 µs and observes completion in one of six ways, while the pool runs back-to-back
2,000-item levels. Latencies are measured from the GPU's own `GPUStartTime` / `GPUEndTime` (host time
base). Indicative (load average 1.8–3.5 from other agents, who may also have used the GPU): the final run
(`--rounds 2`, 400 buffers per row) plus one `--quick --rounds 2` run (150 buffers per row), so four
rounds per pool configuration (two for "none"). p99 in µs, range over all completion methods and rounds:

| pool (QoS) | commit → GPU start | GPU end → completion handler | GPU end → feeder sees it (`MTLSharedEvent` modes) | commit → feeder sees it (event-poll) | buffers > 1 ms |
|---|---|---|---|---|---|
| none | 107–147 | 68–136 | 51–108 | 194–198 | 0–0.2% |
| 11 (user-interactive) | 146–866 | 104–773 | 39–116 | 257–422 | 0–1% |
| 12 (user-interactive) | 116–10,000 | 46–9,800 | 39–123 | 185–8,000 | 0–18% |
| 12 (user-initiated) | 95–10,100 | 43–9,700 | 41–78 | 180–7,900 | 0–29% |
| 12 (**utility**) | 96–288 | 41–126 | 39–121 | 172–338 | **0%** |

Medians are flat across configurations: commit → GPU start 54–78 µs, GPU end → handler 36–71 µs,
GPU end → event seen by the feeder 32–56 µs, commit → seen 94–144 µs. The time spent inside
`[cb commit]` is ≤ 7 µs at p99, so submission is asynchronous: the commit → GPU start tail is Metal's
submission thread being starved, not the feeder. In detail:

* **Completion handlers, `waitUntilCompleted` and polling `cb.status` all depend on Metal's completion
  thread**: with 12 user-interactive workers each of them has p99 of 1–10 ms in most rounds. The review's
  concern is confirmed: a completion handler must not be on the critical path.
* **An `MTLSharedEvent` signalled at the end of the command buffer (`encodeSignalEvent`) and observed by
  the real-time feeder** (polling `signaledValue` with 5 µs `mach_wait_until` sleeps, or blocking in
  `waitUntilSignaledValue:timeoutMS:`) is robust in every configuration: GPU end → seen p50 ~32 µs, p99
  ≤ 123 µs. So the event's signal evidently does not wait for a starved user-space Metal thread.
* **Submission is the remaining hole**: with 12 user-interactive (or user-initiated) workers, commit → GPU
  start has ms tails in most rounds, whichever completion method is used. Pre-committing the buffer one
  period (250 µs) early behind `encodeWaitForEvent` on a CPU-signalled shared event and releasing it with
  `event.signaledValue = i` takes encoding and the commit call off the critical path (release → seen
  ~95 µs p50), but does not remove the tail: the early commit is starved just the same.
* **Pool at utility QoS fixes both**: Metal's user-interactive threads then preempt the workers, every
  method is clean (no buffer over 1 ms in four rounds, every p99 ≤ 338 µs), and pool throughput stays
  within ~5% here (level time 51–58 vs 48–54 µs in this bench; equal within noise in `thread_bench`,
  §3.6). It also un-starves an
  ordinary user-interactive feeder: `thread_bench --section 6 --pool-qos utility`, 12 workers + a
  user-interactive feeder: wake p50 77 µs, p99 129–178 µs, 43 wake-ups out of 43 (vs 3–5 wake-ups and
  p99 6–9.5 ms with user-interactive workers); the real-time feeder is unchanged (p99 4–13 µs).

Recommended M6 setup:

* Pool of **12** participants at **`ThreadQos::kUtility`**; the master (participant 0) is the CPU
  orchestrator that runs the team passes and also sets its own QoS to utility for the solve.
* A separate `std::thread` feeder, created before the solve, calls
  `set_current_thread_time_constraint(chunk_period, 50 µs, ~100 µs)`. It encodes and commits the chunk's
  terminal batches (`TreeLayout::terminal_batches()`), ending each command buffer with
  `encodeSignalEvent(done_event, chunk_seq)`. **It observes completion itself**, by blocking in
  `[done_event waitUntilSignaledValue:chunk_seq timeoutMS:]` or polling `done_event.signaledValue` with
  short `mach_wait_until` sleeps, and then publishes the chunk's done flag (an atomic in our memory, with
  `notify_all`). No completion handler, `MTLSharedEvent` listener, `waitUntilCompleted` or `cb.status`
  poll is on the critical path (handlers may still be used for error reporting).
* Optionally commit chunk i's buffers while chunk i's top-down levels are still running, gated by
  `encodeWaitForEvent(go_event, chunk_seq)`, and release them with `go_event.signaledValue = chunk_seq`
  (from a `single` or from the feeder). This hides encoding and the commit call; it is worth measuring once
  real chunk sizes exist.
* Hand-off from the team: at the end of chunk i's top-down levels, `t.single([&] { feeder.post(i); })`
  (a store plus `notify_one`, no allocation). Before chunk i's bottom-up levels, a `single` waits for the
  feeder's done flag; a `single` runs on whichever participant claims it, not necessarily the master, so
  the wait must only touch shared state (the done flag), never master-only state. Order the loop as
  top-down(i+1) → wait(i) → bottom-up(i) so that the wait is normally already satisfied. The other
  participants wait for that level like any other: spin 100 µs, then block, so a long GPU wait does not
  burn the cores.
* If a time-constraint thread is ever not acceptable (it is a privileged scheduling class; overrunning the
  declared computation gets it demoted), the utility-QoS pool still lets a user-interactive feeder run
  (p99 wake ~130–180 µs above). Keeping the pool at user-interactive is the configuration to avoid in M6:
  even with only 11 workers commit → GPU start reached 866 µs at p99 and up to 1% of buffers took over
  1 ms.

## 6. Open questions

* **Re-measure on an idle machine**, particularly the 8 → 12 thread gain and the E-core ratio (770 vs
  1,054 ns per terminal per thread between two runs).
* **Claim-counter contention**: ~60–90 ns per claim at 12 threads. Auto grain (8 chunks per participant)
  is right for the regret-matching level; if M4 profiles show many small levels, try static first
  assignment plus stealing, or per-cluster counters.
* **E-core tails**: a level's last chunk may land on an E-core and take 2–3× longer. Smaller final chunks
  (guided scheduling) would cut that tail; not done because it needs a CAS per claim (§3.3).
* **Sustained clocks**: these runs are seconds long; a full solve should be checked for thermal effects with
  12 threads.
* The real-time feeder's period / computation values should be set from the measured chunk time in M6.
* **Pool QoS default**: utility measured equal to user-interactive for throughput (§3.6) and is required
  for M6 (§5.2). If the idle-machine re-run confirms that, make `kUtility` the default. Not checked:
  behaviour on battery / Low Power Mode and under thermal pressure, where the scheduler may treat utility
  work differently.
* **GPU completion under real load**: `gpu_completion_bench` uses a one-blit buffer; re-check the event
  path with the real terminal kernels and chunk sizes, and on an idle machine (other agents may have been
  using the GPU during these runs).
* **Per-level participant cap** for narrow levels (§3.4): measure on an idle machine before trading away
  straggler tolerance.
