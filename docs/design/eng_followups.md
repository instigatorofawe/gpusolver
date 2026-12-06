# Engine follow-ups after P4b (package eng/followups)

Status: implemented on branch `eng/followups`. This package covers seven items:

1. `estimate()` on CUDA builds.
2. An automatic cpu/hybrid choice.
3. Process-wide GPU memory accounting.
4. Per-half shard syncs.
5. Linux G-QoS through nice values.
6. `peak_rss_bytes` on Linux.
7. The intermittent macOS test failures under load.

The CUDA box (RTX 5070) was not reachable while this package and its review fixes were written; the CUDA code was first compiled with nvcc 13.0 in Docker arm64 only. When the box came back on Linux the CUDA half was built and run there (see "Verification", Linux box): every check passed, and the one regression found (the regrets-first layout, §4) was fixed during the S2 integration.

## 1. GPU limits are device-neutral; `estimate()` predicts the CUDA split

`src/spot/spot.hpp` adds `struct GpuLimits` and `gpu_limits()`. There is one implementation per device:

* `src/spot/gpu_limits.mm` (Metal).
* `src/spot/gpu_limits_cuda.cpp` (CUDA).
* `src/spot/gpu_limits_none.cpp` (no GPU backend).

The file is chosen in `cmake/GpusolverGpuLimits.cmake`. `GpusolverAPI.cmake` only includes it.

| field | Metal | CUDA |
|---|---|---|
| `device` | MTLDevice name | cudaGetDeviceProperties name |
| `resident` | false (zero-copy: the arena is the GPU buffer) | true (offloaded boards live in device memory) |
| `max_buffer_bytes` | maxBufferLength | 0 |
| `memory_available`, `memory_total` | 0 | `CudaDevice::available_for_hybrid(free, total)`: the free memory less a reserve of `max(256 MiB, 5 % of total)`; and the total |
| `default_fraction`, `default_parts` | 0.35, 4 | 0.9, 8 |
| `threadgroups(lanes, raked, concat)` | none (128) | `river_blocks_per_sm` × SMs (one wave) |
| `min_arena_per_cache`, `min_hands` | 16, 64 | 1, 0 (§2) |

`gpu_max_buffer_bytes()` remains as a thin wrapper, so existing callers keep working. `estimate(spot, opts, GpuLimits)` evaluates against given limits (`estimate(spot, opts)` passes `gpu_limits()`), so tests model a resident device on every build: `spot_estimate_resident_memory_warning` checks no "GPU memory:" warning with 10 GiB free, the warning and a share that fits with a budget of half the boards, and "holds no river board" below the fixed part.

For a resident device, `plan_resident_hybrid()` (src/spot/hybrid_plan.cpp) predicts what `HybridSolver::setup_gpu()` will do, from the tree alone:

* **Per offloaded river board:** regrets plus cumulative strategies of every river decision node, plus one item and one output row per river subtree root.
* **Fixed:**
  * The parts' workspaces, using an upper bound on the rows a subtree program needs.
  * Counters.
  * Both traversers' reach rows for every turn board.
  * The terminal tables (an upper bound).
  * A 1 MiB allowance for programs.
* **Share:** the default fraction rounded to the nearest whole river board (HybridSolver rounds per turn board, so the two can differ by a board per turn), capped at the boards whose predicted device bytes fit `memory_available`. `HybridPlan::limited_by_budget` says whether the cap applied.

The prediction is checked against `HybridSolver<ResidentHostDevice>` with budgets of 75 / 50 / 25 % of a full offload (`spot_resident_plan_matches_hybrid`):

| case | predicted | solver |
|---|---|---|
| full offload | 210.44 MB | 210.10 MB |
| 75 % budget | f = 0.738 | f = 0.746 |
| 50 % budget | f = 0.479 | f = 0.492 |
| 25 % budget | f = 0.219 | f = 0.229 |

The prediction stays within the budget and slightly below the solver's own share. The model's fixed part errs high, and the solver rounds per turn.

