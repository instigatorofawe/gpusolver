# P4a: CUDA kernels, standalone (results, 2026-12-06)

Package P4a of docs/design/multiplatform.md §8: the CUDA port of the Metal kernels (§5.2, §5.5), with a
narrow POD interface, a thin host launch API, CMake support and tests. Integration into `HybridSolver`
(`CudaDevice`, resident shards) is P4b, after P3. Branch `p4a/cuda`.

## 1. What was built

| File | Content |
|---|---|
| `src/cuda/kernels.h` | The POD interface, plain C (C99 / C++): `GsTravLookup`, `GsTerminalParams` / `GsTerminalArgs`, `GsRiverParams`, `GsSubtreeProg`, `GsDecOp`, `GsTermGroup`, `GsRiverItem`, `GsRiverArgs`. Sizes pinned by static asserts (16 / 36 / 64 / 48 / 56 / 64 / 16 bytes, as the Metal structs). |
| `src/cuda/launch.h` | Host API (plain C++ over the CUDA runtime's C API, no exceptions, no core headers): `device_count`, `device_info`, `launch_vec_add`, `poll_event` / `wait_event`, `launch_showdown_scan`, `launch_fold_scan`, `launch_river_train`, shared-memory sizing helpers. |
| `src/cuda/common.cuh` | Device helpers: `Lanes<L>` (the Metal `vec<float, L>`), warp scans and sums, the dynamic shared memory declaration. |
| `src/cuda/terminal_eval.cu` | `showdown_scan` / `fold_scan`, L = 1, 2, 4 (port of `terminal_eval.metal`). |
| `src/cuda/river_solve.cu` | `river_train`, L = 1, 2, 4, unraked and raked (port of `river_solve.metal`). |
| `src/cuda/probe.cu` | `vec_add` smoke kernel (port of `probe.metal`), device queries, event polling, the shared-memory opt-in helper. |
| `cmake/GpusolverCuda.cmake` | `GPUSOLVER_ENABLE_CUDA` (default OFF), toolchain, flags, `gpusolver_cuda` library, `tests/cuda`. One `include(GpusolverCuda)` line in `CMakeLists.txt`. |
| `tests/cuda/*` | `gpusolver_cuda_tests` (own `main`: exit 77 = ctest "skipped" without a CUDA device; ctest label `cuda`). |

The `.cu` files include only `cuda/kernels.h`, `cuda/launch.h` and `cuda/common.cuh`: nvcc never sees a
Clang-only core header. The tests (clang) include both the core headers and `cuda/launch.h`.

### 1.1 Metal → CUDA mapping

| Metal | CUDA |
|---|---|
| `vec<float, L>` lanes | `Lanes<L>` (struct of L floats, `alignas(4L)`), elementwise `+ - *` |
| `simd_prefix_inclusive_sum` | Hillis-Steele over `__shfl_up_sync` (steps 1..16), fixed order |
| `simd_prefix_exclusive_sum` | the inclusive scan shifted up one lane (`__shfl_up_sync`), lane 0 = 0 |
| `simd_broadcast(x, 31)` | `__shfl_sync(x, 31)` |
| `simd_sum` | `__shfl_xor_sync` butterfly (IEEE `+` is commutative, so every lane gets the same bits) |
| `threadgroup_barrier(mem_threadgroup / mem_device)` | `__syncthreads()` |
| `threadgroup` arrays, `[[threadgroup(0)]]` | static `__shared__` arrays, one `extern __shared__` dynamic buffer |
| `as_type<uint>(D) == 0`, `signbit(r)` | `__float_as_uint` tests |
| `atomic_fetch_add_explicit(counter, 1, relaxed)` | `atomicAdd(counter, 1u)` |
| `constant RiverParams&` | kernel argument by value (constant bank) |

`__syncthreads()` alone is enough where Metal uses `mem_device`: it waits for the block and makes every
global and shared memory access before it visible to the block's threads. multiplatform.md §5.5 says
"`__syncthreads()` plus `__threadfence_block()`"; the fence is redundant (doc correction, §5).

### 1.2 Interface decisions

* **Addressing generalized for resident shards (§5.2).** Metal's river kernel has one `arena` buffer and
  addresses `arena + parent_off + turn * parent_bs` (reach) and `arena + reg_off + rb * bs` (regrets,
  cumulative strategy). The CUDA kernel takes two bases and a storage slot per item:
  `reach_base + parent_off + item.turn * parent_bs` and `strat_base + reg_off + item.slot * bs`; terminal
  tables still come from `board_index[item.river_board]`. With the whole arena on the device,
  `reach_base = strat_base = arena` and `slot = river_board` (exactly Metal). For P4b's shards, the host
  packs the GPU boards' regrets / cumulative strategies into a compact VRAM buffer (slot = position among
  the GPU boards, per-node `reg_off` / `cum_off` / `bs` into that buffer) and the parent reach rows into a
  small upload buffer, with no kernel change. `GsRiverItem.slot` takes the `uint4`'s unused 4th word.
