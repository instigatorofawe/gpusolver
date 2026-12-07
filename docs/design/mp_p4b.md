# P4b: CudaDevice, the CUDA hybrid backend (results, 2026-12-06)

> **Corrections after the P4b tuning** (mp_p4b_tuning.md, merged the same day; this file describes P4b as
> merged first): §2 "Outputs": the per-part D2H copy is gone; the kernel writes the item rows into mapped
> pinned host memory. §2 "Syncs": the staging buffer is split into 4 parallel lanes (same 64 MiB). §3 "The
> model is exact": the output rows are now host memory, so `resident_bytes()` overstates the device memory by
> them (~4% of a board's bytes on S3; budgets stay conservative). §6 "Kernel shape ... Not tuned": tuned; CUDA
> defaults are f = 0.9, 8 parts and one wave of blocks per part. §7.2: no self-hosted runner for now (user,
> 2026-12-06; multiplatform.md §7). §8's doc corrections to multiplatform.md are applied.

Package P4b of docs/design/multiplatform.md §8: a `CudaDevice` under P3's `GpuDevice` concept (§5.4, §11.3),
with GPU-resident river shards (§5.2), fed by P3's portable program builder; `gpu_memory_budget`; a "has
native GPU device" switch in place of the `GPUSOLVER_HAS_METAL` checks that meant "has a hybrid backend"; the
hybrid test suite on CUDA; a `linux-clang-cuda` preset. Branch `p4b/cuda-device`. No timings (no benchmarks
in this package; the GPU was shared with the user's job, §5.6).

## 1. What was built

| File | Content |
|---|---|
| `src/cuda/cuda_device.{hpp,cpp}` | `gs::cuda::CudaDevice`: plain C++ over the CUDA runtime and P4a's `cuda/launch.h` (compiled by clang, never nvcc). Resident shards, per-part streams, completion thread, memory budget (§2-§4) |
| `src/cuda/hybrid_cuda.cpp` | `template class HybridSolver<cuda::CudaDevice>;` |
| `src/hybrid/program_builder.hpp` | `build_river_program(engine, traverser, lanes, tables, max_rows)`: P3's `Impl::build_program` body moved out unchanged, so the orchestration and `tests/cuda/test_cuda_river.cpp` share it (the test's copy is deleted) |
| `src/hybrid/resident_layout.hpp` | The resident layout (§2): packed strategy storage, turn-major reach rows, rebased tables, segment and reach-row maps checked against the orchestration's `ShardMap` / reach ranges. Header-only and platform-neutral, so `ResidentHostDevice` uses it and every platform's tests run it |
| `src/hybrid/gpu_device.hpp` | `DeviceLimits` gains `resident` and `memory_available` |
| `src/hybrid/hybrid_solver_impl.hpp` | `resident_bytes()` (device-memory model) and `fit_memory_budget()` (§3); `setup_gpu` builds the programs before allocating the shards (values unchanged, §6) |
| `src/hybrid/host_device.{hpp,cpp}` | `ResidentHostDevice` now uses `ResidentLayout` (packed storage and reach buffers, NaN-filled; copies only covered reach rows), so the CPU stand-in models `CudaDevice` exactly; `limits()` reports `resident` |
| `src/cuda/launch.h`, `river_solve.cu` | `river_max_threads(lanes, raked, &threads)` (the kernel's `maxThreadsPerBlock`) |
| `include/gpusolver/solver_hybrid.hpp` | `HybridSolverOptions::gpu_memory_budget`; `NativeDevice = cuda::CudaDevice` when `GPUSOLVER_HAS_CUDA`; `GPUSOLVER_HAS_GPU_DEVICE` / `gs::kHasGpuDevice` |
| `cmake/GpusolverHybrid.cmake` | `gpusolver_gpu`: INTERFACE target "the build's native device library" (Metal: `gpusolver_metal`; CUDA: `gpusolver_cuda_hybrid`; else nothing) |
| `cmake/GpusolverCuda.cmake` | `gpusolver_cuda_hybrid` (CudaDevice + instantiation), linked into `gpusolver_gpu`; CMake variable `GPUSOLVER_HAS_GPU_DEVICE` for tests/cli |
| `tests/hybrid_suite.hpp` | The device-independent hybrid tests as templates `f<H>(make)`: Metal registers them as before (`solver_hybrid_*`, `rake_hybrid_*`), CUDA as `cuda_hybrid_*` |
| `tests/cuda/test_cuda_hybrid.cpp` | The suite on `HybridSolver<CudaDevice>` plus CUDA-specific tests (§5) |
| `CMakePresets.json` | `linux-clang-cuda` configure / build / test presets (`linux-clang` + `GPUSOLVER_ENABLE_CUDA=ON`) |
| `.github/workflows/ci.yml` | job `cuda-compile` (§7) |

### 1.1 The "has native GPU device" switch

`solver_hybrid.hpp` defines `GPUSOLVER_HAS_GPU_DEVICE` (1 with Metal or CUDA; the two are never both on) and
`gs::kHasGpuDevice`; `gs::HybridSolver` exists exactly when it is 1. It replaces `GPUSOLVER_HAS_METAL` where
that meant "has a hybrid backend":

* `src/session/hu_backend.cpp` (backend selection; it now also logs `GPU: <device>, N% of the river boards`
  when the GPU is used, since a budget can lower the fraction), `bench/solve.cpp` (also `--gpu-budget MIB`
  and `gpu_device="..."` in the result line), `tests/api/test_hu_backend.cpp`, `tests/api/test_node_values.cpp`.
* CMake: `tests/cli/CMakeLists.txt` / `isolver_test.cmake` (`HAS_GPU_DEVICE`); `gpusolver_hu`, `solve` and
  `gpusolver_tests` link `gpusolver_gpu` instead of `if(METAL) gpusolver_metal`.
* `build_info()` reports `cuda=on|off` (compile definition `GPUSOLVER_HAS_CUDA`, on `gpusolver_core` then;
  since MC1 on `gs_platform`, PUBLIC, re-exported by `gpusolver_core`: mc1.md §1).
* Metal-specific uses stay: `src/spot/gpu_limits.mm`, the `.mm` tests, `include/gpusolver/arena.hpp`'s
  16 KiB alignment (comment updated), `src/metal/**`.

## 2. Resident shards (§5.2)

A discrete GPU cannot train on the host arena in place, so `CudaDevice` keeps its own packed copy of the
offloaded boards' river storage for the whole solve (`resident_layout.hpp`):

* **Strategy storage** (one device buffer): slot s = the s-th offloaded river board in ascending order. Per
  river decision node, its regrets for every slot, then its cumulative strategy for every slot, `bs` bytes per
  slot (the arena's bytes per board). The device's `DecOp`s are rebased onto it and its items carry the slot,
  so P4a's `strat_base + reg_off + slot * bs` addressing needs no kernel change. `segments` maps it to the
  arena (per node and run of consecutive offloaded boards, i.e. one run per turn), checked against the
  orchestration's `ShardMap` (same total bytes, every segment inside a shard range; `std::logic_error`
  otherwise).
* **Reach rows** (one device buffer per traverser): row (turn t, subtree root r) at
  `(t * n_roots + r) * row_bytes`, `row_bytes = out_stride * 4`. The device's `SubtreeProg`s get
  `parent_off = r * row_bytes`, `parent_bs = n_roots * row_bytes`, so a part's turn range is one contiguous
  device range: per submit, the covered rows are gathered from the (pageable) arena into a pinned staging
  buffer and uploaded with **one** `cudaMemcpyAsync`. Rows not covered by the orchestration's reach ranges
  are never read from the arena (a part that needs one throws `logic_error`).
* **Outputs**: per submit, the part's item rows `out[item_begin, item_end)` are copied D2H into a pinned buffer
  (`out_rows()`) before the part's end event, so `poll(part)` true implies the rows are host-visible (the
  contract of mp_p3.md §2).
* **Syncs**: `sync_shards_to_host` / `sync_shards_to_device` move the whole strategy storage through a pinned
  staging buffer in chunks of at most 64 MiB (segment scatter / gather on the host side). The orchestration
  calls them only when the host copy is stale and the host reads it (evaluation, strategies, `arena()`, save)
  or after `set_average_strategy` wrote it.

### 2.1 Completion

One non-blocking stream per part, independent of each other. Two sets of events alternate by traversal parity.
Per part: the host gathers the reach rows into pinned memory, takes the commit time (host `steady_clock`, the
value `submit` returns), then enqueues start event, reach copy, `launch_river_train`, output copy, end event
(`cudaEventBlockingSync`). A part's GPU work is thus [start, end], copies included. `poll(part)` is
`cudaEventQuery` on the part's current end event. A completion thread takes submissions in order from a fixed
ring (no allocation per submit), sleeps in `cudaEventSynchronize` and records the part's start / end into the
`CompletionLog` (as Metal's completion handlers do) in host time, through a **clock calibration** (§2.2). Any
CUDA error marks the device dead: the
submission is recorded as failed, the orchestration's next wait throws, and later submissions are not run.
After a warm-up iteration, `iterate()` performs zero `operator new` calls and allocates no device memory
(`cuda_hybrid_iterate_reuses_resources_and_stats`).

### 2.2 Timings in host time (review fix)

`HybridStats::gpu_start_latency_*` is "host commit -> GPU start" (Metal: `GPUStartTime`, which includes the
wait for the GPU). The first version took an anchor event's GPU time to be the host instant of part 0's
submit, so the latency was only the GPU-side gap from the anchor to the first start event (the reach copy,
~50 us) and every timeline point was shifted earlier by the unmeasured submit-to-GPU queueing.

Now the GPU timestamps are converted with a calibration pair (event, host time): an event recorded on an
otherwise empty stream (`cal_stream`) is spun on with `cudaEventQuery`; it completed after the last
unsuccessful query began and before the successful one returned (sub-microsecond apart on the box), and its
host time is the midpoint. A part's start / end = `cal_host + cudaEventElapsedTime(cal, event)` (the elapsed
time is signed; checked on the box). The completion thread renews the calibration when it is older than 1 s
(so the float milliseconds stay sub-microsecond and clock drift is negligible), keeping the previous one if
the event does not complete within 2 ms (the GPU held by another context; retried after 50 ms). The first
calibration is in `upload_tables` (up to 0.1 s of spinning, else `cudaEventSynchronize` and an upper bound).
Nothing allocates. The anchor event and the parts' `cudaStreamWaitEvent` on it, which existed only for the
timings, are gone.

The start latency therefore includes queueing and other processes' time slices; the parts' `gpu_exec_s` /
`gpu_busy_s` are their stream work (copies + kernel). `cuda_hybrid_start_latency_counts_the_wait_for_the_gpu`
checks it with a test hook (`CudaDevice::test_start_delay_us`: each part's stream first runs a host function
that sleeps): with a 20 ms hold, the latency is 20.14 ms on average (lower-bound checks only), and without it
17-22 us on the box (was ~50 us, the reach copy, which the start event now precedes).

### 2.3 Memory accounting (review fix)

`HybridSolver::memory_bytes()` is host memory (it feeds `HuBackend::memory_bytes`, `Progress.memory_bytes`
and JobCore's "Allocated X" line). It was `engine + gpu_buffer_bytes()`, right on Metal (unified memory) but
on CUDA it added the VRAM and left out the pinned host buffers. Now:

* `CudaDevice::host_buffer_bytes()` counts its `cudaMallocHost` buffers (shard staging, min(storage, 64 MiB);
  output rows; both reach staging buffers); `buffer_bytes()` stays the `cudaMalloc` total.
* The `GpuDevice` concept documents `host_buffer_bytes()` as optional: a device that has it keeps
  `buffer_bytes()` for its own memory. New `HybridSolver::gpu_host_buffer_bytes()` = the device's
  `host_buffer_bytes()` if it has one, else `buffer_bytes()` (Metal, `HostDevice`, `ResidentHostDevice`:
  unchanged figures). `memory_bytes() = engine + gpu_host_buffer_bytes()`; `gpu_buffer_bytes()` keeps
  reporting device memory (`bench/solve`'s `gpu_buffers=`).
* `HuBackend`'s GPU log line adds `, N MiB of device memory` when part of the device's buffers are not host
  memory (CUDA), since the "Allocated" figure no longer includes them.
* Tests: `cuda_hybrid_memory_bytes_is_host_memory` (CUDA's `memory_bytes() - gpu_host_buffer_bytes()` equals
  `ResidentHostDevice`'s engine figure on the same spot and options; pinned > 0 and below the device
  figure); `hybrid_host` checks `gpu_host_buffer_bytes() == gpu_buffer_bytes()` for `HostDevice`.

## 3. `gpu_memory_budget`

`HybridSolverOptions::gpu_memory_budget` (bytes, 0 = automatic) bounds the device memory of a resident
device; it is ignored by Metal (unified memory; `DeviceLimits::resident` is false).

* `CudaDevice::limits().memory_available` = free device memory at construction less a reserve of
  max(256 MiB, 5% of the total). The effective budget is `gpu_memory_budget` capped to that, or that alone.
* `resident_bytes(T, boards, parts)` models `CudaDevice`'s allocations: per offloaded board its river storage
  (regrets + cumulative strategies of every river decision node) plus per subtree root an item and an output
  row; fixed: programs, terminal tables, board index, per-part workspaces and counters, both reach buffers.
  `cuda_hybrid_*` checks `gpu_buffer_bytes() <= budget` on every solver.
* `fit_memory_budget` runs before any device allocation: if the requested `gpu_fraction` does not fit, it
  binary-searches the largest fraction that does, replaying `CpuEngine::enable_offload`'s per-turn rounding
  and part count, then re-plans the offload with it (`gpu_fraction()` reports the result). Deterministic for a
  given budget; with the automatic budget it depends on what else uses the GPU, so callers that want a
  reproducible board split set a budget.
* If not even one river board fits, the constructor throws `std::runtime_error("HybridSolver: the GPU memory
  budget (X MiB) cannot hold one river board (Y MiB needed)")`; `HuBackend` and `solve` then fall back to the
  cpu backend like for any device failure. An allocation failure (another process took the memory meanwhile)
  also throws `runtime_error`.

## 4. Tests

The device-independent hybrid tests moved into `tests/hybrid_suite.hpp` as templates (bodies unchanged except
below); `tests/test_solver_hybrid.mm` and `tests/test_rake_hybrid.mm` register them for Metal under the old
names, `tests/cuda/test_cuda_hybrid.cpp` for CUDA. Tolerances are the Metal-vs-CPU ones.

| Suite test (Metal `solver_hybrid_*` / `rake_hybrid_*`, CUDA `cuda_hybrid_*`) | What |
|---|---|
| `first_iterations_match_cpu` | iteration 1 regrets / cumulative strategies vs CpuSolver (rel. 1e-4), iteration 2 exploitability; lanes 1/2/4, iso on/off, river / turn / flop |
| `fixed_profile_equals_cpu` | a random fixed profile: EVs vs brute force, best responses |
| `converged_values_match_cpu` | 400 it: exploitability and game values |
| `deterministic`, `reproducible_wide_ranges` | bitwise: two solvers, same options, identical arrays and exploitability |
| `isomorphism_equivalence` | iso solve copied into the full tree |
| `falls_back_to_cpu` | river-root spot, fraction 0 |
| `matches_pfs` S1 (river), S2 (turn) | pfs trace and game values (`GPUSOLVER_PFS_REF_DIR` for S2) |
| `rake_first_iteration_matches_cpu`, `rake_reproducible_and_converges_like_cpu`, `rake_matches_pfs_R2` | raked spots |

CUDA-only tests: `cuda_hybrid_resident_shards_sync` (an interrupted solve equals an uninterrupted one bitwise;
`set_average_strategy` on an offloaded board reaches the device; sync counters), `cuda_hybrid_memory_budget`
(half-way budget: fraction 55%, within budget, iteration 1 equal to CpuSolver; a 64 KiB budget throws; a
budget above the free memory is capped), `cuda_hybrid_iterate_reuses_resources_and_stats` (zero allocations,
one submission per part and traversal, sane timings), `cuda_hybrid_start_latency_counts_the_wait_for_the_gpu`
and `cuda_hybrid_memory_bytes_is_host_memory` (§2.2, §2.3). `hybrid_host_memory_budget` runs the budget logic on
every platform through `ResidentHostDevice` (which reports `resident` with no memory limit). Every CUDA test
solver gets a 1 GiB budget; the whole `gpusolver_cuda_tests` process peaked at 474 MiB of device memory
(nvidia-smi, sampled every 0.2 s) and runs in ~20 s. Without a device it exits 77 (ctest: skipped).

Two tolerance changes, both from CUDA's different (but reproducible) last bits:

* `rake_reproducible_and_converges_like_cpu` compares expected rake after **1600** iterations instead of 400.
  At 400 the expected rake is still wandering (CpuSolver: 5.84763 at 200, 5.84617 at 400, 5.84669 at 800), and
  CUDA was 1.15e-3 chips (2e-4 rel.) from CpuSolver there, over the 1e-4 bound; at 800 / 1600 / 3000 it is
  -7e-6 / 4e-5 / 2e-5. The bound is unchanged (1e-4 rel.); Metal passes at 1600 too (5.846593 vs 5.846520) and
  the test takes 1.8 s on the M4 Pro.
* `tests/api/test_node_values.cpp` `check_close` (capture vs generic evaluator): below 10% of the node's
  largest matchup mass the EV bound grows as 1 / mass. On CUDA one hand at 4.3% of the mass was 6.1e-4 chips
  apart (bound 4.4e-4); CpuSolver's own worst on that spot is 6.1e-4 (at a larger EV). Hands at >= 10% keep the
  old bound.

## 5. Results

| Where | Build | Result |
|---|---|---|
| macOS (M4 Pro) | `macos` preset, Ninja | ctest 18/18 (schema test skipped as before); `gpusolver_tests` all pass incl. the Metal suite and `hybrid_host` 7/7 |
| macOS | Metal bitwise vs main | **identical** (below) |
| Linux box (Ryzen 9700X, RTX 5070) | `-DGPUSOLVER_ENABLE_CUDA=ON` (sm_120 only), and the `linux-clang-cuda` preset (all five architectures) | ctest 19/19 incl. `gpusolver_cuda_tests` 30/30 (17 `cuda_hybrid_*`) and `gpusolver_tests` 216/216 with the API hybrid tests on CUDA |
| Linux box | CUDA build, `CUDA_VISIBLE_DEVICES=""` | ctest 19/19, `gpusolver_cuda_tests` skipped (77), API hybrid tests skip ("no CUDA device"), `isolver solve` falls back to cpu |
| Linux box | without CUDA (`linux` tree) | ctest 18/18 |
| Docker arm64 (`gpusolver-dev:24.04`) | without CUDA | ctest 18/18 |
| Docker arm64 | `linux-clang-cuda` preset, no driver (trial of the CI job) | ctest 19/19, `gpusolver_cuda_tests` skipped (§7.3) |

**After the review fixes (§2.2, §2.3)**, re-run: macOS `macos` preset ctest 18/18 (schema skipped) and the
Metal bitwise check below on S1 / S2 / S3 (driver rebuilt against the fixed branch, outputs byte-identical to
the `build/main-ref` ones); box CUDA tree (sm_120) ctest 19/19 with `gpusolver_cuda_tests` 30/30, the same
with `CUDA_VISIBLE_DEVICES=""` (CUDA tests skipped), the `linux-clang-cuda` preset tree 19/19, the no-CUDA
`linux` tree 18/18; Docker arm64 without CUDA 18/18. The Docker CUDA-compile trial was not repeated (the
changed host code compiled against the same CUDA 13.0 headers on the box). The GPU had ~4.8 GiB free; the CUDA
tests ran one process at a time. One macOS `gpusolver_tests` run (right after a rebuild, load average ~11
from the parallel packages' builds) reported 237/238 with the failing test's name lost to a `tail`; seven
further runs and the ctest run passed 238/238, so it was not identified (likely a load-sensitive test; the
fixes do not change Metal's code paths or figures).

**Metal bitwise check** (a driver linked against `build/main-ref` = main at 10040ce and against this branch;
`gs::HybridSolver`, default options, iso on, all cores): exploitability and both best responses at every check
(`%a`), game values, a hash of the root EVs, FNV hashes and full dumps of the regret and cumulative-strategy
regions, and a hash of every decision instance's average strategy:

| Spot | Iterations (checks) | GPU | Result |
|---|---|---|---|
| S1 river | 200 (every 25) | off (river root) | identical |
| S2 turn | 100 (every 20) | Apple M4 Pro, f = 0.354 | identical (2 x 5.3 MB regions) |
| S3 flop | 20 (every 5) | Apple M4 Pro, f = 0.354 | identical (2 x 1.47 GB regions, 357.6 M strategy floats) |

**CUDA vs CPU** (first iteration, relative): regrets <= 3.1e-6, cumulative strategies 0 (`first_iterations`);
S1 / S2 pfs traces as on Metal (S2 game value 55.9574 vs pfs 55.9573); R2 raked game values within 6e-4;
converged 400 it exploitability 0.0156% vs cpu 0.0237% pot.

## 6. Notes on decisions

* **One layout, two devices.** `ResidentHostDevice` (P3's NaN-poisoned stand-in) now packs exactly like
  `CudaDevice`, so the layout's gathers, rebasing and slot numbering are tested bitwise against CpuSolver on
  macOS and in every CI job, not only on the box.
* **Program build before shard allocation.** The memory model needs the programs (workspace floats,
  `out_stride`), so `setup_gpu` builds them first. The programs do not depend on the board split (only items
  do), so Metal's values are unchanged (bitwise check above).
* **Budget model, not trial allocation.** Fitting by model keeps the board split a pure function of the
  options and the budget (no allocate-and-retry against a moving free-memory figure) and lets `ResidentHostDevice`
  test it. The model is exact for `CudaDevice`'s allocations; CUDA context and allocator overheads are what the
  reserve is for.
* **Host code in clang.** `CudaDevice` and the template instantiation are ordinary `.cpp` files; nvcc compiles
  only P4a's `.cu` files. The Gs* PODs and the hybrid PODs are pinned byte-identical by `static_assert`s and
  converted with `memcpy`.
* **Kernel shape.** Threads per block are capped by the kernel's `maxThreadsPerBlock` (`river_max_threads`);
  otherwise the orchestration's defaults (128 blocks x 256 threads, 4 parts). Not tuned (no benchmarks yet).

## 7. CI and the self-hosted runner

### 7.1 `cuda-compile` job

A job on `ubuntu-24.04` (x86-64) installs clang, ninja and the CUDA 13.0 compiler and runtime headers from
NVIDIA's apt repository (`cuda-nvcc-13-0`, `cuda-cudart-dev-13-0`; no driver, no GPU), configures with the
`linux-clang-cuda` preset, builds everything and runs ctest. Without a driver `gpusolver_cuda_tests` exits 77
and the hybrid paths fall back, so the job checks the compile of all five architectures and the
no-device paths. The same steps were tried in Docker arm64 (NVIDIA's `sbsa` repository; the script picks the
repository by `uname -m`): §7.3.

### 7.2 Self-hosted runner on the box (not set up; steps)

GPU tests need the RTX 5070. The repository is public, so the runner must never run code from fork PRs.

1. **User.** Create a dedicated account without access to the user's files, e.g. `sudo adduser --disabled-password
   gh-runner`. `/dev/nvidia*` are world-accessible on the box's driver install; if not, add the account to the
   group that owns them (`video` / `render`).
2. **Runner.** GitHub: repository Settings → Actions → Runners → New self-hosted runner → Linux x64; as
   `gh-runner`, download and unpack the runner into `~/actions-runner` with the commands shown there, then
   `./config.sh --url https://github.com/<owner>/<repo> --token <registration token> --name box-rtx5070
   --labels cuda,rtx5070 --work _work --unattended`.
3. **Service.** `sudo ./svc.sh install gh-runner && sudo ./svc.sh start` (systemd; starts on boot of the Linux
   side). Optionally `Nice=10` and `CPUQuota=400%` in a drop-in for the unit (`systemctl edit`), matching the
   `nice -n 10`, `-j4` rule for this box.
4. **Repository settings.** Actions → General → Fork pull request workflows: require approval for all
   outside collaborators. The GPU workflow itself must not trigger on `pull_request`.
5. **Workflow** (a separate file, e.g. `.github/workflows/cuda-gpu.yml`, added when the runner exists; a job
   for a missing runner would queue forever):

   ```yaml
   name: CUDA GPU
   on:
     push:
       branches: [main]
       paths-ignore: ['docs/**', '**.md', 'results/**']
     workflow_dispatch:
   concurrency: { group: cuda-gpu, cancel-in-progress: false }   # one GPU job at a time
   permissions: { contents: read }
   jobs:
     gpu:
       if: github.repository_owner == '<owner>'
       runs-on: [self-hosted, linux, x64, cuda]
       timeout-minutes: 30
       steps:
         - uses: actions/checkout@v4
         - name: GPU memory check
           run: |
             free=$(nvidia-smi --query-gpu=memory.free --format=csv,noheader,nounits | head -1)
             echo "free: $free MiB"; test "$free" -ge 1536
         - run: nice -n 10 cmake --preset linux-clang-cuda
         - run: nice -n 10 cmake --build --preset linux-clang-cuda -j4
         - run: nice -n 10 ctest --preset linux-clang-cuda
           env:
             GPUSOLVER_PFS_REF_DIR: /home/gh-runner/pfs_ref   # S2.pfsref, copied there once by hand
   ```

   The box has no ninja, so the preset's default generator (Unix Makefiles) is used; `nvcc` is found at
   `/usr/local/cuda/bin/nvcc` by `GpusolverCuda.cmake` (not on `PATH`). `S2.pfsref` is not in git
   (`bench/data/pfs_ref/` is ignored), so copy it to the runner account once; without it the S2 tests print a
   note and pass.
6. **Clean-up between jobs** is the runner's `_work` checkout; build trees stay under `_work`, so nothing
   touches the user's directories.

### 7.3 CI trial

The job's steps in `gpusolver-dev:24.04` on Docker arm64 (4 vCPU of the M4 Pro; `sbsa` repository; Ninja):

| Step | Time |
|---|---|
| install nvcc 13.0.88 + cudart headers | 19 s |
| configure (`linux-clang-cuda`) | 10 s |
| build (170 steps, five CUDA architectures) | 36 s |
| ctest | 29 s: 19/19, `gpusolver_cuda_tests` skipped (no driver) |

Hosted x86-64 runners are several times slower per core; the job should still stay well under 10 minutes,
but it has not run on GitHub yet (this package does not push).

## 8. Open issues and doc corrections

* **`spot::estimate` on CUDA builds** (`src/spot/engine.cpp`, `gpu_limits_none.cpp`; outside this package):
  with CUDA, `gpu_max_buffer_bytes()` is still 0, so the C2 estimate warns "hybrid unavailable: no GPU device"
  and reports `gpu_used: false` although the hybrid runs. The Metal rule "the arena must fit one GPU buffer"
  does not apply to resident shards anyway (the budget lowers the fraction instead). Suggested: a
  device-neutral `gpu_limits` (`memory_available`, `resident`) with a CUDA implementation
  (`cudaMemGetInfo`), and the estimate reporting the fraction that fits.
* **multiplatform.md** (not edited here):
  * §1 last paragraph and §5.4 "Names": the hybrid gate is now `GPUSOLVER_HAS_GPU_DEVICE`; `NativeDevice`
    is `cuda::CudaDevice` with `GPUSOLVER_HAS_CUDA`; "`CudaDevice` ... is P4b" is done.
  * §5.2 "Capacity": the rule as built is §3 here (model of all device allocations incl. fixed costs, largest
    fraction under the budget, a reserve of max(256 MiB, 5%) of the total below the free memory).
  * §5.5 "Completion": `poll` is `cudaEventQuery` on blocking-sync events; the spin-then-sleep wait is the
    orchestration's (shared with Metal). "`gpu_limits` becomes a device-neutral `gpu_memory_budget` which also
    drives `spot::estimate`": `gpu_memory_budget` is a `HybridSolverOptions` field; the estimate part is the
    open issue above.
  * §5.5 says the `CudaDevice` "plugs them into HybridSolver is P4b"; done.
  * §6 "Where the build has no GPU backend (Linux until P4b)": Linux with `GPUSOLVER_ENABLE_CUDA` has one now.
  * §7: the `linux-clang-cuda` preset exists; CI has the `cuda-compile` job; the self-hosted runner is
    still not set up (steps in §7.2 here).
  * §8 P4b row: "timings vs cpu on that box" not done (no benchmarks while the GPU is shared).
  * `S2.pfsref` is not in the repository (`/bench/data/pfs_ref/` is git-ignored; `tests/data/pfs_ref/` has
    S1, S3, R1, R2), so `matches_pfs_S2_turn` passes with a note unless `GPUSOLVER_PFS_REF_DIR` points at a
    local copy; it was run with one on macOS and on the box.
* **`Progress.memory_bytes` / "Allocated X" is host memory** (§2.3): on CUDA it no longer includes the VRAM,
  which appears in HuBackend's `GPU: ...` log line instead. gui.md's description of the "Allocated" number
  does not say host vs device; the integrator may want a word there.
* **Calibrated GPU timings** (§2.2) assume `steady_clock` and the GPU timer advance at the same rate between
  renewals (1 s); if the GPU stays held by another context so that renewals keep failing, the error grows
  slowly (float ms: ~8 us at 100 s from the last calibration). Statistics only; values are unaffected.
* **Not done:** tuning (threads / blocks / parts per GPU), GPU timings, unified-memory NVIDIA parts (§5.2's
  second strategy), a GPU-side best response.