`estimate()` details now carry:

* `gpu_device`, `gpu_resident`, `gpu_max_buffer`, `fits_gpu` and `gpu_used`.
* `gpu` = {`fraction`, `boards`, `device_bytes`, `host_pinned_bytes`, `memory_available`, `host_bytes`}.
  * `host_bytes` is the arena plus pinned staging and output buffers. Together with `device_bytes` it gives the predicted host/device split.
  * On Metal `gpu` is {`fraction`} only.

`estimate()` adds these warnings:

* "hybrid unavailable: the free GPU memory (...) holds no river board".
* "GPU memory: N% of the river boards on the GPU (...)" only when the free memory lowers the fraction (`limited_by_budget`). Before the review fix this compared the floored share with the default fraction and fired on almost every CUDA spot (0.9 × 48 rivers is not a whole number), even with 10 GB free.
* "hybrid: the GPU share rounds to no river board" when the requested fraction is too small for one board.
* "automatic backend: cpu (...)" (§2).
* The existing Metal max-buffer warning.

## 2. Automatic backend

`spot::auto_backend(arena_bytes, hands, cache_bytes, gpu)` picks cpu when either:

* `arena ≤ gpu.min_arena_per_cache × last-level cache`, or
* the smaller range has fewer than `gpu.min_hands` hands.

`platform::last_level_cache_bytes()` is new:

* macOS: per perflevel, l2 × clusters. On the M4 Pro: 2 × 16 MiB + 4 MiB = 36 MiB.
* Linux: sysfs `cache/index*`, the highest data/unified level, summed over distinct `shared_cpu_list`. On the box: 32 MiB of L3.

**Where the rule applies.** It is applied in `HuBackend::build` and in `estimate()`, and only when the engine options carry no `"backend"` key (`HuEngineOptions::backend_given`). An explicit `"backend":"hybrid"` is always respected, and `HybridSolver` itself is unchanged. HuBackend logs `Automatic backend: cpu (the arena, X MB, is at most k x the CPU's Y MB of last-level cache)`, and the job's `backend` is then `cpu`.

**Why these quantities.**

* **Arena vs cache:** when the arena (mostly the river) fits a small multiple of the CPU's last-level cache, the CPU's river traversal runs from cache. The GPU's fixed costs per traversal then dominate: submission, reach and shard transfers (CUDA), completion, and the CPU's partial sums waiting for them.
* **Narrow ranges:** a threadgroup (block) works on one board's hands. With a few dozen hands most of its threads idle, while the CPU's SIMD rows stay full.

### Measurements

All on a Mac M4 Pro (12 threads, Metal, f = 0.35 default). Interleaved cpu/hybrid runs of `bench/solve`. Steady-state ms per iteration, taken from the check lines (it 50 to 150 on turns, 10 to 30 on flops). The Mac was shared with other builds (load 3 to 8), so treat ±15 % as noise.

**Turn QsJh2h8d, pot 120, stack 940, S2 ranges (354 / 466 hands), 1 round:**

| turn / river bets | arena | cpu ms/it | hybrid ms/it | hybrid / cpu speed |
|---|---|---|---|---|
| 75 / 75 (S2) | 10.6 MB | 0.35 | 1.31 | 0.27× |
| 75 / 33,75 | 24.2 MB | 0.61 | 1.67 | 0.37× |
| 33,75 / 75 | 26.3 MB | 0.72 | 1.84 | 0.39× |
| 50,100 / 50,100 | 43.9 MB | 1.39 | 2.85 | 0.49× |
| 33,75 / 33,75 | 61.5 MB | 1.84 | 2.82 | 0.65× |
| 33,75,150 / 33,75,150 | 93.2 MB | 2.56 | 2.92 | 0.88× |

**Flop QsJh2d, pot 55, stack 975, flop 33 %, 2 rounds:**