* **Grid of the terminal kernels.** Metal dispatches (lane group, row); CUDA uses (row, lane group), because
  `gridDim.y` is limited to 65535 and a batch can have more rows than that is safe for. The launch
  function rejects `n_terminals / lanes > 65535`.
* **Counter reset.** `launch_river_train` resets the part's item counter with `cudaMemsetAsync` on the
  launch stream, so the host needs no shared-memory write (Metal's host `memset`s the counter in unified
  memory).
* **Dynamic shared memory.** The prefix array is `(concat_stride + 1) * L` floats: up to 63.7 KB for
  1326 opponent hands at L = 4. CUDA's default limit is 48 KiB for static and dynamic shared memory
  together, so a kernel's default dynamic limit is 48 KiB less its static arrays (`river_train` L = 4:
  1520 B static, so 47632 B dynamic; `showdown_scan` L = 4: 636 B static). The launch functions read the
  kernel's current limit (`cudaFuncGetAttributes().maxDynamicSharedSizeBytes`) on first use and raise it
  with `cudaFuncSetAttribute` whenever a launch needs more (cached per kernel, serialized so it only
  grows). The RTX 5070 allows 99 KB per block (static + dynamic), so L = 4 fits every range up to 1326
  combos (63.7 KB + 2.5 KB at most; Metal's 32 KB forces L = 2 or 1 above ~650 combos).
  `river_static_smem_bytes()` gives the static part (1.5-2.5 KB) for P4b's lane choice.
  *Review fix:* the first version skipped the opt-in whenever the dynamic size was <= 48 KiB, comparing
  against 48 KiB alone; launches with L = 4 and 993-1023 opponent hands (`river_train`) or 1011-1023
  (`showdown_scan`) then failed with `cudaErrorInvalidValue`. The new tests below reproduced that before
  the fix (both failed with exactly that error) and pass after it.
* **Completion.** `wait_event` implements §5.5: `cudaEventQuery` spinning for `spin_us` (default 50), then
  20 µs sleeps.
* **Errors.** Launch functions return `cudaError_t` (validation: `cudaErrorInvalidValue` without
  launching). No exceptions cross the `.cu` boundary.

## 2. Toolchain

* **nvcc**: `CMAKE_CUDA_COMPILER`, else `/usr/local/cuda/bin/nvcc` if it exists (it is not on the box's
  `PATH`), else CMake's search. CUDA >= 12.8 is required (sm_120).
* **Host compiler: clang 18** (the project's `CMAKE_CXX_COMPILER`, unless `CMAKE_CUDA_HOST_COMPILER` is
  given). Why: CUDA 13.0 accepts clang 18 without `-allow-unsupported-compiler`; host objects of the `.cu`
  files and the clang `.cpp` files then share one compiler and one standard library, so the launch API's
  C++ types (`DeviceInfo`, references to the POD structs) have one ABI. gcc 14 also works
  (`-DCMAKE_CUDA_HOST_COMPILER=g++`): checked on the box, all 11 CUDA tests pass; the device code does not
  depend on the host compiler. Windows will use MSVC as host (P5).
* **Arithmetic flags**: `-fmad=false -prec-div=true -prec-sqrt=true -ftz=false`, no `--use_fast_math`.
  Checked in the output: the PTX of `river_solve.cu` has no `fma` instruction (only `mul.rn`, `add.rn`,
  `div.rn.f32`); the SASS `FFMA`s all come from ptxas's correctly rounded `div.rn.f32` expansion
  (`terminal_eval.cu`, which divides nothing, has none).
* **Architectures**: `80-real;86-real;89-real;90-real;120` (SASS for A100, Ampere and Ada consumer parts,
  H100; SASS + PTX for sm_120, the RTX 5070, so newer GPUs JIT from PTX). Override with
  `-DCMAKE_CUDA_ARCHITECTURES=120` for faster local builds.
* **Resources** (sm_120, ptxas): `river_train` uses 58-64 registers, no local memory (16-byte stack in three
  of the six variants), 1.5-2.5 KB static shared memory.

## 3. Tests (`tests/cuda`, built only with `GPUSOLVER_ENABLE_CUDA`)

| Test | What |
|---|---|
| `cuda_vec_add` | smoke kernel, n = 1000003 |
| `cuda_launch_rejects_bad_shapes` | bad lanes / threads / padding / missing counter return `cudaErrorInvalidValue` and launch nothing |
| `cuda_showdown_scan_matches_naive`, `cuda_fold_scan_matches_naive` | synthetic tables (5 boards, 230 × 310 hands), 7 rows through a non-trivial board index; L = 1, 2, 4; 64-1024 threads; vs `showdown_naive` / `fold_naive`, worst error < 1e-5 of pay × Σ reach (the Metal tolerance) |
| `cuda_terminal_kernels_wide_opponent_ranges` | showdown and fold, L = 4, 256 threads, 1015 / 1100 / 1326 opponent hands (230 traverser hands): 1015 needs 48736 B of dynamic shared memory, under 48 KiB alone but over it with the static arrays; 1100 and 1326 need more than 48 KiB of dynamic memory alone. vs the naive references, < 1e-5. The 1015 case runs first, before any launch has raised the limit |
| `cuda_terminal_kernels_deterministic` | the same launch twice: bitwise equal |
| `cuda_layout_batches_match_cpu`, `cuda_isomorphic_layout_batches_use_unique_board_tables` | the TreeLayout batch contract on real layouts (port of test_metal.mm): every `TerminalBatch` in place in a device copy of the scratch region, vs `showdown_scan<1>` / `fold_scan<1>` and the naive references; instance, unique and permuted tables; QsJh2h with isomorphism (1429 rows over 799 unique boards) |
| `cuda_river_train_matches_cpu` | real spots (turn Ks7s2s5h, flop QsJh2d, wide turn QsJh2h8d; with and without isomorphism; 30-100% of the river boards on the GPU; 4 kernel shapes: L1-L4, 64-1024 threads, 20-96 blocks, 1-4 parts) against `CpuSolver`, see below |
| `cuda_river_train_raked_matches_cpu` | the same for the raked variant (rake 5%, caps 15 and none) |
| `cuda_river_train_wide_ranges_match_cpu` | turn Ks7s2s5h, every combo of `Range::full()` truncated to 1015 hands per player, then all 1128; unraked and raked (5%, cap 10); L = 4, 256 threads, 100% of the river boards on the GPU; vs `CpuSolver` as below. Same shared-memory bands as the terminal test, 1015 first |
| `cuda_river_train_deterministic` | flop QsJh2h with isomorphism, unraked and raked: 64 / 7 / 200 blocks, 4 / 1 / 9 parts (one stream each), 1 / 6 / 3 CPU threads, and a repeat: 6 iterations, regrets and cumulative strategies bitwise equal |
| `cuda_river_train_reproducible_wide_ranges` | wide ranges on a deep turn spot, two solves of 5 iterations bitwise equal |

**River kernel vs CpuSolver.** The tests plug the kernel into the CPU engine through a test-only
`RiverOffload` (`CudaTestOffload` in `test_cuda_river.cpp`): the program tables come from a copy of
`HybridSolver::Impl::build_program` (`solver_hybrid.mm`, read-only) filling the `kernels.h` structs; before
each training traversal the whole arena goes to the device; each part runs on its own stream with an event,
and `wait_part` copies that part's GPU boards' regrets / cumulative strategies back. So an engine iteration
is the CPU's upper streets plus the CUDA kernel on a fraction of the river boards, summed by the engine in
f64 in board order. Iteration 1 starts from scratch; iterations 2 and 3 start from `CpuSolver`'s arena
(copied in), so each compared iteration isolates the kernel's own rounding.

Results on the RTX 5070 (relative to the largest |value| of the array):

| | regrets | cumulative strategy |
|---|---|---|
| OOP, every spot and iteration | 1.1e-7 – 1.4e-6 | **0 (bitwise)** |
| IP, iteration 1 of the exact spots | 4.5e-7 – 3.1e-6 | **0 (bitwise)** |
| raked spots (OOP) | 1.1e-7 – 4.4e-7 | **0 (bitwise)** |
| wide ranges, 1015 / 1128 hands (OOP), unraked and raked | 2.5e-6 – 8.3e-6 | **0 (bitwise)** |

The cumulative strategies are bitwise equal because sigma depends only on the regrets: the node
arithmetic is CpuSolver's operation for operation. The regrets differ by the terminal scans' summation
order only. The test bound is 1e-4 (as the Metal hybrid tests), the measured differences are 12-1000 times
below it (the widest ranges sum the most terms per scan and come closest). Best-response values after iteration 3 agree to 1e-3 relative.

**Without a device** (`CUDA_VISIBLE_DEVICES=""` on the box): the binary prints "no CUDA device: skipped" and
exits with 77; ctest reports the test as skipped.

**Sanitizers** (compute-sanitizer, correctness tools, no profiling): memcheck on the terminal, layout and
raked river tests; racecheck (shared memory hazards) on the showdown, fold, raked river and unraked river
tests; synccheck on the unraked river and isomorphic layout tests: 0 errors, 0 hazards. After the review fix:
memcheck and racecheck on `cuda_terminal_kernels_wide_opponent_ranges`, memcheck on
`cuda_river_train_wide_ranges_match_cpu`: 0 errors, 0 hazards.

**Device memory** (arena copy + workspaces + outputs, measured by the tests): 2-121 MB per solver (the
wide-range river test 23-26 MB); the
determinism test holds four flop solvers at once, 300 MB. Every solver asserts < 1 GiB. Free memory was
checked with `nvidia-smi` before each run (7-10 GiB free; the user's job kept running; 6.1-6.4 GiB free
during the review-fix runs).

## 4. Results per platform

| Platform | Build | Tests |
|---|---|---|
| Linux x86-64 (box), `GPUSOLVER_ENABLE_CUDA=ON`, clang 18 host | all targets, no warnings | ctest: 16 tests, 15 passed, `gpusolver_schema_validate` skipped (no jsonschema on the box, as before); `gpusolver_cuda_tests` 11/11; `gpusolver_tests` 202/202 |
| Linux x86-64 (box), CUDA ON, gcc 14 host | `gpusolver_cuda_tests` target | 11/11 |
| Linux x86-64 (box), default (CUDA OFF) | unchanged: no CUDA cache entries besides the option | ctest: 15 tests, 14 passed, 1 skipped (as before); `gpusolver_tests` 202/202 |
| Linux arm64 (Docker `gpusolver-dev:24.04`), default | builds | ctest: no failures, 1 skipped (schema); `gpusolver_tests` 202/202 |
| macOS arm64 (M4 Pro), `macos` preset | builds | ctest: 15 tests, 14 passed, 1 skipped (as before); `gpusolver_tests` 226/226. In the implementation round the first ctest run reported 225/226 and the failing case was not captured; this file first said two reruns passed and the implementation report said five, and the actual count is not recorded anywhere, so neither number is reliable. Probably one of the timing-window tests (see open issues). |
| Review fix, all of the above re-run | box CUDA ON (clang 18 host) and CUDA OFF, macOS | box CUDA ON: ctest 16 tests, 15 passed, schema skipped; `gpusolver_cuda_tests` 13/13. Box CUDA OFF: ctest 15 tests, 14 passed, schema skipped. macOS: ctest 15 tests, 14 passed, schema skipped, then the `gpusolver_tests` binary 3 more times in a row: 226/226 each (4 clean runs in total; the 225/226 case did not reappear). The fix touches only `src/cuda` and `tests/cuda`, which the CUDA-off builds do not compile, so Linux arm64 was not re-run |

Test time: `gpusolver_cuda_tests` takes about 11-12 s on the box (11.1 s under ctest after the review fix) (per test: 0.2-0.5 s for the synthetic ones,
1.5 s and 4.5 s for the two layout tests, whose naive CPU references dominate, 0.3-2.8 s for the river tests,
mostly CPU solver iterations). Nothing in it is timing-sensitive. It never runs on the hosted CI runners
(CUDA is off there).

## 5. Found on the way; notes for the integrator

1. **Engine bug on x86-64 with AVX-512 (fixed here, shared file).** `CpuEngine::RiverPlan::partial`
   (`src/core/cpu_engine.hpp`) was a `std::vector<double>`, but `solver_cpu.cpp` reads it through
   `MapD = Eigen::Map<ArrD, Eigen::Aligned64>`. glibc's `malloc` gives 16-byte alignment, and with
   `-march=native` on Zen 5 Eigen uses 64-byte AVX-512 aligned stores: the first hybrid traversal crashed
   with SIGSEGV in `offload_task` (address `...750`, 16 mod 64). It never showed on macOS (NEON packets need
   16 bytes) and only shows on Linux when partial sums are used (offload, or CPU river segments > 1). Fix:
   `std::vector<double, Eigen::aligned_allocator<double>>` (Eigen's max alignment: 64 with AVX-512, 16 on
   NEON, so macOS is unchanged). P3 / P4b: keep that when moving the struct.
   **Superseded at the merge (2026-12-06):** main keeps P3's 64-byte `VectorAlignedAllocator` instead;
   `Eigen::aligned_allocator` aligns only to 16 bytes on NEON, which trips Eigen's `Aligned64` assertion
   in Debug builds (mp_p3.md §3.1).
2. **multiplatform.md §5.5** should say `__syncthreads()` alone (§1.1 above), architectures
   `80-real;86-real;89-real;90-real;120` (SASS for each, PTX for the newest), and that `river_train` takes
   `reach_base` / `strat_base` / `slot` (§1.2), which is what makes §5.2's shards a host-only change.
3. **§7**: a `linux-clang-cuda` preset was not added (`CMakePresets.json` is shared); suggested:
   `linux-clang` plus `GPUSOLVER_ENABLE_CUDA=ON`. The self-hosted CUDA runner can run
   `ctest -L cuda`.
4. **P4b inputs.** The program builder in `tests/cuda/test_cuda_river.cpp` duplicates `build_program`
   until P3 exposes the portable one; P4b should fill `kernels.h` structs from P3's builder and delete the
   test copy. The test offload is deliberately naive (whole-arena upload per traversal, per-(node, turn)
   copy-back): it is a correctness harness, not the §5.2 design.
5. **Not done (by scope):** no benchmarks, no profiling, no tuning of the launch shape for the RTX 5070
   (P4b, when the GPU is free). Multi-GPU: `allow_dynamic_smem` caches the limit per kernel, not per
   device.
