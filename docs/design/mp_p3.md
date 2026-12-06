# P3 results: `HybridSolver<Device>` and the `GpuDevice` concept (2026-12-06)

Package P3 of docs/design/multiplatform.md (§5.4, §11.3). Branch `p3/hybrid`. For the integrator, to merge
into multiplatform.md (§5.4, §8 P3 row, §11.3) and m6.md.

## 1. What was done

`src/metal/solver_hybrid.mm` (632 lines, Objective-C++) is split into three parts:

| File | Content |
|---|---|
| `src/hybrid/hybrid_solver_impl.hpp` | The portable host orchestration, `gs::hybrid::HybridSolver<Device>`. Plain C++, no Objective-C, no device header; compiles with clang on macOS and Linux. Option checks, lane choice, the river training program (`build_program`), items, shard map, per-part reach ranges, the `RiverOffload` hooks (`submit` / `settle` / `wait_part` / `item_row`), timing statistics, and the evaluation hooks (shard syncs). The board split, part planning, offload tasks and f64 sums into partial slot 0 were already in `CpuEngine` (`enable_offload`, `offload_task`) and stay there. |
| `src/hybrid/gpu_device.hpp` | The C++20 concept `GpuDevice`, and what the orchestration hands a device: `RiverTables`, `ShardMap`, `ByteRange`, `DeviceLimits`, `CompletionLog`. |
| `src/hybrid/river_program.hpp` | The kernel PODs (`RiverParams`, `SubtreeProg`, `DecOp`, `TermGroup`, `RiverItem`), with `<cstdint>` as the only include, so kernels can mirror them. Moved out of the `.mm`; sizes are pinned by `static_assert`s. |
| `src/metal/metal_device.{hpp,mm}` | `gs::metal::MetalDevice`: a plain C++ header with the Metal objects behind a pimpl. The `.mm` holds the code that was in `setup_gpu` / `submit` / `settle` / `wait_part`, unchanged. |
| `src/metal/hybrid_metal.cpp` | `template class HybridSolver<MetalDevice>;`, in plain C++. |
| `src/hybrid/host_device.{hpp,cpp}` | Test-only `HostDevice` / `ResidentHostDevice` and their instantiations (§4). |
| `tests/test_hybrid_host.cpp` | 6 tests over `HostDevice`, on every platform (§4). |
| `cmake/GpusolverHybrid.cmake` | Adds the Metal device sources to `gpusolver_metal`, and the test library `gpusolver_hybrid_host`. |