| spot | hands (oop / ip) | arena | cpu ms/it | hybrid ms/it | speed |
|---|---|---|---|---|---|
| W0: no river bets | 372 / 483 | 157 MB | 6.5, 6.2 | 6.5, 11.2 | 0.55 to 1.0× |
| T: tight ranges | 22 / 21 | 215 MB | 7.3, 6.7 | 15.0, 14.9 | 0.47× |
| MM0: no raises | 145 / 119 | 263 MB | 8.6, 7.9 | 9.3, 7.5 | ~1.0× |
| N | 43 / 19 | 269 MB | 8.0, 8.0 | 15.4, 15.1 | 0.52× |
| M | 145 / 46 | 699 MB | 17.9, 21.5 | 18.6, 17.9 | 0.96 to 1.2× |
| W5: no raises | 372 / 483 | 803 MB | 23.2, 20.2 | 17.4, 19.1 | 1.06 to 1.33× |
| MM | 145 / 119 | 967 MB | 30.1, 34.8 | 24.8, 21.0 | 1.2 to 1.65× |
| W4 | 372 / 483 | 1250 MB | 31.2, 30.1 | 24.1, 24.3 | 1.25× |
| N3: 3 sizes | 43 / 19 | 1757 MB | 49.6, 48.0 | 93.5, 92.6 | 0.52× |
| W2 | 372 / 483 | 1846 MB | 50.0, 46.1 | 38.4, 36.1 | 1.29× |
| Mw | 145 / 483 | 2205 MB | 54.2, 60.0 | 43.1, 43.7 | 1.26 to 1.37× |
| W1 = S3 | 372 / 483 | 2955 MB | 72.8, 69.3 | 57.2, 58.8 | 1.18 to 1.27× |

**Box (RTX 5070 + Ryzen 9700X, 32 MiB L3), from mp_p4b_tuning.md (not re-run):**

* S2 turn, 10.6 MB: hybrid 0.54× of cpu.
* S2 board with 33/75 % sizes, 57 MB: 2.2×.
* S2 board with 33/75/150 %, 87 MB: 3.4×.
* S3: hybrid faster.

### Thresholds

* **Metal:** `min_arena_per_cache` = 16, i.e. about 600 MB on the M4 Pro. Hybrid lost or broke even on every spot up to 0.3 GB and won from 0.8 GB with ≥ 119 hands. `min_hands` = 64: with 43 / 19 or 22 / 21 hands it lost even at 1.8 GB; M (46 hands) broke even.
* **CUDA:** `min_arena_per_cache` = 1 (break-even between 10 MB and 57 MB, so 32 MB). `min_hands` = 0, because narrow ranges have not been measured on CUDA (open issue).
* The thresholds sit per device in `GpuLimits`, so a device or CPU with a different cache moves them through the measured quantity, not through a constant.

### Callers that always send "backend"

`tools/isolver` (engine_opts.cpp) and the GUI (src/app/settings.cpp) always send `"backend"`, so the automatic rule never fires for them today. They need to omit the key (or offer an "Automatic" choice that omits it); those packages own that change (open issue).

## 3. Process-wide device memory

`src/hybrid/device_memory.hpp`: `DeviceMemoryLedger::process()`.

* **Setup gate.** A resident device (CudaDevice, ResidentHostDevice) takes the gate in its constructor, before it reads the free memory. It releases the gate at the end of `upload_tables`, once its allocations are done, or on destruction if setup failed.
  * Concurrent `HybridSolver` setups therefore run one at a time. Each one's free-memory reading already includes the memory of the solvers set up before it.
  * The free memory is split in setup order: the first takes what its fraction needs, the next what is left.
  * A setup that cannot hold one river board throws, and HuBackend falls back to cpu.
* **Accounting.** Devices report the device bytes they hold (`allocated` / `freed`). `in_use()` is the process total.
* **Test hooks:**
  * `fail_after = n` makes the (n+1)-th next device allocation fail. CudaDevice checks it in every `cudaMalloc`; ResidentHostDevice checks it in its upload.
  * `ResidentHostDevice::memory_capacity` and `CudaDevice::test_free_bytes` model a smaller device shared by the process's solvers.

