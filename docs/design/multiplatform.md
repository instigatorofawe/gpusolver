# Multi-platform solvers and a CUDA hybrid backend: scope

Status: scoped 2026-12-05 against main at 4a91c9b. **P1 and P1b done** (§10, §11.1). **P2: the `isolver` CLI
is done** (§6, §6.1) and the CI matrix runs (§7); the per-platform `.pfsref` is a separate package. **P2b, P3
and P4a done 2026-12-06** (§8; results in mp_p2b.md, mp_p3.md, mp_p4a.md). **P4b done 2026-12-06, with its
tuning** (§5, §8; mp_p4b.md, mp_p4b_tuning.md): the CUDA hybrid is 4.7× `cpu` per iteration on S3 on the
Linux box. P5 (Windows) deprioritized; no CUDA CI runner (§7). **Engine follow-ups** (eng_followups.md,
merged with the GUI's S2 on 2026-12-06): `estimate()` on CUDA (§5.5), the automatic cpu/hybrid rule (§5.7),
process-wide device memory (§5.2), per-half shard syncs (§5.2) and Linux thread priorities through nice
values (§3). **GPU best response + predicted check schedule done 2026-12-06** (eng_gpu_br.md, §5.2): CUDA
evaluations run on the resident shards (S3 best response 21.5 ms, wall time with checks to 0.3% pot 6.40 s,
4.36× `cpu`). **Same-machine Linux box comparison against postflop-solver done 2026-12-06** (pfs_box.md,
§5.8): CUDA hybrid beats pfs by 4.1–5.3× solve time and 4.6–6.7× with checks, while our `cpu` path only ties
pfs on x86. **`eng/cpu-x86` done 2026-12-07** (eng_cpu_x86.md, §5.8, §8): the x86 `cpu` path is
DRAM-bandwidth bound on the box; an opt-in 16-bit `cpu` storage package follows after v0.2 (user decision
2026-12-07). Also merged: Metal runtime-shader fallback fix (`GPUSOLVER_METAL_RUNTIME_SHADERS`), S3a portable
CI packaging (§7), v0.2 engine wave A (SQLite `Store` built from source, Full saves, CLI extensions;
v02_wave_a.md), wave B (hybrid continuation of Full saves on Metal and CUDA, §6; v02_wave_b.md), E10 node
locking on cpu, Metal and CUDA hybrids (v02_e10_integration.md) and E8b / E10b (v02_e8b_e10b.md).

## 0. Goal and non-goals

* **Goal.** The solvers (`ref`, `cpu`, `hybrid`) build and run as command-line tools on Linux.
  Windows: see the platform table. `hybrid` keeps its Metal device on macOS and gains a CUDA device for NVIDIA GPUs.
* **GUI (changed 2026-12-05).** The GUI moves to Slint and ships on macOS, Linux and, later, Windows
  (gui.md "Revision 3").
* **Non-goals.** No AMD/Intel GPU backend. No change to the solvers' numerics or to the file formats.

Supported platforms (decided 2026-12-05; Windows added later that day with the Slint GUI):

| Platform | Backends | Notes |
|---|---|---|
| macOS arm64 | ref, cpu, hybrid (Metal) | today; GUI |
| Linux x86-64 | ref, cpu, hybrid (CUDA) | the Linux box (§5.6) |
| Linux arm64 | ref, cpu (hybrid CUDA on Grace / GB10) | builds in a local container on this Mac |
| Windows x86-64 | ref, cpu, hybrid (CUDA) | **deprioritized (2026-12-06)**: P5 waits, but the GUI must run here eventually, so new code avoids needless POSIX-only assumptions. clang-cl; CUDA `.cu` files compiled by nvcc with MSVC as host (§5.5); the Linux box dual-boots Windows (§5.6) |

## 1. What ties the code to macOS today

A sweep of `src/`, `include/`, `tests/`, `bench/` and `tools/` (bench `.mm` files and the Metal backend
excluded, they stay Apple-only):

| Where | What | Off-Apple replacement |
|---|---|---|
| `CMakeLists.txt` | `FATAL_ERROR` unless APPLE; `LANGUAGES ... OBJCXX`; `-mcpu=native`; Accelerate linked | OBJCXX and Metal only on APPLE; `-march=native` on x86; Accelerate **is linked but unused** (no cblas/vDSP call in src): drop it |
| `src/core/solver_cpu.cpp`, `terminal_eval.cpp` | `ext_vector_type(4)`, `__builtin_shufflevector` (the hot loops) | Clang extensions: keep, **require Clang on every platform** (see §2) |
| `solver_cpu.cpp`, `solver_ref.cpp`, `solver_common.cpp` | `#pragma clang fp contract(off)` (pfs bit-identity) | Clang: as is (no global flag: Clang's default is the same on both systems, and a global `-ffp-contract=off` would change the other files' macOS results) |
| `src/core/thread_pool.cpp` | mach timebase + `THREAD_TIME_CONSTRAINT_POLICY`, `pthread_set_qos_class_self_np`, `pthread_setname_np(name)`, `__builtin_arm_isb` spin, `hw.perflevel{0,1}` P/E counts | §3 platform layer |
| `src/core/arena.cpp` | `mmap(MAP_ANON)` | Linux: as is |
| `src/api/registry.cpp`, `src/spot/engine.cpp` | `sysctlbyname("hw.memsize")` | `sysconf(_SC_PHYS_PAGES)` |
| `src/gsol/gsol.cpp` | `hw.model`; `F_FULLFSYNC`/`fsync` + `std::rename` for crash-safe saves | Linux: `fsync` the file **and its directory** after the rename; note: `fsync`/`F_FULLFSYNC` in `gsol.cpp` is pre-existing POSIX-only code that the Windows port (P5) must wrap |
| `src/spot/gpu_limits.mm` (in `gpusolver_spot`) | `MTLDevice.maxBufferLength` | `gpu_limits.cpp`: 0 without a GPU, `cudaDeviceProp` with CUDA |
| `tests/test_thread_pool.cpp`, `tests/api/test_hu_backend.cpp` | assert `qos_class_self()` values | assert through the platform layer's own getter, or skip off-Apple |
| `tools/gqos` | measures the GUI's QoS separation | macOS and Linux (nice-value classes on Linux) |

The backend selection is gated: `src/session/hu_backend.cpp` compiles the hybrid path only under
`GPUSOLVER_HAS_GPU_DEVICE` (since P4b; it was `GPUSOLVER_HAS_METAL`, §5.4), `tests/CMakeLists.txt` and
`bench/CMakeLists.txt` add the `.mm` files only with Metal. Third-party code is portable (OMPEval with SSE4
off, Eigen, zstd, vendored json, and SQLite 3.54.1 amalgamation fetched from source via
`cmake/GpusolverSqlite.cmake` — no system `libsqlite3` needed on Linux or Windows). The `Store` (`src/store/`,
E7b) uses `std::filesystem` only, converting file times through `file_clock::to_sys` on libc++ / libstdc++
and `std::chrono::clock_cast<system_clock>` under `_WIN32` / `_MSC_VER` (`v02_e7b.md §7`).

## 2. Compiler policy: Clang everywhere

The hot loops use Clang vector extensions, and the pfs bit-identity relies on `#pragma clang fp contract`.
GCC would need a port of the SIMD code to `vector_size` / `__builtin_shuffle` and would contract by
default. Requiring Clang (>= 17) on Linux and clang-cl on Windows costs nothing in code and keeps one
SIMD source. CUDA translation units are the exception (§5.5).

## 3. Platform layer (`src/platform/`)

One small header with per-OS implementations (`platform_apple.cpp`, `platform_linux.cpp`), so that core code has no `#ifdef __APPLE__`:

* `hw_info()`: physical memory, model string, logical CPUs, and a P/E split.
  * Linux reads `/sys/devices/system/cpu/cpu*/cpu_capacity` (Arm big.LITTLE) or the max cpufreq
    (Intel hybrid).
  * The fallback is all cores = P.
* `set_current_thread_qos(ThreadQos)`: QoS classes on Apple.
  * Linux (since the engine follow-ups, eng_followups.md §5): a per-thread nice value above the process's
    base nice (read at startup, so a `nice -n N` launch shifts every class), set with
    `setpriority(PRIO_PROCESS, tid)`, which is per thread on Linux:

    | Class | Nice | Policy | Profile |
    |---|---|---|---|
    | user-interactive | base + 0 | SCHED_OTHER | Max (and the UI thread) |
    | user-initiated | base + 3 | SCHED_OTHER | Balanced |
    | default | base + 5 | SCHED_OTHER | |
    | utility | base + 10 | SCHED_BATCH | Background |
    | background | 19 | SCHED_BATCH | |

    So Balanced is below the UI thread, as on macOS, and `gs::api::schedules_below` follows the class
    order on both. (P1 had set only the policy, so Balanced ran at the UI thread's weight.)
  * **Raising.** Moving down is always allowed. Moving back up needs CAP_SYS_NICE or an RLIMIT_NICE
    allowance; without them `set_current_thread_qos` returns false and changes nothing. New threads inherit
    their creator's nice value, so a higher class always comes from a thread that never went down:
    * `start_thread_at_base_priority(fn)`: on Linux a launcher thread, created at the process's first
      `set_current_thread_qos` (before anything is lowered) and never changed, creates the thread at the
      base nice with SCHED_OTHER; on macOS a plain `std::thread` (QoS classes can be raised again).
      `current_thread_below_base_priority()` says whether a thread is below the base (false on macOS).
    * JobCore's worker is started that way. Before a build or a performance change, a lowered worker hands
      the job over to a fresh worker (the request still pending) and exits.
    * The `ThreadPool` starts its workers that way; a `set_qos` to a higher class while a worker is below the
      base replaces the workers at the start of the next `parallel_for` / `team`.
    * Device completion threads (CudaDevice, HostDevice) start at the base priority whatever the solve's
      class.
    * If no thread can be made, the job carries on at its lower class; HuBackend logs a warning when a class
      cannot be set.
* `set_current_thread_time_constraint(period, computation, constraint)`: the mach time-constraint policy on
  Apple; returns false elsewhere (Linux `SCHED_FIFO` needs privileges).
* `cpu_relax()`: `isb` on arm64 (also valid on Linux arm64), `_mm_pause` on x86.
* `set_thread_name`, `monotonic_ns` (`std::chrono::steady_clock` instead of `mach_absolute_time`),
  `reserve_memory` / `release_memory`, `durable_replace(tmp, file)`.

## 4. Correctness risks off-Apple

* **pfs bit-identity (tests/test_solver_ref.cpp check 3).**
  * Add, multiply, divide and sqrt in f64 with contraction off are IEEE-exact everywhere.
  * `std::pow` is not guaranteed correctly rounded. It appears in the DCFR discount
    (`src/core/solver.cpp:16-19`, β always; α/γ only off their defaults) and in geometric bet sizing
    (`src/core/action_tree.cpp:83`). A last-bit difference can change a rounded chip amount, which
    changes the tree.
  * Plan: run pfs (Rust, portable) on each platform to make that platform's `.pfsref` files rather
    than reuse the macOS ones. If they disagree, use a correctly rounded `pow` for those call sites.
  * Result (P2, 2026-12-05): `make_refs.sh` on Linux x86-64 produces all five references (S1, S2, S3,
    R1, R2) byte for byte identical to the macOS arm64 ones. The references are platform-independent,
    so one set serves every platform (no per-platform directories). See §10.
  * What this covers: with the default DCFR parameters the only `pow` in the discount is
    `pow(t, 0) = 1`, which is exact everywhere. None of the five spots uses geometric sizes, so
    `action_tree.cpp:83` is not covered by any reference, and neither is pfs's own `powf`
    (`compute_geometric`, its only libm call). A spot with geometric sizes, or non-default α/β/γ,
    needs a check on each platform before it becomes a reference.
* **Cache-line and alignment assumptions** (128-byte M-series lines, `alignas(64)` scratch) are
  over-alignment on x86. They are harmless but should be one named constant.
* **Under-aligned heap buffers.** NEON does not fault on a misaligned vector access; AVX-512 aligned
  stores do. Found 2026-12-06 by P3 and P4a on the Linux box: `CpuEngine::RiverPlan::partial` (the f64
  partial sums, read through an `Eigen::Map<..., Aligned64>`) was a plain `std::vector<double>`, 16-byte
  aligned by glibc, and the first hybrid traversal on Zen 5 segfaulted in `offload_task`. Fixed in
  `src/core/cpu_engine.hpp` with a 64-byte `VectorAlignedAllocator` (`PlatformTraits::kVectorAlign`);
  test `hybrid_partial_sums_vector_aligned`, every platform (mp_p3.md §3). P4a's alternative,
  `Eigen::aligned_allocator`, was dropped at the merge: it aligns only to `EIGEN_MAX_ALIGN_BYTES` (16 on
  NEON), which trips Eigen's `Aligned64` assertion in Debug builds (mp_p3.md §3.1).
* **Endianness.** Every target is little-endian, so `.isol` (C9) needs nothing.
* **x86-64 without `GPUSOLVER_NATIVE`.** Baseline x86-64 has no FMA, so Clang's default
  `-ffp-contract=on` fuses nothing there. Files without `#pragma clang fp contract(off)` then round
  differently from native x86-64 and arm64 builds. Each build stays deterministic. Portable builds
  should target x86-64-v3 (AVX2 + FMA) to match.

## 5. CUDA hybrid backend

### 5.1 Why it is not a port of the Metal host code

The Metal `HybridSolver` (docs/design/m6.md; since P3 `MetalDevice` in `src/metal/metal_device.mm` under the
portable orchestration in `src/hybrid/hybrid_solver_impl.hpp`, §5.4) relies on **unified memory**:

* The GPU reads reach rows and updates regrets and cumulative strategy **in place in the CPU arena**,
  through a no-copy buffer over the whole arena.
* The CPU sums the GPU's root cfv rows straight from shared memory.

A discrete NVIDIA GPU cannot do that at PCIe speed:

* The arena is 11.7 GiB on S4.
* Each traversal touches the GPU boards' whole river storage.

### 5.2 The design that does fit: GPU-resident river shards

The split is **static**: a fixed set of river boards per turn goes to the GPU, chosen from the tree and
`gpu_fraction` only (m6.md §5). The regrets and cumulative strategy of those boards' river subtrees
therefore never need to be on the host during training.

* **Storage.** Allocate the GPU boards' river storage in VRAM; the host arena holds only the rest. The
  layout already gives each (node, board) its own rows, so a shard is a gather of row ranges.
* **Per traversal, host → device.** Only the reach rows of the parent turn chance nodes, about 1326
  floats per turn node. That is one async copy per part.
* **Per traversal, device → host.** Only the `out[item]` root cfv rows, about 1326 floats per GPU item.
  The f64 board-order sums stay on the CPU, so determinism and the reduce order are unchanged.
  * Corrected by the P4b tuning (mp_p4b_tuning.md §3): an item is a (river board, subtree root) pair, not a
    board. S3 has ~27 subtree roots per river board, so the rows are ~110 MB per traversal at f ≈ 0.9
    (~45 MB at 0.35), not "833 items ≈ 4.4 MB".
  * As built after the tuning, the kernel writes the rows straight into mapped pinned host memory, so they
    cross PCIe while the part runs (~7 GB/s on S3, well under the link) and no copy follows the kernel.
* **Evaluation** (best response, exploitability, `current_values`, `root_values`, `average_cfv`):
  * **On CUDA (done 2026-12-06, `eng_gpu_br.md`):** evaluations run directly on the GPU's resident river shards
    with **zero shard bytes copied back to the host** (`HybridSolverOptions::gpu_evaluation` default true;
    `--cpu-eval` reverts to the CPU path, bitwise unchanged). The CUDA river kernel gains evaluation modes
    (`GS_CUDA_RIVER_AVERAGE` and `GS_CUDA_RIVER_BEST_RESPONSE`), returning per-hand river-root rows for the CPU
    to sum in f64 while the CPU solves its own boards. Device evaluations match the CPU path within 1e-5 × pot
    for totals and 5e-5 × pot per hand (measured for totals ≤ 1.7e-6 in tests, ≤ 6.5e-8 over whole solves;
    per-hand ≤ 4.1e-6 in tests, ≤ 3.2e-7 over whole solves; `eng_gpu_br.md` §3, §6.3).
  * **On Metal:** evaluations stay on the CPU (unified memory is zero-copy, so a hybrid best response already
    costs what `cpu`'s does, ~50 ms on S3, and keeping it on the CPU leaves Metal bitwise unchanged).
  * **Per-half syncs remain for host-only reads** (`eng_followups.md §4`): `arena()` (saving `.isol`,
    including CUDA Full saves; `v02_wave_a.md §3.2`) syncs both halves, and `set_average_strategy` pushes the
    cumulative half to the device before a device evaluation. **Strategy reads copy only their row**
    (`eng_hybrid_query_copy.md`, 2026-12-07): `average_strategy` / `current_strategy` of a flop, turn or
    CPU-board river instance copy nothing, and one on a GPU board copies its row of the half it reads, once
    per iteration (`sync_rows_to_host`); after 1024 rows of a half in one iteration the next miss syncs the
    whole half (saves walk every instance). Before, the first strategy read after an iteration synced the
    whole half, about 0.38 s per live query on S4. The resident layout keeps each river node's regrets and
    cumulative strategy adjacent (`resident_layout.hpp`; separating them slowed S3 by ~4% per iteration and
    was reverted in `7289ea2`).
    * Whole-shard sync cost (still applies to `arena()`, measured on the box in `mp_p4b_tuning.md §6`): S3 at
      f = 0.9 is 2.6 GB in 14,308 segments and takes ~187 ms with 4 parallel staging lanes (~220 ms with one).
      PCIe is not the limit (~50 GB/s, ~1.3 ms per 64 MiB); the host `memcpy` between pinned staging and the
      pageable arena is (DRAM-bound). The plan's "S4 at f = 0.35, about 4 GiB, roughly 0.2 s at PCIe speed"
      underestimated it for the same reason.
  * **History and measured speedup on the box (`eng_gpu_br.md §6`):**
    * P4b (whole-shard sync of 2.6 GB on S3, DRAM-bound host memcpy): 235–271 ms per check; S3 wall time to
      0.3% pot with the PoC's 85 checks was 25.5 s (1.17× `cpu`'s 30.0 s).
    * Engine follow-ups (per-half sync): best response dropped to 157.8 ms (138–164 ms on main before GPU BR);
      S3 wall time with 85 checks was 17.34 s (1.73× `cpu`).
    * **GPU best response + predicted check schedule (`eng_gpu_br.md`):** S3 QsJh2d best response **21.4–21.6 ms**
      per call (6.4–7.7× faster than main's 138–164 ms; 2× faster than `cpu`'s 43 ms), ms/iteration unchanged
      (32.85). Combined with `CheckSchedule` (power-law prediction skipping ~52% of checks across 17 runs /
      466 crossings with 0 late crossings — measured, not guaranteed), S3 wall time with checks to 1 / 0.5 / 0.3% pot drops from
      5.17 / 9.82 / 17.34 s to **2.89 / 4.31 / 6.40 s** (2.71×; **4.36×** `cpu`'s 27.91 s), and peak RSS
      drops from 2.06 GB to 0.78 GB (0.72 GiB) because the host copy of GPU boards is never touched. S4 QsJh2h:
      best response 569 → **89 ms**, 0.3% pot with checks 120.4 → **51.6 s** (2.33×), peak RSS 7.57 → 2.68 GiB.
      The predicted schedule applies on Metal too (~48 of 87 checks skipped on S3).
  * **CUDA Graph replay: prototype merged 2026-12-11** (eng_gpu_resident.md): a device-resident
    engine replaying each iteration as one graph. Idle box (§8.6 there): S2 0.206 ms/iteration (1.7-2.0× the
    hybrid, 0.93× `cpu`); a 137 MB turn level with the hybrid (1.900 vs 1.880); flops 8-16% slower than the
    hybrid (S3 QsJh2d 38.97 vs 32.90), which also uses the CPU. Its advantage is insensitivity to CPU load. The original
    note: **possible later follow-up: CUDA Graph replay** of an iteration's kernel sequence (Li & Huang 2026,
    "GPU-CFR: 80x Faster Counterfactual Regret Minimization by Compiling the Game to Static Dataflow and CUDA
    Graph Replay", arXiv:2609.11923), not attempted in `eng_gpu_br.md`. Intended to cut launch and
    synchronization overhead where it dominates: small trees (S2 turn runs at 0.54× of `cpu`) and the ~1.4 ms
    per traversal of serial submits on S4. Little gain expected on large trees, whose river kernels are
    bandwidth-bound.
* **Capacity** (as built, mp_p4b.md §3): `HybridSolverOptions::gpu_memory_budget` (0 = automatic) bounds
  the device memory. The automatic budget is the free device memory at construction minus a reserve of
  max(256 MiB, 5% of the total); an explicit budget is capped to it. A model of every device allocation
  (river storage per offloaded board, items and output rows per subtree root, fixed programs, tables,
  workspaces and reach buffers) gives the largest `gpu_fraction` that fits; if not even one board fits,
  the constructor throws and the engine falls back to `cpu`. On the 12 GiB RTX 5070 S3 fits entirely and S4
  is capped at f = 0.865 (10.2 GiB). A 24 GB card would hold all of S4 (~13 GB, §5.7); the plan's "two
  thirds" was wrong.
  * Decided 2026-12-06 (user): the automatic budget stays; there is no extra cap for a GPU shared with
    other jobs. A caller that wants a fixed board split (reproducible across runs) sets a budget.
  * **Several solvers in one process** (engine follow-ups, eng_followups.md §3;
    `src/hybrid/device_memory.hpp`): `DeviceMemoryLedger::process()` has a **setup gate**. A resident device
    (CudaDevice, ResidentHostDevice) takes it in its constructor, before it reads the free memory, and
    releases it when its allocations are done (end of `upload_tables`) or on destruction if setup failed. So
    concurrent `HybridSolver` setups run one at a time, each one's free-memory reading includes the
    solvers set up before it, and the free memory is split in setup order; a setup that cannot hold one
    river board throws and HuBackend falls back to `cpu`. Devices report the bytes they hold to the
    **ledger** (`allocated` / `freed`; `in_use()` is the process total). Tested on every platform with
    `ResidentHostDevice` and on the box with `cuda_hybrid_device_memory_is_shared` (two concurrent setups
    get 100% and 23.8% of the river boards; injected allocation failures leave the ledger and gate clean).
* **Unified-memory NVIDIA parts** (Grace Hopper, GB10 / DGX Spark): the m6 in-place model applies
  directly through system-allocated or `cudaHostRegister`ed memory. This is a second, optional storage
  strategy for the same kernels.

### 5.3 Expected economics (measured in P4b tuning)

The expectation, written before P4b:

* On the M4 Pro the GPU is slower than the CPU (≈50 k vs 69 k boards/s). The loss is shared-SoC
  interference: +24% CPU time per board (m6.md §6).
* A discrete NVIDIA GPU has its own memory and power budget, so that interference largely goes away.
  It is also likely several times faster than the M4 Pro GPU.
* The best split is therefore likely GPU-heavy, f > 0.5, bounded by VRAM. The CPU's remaining work is
  the upper streets, its share of river boards, and the f64 sums.
* Once the GPU is fast, the 1.3 ms of f64 summing per traversal and the upper levels become the
  bottleneck (Amdahl). They may need a GPU-side per-turn reduce in a fixed order.

**Measured** on the box (mp_p4b_tuning.md §3-§5): the RTX 5070 solves ~130 k river boards/s, **4.4× the
CPU's ~30 k** (the CPU path is memory-bound there: 8 threads are as fast as 16). The best split is
**f ≈ 0.9** (the default for CUDA, `kDefaultCudaGpuFraction`); above ~0.85 the GPU is the critical path and the
CPU pool idles ~21%, so faster kernels would move the optimum up. Upper streets and reductions cost ~0.5 ms
per traversal; the Amdahl limit has not been reached. The resulting speedups and their dependence on VRAM
are in §5.7.

### 5.4 Restructuring `HybridSolver`

**Done in P3 (2026-12-06); details in mp_p3.md.** The plan was to split the 632-line
`src/metal/solver_hybrid.mm` into a portable host orchestration and a `GpuDevice` concept (decided
2026-12-05, §11). The file is gone; the layout now is:

| File | Content |
|---|---|
| `src/hybrid/hybrid_solver_impl.hpp` | `gs::hybrid::HybridSolver<Device>`: the portable orchestration in plain C++ (option checks, lane choice, the river training program, items, shard map, reach ranges, the `RiverOffload` hooks, statistics, the evaluation hooks). The board split, part planning, offload tasks and f64 sums stay in `CpuEngine` |
| `src/hybrid/gpu_device.hpp` | The concept `GpuDevice` and what the orchestration hands a device: `RiverTables`, `ShardMap`, `ByteRange`, `DeviceLimits`, `CompletionLog` |
| `src/hybrid/river_program.hpp` | The kernel PODs (`RiverParams`, `SubtreeProg`, `DecOp`, `TermGroup`, `RiverItem`), sizes pinned by `static_assert` |
| `src/metal/metal_device.{hpp,mm}` | `gs::metal::MetalDevice` (Metal objects behind a pimpl) |
| `src/metal/hybrid_metal.cpp` | `template class HybridSolver<MetalDevice>;` |
| `src/hybrid/host_device.{hpp,cpp}` | Test-only `HostDevice` (zero-copy) and `ResidentHostDevice` (resident shards, NaN-poisoned): a CPU stand-in device, so `tests/test_hybrid_host.cpp` runs the orchestration on every platform |
| `cmake/GpusolverHybrid.cmake` | Adds the Metal device sources to `gpusolver_metal`, and the test library `gpusolver_hybrid_host` |

* **The concept as built** (mp_p3.md §2): `D::kArenaAlignment`, `name()`, `limits()`,
  `load_kernel(lanes, raked)`, `allocate_shards(arena, shard_map)`, `upload_tables(tables)`,
  `submit(part, traverser, RiverParams, reach ranges)` (returns the host commit time), `settle()`,
  `poll(part)`, `out_rows()`, `sync_shards_to_host()`, `sync_shards_to_device()`, `buffer_bytes()`, and a
  constructor from the orchestration's `CompletionLog`, into which the device reports each finished part.
  * The planned `fetch_out(part)` became a contract instead: once `poll(part)` is true, the part's rows
    in `out_rows()` are host-visible (`CudaDevice`'s kernel writes them into mapped host memory, §5.2).
  * `sync_shards_to_device()` is needed because `set_average_strategy` writes the host arena.
  * The orchestration tracks when each half (regrets, cumulative strategies) is stale on the host and syncs
    only what a host read needs (`arena()`: both halves; `average_strategy`, `current_strategy`: the
    instance's row with the optional `sync_rows_to_host`, `eng_hybrid_query_copy.md`); devices declaring
    `kEvaluationModes = true` (`CudaDevice`, `ResidentHostDevice`) run evaluations on the device without
    syncing shards (`eng_gpu_br.md §2.2`). For Metal both syncs are no-ops.
* **Devices.** `MetalDevice` (zero-copy; alignment 16 KiB). `cuda::CudaDevice` (resident shards, §5.2;
  alignment one OS page; P4b, `src/cuda/cuda_device.{hpp,cpp}`, plain C++ compiled by clang).
  `HostDevice` and `ResidentHostDevice` (alignment 64) exist for tests only; `ResidentHostDevice` packs
  exactly like `CudaDevice` (`src/hybrid/resident_layout.hpp`), so the resident layout is tested bitwise on
  every platform.
* **Optional device defaults** (P4b tuning): a device may provide `kDefaultGpuFraction`,
  `kDefaultGpuParts` and `default_threadgroups(threads, concat_stride)`; the orchestration uses them when
  present, else 0.35 / 4 parts / 128 threadgroups. Only `CudaDevice` has them (0.9 / 8 / one wave of
  resident blocks per part), so Metal is unchanged. Optional `host_buffer_bytes()` separates a device's
  pinned host buffers from its device memory (`memory_bytes()` is host memory, mp_p4b.md §2.3).
* **Names: the "has native GPU device" switch.** Each build has one device. `include/gpusolver/solver_hybrid.hpp`
  defines `NativeDevice` (`metal::MetalDevice` with `GPUSOLVER_HAS_METAL`, `cuda::CudaDevice` with
  `GPUSOLVER_HAS_CUDA`; never both), **`GPUSOLVER_HAS_GPU_DEVICE`** (1 with either) and `gs::kHasGpuDevice`.
  `gs::HybridSolver = hybrid::HybridSolver<NativeDevice>` exists exactly when it is 1; it is what the
  `Solver` registry creates. Since P4b this switch, not `GPUSOLVER_HAS_METAL`, gates the hybrid in
  `hu_backend.cpp`, `bench/solve.cpp` and the tests; CMake links the INTERFACE target `gpusolver_gpu` (the
  build's device library) and exports a `GPUSOLVER_HAS_GPU_DEVICE` variable to the test scripts. Metal-only
  code (`gpu_limits.mm`, the `.mm` tests, `src/metal/**`) keeps `GPUSOLVER_HAS_METAL`. `Solver` stays
  virtual (§11). `gpu_device()` returns the device name; `HuBackend` logs `GPU: <device>, N% of the river
  boards` when the GPU is used.

Metal behaviour stayed bitwise identical: regrets, cumulative strategies, exploitability and root values on
S1-S3 against main (e01707d), and the Metal tests are unchanged; ms/iter within noise (mp_p3.md §5).

### 5.5 Kernels and toolchain

The kernels and their toolchain are done (P4a, 2026-12-06; details in mp_p4a.md): `src/cuda/` (`kernels.h`,
`launch.h`, `common.cuh`, `terminal_eval.cu`, `river_solve.cu`, `probe.cu`), `cmake/GpusolverCuda.cmake`
and `tests/cuda/`. P4b's `CudaDevice` plugs them into `HybridSolver` (mp_p4b.md); nvcc compiles only the
`.cu` files.

* **Kernel size.** `river_solve.metal` (350 lines) and `terminal_eval.metal` (219 lines) port almost
  line for line.
  * A SIMD group is 32 wide, the same as a warp.
  * `simd_prefix_*` → `__shfl_up_sync` scans.
  * `threadgroup` → `__shared__`.
  * `threadgroup_barrier(mem_threadgroup / mem_device)` → `__syncthreads()` alone: it waits for the
    block and makes every global and shared memory access before it visible to the block's threads, so
    a `__threadfence_block()` would be redundant.
  * Per-part atomic item counters as they are.
  * **Addressing for resident shards.** `river_train` takes two bases and a storage slot per item: reach
    rows at `reach_base + parent_off + item.turn * parent_bs`, regrets and cumulative strategies at
    `strat_base + reg_off + item.slot * bs`. With the whole arena on the device `reach_base = strat_base
    = arena` and `slot = river_board` (exactly Metal). For §5.2's shards the host packs the GPU boards'
    storage into a compact buffer and renumbers `slot` / rebases the offsets in its copy of the tables,
    so the shards need no kernel change.
* **Arithmetic.** Compile with `-fmad=false`, no `--use_fast_math`, and IEEE div/sqrt (`-prec-div=true
  -prec-sqrt=true`). That matches m6's "operation for operation" contract. Results are bitwise
  reproducible per configuration, not bitwise equal to Metal (terminal sums differ in the last bits,
  as Metal's do from the CPU's).
* **Completion** (as built, mp_p4b.md §2.1). One non-blocking stream per part. `poll(part)` is
  `cudaEventQuery` on the part's end event (`cudaEventBlockingSync`); the spin-then-sleep wait is the
  orchestration's, shared with Metal. A completion thread records each part's GPU start / end in host time
  through a clock calibration (statistics only). Launches use a persistent grid of `threadgroups × threads`.
* **Kernel shape** (tuned, mp_p4b_tuning.md §4): 256 threads per block (unchanged), 8 parts, and per part
  "one wave": SMs × resident blocks per SM for the kernel's registers and the spot's shared memory (144 on
  S3 on the RTX 5070; `river_blocks_per_sm`). The rule scales with the GPU instead of a constant tuned on one
  card. None of these changes a value for a given fraction.
* **Toolchain.**
  * `.cu` files do not include the Clang-only core headers. They see one narrow POD header
    (`src/cuda/kernels.h`: tree tables, offsets, launch parameters) and the host API `src/cuda/launch.h`.
  * Host compiler: the project's C++ compiler (clang 18 on the box) unless `CMAKE_CUDA_HOST_COMPILER` is
    given, so `.cu` and `.cpp` objects share one compiler and standard library. gcc 14 also works
    (checked on the box). Windows will use MSVC (P5).
  * CMake: `GPUSOLVER_ENABLE_CUDA` (default OFF, not on macOS) with `enable_language(CUDA)`; nvcc from
    `CMAKE_CUDA_COMPILER`, else `/usr/local/cuda/bin/nvcc`; CUDA >= 12.8 (sm_120). Architectures
    `80-real;86-real;89-real;90-real;120` (SASS for each, plus PTX for sm_120 so newer GPUs JIT);
    `-DCMAKE_CUDA_ARCHITECTURES=120` for faster local builds.
* **`gpu_limits`.** The plan: `gpu_max_buffer_bytes` becomes a device-neutral `gpu_memory_budget`, which
  also drives `spot::estimate` (C2) for `gpu_fraction`. As built, `gpu_memory_budget` is a
  `HybridSolverOptions` field (§5.2). Until the engine follow-ups, `spot::estimate` on CUDA builds used
  `gpu_limits_none.cpp` and warned "hybrid unavailable: no GPU device".
* **`estimate()` on CUDA** (engine follow-ups, eng_followups.md §1). `spot::GpuLimits` / `gpu_limits()`
  (`src/spot/spot.hpp`) is device-neutral, with one implementation per build (`gpu_limits.mm`,
  `gpu_limits_cuda.cpp`, `gpu_limits_none.cpp`): device name, `resident`, `max_buffer_bytes` (Metal),
  `memory_available` (CUDA: the free memory less the §5.2 reserve), default fraction and parts, and the
  automatic-backend thresholds (§5.7). For a resident device `plan_resident_hybrid()` predicts
  `HybridSolver::setup_gpu()` from the tree alone (per-board river storage and output rows, a fixed part),
  rounds the default fraction to whole river boards and caps it at what fits; against
  `HybridSolver<ResidentHostDevice>` it stays within the budget and slightly below the solver's share.
  `estimate()` reports `gpu_device`, `gpu_resident`, `gpu` = {`fraction`, `boards`, `device_bytes`, ...},
  and warns "GPU memory: N% of the river boards on the GPU" only when the free memory lowers the share. On
  the box: the GUI's e2e flop at 0.9, 298.5 MB of 11.41 GB free; S3 QsJh2d 0.9, 2.89 GB; S4 QsJh2h warns
  86%. `estimate(spot, opts, GpuLimits)` lets tests model a resident device on every build.

### 5.6 Hardware: the Linux box (`ran@192.168.0.168`, checked 2026-12-05)

| | |
|---|---|
| OS | Ubuntu 24.04.5, kernel 7.0, x86-64 |
| CPU | AMD Ryzen 7 9700X (Zen 5), 8 cores / 16 threads, one core type, AVX-512 (f, bw, dq, vl, vbmi, ifma) |
| RAM | 46 GiB (S4's 11.7 GiB arena fits) |
| GPU | NVIDIA GeForce RTX 5070, Blackwell, compute capability 12.0, 12 GiB, PCIe 5 x16, 250 W |
| Toolchain | CUDA 13.0 in `/usr/local/cuda` (`bin/` not on `PATH`), clang 18.1.3, gcc 14.2, cmake 3.28, cargo 1.95 (pfs builds there); no ninja |

Consequences:

* **Architecture.** `CMAKE_CUDA_ARCHITECTURES` must include `120`; CUDA 13 supports it, and clang 18
  works as nvcc's host compiler (confirmed by P4a).
* **VRAM.** 12 GiB bounds the resident shards. S3 fits entirely. S4's river storage does not, so
  `gpu_fraction` is capped by VRAM there, which exercises §5.2's capacity rule.
* **A homogeneous CPU** tests the P/E fallback (all cores = P).
* **Windows.** The box dual-boots Windows (user, 2026-12-05), which covers P5 and the GUI's Windows
  checks. Rebooting it takes down the Linux side, including the user's other jobs. Schedule each switch
  with the user.
* **Zen 5's full-width AVX-512** made the x86 SIMD width worth measuring. P2b did (§11.2): 8 floats
  are about 5% faster than 4 there, 16 no faster than 8.
* **The GPU also runs the user's other jobs.** At the time of checking (2026-12-05), one of them held
  7.1 GiB of VRAM, the GPU was 62% busy and the load average was 1.5.
  * While such a job runs, only about 5 GiB of VRAM is free (P4b's tests saw ~4.8 GiB) and GPU timings are
    not clean. The P4b tuning session (2026-12-06) found no other GPU process and measured on an idle GPU.
  * Building and correctness tests can run at any time. GPU benchmarks wait until the user says the
    GPU is free (decided 2026-12-05).
  * Our work goes in its own directory (e.g. `~/gpusolver`) and leaves the other jobs alone.
  * The box is not always online, which is one reason there is no CUDA CI runner (§7).

### 5.7 How the GPU speedup depends on VRAM and tree size (CUDA, measured 2026-12-06)

On the box, per iteration on S3 QsJh2d (f = the share of river boards on the GPU), a rough fit to the fraction
sweeps of mp_p4b_tuning.md §4.1 and §4.5:

```
ms per iteration ≈ max( CPU: ~9 + 145·(1 − f),  GPU: ~37·f )
```

* The CPU term is `cpu` alone at f = 0 (154 ms) and falls with the boards it hands over; the GPU term is the
  GPU-only time at f = 1 (36-38 ms). The two cross near f ≈ 0.85. The fit matches the sweep within a few
  percent at f ≤ 0.7 and at f ≥ 0.9; near the crossing it is 3-5 ms optimistic (the measured optimum is
  32.8 ms at f = 0.9, 34.4 ms at 0.85).
* **f is limited by VRAM**: roughly f_max ≈ (free VRAM − reserve) / (the tree's full river storage on the
  device), with the reserve of §5.2. Full river storage: S3 ~2.9 GB (2.6 GB at f = 0.9), S4 ~13 GB
  (10.2 GiB at f = 0.865), plus a few percent for output rows. S3 fits on the 12 GiB card; S4 does not.
* Measured points:

| Spot | f | Why this f | hybrid vs `cpu` per iteration |
|---|---|---|---|
| S3 QsJh2d | 0.9 | the CUDA default; fits | 4.7× (32.8 vs 154 ms) |
| S4 QsJh2h | 0.865 | capped by the automatic budget on 12 GiB | 4.5× (144.8 vs 647 ms) |
| S3 QsJh2d | 0.35 | the old (Metal) default | 1.47× (104.6 vs 154.1 ms) |

* So on a card that holds only part of a tree's river storage, the gain follows the CPU term: by the fit
  about 1.9× at f = 0.5 and 2.9× at f = 0.7 (not measured at those budgets). A busy GPU (another job's
  VRAM) lowers f the same way for that solve.
* **Small trees** do not gain: a turn tree whose arena fits in the 32 MB L3 (S2, 10 MB) is slower on the
  hybrid (0.54×); larger turn trees gain (57 MB: 2.2×, 87 MB: 3.4×).
* **Automatic backend** (engine follow-ups, eng_followups.md §2). `spot::auto_backend` picks `cpu` when the
  arena is at most `min_arena_per_cache` × the CPU's last-level cache (`platform::last_level_cache_bytes()`:
  36 MiB on the M4 Pro, 32 MiB of L3 on the box), or when the smaller range has fewer than `min_hands` hands.
  The thresholds are per device in `GpuLimits`: Metal 16× (about 600 MB on the M4 Pro) and 64 hands, from
  interleaved M4 Pro runs; CUDA 1× (break-even between 10 and 57 MB) and no hand limit (narrow ranges not
  measured on CUDA). HuBackend and `estimate()` apply the rule **only when the engine options carry no
  `"backend"` key**; an explicit `hybrid` is always respected. **Caveat:** `isolver` and the GUI always
  send `"backend"` (hybrid by default), so neither reaches the rule today; offering an "Automatic" choice is
  an open UX decision (gui.md R3.5). The CUDA thresholds and the narrow-range rule still need box
  measurements.
* These constants are one machine's (GPU ≈ 4.4× the CPU per board). A faster CPU or a slower GPU moves the
  optimum below 0.9; the plateau is flat (0.875-0.9 within 1-3%).
* **Possible later item: 16-bit GPU storage.** Regrets and cumulative strategies of the resident boards in
  16 bits (postflop-solver's compressed mode does this on the CPU) would halve the river storage per board,
  so a VRAM-capped tree gets about twice the f (S4 would fit on 12 GiB), and the shard syncs halve. It
  changes the numerics (convergence must be checked, PLAN.md §8 "Reduced precision") and needs kernel and
  sync work. Not planned yet.
* **Deferred (user, 2026-12-06): dynamic CPU/GPU work-stealing and out-of-core streaming.** Proposed by an
  external GPU research report; revisit later. Two parts, estimated from the box's S3 rates (GPU on
  resident boards ~70 GB/s of river state, CPU ~18, today's host scatter sync ~14), not measured:
  * *Adaptive split when the tree fits:* measure both sides each iteration and migrate a few boards between
    host and device to balance them (on CUDA a board's state lives on one side, so true in-iteration
    stealing needs a copy; on Metal's unified memory a shared work queue is easy). S3's cost model puts the
    balanced point at f ≈ 0.85 (≈31.3 ms vs 32.8 at 0.9), about 5%; the main value is robustness to CPU
    load and the Background profile, and on Metal, where f = 0.35 was hand-tuned on one spot. A small
    package when it comes up.
  * *GPU streaming cold boards from host memory* (with the CPU draining the same queue): only for trees well
    beyond VRAM, CUDA only. It needs cold boards packed contiguously in pinned host memory (today's
    scatter sync is slower than the CPU), a three-stream copy/compute pipeline, and shares host DRAM
    bandwidth with the CPU. Estimate: ~2.2× → ~3× vs cpu at 2× VRAM (e.g. S4 rainbow, 19.3 GB) and ~1.4× →
    ~2.2-2.5× at 4× VRAM; the report's 6.85× assumes 4-8× compression (16/8-bit storage, against the
    full-precision default) and a streaming rate 5× the CPU's.

### 5.8 Same-machine comparison against postflop-solver on the Linux box (`pfs_box.md`, 2026-12-06)

Timed postflop-solver (`9d1509f`, `CUSTOM_ALLOC=1`, fp32 and 16-bit compressed), `cpu` and CUDA `hybrid`
(`b7e1cce`, with GPU best response and predicted check schedule) on the Linux box at 16 threads using the
PoC method (median of 3 interleaved runs on S3, 1 run on S4; "best pfs" = faster of fp32 and c16 per cell):

| Spot (to 0.3% pot) | best pfs | `cpu` | `hybrid` (CUDA) | cpu vs pfs | hybrid vs pfs | hybrid vs cpu |
|---|---:|---:|---:|---:|---:|---:|
| S3 QsJh2d — solve only | 25.96 s (c16) | 26.15 s | 5.58 s | 0.99× | **4.65×** | 4.69× |
| S3 QsJh2d — with checks | 37.34 s (c16, fine) | 27.85 s (predict) | 6.40 s (predict) | 1.34× | **5.84×** | 4.35× |
| S3 QsJh2h — solve only | 18.27 s (c16) | 18.62 s | 4.06 s | 0.98× | **4.50×** | 4.59× |
| S3 QsJh2h — with checks | 25.89 s (c16, fine) | 19.50 s (predict) | 4.61 s (predict) | 1.33× | **5.62×** | 4.23× |
| S4 QsJh2h (1 run) — solve only | 245.7 s (fp32) | 212.9 s | 46.5 s | 1.15× | **5.29×** | 4.58× |
| S4 QsJh2h (1 run) — with checks | 342.9 s (fp32, fine) | 223.9 s (predict) | 51.6 s (predict) | 1.53× | **6.65×** | 4.34× |

* **CUDA `hybrid` beats postflop-solver by 4.1–5.3×** in solve time across 1 / 0.5 / 0.3% pot, and **4.6–6.7×**
  including best-response checks (pfs's best response costs 130 ms on S3 and 600 ms on S4, 6–7× our hybrid's
  21.6 / 89.4 ms). Root EVs agree across all solvers within 0.0104% pot (≤ 0.0034% on S3 QsJh2d and S4).
* **x86 CPU finding (`eng/cpu-x86`, done 2026-12-07; eng_cpu_x86.md):** on the Linux box our `cpu` path only
  ties pfs (153.8 vs 151.8 ms/it on S3 QsJh2d; 0.98–1.01× on S3, 0.85–1.16× on S4), whereas on the M4 Pro it is
  2.1–2.75× faster. pfs runs at almost the same speed on both machines (fp32: 175.6 vs 161 ms/it on S3 QsJh2d),
  while our `cpu` path runs 2.15–2.25× slower on the box (`pfs_box.md §5`). **Measured cause:** the `cpu` path
  is DRAM-bandwidth bound on the box: an S3 iteration moves its regrets and cumulative strategies at 47.9 GB/s
  against a measured roof of about 48 GB/s for that read/write mix (the M4 Pro has 237 GB/s and is
  compute-bound there). It is not the build flags, the kernels (AVX-512 / AVX2 vector code at W = 8, §11.2) or
  threading (8 threads give the speed of 16 on this SMT machine); the compute floor with the state in cache
  is 41 ms/it. The one result-preserving change, a zero-reach skip in the opponent push, is bitwise identical
  and saves 1.2–1.8% (new box numbers in eng_cpu_x86.md §6.1; the table above predates it). The remaining lever
  is 16-bit storage (about 1.9× estimated on the box), which changes results: **user decision 2026-12-07:** an
  opt-in package after v0.2, f32 stays the default (§8; eng_cpu_x86.md §8 item 1).
* **Measurement rule (user decision 2026-12-06/07, PLAN.md §6):** future measurements use **one run per
  configuration by default**, reserving repeated or interleaved runs for numbers close to a decision threshold,
  failing or disturbed runs, or suspected regressions.

## 6. CLI

`bench/solve` is the benchmark driver, with ad-hoc flags. The user-facing tool is `isolver` (name decided
2026-12-05; `tools/isolver`, CMake target `isolver`, built with `GPUSOLVER_BUILD_API` on every platform;
the Windows build is checked in P5, §8). It uses only the `gs::api` facade (C1), the same path as the GUI: `include/gpusolver/api/*.hpp`, plus the vendored
JSON library for its own reports. The `isolver_includes` test rejects any other include.

Final command set (P2, 2026-12-05):

```
isolver solve SPOT -o OUT.isol [--backend hybrid|cpu] [--target PCT] [--max-iters N] [--max-seconds S]
              [--threads N] [--perf background|balanced|max] [--no-isomorphism] [--save standard|full] [-q | -v]
isolver solve --continue FULL.isol -o OUT.isol [options]
isolver check SPOT [--json] [--backend hybrid|cpu] [--no-isomorphism]
isolver info  FILE.isol [--json] [--open [--browse-only]]
isolver pio   import CONFIG [--base SPOT] [--tree-only] [-o SPOT.json]
isolver pio   export SPOT [-o CONFIG.txt]
isolver --version | help [COMMAND] | COMMAND --help
```

* **Inputs.** `SPOT` is a gs.spot/1 file or a gs.spotdoc/1 (`.ispot`) document, `-` for stdin. An `.ispot`'s
  `engine` settings and `targets` are the defaults of `solve` and of `check`'s estimate; flags override them.
  `check_spot` only warns about the envelope, so isolver reports a `threads`, `perf` or `targets` value it
  cannot use (wrong type, negative, too large for the API's `int32` threads or `uint32` iterations) as an
  error at its pointer: `check` says invalid, `solve` stops before the build. Nothing wraps around.
* **solve.**
  * Steps: `check_spot` (diagnostics with their JSON pointers, before anything is allocated), `estimate`,
    an output check (a probe file `<OUT>.tmp-probe-<random>` is created and removed next to `OUT`, so a
    missing or unwritable directory fails before the build, not after the solve), `job_create("hu_postflop")`,
    `build`, `go`, then `Job::save`.
  * If the save still fails (the directory went away or the disk filled up during the solve), the solve
    is saved to the temporary directory (`TMPDIR`) as `isolver-<random>-<name>.isol`, isolver names that
    file, and the exit code is 1.
  * Defaults: target 0.3% of the pot, no iteration or time limit, all cores, `balanced`, isomorphism on.
  * Progress goes to stderr, at most one line per second, when a new exploitability measurement arrives
    (or every 10 s without one): elapsed time, iteration, exploitability in % pot and chips with the
    iteration it was measured at, ms per iteration.
  * Build log lines and the final summary (stop reason, exploitability, EVs, the saved file) also go to
    stderr. `-v` prints the engine's whole log instead, including every measurement line; `-q` prints only
    errors and the fallback note.
* **Backends.** `hybrid` (default) or `cpu`, the HU engine's options (`EngineInfo::options_schema_json`).
  isolver always passes one, so the engine's automatic choice (§5.7, for options without `"backend"`) does
  not apply to it.
  * Where the build has no GPU backend (Linux without `GPUSOLVER_ENABLE_CUDA`) or the GPU cannot be used
    (no device or driver, not even one river board fits the memory budget), the engine falls back to `cpu`. It logs the reason, and isolver adds a note on stderr naming the backend it uses. On a
    river-rooted spot `hybrid` runs CPU-only (an `estimate` warning, printed before the build).
  * `ref` is rejected with a usage error. The f64 reference solver is a correctness oracle, not an engine
    backend; `bench/solve --backend ref` still runs it.
* **Save modes and continuing (updated in E7b, `v02_e7b.md`).** `--save` supports `standard` (default) and
  `full` (adds `state/<street>` in f32 with CRC-32 so `--continue FULL.isol` can resume it). Since E7c
  (wave B) a continuation takes the same `--backend` options as a fresh solve (`cpu` or `hybrid`, on Metal or
  CUDA); it is bitwise identical to the uninterrupted run on the same backend and board split. `no-rivers` and `no-turns` remain unavailable (v0.3) and fail right after the build
  from `Solution::capabilities().save_modes`.
* **Files.** The `.isol` is written by `Job::save` (`solfile::save_standard`: temporary file, fsync, rename,
  directory fsync). `pio` outputs and spots go through a temporary file and `std::filesystem::rename`, which
  replaces an existing file on every platform. Without `-o`, `pio` writes to stdout.
* **Signals.** SIGINT / SIGTERM call `Job::stop` (stop at the next batch boundary, then the value pass); the
  solve is saved as usual and the exit code is 0. A second signal, SIGINT or SIGTERM, ends the process with
  that signal's default action, without saving. The handler counts signals (installed with `std::signal`,
  no POSIX-only calls), so a Ctrl-C followed by a `kill` quits too. Two identical signals sent at the same
  instant can merge into one pending signal, which then counts once.
* **Exit codes.** 0 ok; 1 runtime error (invalid spot, unreadable file, build / solve / save failure, Pio
  text with errors); 2 usage error (unknown command or option, bad value, missing argument). Errors print
  the API's `Status` message, its location (JSON pointer or path token) and code. Pio diagnostics carry
  their line.
* **Machine-readable output.** `check --json`: validity, status, spot key, diagnostics, estimate (streets,
  bytes, warnings, engine details) and the normalized spot. `info --json`: the whole header, `open_bytes`,
  `fits_ram`, `browse_bytes`, `browse_fits_ram`, `resumable` (since E7b), and with `--open` the root (actor,
  actions with frequencies, seat EVs). stdout carries only these reports and the `pio` text.
* **info --open** loads the file the way the GUI does (`solution_open`: tree fingerprint, hands, boards,
  strategies; full arena, or without the regret region when `--browse-only` is passed, since E7b) and shows
  the root strategy and EVs. Without it, `info` reads the header only (`probe_solution`).

Changes from the proposal: `pio` has `import` and `export` subcommands (export is the reverse direction);
`--backend ref` is gone (above); `--max-seconds`, `--perf`, `--no-isomorphism`, `--save`, `-q` / `-v`,
`info --open` and the `.ispot` defaults are new.

Spots in gs.spot/1 JSON (C2) and solutions in `.isol` (C9) are portable both ways: a solve made on Linux
opens on the Mac (§6.1).

### 6.1 P2 results: isolver (2026-12-05)

**Found:** the facade did not run the engine.

* `detail::backend_factory` still handed every `hu_postflop` job to the W0 stub. E5 was to switch it, and
  E5 comes after P1-P4 (§8), so no `gs::api` caller could solve a real spot.
* `HuBackend::save` returned `kUnsupported`, although the E7a writer (`solfile::save_solve`) existed.
* P2 therefore did the engine-registration part of E5:
  * `hu_postflop` creates `session::HuBackend`; `gpusolver_api` links `gpusolver_hu`, which links
    `gpusolver_gsol`.
  * `HuBackend::save` writes Standard files with the spot key and the engine options in the provenance.
  * The stub stays behind test ids: `hu_postflop_stub` (the stub-specific facade and path tests),
    `hu_postflop_stub_warmup`, and `hu_postflop_fixtures` (C7 dumps, unchanged).
  * `hu_engine_info().version` drops `-stub` (0.1.0); `tests/fixtures/api/engines.json` was regenerated.
  * New `api_engine_hu_solve_save_open`: build, go, save, probe and `solution_open` through the facade on
    the golden river spot.
* E5 keeps the rest: real-engine C7 fixtures, `request_value_pass` on `Job`, preflight.

**Tests** (`tests/cli`, about 4 s; they run the built binary on `tests/fixtures/gsol/golden_river.spot.json`):

| Test | Checks |
|---|---|
| `isolver_usage` | exit 2 for no arguments, unknown command / option, bad values (`--backend gpu` / `ref`, `--threads many`, `--target -1`, `--save tiny`), missing `-o` or file; `--help` for every command; `--version` |
| `isolver_check_valid` | text and `--json` (valid, spot key, estimate, normalized board); stdin |
| `isolver_check_invalid` | exit 1 with the JSON pointer; `--json` with `estimate: null`; not JSON; missing file; `solve` of an invalid spot writes nothing; `info` on a non-`.isol` |
| `isolver_solve_info` | `solve --backend cpu` → `info` / `info --json` (schema, iterations, backend, stored spot, exploitability) → `info --open` (root actor and actions); default backend (the fallback note on builds without Metal); overwrite; `--save full` fails; a missing output directory and a directory as output fail before the solve |
| `isolver_solve_spotdoc` | `.ispot` engine options and targets apply; a flag overrides them; `check` estimates with the document's options (the same memory as `solve`; on S3 the document's `isomorphism: false` equals the flags); out-of-range or wrong-type `threads` / `perf` / `targets` values are errors at their pointer in `check` and `solve` |
| `isolver_pio` | export (file and stdout) → import with the original as base gives the same spot key; import without a base gives a valid spot; errors with their lines, nothing written; `--tree-only` needs `--base` |
| `isolver_includes` | `tools/isolver` includes only `gpusolver/api/*.hpp`, the JSON library and its own headers |
| `isolver_sigint` | SIGINT on a running solve: "Stopped: user", the file is saved, exit 0, `info` reads it; SIGINT then SIGTERM: killed by the signal, nothing saved |
| `isolver_rescue` | the output directory is removed during the solve: the save error, the solve saved under `TMPDIR`, exit 1, `info` reads it |

**Results:**

| Platform | Where | Tests |
|---|---|---|
| macOS arm64 | M4 Pro, Apple Clang 17, Metal | gpusolver_tests 226/226 (225 + `api_engine_hu_solve_save_open`); ctest 15: 14 passed, `gpusolver_schema_validate` skipped (no `jsonschema` here) |
| Linux x86-64 | the Linux box (§5.6), clang 18 | gpusolver_tests 202/202; ctest 15: 14 passed, schema test skipped |
| Linux arm64 | Ubuntu 24.04 container (colima), clang 18 | gpusolver_tests 202/202; ctest 15: 14 passed, schema test skipped |

**Review fixes** (2026-12-05): `solve` checks the output path before the build and saves a solve whose
final save fails under `TMPDIR` (exit 1); `check` estimates with the `.ispot`'s engine options, as `solve`
does; `.ispot` values that do not fit the API's integer types are errors instead of wrapping (4294967297
iterations used to run 1); a second signal of either kind quits (before, SIGINT then SIGTERM still saved);
`getpid`, `sigaction` and `std::rename` over an existing file are gone, so the code has no POSIX-only calls
left, and the Windows items are on the P5 list (§8).

**Portability, both directions:** a turn spot (QsJs2s8h, 72 nodes, 35 river boards) solved by `isolver` on the
Linux box (cpu, after the hybrid fallback note) opens with `isolver info --open` on the Mac, and the Mac's
hybrid solve of the same spot opens on the box. The tree fingerprint, spot key and root strategy agree.

## 7. Build and CI

* CMake presets (`CMakePresets.json`): `macos`, `linux-clang`, and `linux-clang-cuda` (P4b: `linux-clang`
  plus `GPUSOLVER_ENABLE_CUDA=ON`, all five CUDA architectures). Build trees go to `build/<preset>`. On the
  box, `-DCMAKE_CUDA_ARCHITECTURES=120` builds only sm_120.
* `GPUSOLVER_BUILD_API` builds the portable libraries (api, session, spot, nav, gsol). The xcframework
  packaging was removed with the SwiftUI app (2026-12-05).
* Linux x86-64 builds, tests and timings run natively on the Linux box (§5.6) over ssh. Linux arm64
  builds and tests run locally in a Docker container (colima is installed).
* CI (2026-12-05): GitHub Actions, `.github/workflows/ci.yml`, on every push (docs-only pushes skipped)
  and on fork PRs. Hosted runners: macOS arm64 (Apple Clang, Metal), Ubuntu 24.04 x86-64 and arm64
  (clang 18), each building with Ninja and running ctest, `tools/schemas/validate.py` (a missing
  `jsonschema` fails the job) and a C7-fixture reproduction check. Windows joins with P5. The macOS VM
  has a paravirtual Metal device: the Metal and hybrid tests run and pass there. Hosted runners are slow
  and noisy, so CI sets `GPUSOLVER_TEST_TIME_SCALE=4` to widen the windows of timing tests. ctest includes the
  `isolver` end-to-end tests (§6.1), so every runner exercises the CLI, and the GUI's app-core tests
  (`gpusolver_app_tests`, `gpusolver_app_include_check`), which are built whenever the API is on. macOS needs
  Xcode 26 (Xcode 16's libc++ has no floating-point `std::from_chars`), so the matrix has no macOS 15.
* CI job `gui` (2026-12-06, S0; extended in S1, S2, `gem/s2-leftovers`, and S3a, `gui_s3a.md`): on macos-26
  and ubuntu-24.04 (x86-64) it installs Rust and the Slint dependencies, configures with the portable CPU
  baseline (`-DGPUSOLVER_BUILD_GUI=ON -DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto`: `-mcpu=apple-m1`
  on macOS arm64, `-march=x86-64-v3` on Linux x86-64, `-march=armv8.2-a` on Linux arm64), builds
  `gpusolver_app_tests`, `isolver_gui`, `isolver_shell_tests`, `isolver_components` and `isolver`, and runs
  `ctest -R "gpusolver_app|isolver"` (app core, shell, component input and gallery tests, CLI tests). On Linux
  it also runs the smoke run, the gallery, the feature gate on the stub engine (300 s gate limit, 420 s CI
  timeout) and the real-engine end-to-end scenario (`--e2e`, 240 s timeout) under Xvfb. Then on both platforms
  it runs `tools/packaging/rust_notices.sh build/gui` (optional `cargo-about` transitive Rust crate notices)
  and packages via CPack (`ZIP` on macOS, `TGZ` on Linux): macOS unpacks the `.zip` and verifies
  `codesign --verify --deep --strict` on `iSolver.app` and `bin/isolver` (ad-hoc signed by default via
  `GPUSOLVER_CODESIGN_IDENTITY="-"`; Developer ID signing and notarization later via
  `GPUSOLVER_CODESIGN_IDENTITY` and `packaging/macos/notarize.sh`, decided 2026-12-06/07); Linux extracts the
  `.tar.gz` and runs `--smoke` with `ISOLVER_NO_SOURCE_FALLBACK=1` so broken bundled-template resolution fails
  CI. Both archives upload via `actions/upload-artifact@v4`. The cargo registry and Slint's build are cached.
* **Metal runtime-shader fallback (`edd74f3`, 2026-12-06):** when the offline Metal toolchain is missing,
  CMake concatenates the `.metal` sources for runtime compilation. Duplicate definitions (`TravLookup`,
  `kSegCount`, `kMaxSimdGroups`, `LaneT`) between `terminal_eval.metal` and `river_solve.metal` are now
  macro-guarded; `GPUSOLVER_METAL_RUNTIME_SHADERS=ON` forces the runtime path for testing (`gpusolver_tests`
  257/257 with it).
* CI job `cuda-compile` (P4b, mp_p4b.md §7.1): ubuntu-24.04 x86-64 with clang, ninja and NVIDIA's CUDA 13.0
  compiler and runtime headers (no driver, no GPU); the `linux-clang-cuda` preset, a full build and ctest.
  Without a driver `gpusolver_cuda_tests` exits 77 (skipped) and the hybrid paths fall back, so the job
  checks the compile of every architecture and the no-device paths.
* The partial-sum alignment fix (§4) matters for CI too: without it, `test_hybrid_host` would crash on
  hosted x86-64 runners with AVX-512.
* CUDA tests (`gpusolver_cuda_tests`, ctest label `cuda`; exit 77 = skipped without a device) need the
  RTX 5070. **Decided 2026-12-06 (user): no self-hosted runner for now**, because the box is not always
  online. CI keeps the compile-only `cuda-compile` job, and the CUDA tests run by hand on the box (ctest in a
  CUDA build tree, with `GPUSOLVER_PFS_REF_DIR` pointing at the S2 reference; `nice -n 10`, at most `-j4`).
  The runner set-up, if it is wanted later, is written down in mp_p4b.md §7.2 (a dedicated account, push
  and manual triggers only, never fork PRs).

## 8. Phases

| Phase | Content | Size | Exit criterion |
|---|---|---|---|
| P1 | CMake gating, Clang policy, platform layer, gpu_limits stub, drop Accelerate | one package | Linux arm64 container: all non-Metal tests pass; macOS unchanged (225/225) |
| P1b | Platform traits: cache line, OS page, arena alignment from the backend (§11.1) | small | macOS bitwise unchanged; Linux 201/201 without the P1 trim path |
| P2 | Linux x86-64; `.pfsref` regenerated on Linux; the `isolver` CLI; CI matrix. **Done 2026-12-05**: the references are identical to macOS, so one set serves both (§10); CLI §6.1: a Linux solve opens through `solution_open` on the Mac and the reverse; CI §7 | one package | pfs checks pass on x86-64; a CLI solve on Linux opens in iSolver |
| P2b | SIMD lane width as a template parameter of the CPU kernels (§11.2) | one package + benchmarks on the Linux box | **Done 2026-12-06** (mp_p2b.md): widths 4 / 8 / 16 all compiled and selectable at run time, results bitwise identical across widths; Zen 5 A/B: W = 8 about 5% faster than W = 4 (noisy), so the default is 8 on AVX2 / AVX-512 targets and 4 elsewhere |
| P3 | `HybridSolver<Device>` split into orchestration + the `GpuDevice` concept; Metal behind it | one package, strict review | **Done 2026-12-06** (mp_p3.md, §5.4): Metal hybrid bitwise identical to main on S1-S3, ms/iter within noise; `HostDevice` tests run the orchestration on every platform; the x86-64 partial-sum alignment bug fixed (§4) |
| P4a | CUDA kernels, standalone: ports of `terminal_eval` and `river_train`, POD interface, launch API, CMake option, tests | one package; needs NVIDIA hardware | **Done 2026-12-06** (mp_p4a.md, §5.5): `GPUSOLVER_ENABLE_CUDA`; on the RTX 5070 the river kernel matches `CpuSolver` (cumulative strategies bitwise, regrets within 8.3e-6 relative), deterministic, sanitizers clean; no benchmarks |
| P4b | `CudaDevice` under the P3 concept, with resident shards (§5.2); `gpu_memory_budget`; a "has native GPU device" switch replacing the `GPUSOLVER_HAS_METAL` checks in `src/session/hu_backend.cpp`, `bench/solve.cpp` and the tests; the program builder from P3 instead of the copy in `tests/cuda/test_cuda_river.cpp`; tuning. GPU benchmarks only when the user says the GPU is free | one package + a tuning package; needs NVIDIA hardware | **Done 2026-12-06** (mp_p4b.md, mp_p4b_tuning.md, §5): the hybrid suite passes on CUDA (`cuda_hybrid_*`, 18 tests; `gpusolver_cuda_tests` 31/31, `gpusolver_tests` 216/216 on the box); Metal bitwise unchanged; `GPUSOLVER_HAS_GPU_DEVICE`, `linux-clang-cuda`, CI `cuda-compile`. Tuned defaults: f = 0.9, 8 parts, one wave of blocks per part, output rows in mapped host memory, 4-lane shard syncs. S3: 4.7× `cpu` per iteration and to 0.3% pot (best responses excluded), S4 4.5× |
| P5 | **Deprioritized (2026-12-06); after P4b and the first Slint waves.** Windows: `platform_win.cpp` (VirtualAlloc, GlobalMemoryStatusEx, thread priority / naming / topology, `_aligned_malloc` for the pool scratch, `FlushFileBuffers` + `MoveFileExW` saves — wrapping the pre-existing POSIX-only `fsync` / `F_FULLFSYNC` in `src/gsol/gsol.cpp`, UTF-8 paths), clang-cl build, `isolver` (UTF-8 `argv` and paths through `wmain` or a UTF-8 code-page manifest; Ctrl-C through the CRT's SIGINT; Windows versions of the POSIX `sh` tests `isolver_sigint` and `isolver_rescue`), CUDA with MSVC host; CI on GitHub's Windows runners. SQLite builds from source everywhere (FetchContent amalgamation, no system package) and the `Store` already handles MSVC's `clock_cast<system_clock>` under `_WIN32` (`v02_e7b.md`) | one package | Windows (the box's dual boot): tests green; CUDA hybrid green on the RTX 5070 |
| Engine follow-ups | CUDA `spot::estimate`, the automatic cpu/hybrid rule, process-wide device memory, per-half shard syncs, Linux nice-based G-QoS, `peak_rss_bytes` on Linux, load-sensitive macOS tests | one package (eng/followups) | **Done 2026-12-06** (eng_followups.md), merged with the GUI's S2: on the box `gpusolver_cuda_tests` 33/33 including the half-sync and shared-memory tests; S3 best response 270.8 → 157.8 ms per call, ms/iteration unchanged; Metal bitwise identical to main on S1-S3 and R2 |
| GPU best response | CUDA evaluations (`best_response`, `current_values`, `root_values`, `average_cfv`) on resident shards (§5.2), `CheckSchedule` predicted check schedule in `bench/solve` and `JobCore` | one package (`eng/gpu-br`) | **Done 2026-12-06** (`eng_gpu_br.md`): S3 best response 138–164 → 21.4–21.6 ms (0 shard bytes moved), S3 wall time with checks to 0.3% pot 17.34 → 6.40 s (4.36× `cpu`), S4 120.4 → 51.6 s; `gpusolver_cuda_tests` 35/35, `gpusolver_tests` 237/237; Metal bitwise unchanged |
| `eng/cpu-x86` | **x86 CPU profiling and optimization** (added 2026-12-06/07, after S3b): on the Linux box `cpu` only ties postflop-solver (153.8 vs 151.8 ms/it on S3 QsJh2d) while on the M4 Pro it is 2.35× faster per iteration (68.5 vs 161 ms/it, S3 QsJh2d) and 2.1–2.75× to target | one package | **Done 2026-12-07** (eng_cpu_x86.md, §5.8): DRAM-bandwidth bound on the box (47.9 GB/s of a ~48 GB/s roof; M4 Pro 237 GB/s), not flags, kernels or threading; compute floor 41 ms/it; zero-reach skip in the opponent push, bitwise identical, −1.2 to −1.8% |
| after v0.2 (16-bit `cpu` storage) | **16-bit strategy-state storage for the `cpu` path, opt-in, f32 default** (user decision 2026-12-07; scope in eng_cpu_x86.md §8 item 1): cumulative strategies first, then regrets; accuracy against f32 and the pfs references; memory and speed on the box (bandwidth-bound) and the M4 Pro (compute-bound); the format recorded in Full saves; whether `hybrid` keeps f32 shards decided in the package | one package | Accuracy checks against f32 with an explicit tolerance for the option (f32 keeps its bitwise tests); ms/iteration, time to target and memory measured on both machines decide whether the GUI offers it per machine (estimate: ~1.9× on the box with both arrays in 16 bits) |
| later | **CUDA Graph replay** (§5.2; prototype merged 2026-12-11, eng_gpu_resident.md); unified-memory CUDA mode (Grace/GB10); adaptive CPU/GPU split and out-of-core streaming (§5.7, deferred); 16-bit GPU storage (§5.7, opt-in only); measured CUDA thresholds for the automatic backend (§5.7); a self-hosted CUDA runner if the box becomes always-on; a physical-cores default thread count for `cpu` on SMT x86 (proposal, not decided; eng_cpu_x86.md §8 item 2) | – | – |

Ordering with the GUI work (decided 2026-12-05): **P1–P4 come before Waves 2–3.** Changed 2026-12-06: the
Slint GUI's S0 ran alongside P2b, P3 and P4a (gui.md decision 8). E5 (packaging and
wiring the engine into the facade) then starts from the split `GPUSOLVER_BUILD_API` and the refactored
`HybridSolver`, so it no longer conflicts with P1. P2 already registered the engine in the facade, because
`isolver` needed it (§6.1). E5's checklist gains one item: the facade's `hybrid`
backend must report which GPU device it uses (Metal or CUDA); P3 added `HybridSolver::gpu_device()` for it.

## 9. Open decisions

1. ~~Platforms~~: macOS, Linux and Windows (Windows re-added 2026-12-05 with the Slint GUI, then deprioritized 2026-12-06: GUI support there is still wanted eventually). Windows tests run on the Linux box's Windows install (dual boot, §5.6).
2. ~~Which NVIDIA hardware~~: the Linux box (§5.6). GPU benchmarks wait for the user's go-ahead.
3. ~~Order~~: P1–P4 before Waves 2–3 (2026-12-05); S0 alongside P2b, P3 and P4a (2026-12-06).
4. ~~CLI name~~: `isolver` (2026-12-05). ~~Command set~~: final with P2 (§6).
5. ~~CUDA CI~~: no self-hosted runner for now; CI compiles CUDA only, the tests run by hand on the box
   (user, 2026-12-06; §7).
6. ~~VRAM on a shared GPU~~: the automatic `gpu_memory_budget` (free memory minus max(256 MiB, 5%)) stays;
   no shared-machine cap (user, 2026-12-06; §5.2).
7. ~~Linux thread priorities for the GUI's Balanced profile~~: built as per-thread nice offsets, with raises
   through fresh threads (engine follow-ups, §3).

## 10. P1 results (2026-12-05)

**Done:**

* CMake: macOS or Linux, Clang required, OBJCXX / Metal / Accelerate on macOS only, `-march=native` on
  x86-64. Accelerate is now linked only by the two AMX benchmarks. The xcframework, `gqos` and
  `thread_bench` are macOS-only.
* Platform layer:
  * `include/gpusolver/platform.hpp` (memory, machine model, monotonic clock, `cpu_pause`).
  * `src/platform/platform_{apple,linux}.cpp`, which also implement thread QoS, topology, naming and
    `current_thread_qos()` (new, for the tests).
  * The Linux QoS mapping is SCHED_OTHER (user-interactive, user-initiated, default) / SCHED_BATCH
    (utility, background), without nice values (§3). The topology respects the affinity mask, and memory
    respects the cgroup v2 limit.
* `src/spot/gpu_limits_none.cpp` for builds without Metal; the no-GPU hybrid fallback now logs "built
  without a GPU backend".

**Found by the Linux build, not by the §1 sweep:**

1. `src/spot/canonical.cpp` took SHA-256 (the v1 spot key) from CommonCrypto. It is replaced by a
   portable FIPS 180-4 implementation, used on both systems. The NIST vectors (empty, "abc", the
   448-bit message, 10^6 × 'a') and the existing spot-key goldens pass on macOS and Linux.
2. `src/session/json_lite.hpp` and `tests/api/mini_json.hpp`: `std::vector<std::pair<std::string,
   Value>>` inside `Value` does not compile with libstdc++. Its pair default-constructibility check needs
   the incomplete `Value`; libc++ accepts it. They are replaced by a `Value::Member {first, second}` struct
   with the lookups defined after it.
3. `Arena` requires 16 KiB alignment (Apple Silicon's page). Linux's 4 KiB-page `mmap` returned
   misaligned memory, so every solver threw `bad_alloc`. `mmap_allocate` now maps one extra arena page
   and trims both ends, but only when the first mapping is misaligned, so macOS is unchanged.
4. Tests:
   * The malloc-zone statistics in `thread_pool_no_allocation_per_call` are macOS-only. The counting
     `operator new` still runs everywhere.
   * The QoS assertions use `gs::current_thread_qos()`.
   * The Eigen smoke test accepts SSE2 on x86-64.

**Results:**

| Platform | Where | Tests |
|---|---|---|
| macOS arm64 | M4 Pro | 225/225; ctest 6/6 (1 skipped as before); xcframework builds; `smoke.sh`, `check_imports.sh` pass |
| Linux arm64 | Ubuntu 24.04 container (colima), clang 18 | 201/201 (no Metal tests, no `api_gqos_harness_smoke`); ctest 5/5 + 1 skipped |
| Linux x86-64 | the Linux box (§5.6), clang 18 | 201/201 |

The pfs reference checks (`solver_*_matches_pfs_*`, which compare against the `.pfsref` files made on
macOS) pass on both Linux targets. So the `std::pow` risk of §4 did not show up with glibc on these
spots. P2 (below) regenerated the same five references on Linux to compare them directly.

**P2: references made on Linux x86-64 (2026-12-05).** On the Linux box (Ryzen 7 9700X, Ubuntu 24.04,
rustc 1.95.0), `tools/pfs_baseline/make_refs.sh` built pfs `9d1509f` with the pinned `pfs.Cargo.lock`
(`-C target-cpu=native`, so AVX-512 on Zen 5) and ran all five spots with `RAYON_NUM_THREADS=8`:

* S1, S2, S3, R1, R2 are byte for byte identical (`cmp`, same SHA-256) to the macOS arm64 references
  (`tests/data/pfs_ref/`, and the gitignored `bench/data/pfs_ref/S2.pfsref`). Headers, traces, values
  and strategies all match. `check_ref.py` accepts every file.
* So the CPU target (AVX-512 against NEON) and the rayon thread count changed no bit of pfs's output
  on these spots. Rust does not reassociate float arithmetic, so a wider vector unit cannot change
  pfs's sums.
* This says nothing about glibc against Apple libm. pfs makes no libm call on these spots: its DCFR
  discount uses `sqrt` and `powi(3)` (plain multiplication), and its only `powf` is in geometric bet
  sizing (`compute_geometric`, `src/action_tree.rs:541`), which none of the five spots uses. The libm
  limit is in §4.
* Our tests on the box against the Linux-made files (`GPUSOLVER_PFS_REF_DIR` pointing at them, S2
  included): 201/201, ctest 5/5 + 1 skipped. That includes check 3 of `tests/test_solver_ref.cpp` (own
  solve with f64 terminals: same trace, max strategy difference 0 on S1, all 400 S1 trace points within
  1.1e-5 relative), `solver_ref_matches_pfs_*`, `solver_cpu_matches_pfs_*` and
  `rake_ref_matches_pfs_R1/R2` (all trace points identical, strategy difference 0).

Decision: one reference set for all platforms. `tests/data/pfs_ref/` stays as it is, and the
`.pfsref` lookup is unchanged. The limits are in §4.

Not measured: Linux timings. That is P2, on the Linux box, at `nice` and with the GPU unused.

## 11. Platform and backend parameters (decided 2026-12-05)

The platform-specific details are parameters, and each kind uses the mechanism that fits it.

### 11.1 Layout constants: compile-time traits (P1b)

* **Where.** `include/gpusolver/platform.hpp` gains `struct PlatformTraits` with
  `kCacheLine`, `kOsPage` and `kSimdBytes`, selected by target.
  * `kCacheLine`: 128 on Apple Silicon, 64 on x86-64 and on Linux arm64. (Asahi Linux on Apple
    chips would need 128: detect it, or accept false sharing.)
* **Why not a template parameter.** A binary targets one platform, so threading a template
  parameter through the tree, the layout and the solvers would buy nothing. Code that must reason
  about another platform (tests) uses the struct type explicitly.
* **Arena alignment** = max(`kOsPage`, the backend's `kArenaAlignment`).
  * Metal needs 16 KiB for its no-copy buffer.
  * CUDA's `cudaHostRegister` needs one OS page.
  * CPU-only builds need one OS page.
  * `kArenaPageSize` becomes this value. The P1 over-allocate-and-trim path in `arena.cpp` was
    removed in P1b: the requirement never exceeds the OS page on a supported configuration.
  * `tree_layout` rounds sections to it, so memory estimates differ slightly per platform.
* **Literal values.** `alignas(64)` in `solver_common.hpp` and `terminal_eval.cpp` becomes
  `alignas(PlatformTraits::kCacheLine)`.

### 11.2 SIMD lane width: a template parameter of the hot kernels (P2b)

Done 2026-12-06; details, measurements and the review fixes in mp_p2b.md.

* **Before.** `solver_cpu.cpp` and `terminal_eval.cpp` used a 4-wide `ext_vector_type(4)`. That is
  NEON's 128 bits, but only a quarter of an AVX-512 register on Zen 5.
* **The change.** The node and terminal kernels are templated on the width V (4 / 8 / 16 floats), with
  width-generic helpers in `src/core/simd.hpp` (`load` / `store`, `sel`, `pos`, `quad`, `transpose4`,
  `dispatch`). Every width is compiled into every build and selected at run time
  (`CpuSolverOptions::simd_width`, 0 = the build's width; the terminal scans take a trailing
  `simd_width`). Showdown lane groups follow the width (16 terminals at V = 16).
* **Width choice.**
  * The build's width is `GPUSOLVER_SIMD_WIDTH` (CMake cache variable, `cmake/GpusolverSimd.cmake`) if
    non-zero, else automatic from the compile target (`PlatformTraits::kSimdBytes`).
  * Automatic: 4 on 16-byte SIMD targets (NEON: macOS and Linux arm64; portable x86-64 / SSE2 builds),
    8 on AVX2 and AVX-512 targets (`kAutoWidthFor32` / `kAutoWidthFor64` in simd.hpp). With
    `GPUSOLVER_NATIVE`, the Linux box (znver5) builds with 8.
  * Run-time CPUID dispatch for portable x86-64 builds is **not done** (the gain is small and only for
    non-default builds); the plan is in mp_p2b.md.
  * Wide vectors on narrower x86-64 targets trigger Clang's `-Wpsabi`, which is harmless here (the
    vector types never cross a translation unit); `gpusolver_core` is built with `-Wno-psabi`.
* **Numerics.** Results are **bitwise identical across widths**, not just deterministic per width: the
  terminal lanes are terminals, not partial sums of one value, so each lane does the 4-wide kernel's
  operations in the same order; the node kernels are element-wise per hand with contraction off. W = 4 is
  bitwise identical to main on macOS, and the Linux box prints the same best-response and current values
  as macOS.
  * The f64 `RefSolver` and the pfs-rounding terminals (check 3) are unaffected.
  * The f32 pfs checks keep their convergence tolerances and run at every width.
  * Tests run every width on every platform (`terminal_eval_simd_widths_bitwise_identical`,
    `solver_cpu_bitwise_independent_of_simd_width`).
* **Acceptance.** Zen 5 (CPU-only, interleaved A/B, two short runs on the shared box): W = 8 was about
  5% faster than W = 4 in all 8 pairs, in both run orders; W = 16 was no faster than W = 8. The numbers
  are noisy (the user's job was running), and AVX2-only targets are unmeasured. Since every width gives
  the same bits, a wrong default costs only speed.
* **Checked in `eng/cpu-x86` (eng_cpu_x86.md §3.2):** on the box the kernels compile to AVX-512 / AVX2
  vector code at W = 8 as designed; they are not the reason the x86 `cpu` path trails the M4 Pro (memory
  bandwidth is, §5.8).

### 11.3 GPU backend: `HybridSolver<Device>` (P3)

* **Mechanism.** A C++20 concept `GpuDevice` (§5.4) and the orchestration as a class template.
* **Why a template.** Speed is the same either way: a few device calls per part per traversal. The
  template's gains are a compile-time check of the interface and a single concrete type per build.
* **Constraint.** The template lives in clang-compiled code. CUDA `.cu` files implement
  `CudaDevice`'s kernels behind a plain POD header (§5.5), so nvcc never sees the template.
* **As built (P3).** `gs::hybrid::HybridSolver<Device>`, `final`, with a pimpl so the public header
  includes no internal header; each device's library instantiates it once. `gs::HybridSolver` is an alias
  of `hybrid::HybridSolver<NativeDevice>` (§5.4), so the registry, `hu_backend.cpp`, `bench/solve.cpp` and
  the tests compile unchanged.
* **What stays dynamic.** `Solver` stays a virtual base, because ref / cpu / hybrid are chosen at
  run time by the CLI and the GUI.

### 11.4 P1b results (2026-12-05)

* **`PlatformTraits`** (`platform.hpp`): `kCacheLine` (128 on Apple Silicon, 64 elsewhere),
  `kMinOsPage` (16 KiB / 4 KiB), `kSimdBytes` (16 / 32 / 64 from the target's vector extensions, for
  P2b), and `kVectorAlign` (64).
* **Arena.** `kArenaPageSize` = max(`kMinOsPage`, `kGpuArenaAlignment`), where `kGpuArenaAlignment` is
  16 KiB with Metal and 0 otherwise. That gives 16 KiB on macOS and 4 KiB on Linux, so the P1 trim path
  is gone. Since P3 the requirement lives in the device (`Device::kArenaAlignment`: Metal 16384,
  `HostDevice` 64), but the core cannot see the device, so `kGpuArenaAlignment` stays in `arena.hpp` as a
  mirror, and `HybridSolver<Device>` checks at compile time (`static_assert`) that `kArenaPageSize` is a
  multiple of `Device::kArenaAlignment`.
* **Alignment literals.** The two `alignas(64)` are vector-load alignment, not false-sharing padding, so
  they use `kVectorAlign` rather than the cache line.
* **Checks.**
  * macOS: the disassembly of every `gpusolver_core` object is identical to main's; 225/225.
  * Linux arm64 and x86-64: 201/201.