**Names.**
* The template is `gs::hybrid::HybridSolver<Device>`.
* `include/gpusolver/solver_hybrid.hpp` defines the class template with the same public API as before, plus
  `gpu_device()`, which returns the device name (for E5's "report which GPU device"). With
  `GPUSOLVER_HAS_METAL` it also defines:
  * `using NativeDevice = metal::MetalDevice;`
  * `extern template class hybrid::HybridSolver<NativeDevice>;`
  * `using HybridSolver = hybrid::HybridSolver<NativeDevice>;`
* So `gs::HybridSolver` is what the registry creates, and every caller compiles unchanged:
  `src/session/hu_backend.cpp`, `bench/solve.cpp`, `tests/api/test_node_values.cpp` and the `.mm` tests.
  None of them needed an edit.
* `Solver` stays the virtual base. `HybridSolver<Device>` is `final`, with a pimpl, so the public header
  includes no internal header.

**Other changes outside the new files:**
* `CMakeLists.txt`: drops `solver_hybrid.mm` from `gpusolver_metal` and adds one line,
  `include(GpusolverHybrid)`.
* `tests/CMakeLists.txt`: one source line and one `target_link_libraries` line.
* `include/gpusolver/arena.hpp`: a comment only (§2.3).
* `river_solve.metal`: a comment only (which struct it must match).
* `src/core/cpu_engine.hpp`: an alignment fix (§3). **P4a changes the same line in its own way, so the
  two branches conflict there; see §3.1 for how to resolve it.**

## 2. The `GpuDevice` concept as built

The concept in `gpu_device.hpp`:

```c++
template <class D>
concept GpuDevice = std::constructible_from<D, CompletionLog&> && requires(...) {
  { D::kArenaAlignment } -> std::convertible_to<size_t>;
  { cd.name() } -> std::convertible_to<std::string>;
  { cd.limits() } -> std::same_as<DeviceLimits>;                 // threadgroup memory (lane choice)
  { d.load_kernel(lanes, raked) } -> std::convertible_to<int>;  // max threads per threadgroup
  d.allocate_shards(arena, shard_map);
  d.upload_tables(tables);                                      // + output rows, workspaces, counters
  { d.submit(part, p, prm, reach_ranges) } -> std::convertible_to<double>;  // commit time
  d.settle();
  { cd.poll(part) } -> std::same_as<bool>;                      // any thread, non-blocking
  { cd.out_rows() } -> std::same_as<const float*>;
  d.sync_shards_to_host();
  d.sync_shards_to_device();
  { cd.buffer_bytes() } -> std::convertible_to<size_t>;
};
```

### 2.1 Differences from the §5.4 list (the code needs them)

* **`fetch_out(part)` → `out_rows()`.**
  * Many participants read a part's rows concurrently: each turn's offload task calls `wait_part` on its
    own. So making rows visible cannot be a per-call copy.
  * The contract is instead: once `poll(part)` is true, the part's rows in `out_rows()` are host-visible.
  * A CUDA device enqueues the D2H copy of the part's rows on the part's stream before its completion
    event, so `poll` covers it.
* **`submit(part, traverser, RiverParams, reach ranges)`** returns the host commit time in the device's
  time base, for the start-latency statistic.
  * The orchestration builds `RiverParams`: DCFR factors, item range, strides.
  * The reach ranges are the arena byte ranges of the parent turn chance nodes' reach rows for the part's
    turns, precomputed per (traverser, part) and merged.
  * Metal ignores them; a resident-shard device copies them H2D.
* **Added:**
  * `name()`.
  * `limits()` and `load_kernel()`: the lane choice and the threads check stay portable.
  * `settle()`: Metal's wait until the last command buffer is scheduled; for CUDA probably a no-op.
  * `buffer_bytes()`: for `memory_bytes()`.
  * `sync_shards_to_device()`: needed because `set_average_strategy` writes the host arena (§2.2).
* **Completion records.** The device reports each finished part into a `CompletionLog` owned by the
  orchestration: start, end, ok, in per-part submission order, from any thread (Metal: its completion
  handlers). The orchestration folds the timings into `HybridStats` as before.
* **`kArenaAlignment`** is a static member of each device: Metal 16384, `HostDevice` 64. The core cannot see
  the device, so `arena.hpp` keeps `kGpuArenaAlignment` (16 KiB with Metal) as a mirror, and
  `HybridSolver<Device>` `static_assert`s that `kArenaPageSize` is a multiple of `Device::kArenaAlignment`.
  §11.4's "P3 moves it into the GpuDevice concept" is therefore only half true: the requirement now lives in
  the device, and the core's constant is checked against it.

### 2.2 Shards and the evaluation hooks

* **`ShardMap`.** At setup, the orchestration computes the arena byte ranges a device must own during
  training: per river decision node and turn board, the regrets and cumulative strategy of the boards
  `[first river board of t, gpu_end[t])`, sorted and merged.
  * Metal ignores them: zero-copy over the whole arena, as before.
  * `CudaDevice` gets exactly the ranges to keep resident.
* **When the host is current.** The orchestration tracks this with two flags:
  * `host_stale`: set by `iterate()` when a device exists. The first host read after it calls
    `sync_shards_to_host()` once, under a mutex. Host reads are `best_response_values`, `current_values`,
    `root_values`, `average_cfv`, `average_strategy`, `current_strategy` and `arena()`.
  * `device_stale`: set by `set_average_strategy` (after syncing the host). The next `iterate()` calls
    `sync_shards_to_device()` first.
* For Metal both syncs are no-ops: the cost is one atomic load per accessor.

### 2.3 Notes for P4 (`CudaDevice`)

* `RiverItem.slot` is set to the river board, which is the storage slot in the arena. That matches P4a's
  in-progress `GsRiverItem.slot` (`src/cuda/kernels.h` in the p4a worktree). Metal ignores the field.
* A resident-shard device renumbers `slot`, and rebases `DecOp::reg_off` / `cum_off` / `bs`, in its own copy
  of the tables in `upload_tables`. The orchestration's tables stay in arena terms.
* `ResidentHostDevice` (§4) is the executable spec of the resident model:
  * Its private arena copy is NaN except for the shards and the reach ranges of each submit.
  * The host's shard ranges are NaN-poisoned while the device owns them.
* The template is compiled by clang only. nvcc sees `river_program.hpp`-style PODs (P4a's `kernels.h`
  mirrors them).

## 3. Bug found and fixed: misaligned f64 partial sums on x86-64

* **The crash.** On the Linux box (Zen 5, `-march=native`), the first hybrid run off Apple segfaulted in
  `CpuEngine::offload_task`, on `vmovapd %zmm0, ...`.
* **Cause.** `offload_task` maps `RiverPlan::partial` with `Eigen::Map<..., Aligned64>`, but `partial` was a
  plain `std::vector<double>`, which glibc aligns to 16 bytes. NEON does not fault on misaligned access, so
  macOS and Linux arm64 never showed it. Before P3 the hybrid could not run on x86, so nothing reached this
  code there.
* **Fix.** In `src/core/cpu_engine.hpp` (not `solver_cpu.cpp`, which P2b owns), `partial` uses a 64-byte
  `VectorAlignedAllocator`. Every `partial_at` offset is a multiple of the 64-byte row stride.
* **Effect on macOS.** Values and summation order are unchanged; the bitwise checks in §5 were rerun after
  the fix.
* **CI.** Without this fix, the new `test_hybrid_host` would crash on x86-64 runners with AVX-512.
* **Test.** `hybrid_partial_sums_vector_aligned` (in `tests/test_hybrid_host.cpp`) allocates
  `decltype(CpuEngine::RiverPlan::partial)` at many sizes and checks that every buffer is
  `PlatformTraits::kVectorAlign` (64-byte) aligned. It runs on every platform in milliseconds.

### 3.1 Conflict with P4a: keep P3's allocator

P4a found the same crash on the box and fixed the same line differently: in its worktree,
`src/core/cpu_engine.hpp` changes `partial` to `std::vector<double, Eigen::aligned_allocator<double>>` and
adds `#include <Eigen/Core>` (mp_p4a.md §5 item 1; P4a's change is uncommitted as of this writing). When
I merged both versions of `cpu_engine.hpp` onto main's in a scratch repo, git reported a content conflict
there. The review found that `CMakeLists.txt` merges cleanly. The integrator has to pick one version on
purpose; both allocators cannot be kept, since they declare the same member.

**Recommendation: keep P3's `VectorAlignedAllocator` and drop P4a's hunk, including its `<Eigen/Core>`
include.** The reason:

* `offload_task` maps `partial` with `Eigen::Map<..., Eigen::Aligned64>`, so the memory must be 64-byte
  aligned on every target. `VectorAlignedAllocator` always aligns to `PlatformTraits::kVectorAlign` (64).
* `Eigen::aligned_allocator` aligns only to `EIGEN_MAX_ALIGN_BYTES`: 64 with AVX-512, 32 with AVX2, and 16
  on NEON. That stops the AVX-512 fault. But in any build without `NDEBUG`, Eigen's `MapBase::checkSanity`
  asserts `"data is not aligned"` whenever an `Aligned64` map gets a pointer that is only 16- or
  32-byte aligned. I checked this with a standalone program against Homebrew Eigen 5 on this Mac:
  `EIGEN_MAX_ALIGN_BYTES=16`, and the `Aligned64` map aborted on the allocator's pointer. A Debug build on
  arm64 or on AVX2 x86 would therefore abort as soon as partial sums are used.
* Checked: with P4a's line swapped into this branch, `hybrid_partial_sums_vector_aligned` fails on macOS
  (27 of 56 buffers misaligned). With P3's line it passes on macOS, on Linux arm64 and on the x86-64 box.
  If the integrator keeps P4a's version anyway, this test will fail on arm64 and must change too.

P4a's comment line ("Read through the Aligned64 MapD of solver_cpu.cpp") is accurate and can be merged
into P3's comment above the allocator. Nothing else in P4a's change depends on which allocator is used,
since `partial` is only touched through `partial_at` and `assign`.

## 4. `HostDevice`: the orchestration tested on every platform

`BasicHostDevice<Resident>` (test-only, `gpusolver_hybrid_host`):

* **Asynchronous like a GPU.** `submit` queues the part for one worker `std::thread`. The worker runs the
  part's items in order, signals the part (`poll`) and records its completion.
* **Same arithmetic as CpuSolver.**
  * Regret matching, the DCFR update and opponent sums are done element by element exactly as
    `solver_cpu.cpp` / `river_solve.metal` do them, under `#pragma clang fp contract(off)`.
  * Terminals use the CPU's `showdown_scan<4>`, `fold_scan<4>` and `showdown_scan_raked<4>` on the
    program's 4-lane groups.
* **Two memory models.**
  * `HostDevice`: zero-copy, like Metal.
  * `ResidentHostDevice`: resident shards, like the CUDA plan, NaN-poisoned (§2.3).

Tests (`tests/test_hybrid_host.cpp`, about 1.4 s on the M4 Pro). None is timing-sensitive.

1. `hybrid_host_full_offload_is_cpu_bitwise`: with `gpu_fraction` 1 every board is summed in board order
   into one partial slot, as CpuSolver does with `river_segments = 1`. On a turn spot, a raked turn spot and
   a small flop spot, each with and without isomorphism, three checks:
   * Exploitability every 4 iterations is bit for bit CpuSolver's, for both memory models, at different
     thread counts and part splits.
   * The regret and cumulative-strategy arrays are identical.
   * Root EVs are identical.
2. `hybrid_host_resident_equals_shared`: partial offload, iterate, then evaluate. A strategy is then read
   and overwritten (`set_average_strategy`) on a device board, and training continues. Checks:
   * The resident model's bits equal the zero-copy model's.
   * The sync counters move as expected.
3. `hybrid_host_partial_offload_matches_cpu`: the default 35% split against CpuSolver after 50 iterations
   (1e-4 relative; in practice equal).
4. `hybrid_host_deterministic`: thread counts 1 / 6 / 3 and parts 1 / 4 / 9 (the last one resident) give
   identical arrays.
5. `hybrid_host_stats_and_fallbacks`:
   * `HybridStats` counts (traversals, submissions = parts × traversals, busy ≤ exec).
   * `gpu_device()`, `gpu_buffer_bytes()`.
   * No device object for fraction 0 or a river root.
   * Option validation.
6. `hybrid_host_device_failure_is_fatal`: a failed part makes `iterate()` throw "a GPU command buffer
   failed", and the next `iterate()` throws too.

**Mutation checks** (each one temporarily put into the orchestration; every one turned the suite red):
* Dropping the reach ranges.
* Skipping `sync_shards_to_host`.
* Dropping the cumulative-strategy shard ranges.
* Skipping `sync_shards_to_device`. Test 2 originally caught this only through its sync counter: the
  overwritten instance was on a CPU board, and the power-of-4 restart of the average wiped it. It now
  overwrites a device board and keeps training before iteration 16, so the bits differ.

## 5. Verification

### Tests

| Platform | Where | Result |
|---|---|---|
| macOS arm64 | M4 Pro, Apple Clang, `build/macos` | 233/233 (main: 226/226, + the 6 host tests + the §3 alignment test); ctest 15/15 passed, `gpusolver_schema_validate` skipped as on main. The 10 `solver_hybrid_*` and the `rake_hybrid_*` Metal tests are unchanged and green |
| Linux arm64 | `gpusolver-dev:24.04` container, clang 18 | 209/209; ctest all passed (schema validate skipped) |
| Linux x86-64 | the Linux box, clang 18, `-march=native` (AVX-512) | 209/209 after the §3 fix (segfault before); ctest all passed (schema validate skipped) |
| Linux x86-64, trial merge with `p2b/simd` (7032c9c) | the Linux box, API off | merges without conflict; 128/128, including `hybrid_host_full_offload_is_cpu_bitwise` at P2b's default SIMD width |

Review fix (§3.1): the second round added one test and changed no engine or hybrid source, so the Metal
bitwise comparison below was not rerun. All three platforms in the table were rerun after that change.

### Metal bitwise identical to main

* **Method.** Main (e01707d, exported with `git archive`) and this branch were built side by side
  (`build/main`, `build/macos`), and one driver was linked against each.
  * The driver runs `gs::HybridSolver` with isomorphism on, all cores and the default GPU options.
  * Output: the exploitability and both best-response values as hex doubles at every check, the root game
    values, a hash of the root EVs, an FNV hash and a raw dump of the regret and cumulative-strategy regions,
    and a hash of every decision instance's average strategy.
* **Result.** Text output identical and dumps identical (`cmp`):

| Spot | Iterations (checks) | GPU | Arrays compared |
|---|---|---|---|
| S1 river | 200 (every 50) | CPU-only (river root) | 196,608 B |
| S2 turn | 100 (every 25) | fraction 0.354, 4 lanes | 10.5 MB |
| S3 flop | 40 (every 10) | fraction 0.354, 4 lanes | 2.94 GB; 357,577,245 strategy floats |

### Speed: interleaved A/B, `bench/solve --backend hybrid` on S3

* **Setup.** `--max-iters N --check-every 1000`, so solve time has no best response. Main and P3 runs
  alternate, and who goes first alternates by pair.
* **Noise.** Other packages were compiling on the same Mac: load average 6, rising to 23 during batch 2.
* **Total run time:** about 2 minutes.

| Batch | Iterations | main ms/iter | P3 ms/iter |
|---|---|---|---|
| 1 | 40, 6 pairs | 56.52, 56.17, 56.17, 57.13, 57.43, 63.07 (median 56.83) | 56.33, 56.68, 56.77, 56.59, 58.73, 75.39 (median 56.73) |
| 2 | 100, 6 pairs, heavy external load | median 67.05 | median 65.67 |

* **Paired differences (P3 − main) over 12 pairs:** median +0.5 ms (+0.8%); 5 negative, 7 positive.
* **Quietest pairs:** 1–4 of batch 1 are within ±0.6 ms (±1%).
* **Verdict.** Within noise.
* **Expected.** The device calls per traversal are the same as before plus a few non-inlined C++ calls per
  part. The other differences:
  * one `@autoreleasepool` per part instead of one per traversal;
  * the shard-sync check, one atomic load per accessor.

## 6. Doc corrections for the integrator

* **Merge order with P4a:** `src/core/cpu_engine.hpp` conflicts on the `RiverPlan::partial` line (§3.1).
  Keep P3's `VectorAlignedAllocator`, drop P4a's `Eigen::aligned_allocator` and its `<Eigen/Core>`
  include, and correct mp_p4a.md §5 item 1 ("P3 / P4b: keep that") to match.

* **multiplatform.md §5.1** (line 100) and **§5.4** (line 148) name `src/metal/solver_hybrid.mm`. It is now
  `src/hybrid/hybrid_solver_impl.hpp` (orchestration) and `src/metal/metal_device.mm` (device).
* **§5.4**, the concept's method list: replace it with §2 above.
  * `fetch_out(part)` became the `poll` + `out_rows()` contract.
  * `submit` takes the traverser and `RiverParams` and returns the commit time.
  * New members: `name`, `limits`, `load_kernel`, `settle`, `sync_shards_to_device`, `buffer_bytes`.
* **§11.3**: add that `gs::HybridSolver` is an alias of `hybrid::HybridSolver<NativeDevice>`.
* **§11.4**: `kGpuArenaAlignment` stays in `arena.hpp` as a mirror, checked by a `static_assert` against
  `Device::kArenaAlignment` (§2.1).
* **§8**, P3 row: done; results in this file.
* **m6.md** file table and §7, `gui_research/research_engine_api.md`: line references into
  `solver_hybrid.mm` are stale.