**Tests:**

* `hybrid_host_device_memory_is_shared` (every platform): two solvers built concurrently on threads against a capacity of 1.5 × a full offload.
  * They get 100 % (20.8 MB) and 43.2 % (9.1 MB). The sum is within the capacity, and the ledger matches.
  * A third solver gets nothing or a smaller share.
  * The memory is returned on destruction.
  * An injected failure at setup throws cleanly: the ledger is back where it was, the hook is consumed and the gate is free. The next setup gets a full offload.
* `cuda_hybrid_device_memory_is_shared` (CUDA): the same test on CudaDevice, with failures at the 1st, 5th and 9th device allocation.
* `api_hu_cuda_allocation_failure_falls_back` (CUDA): HuBackend logs `hybrid unavailable (HybridSolver (CUDA): allocating ...`, runs cpu, returns the memory, and the next hybrid build gets the GPU.

## 4. Per-half shard syncs

* **Layout.** The resident layout (resident_layout.hpp) keeps each river node's regrets and cumulative strategy adjacent, as before the package. A half is one device range per node (`half_ranges`), and each segment records its half. The package first moved all regrets ahead of all cumulative strategies so each half was a single range; on the box that made S3 about 4% slower per iteration (33.0 -> 34.4 ms over 3 interleaved runs; with the old order back, 33.0), so the integration reverted the order (7289ea2).
* **Device API.** Devices may offer `sync_shards_to_host(ShardHalves)` / `sync_shards_to_device(ShardHalves)` (gpu_device.hpp). The orchestration keeps `host_stale` / `device_stale` as bit masks per half:
  * `ensure_host_current(need)` syncs only the halves that are stale and needed.
  * `iterate()` pushes only the halves the host wrote.
  * A device without per-half syncs (Metal: zero-copy, nothing to sync) keeps the whole-sync path.
* **What each accessor syncs:**
  * The cumulative half only: best responses, `current_values`, `root_values`, `average_cfv`, `average_strategy`, and `set_average_strategy` (which then marks the cumulative half stale on the device).
  * The regrets only: `current_strategy`.
  * Everything: `arena()`.
* **CudaDevice** transfers only the requested halves through the existing 4-lane staging and counts `shard_bytes_to_host` / `_to_device`. The per-node ranges are packed into batches that fill one lane's staging chunk, so a batch is still one stream synchronization.

**Proof that values are unchanged:**

* `hybrid_host_half_syncs`: the raked turn at f = 0.5, ResidentHostDevice (NaN-poisoned host halves) vs the zero-copy HostDevice.
  * Bitwise equal exploitability, root and current values, average and current strategies, and arena after training and writes.
  * Bytes moved: best response 350,208 of 700,416 (half). `current_strategy` moves the other half. `set_average_strategy` sends only the cumulative half. `arena()` moves the rest.
  * A mutation (best response syncing the regrets) is caught.
* `cuda_hybrid_half_syncs` (CUDA) runs the same checks on the device against a solver whose host copy is always whole. Passes on the RTX 5070 (17.28 MB of 34.57 MB moved for a best response), with both layouts.
* **Metal vs main (e8410de):** a scratch build of the merge base plus the same `bench/solve --bits` driver, 8 threads. The outputs of the two builds are identical, line for line:
  * Every check's exploitability (hex float), the root game values (hex), a FNV hash of the arena's regrets and cumulative strategies, and a hash of a current strategy plus per-hand root values.
  * Spots: S1 (river root, so the cpu path) 40 iterations; S2 turn 60; S3 flop 30; R2 (raked turn) 60. Hybrid f = 0.354 on all non-river spots, and also cpu on S1/S3.

**Best-response time on the box (S3, measured after the box came back):** `bench/solve --ref tests/data/pfs_ref/S3.pfsref --backend hybrid`, GPU idle, interleaved runs:

| Build | br_ms_per_call (60 it, check every 10) | ms/iteration (200 it, no checks; 3 runs) |
|---|---|---|
| main (e8410de) | 270.8 | 32.97-32.99 |
| merged S2, regrets-first layout | 159.1 | 34.34-34.37 |
| merged S2 + interleaved layout (7289ea2) | 157.8 | 32.99-33.02 |

Exploitability, root EVs and final % are identical in all three. The best response is 42% faster (113 ms saved, a bit more than the ~95 ms expected) and the iteration time is main's.

## 5. Linux G-QoS: the solver runs below the UI thread

Linux classes are now per-thread nice values above the process's base nice (read at startup):

* interactive: +0, SCHED_OTHER.
* user-initiated: +3.
* default: +5.
* utility: +10, SCHED_BATCH.
* background: 19, SCHED_BATCH.

`setpriority(PRIO_PROCESS, tid)` is per thread on Linux, and new threads inherit their creator's value.

**Moves.** Moving down is always allowed. Moving back up lowers the nice value, which needs CAP_SYS_NICE or an RLIMIT_NICE allowance. Without them `set_current_thread_qos` returns false and nothing changes: neither the nice value nor the policy nor the recorded class.

**Raising through new threads (review fix).** The first version stopped there, so a raise never happened on Linux: the job's worker thread lives for the whole job (JobCore starts one per job, and the GUI's JobModel reuses the job for every build of a document), and the pool's workers inherit its nice value. After a document's first Balanced solve, Max was never reached again, neither by `set_performance` nor by a rebuild, while `Progress.perf` reported Max. Now a higher class always comes from a new thread that never went down:

* `start_thread_at_base_priority(fn)` (thread_pool.hpp, per platform). Linux: a launcher thread, created at the process's first `set_current_thread_qos` (before that call lowers anything) and never changed, creates the thread, so it starts at the base nice with SCHED_OTHER. macOS: a plain `std::thread` (QoS classes can be raised again). `current_thread_below_base_priority()`: Linux, the thread's nice is above the base; false elsewhere.
* **JobCore:** the worker is started that way, and before a build or a performance change a lowered worker hands the job over to a fresh one (which continues the loop with the request still pending) and exits. If no thread can be made it carries on at its lower class.
* **ThreadPool:** workers are started that way, so a pool built on a lowered thread starts at the base before taking its class. A `set_qos` to a higher class while a worker is below the base replaces the workers at the start of the next call (`parallel_for` / `team`; no call is running then). A failed respawn leaves a pool of one participant.
* **Device completion threads** (CudaDevice, HostDevice) start at the base priority whatever the solve's class: they mostly sleep, and a solve raised from Background to Max must not keep its feeder at nice 19 with SCHED_BATCH. On macOS nothing changes (a plain thread, inheriting as before).
* HuBackend::build logs a warning if the class cannot be set.

Measured in Docker arm64 (unprivileged): a Balanced build then a Max rebuild on the same job, and Background then Max, end with the worker at nice 0 / `kUserInteractive`; `set_performance(kMax)` after Background during a solve does too.

**Consequences:**

* `gs::api::schedules_below` now follows the class order on Linux as on macOS, so Balanced is below the UI thread. `thread_qos_nice()` is exported for tests.
* **Tests updated:**
  * `thread_pool_set_qos` checks the utility workers' nice and SCHED_BATCH.
  * New `thread_qos_linux_nice` steps down through the classes on a fresh thread, then tries to raise: either allowed, or refused with nothing changed.
  * `app_threads` (tests/app) expects `schedules_below` on Linux like Apple.
  * `api_hu_set_performance_runtime` expects Max after Background on every platform (and, on Linux, the worker at the base nice).
  * New `api_hu_rebuild_raises_class`: Balanced then Max, and Background then Max, rebuilt on the same job; the worker ends at `kUserInteractive` (Linux: base nice) and still solves.
  * New `thread_pool_qos_raise_after_lowered`: a pool made on a Background thread with utility workers, raised to interactive: every worker gets it (Linux: base nice, SCHED_OTHER).
  * New `thread_start_at_base_priority_linux`: a thread started from a nice-19 SCHED_BATCH thread is at the base.

## 6. `peak_rss_bytes`

`platform::peak_rss_bytes()` is new:

* macOS: `ru_maxrss` is in bytes.
* Linux: `ru_maxrss` is in KiB, so it is multiplied by 1024.

bench/solve uses it. Before this fix, Linux RESULT lines under-reported peak RSS 1024×.

## 7. Intermittent macOS failures under load

These were reproduced with 14 to 24 busy-loop processes on the 12-core Mac.

**`api_gqos_harness_smoke` `it_per_s > 0` and `queries > 0`.** Failed 4 out of 4 runs under load.

* **Cause:** the 0.4 s window saw fewer than two batch boundaries. The iteration count only moves at a boundary, and queries only run there.
* **Fix (tools/gqos):** `throughput()` extends the window, up to 25×, until it holds two boundaries and the query load recorded a query. The rate is still measured between boundaries.
* **Result:** after the fix, 4 out of 4 runs pass under the same load.

**`thread_pool_set_qos` `utility >= 1`.** Failed 1 of 3 full `gpusolver_tests` runs under load (this is the unnamed gpusolver_tests failure).

* **Cause:** the calling thread ran all 64 chunks before the loaded machine woke the other workers.
* **Fix:** each chunk now waits, bounded by 5 s × `time_scale()`, until all four workers have arrived.
* **Result:** after the fix, 15 out of 15 runs pass under load.

## Review findings and fixes

1. **Linux: a lowered job never went back up (major, fixed).** Confirmed by the reviewer's Docker probes (Balanced then a Max rebuild: worker and pool at nice 3; Background then Max: nice 10 with SCHED_BATCH, while `Progress.perf` said Max). Fixed by raising through new threads (§5): the launcher, the JobCore hand-over, the ThreadPool respawn, device completion threads at the base. Tests: `api_hu_rebuild_raises_class`, `thread_pool_qos_raise_after_lowered`, `thread_start_at_base_priority_linux`, and `api_hu_set_performance_runtime` now expects Max on Linux too. Files outside the package's list: `src/session/job_core.cpp` (the hand-over, a dozen lines in `worker_main` and the thread start in `create`) and `cmake/GpusolverAPI.cmake` (gpusolver_session links gpusolver_core for the thread functions).
2. **Spurious "GPU memory:" warning on CUDA (minor, fixed).** Confirmed: the floored share (43/48 = 0.896) was compared with 0.9. `plan_resident_hybrid` now rounds the requested share to the nearest board and reports `limited_by_budget`; the warning depends on that flag only (§1). Test: `spot_estimate_resident_memory_warning` (CUDA-independent, through the new `estimate(spot, opts, GpuLimits)` overload). `spot_resident_plan_matches_hybrid` is unchanged and passes.
3. **CUDA half unbuilt and unrun (major, closed after the review).** The box was unreachable during the package (it was booted into Windows; host key checking was not bypassed); the CUDA code was compiled with nvcc 13.0 in Docker arm64 only. It has since been built and run on the box: see Verification, Linux box.

## Verification

* **macOS** (`ctest --preset macos`): green, 22/22 with the schema validator skipped as before. `gpusolver_tests` 244/244, including the new tests.
* **macOS under load:** see §7.
* **Metal bitwise vs main:** identical on S1/S2/S3/R2 (§4).
* **Docker arm64** (gpusolver-dev:24.04, clang 18, root without CAP_SYS_NICE): all 22 tests pass (the schema validator is skipped). `thread_qos_linux_nice` reports "nice per class from base 0: 0 3 5 10 19; raising back refused (unprivileged)". `isolver_solve*` and `gpusolver_tests` passed 6 more times at `ctest -j4`.
  * The first Docker run failed `isolver_solve_raked` once: the "Results:" line was missing. `isolver solve -v` polled once after the terminal state, and `wait_progress` returns at the first change. So it printed "Finished:" and missed "Results:", which the worker appends right after.
  * Linux's new nice values put the job worker below the CLI thread, which made this race likelier.
  * **Fix (tools/isolver/cmd_solve.cpp):** drain the log until it has been quiet for 100 ms.
* **GUI app core (build/gui, macOS):** builds; 25/25 tests pass, including gpusolver_app_tests. The GUI was not launched: no GUI code changed, and the Apple branch of `api::schedules_below` is unchanged.
* **Review fixes (second pass):**
  * macOS `ctest --preset macos -j4`: 22/22 (schema validator skipped). `build/gui` (GPUSOLVER_BUILD_GUI=ON): builds, 25/25. The GUI was not launched (no Apple behaviour changed: `start_thread_at_base_priority` is a plain `std::thread` there); no iSolver process left.
  * Docker arm64 without CUDA (gpusolver-dev:24.04, unprivileged): 22/22, then `gpusolver_tests` + `isolver_solve*` 3 more times at `-j4`, all green. The new Linux tests pass; `thread_qos_linux_nice` still prints "0 3 5 10 19; raising back refused (unprivileged)".
  * **CUDA compile (Docker arm64, gpusolver-dev:24.04 + cuda-nvcc-13-0 / cuda-cudart-dev-13-0 from NVIDIA's sbsa repo, `-DGPUSOLVER_ENABLE_CUDA=ON -DCMAKE_CUDA_ARCHITECTURES=120`):** everything builds with no warnings, including gpu_limits_cuda.cpp, cuda_device.cpp, hybrid_cuda.cpp, the gpusolver_spot -> gpusolver_cuda_hybrid link and tests/cuda/test_cuda_hybrid.cpp. ctest 23/23 with gpusolver_cuda_tests skipped (exit 77, no device), as in CI's cuda-compile job; `CUDA_VISIBLE_DEVICES="" gpusolver_tests` 228/228. This closes "never compiled by nvcc/CMake", not "never run on a GPU".
* **Linux box** (after it came back on Linux; RTX 5070, nvidia-smi showed no other process; `nice -n 10`, `-j4`, `GPUSOLVER_PFS_REF_DIR=~/gpusolver/data`):
  * eng/followups (6fde1b3), CUDA on: ctest 23/23 (schema validator skipped); gpusolver_cuda_tests 33/33 including `cuda_hybrid_half_syncs` and `cuda_hybrid_device_memory_is_shared`; `api_hu_cuda_allocation_failure_falls_back` passes. CUDA off: 22/22. `CUDA_VISIBLE_DEVICES=""` on the CUDA build: green, the CUDA test skipped.
  * `isolver check` on the CUDA build: no "GPU memory:" warning on S3_QsJh2d / S3_QsJh2h; S4_QsJh2h warns "86% of the river boards on the GPU" (tuning measured f = 0.865). main said "no GPU device" there.
  * S3 best-response time and iteration time: §4 (the layout regression and its fix). The merged branch with the fix (7289ea2): ctest 23/23, gpusolver_cuda_tests 33/33.

## Doc changes needed elsewhere (owned by the docs package)

* **multiplatform.md:**
  * §5.2 (resident shards): syncs are per half (one device range per river node and half; the layout keeps a node's halves adjacent); the process-wide setup gate and ledger.
  * G-QoS on Linux: nice offsets per class; raising through new threads (`start_thread_at_base_priority`, the launcher thread, the job worker hand-over, the pool respawn).
  * `estimate()` on CUDA (GpuLimits, prediction).
  * The automatic backend rule.
* **gui.md / gui_contracts.md:**
  * Linux: Balanced is now below the UI thread; a switch up (Background to Max, or a rebuild at a higher profile) takes effect through fresh threads (the job worker is handed over, the pool respawned), so the readout's class is the effective one.
  * The engine options' `"backend"` may be omitted to get the automatic choice (an "Automatic" setting).
  * estimate() details `gpu*` keys and the new warnings.
* **README / PLAN:** `bench/solve --bits`; `peak_rss_bytes` is now correct on Linux.
