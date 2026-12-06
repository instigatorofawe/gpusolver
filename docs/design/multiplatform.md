# Multi-platform solvers and a CUDA hybrid backend: scope

Status: scoped 2026-12-05 against main at 4a91c9b. **P1 and P1b done** (§10, §11.1). **P2: the `isolver` CLI
is done** (§6, §6.1) and the CI matrix runs (§7); the per-platform `.pfsref` is a separate package. P3-P5 not
started.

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
| `src/gsol/gsol.cpp` | `hw.model`; `F_FULLFSYNC`/`fsync` + `std::rename` for crash-safe saves | Linux: `fsync` the file **and its directory** after the rename |
| `src/spot/gpu_limits.mm` (in `gpusolver_spot`) | `MTLDevice.maxBufferLength` | `gpu_limits.cpp`: 0 without a GPU, `cudaDeviceProp` with CUDA |
| `tests/test_thread_pool.cpp`, `tests/api/test_hu_backend.cpp` | assert `qos_class_self()` values | assert through the platform layer's own getter, or skip off-Apple |
| `tools/gqos` | measures the GUI's QoS separation | Apple-only (GUI tool) |

The backend selection is already gated: `src/session/hu_backend.cpp` compiles the hybrid path only under
`GPUSOLVER_HAS_METAL`, `tests/CMakeLists.txt` and `bench/CMakeLists.txt` add the `.mm` files only with
Metal. Third-party code is portable (OMPEval with SSE4 off, Eigen, zstd, vendored json).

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
* `set_thread_priority(ThreadQos)`: QoS on Apple.
  * Linux uses the per-thread `setpriority(PRIO_PROCESS, tid, nice)` or `SCHED_BATCH`.
  * The CLI has no UI thread to protect, so "one level below the UI" only matters on macOS.
* `set_thread_realtime(period)`: the mach time-constraint policy on Apple, a no-op elsewhere (Linux
  `SCHED_FIFO` needs privileges).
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
* **Endianness.** Every target is little-endian, so `.isol` (C9) needs nothing.
* **x86-64 without `GPUSOLVER_NATIVE`.** Baseline x86-64 has no FMA, so Clang's default
  `-ffp-contract=on` fuses nothing there. Files without `#pragma clang fp contract(off)` then round
  differently from native x86-64 and arm64 builds. Each build stays deterministic. Portable builds
  should target x86-64-v3 (AVX2 + FMA) to match.

## 5. CUDA hybrid backend

### 5.1 Why it is not a port of the Metal host code

`HybridSolver` (`src/metal/solver_hybrid.mm`, docs/design/m6.md) relies on **unified memory**:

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
* **Per traversal, device → host.** Only the `out[item]` root cfv rows, about 1326 floats per GPU item
  (S3: 833 items ≈ 4.4 MB, under 0.3 ms at PCIe 4 x16). The f64 board-order sums stay on the CPU, so
  determinism and the reduce order are unchanged.
* **Evaluation** (best response, exploitability, node values, saving `.isol`) runs on the CPU over the
  whole arena. Before each evaluation, the shards are copied back to their arena slots.
  * S4 at f = 0.35 is about 4 GiB, roughly 0.2 s at PCIe 4 x16, paid once per `check_every`, not per
    iteration.
  * Later, a GPU best-response kernel could remove the copy.
* **Capacity.** `gpu_fraction` becomes `min(target, VRAM budget / shard bytes)`. A 24 GB card holds
  about two thirds of S4's river storage.
* **Unified-memory NVIDIA parts** (Grace Hopper, GB10 / DGX Spark): the m6 in-place model applies
  directly through system-allocated or `cudaHostRegister`ed memory. This is a second, optional storage
  strategy for the same kernels.

### 5.3 Expected economics (to measure, not promised)

* On the M4 Pro the GPU is slower than the CPU (≈50 k vs 69 k boards/s). The loss is shared-SoC
  interference: +24% CPU time per board (m6.md §6).
* A discrete NVIDIA GPU has its own memory and power budget, so that interference largely goes away.
  It is also likely several times faster than the M4 Pro GPU.
* The best split is therefore likely GPU-heavy, f > 0.5, bounded by VRAM. The CPU's remaining work is
  the upper streets, its share of river boards, and the f64 sums.
* Once the GPU is fast, the 1.3 ms of f64 summing per traversal and the upper levels become the
  bottleneck (Amdahl). They may need a GPU-side per-turn reduce in a fixed order.

### 5.4 Restructuring `HybridSolver`

Split today's 632-line `solver_hybrid.mm` into:

1. **Host orchestration (portable C++).**
   * The static board split.
   * Part planning.
   * Offload tasks in the pool.
   * `settle` / `wait_part`.
   * f64 sums into partial slot 0.
   * Statistics.
   * The evaluation hooks.
2. **`GpuDevice` concept (C++20), with the orchestration as `HybridSolver<Device>`** (decided
   2026-12-05, §11).
   * The concept requires `upload_tables`, `allocate_shards`, `submit(part, reach rows)`,
     `poll(part)`, `fetch_out(part)`, `sync_shards_to_host()`, and a `static constexpr size_t
     kArenaAlignment`.
   * Two implementations: `MetalDevice` (zero-copy; `sync_shards_to_host` is a no-op;
     alignment 16 KiB) and `CudaDevice` (resident shards; alignment one OS page).
   * Each build has one device. `HybridSolver<NativeDevice>` is what the `Solver` registry
     creates, and `Solver` itself stays virtual (§11).

Metal behaviour must stay bitwise identical: same tests, same 0.35 default. This refactor is the
riskiest step, and it lands with the Metal tests green before any CUDA code exists.

### 5.5 Kernels and toolchain

* **Kernel size.** `river_solve.metal` (350 lines) and `terminal_eval.metal` (219 lines) port almost
  line for line.
  * A SIMD group is 32 wide, the same as a warp.
  * `simd_prefix_*` → `__shfl_up_sync` scans.
  * `threadgroup` → `__shared__`.
  * `threadgroup_barrier(mem_device)` → `__syncthreads()` plus `__threadfence_block()`.
  * Per-part atomic item counters as they are.
* **Arithmetic.** Compile with `-fmad=false`, no `--use_fast_math`, and IEEE div/sqrt (`-prec-div=true
  -prec-sqrt=true`). That matches m6's "operation for operation" contract. Results are bitwise
  reproducible per configuration, not bitwise equal to Metal (terminal sums differ in the last bits,
  as Metal's do from the CPU's).
* **Completion.** CUDA events polled with `cudaEventQuery` (spin, then 20 µs sleeps) replace polling
  the `MTLSharedEvent`. One stream per part; launches use a persistent grid of
  `threadgroups × threads`. Tune that shape again per GPU.
* **Toolchain.**
  * `.cu` files must not include the Clang-only core headers. They see one narrow POD header (tree
    tables, offsets, launch parameters).
  * nvcc then works with clang or gcc as its host compiler.
  * CMake: `GPUSOLVER_ENABLE_CUDA` with `enable_language(CUDA)`; architectures `80;86;89;90`
    (+ `120` for Blackwell) as `CMAKE_CUDA_ARCHITECTURES`.
* **`gpu_limits`.** `gpu_max_buffer_bytes` becomes a device-neutral `gpu_memory_budget`, which also
  drives `spot::estimate` (C2) for `gpu_fraction`.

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
  works as nvcc's host compiler.
* **VRAM.** 12 GiB bounds the resident shards. S3 fits entirely. S4's river storage does not, so
  `gpu_fraction` is capped by VRAM there, which exercises §5.2's capacity rule.
* **A homogeneous CPU** tests the P/E fallback (all cores = P).
* **Windows.** The box dual-boots Windows (user, 2026-12-05), which covers P5 and the GUI's Windows
  checks. Rebooting it takes down the Linux side, including the user's other jobs. Schedule each switch
  with the user.
* **Zen 5's full-width AVX-512** makes the x86 SIMD path ("later" in §8) worth measuring. Today's
  4-wide vectors use a quarter of a 512-bit register.
* **The GPU also runs the user's other jobs.** At the time of checking, one of them held 7.1 GiB of
  VRAM, the GPU was 62% busy and the load average was 1.5.
  * Until that changes, only about 5 GiB of VRAM is free and GPU timings are not clean.
  * Building and correctness tests can run at any time. GPU benchmarks wait until the user says the
    GPU is free (decided 2026-12-05).
  * Our work goes in its own directory (e.g. `~/gpusolver`) and leaves the other jobs alone.

## 6. CLI

`bench/solve` is the benchmark driver, with ad-hoc flags. The user-facing tool is `isolver` (name decided
2026-12-05; `tools/isolver`, CMake target `isolver`, built with `GPUSOLVER_BUILD_API` on every platform;
the Windows build is checked in P5, §8). It uses only the `gs::api` facade (C1), the same path as the GUI: `include/gpusolver/api/*.hpp`, plus the vendored
JSON library for its own reports. The `isolver_includes` test rejects any other include.

Final command set (P2, 2026-12-05):

```
isolver solve SPOT -o OUT.isol [--backend hybrid|cpu] [--target PCT] [--max-iters N] [--max-seconds S]
              [--threads N] [--perf background|balanced|max] [--no-isomorphism] [--save standard] [-q | -v]
isolver check SPOT [--json] [--backend hybrid|cpu] [--no-isomorphism]
isolver info  FILE.isol [--json] [--open]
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
  * Where the build has no GPU backend (Linux until P4) or the GPU cannot be used, the engine falls back
    to `cpu`. It logs the reason, and isolver adds a note on stderr naming the backend it uses. On a
    river-rooted spot `hybrid` runs CPU-only (an `estimate` warning, printed before the build).
  * `ref` is rejected with a usage error. The f64 reference solver is a correctness oracle, not an engine
    backend; `bench/solve --backend ref` still runs it.
* **Save modes.** `--save` takes `standard`, `full`, `no-rivers`, `no-turns`, but only `standard` exists in
  v0.1 (C9). An unavailable mode fails right after the build, from `Solution::capabilities().save_modes`,
  not after the solve.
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
  `fits_ram`, and with `--open` the root (actor, actions with frequencies, seat EVs). stdout carries only
  these reports and the `pio` text.
* **info --open** loads the file the way the GUI does (`solution_open`: tree fingerprint, hands, boards,
  strategies; full arena) and shows the root strategy and EVs. Without it, `info` reads the header only
  (`probe_solution`).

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

* CMake presets (`CMakePresets.json`): `macos`, `linux-clang`; `linux-clang-cuda` comes with P4. Build
  trees go to `build/<preset>`.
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
  `isolver` end-to-end tests (§6.1), so every runner exercises the CLI. macOS needs
  Xcode 26 (Xcode 16's libc++ has no floating-point `std::from_chars`), so the matrix has no macOS 15.
* CUDA tests need the box as a self-hosted runner (§5.6), added with P4. The repository is public, so
  that runner must never take fork-PR jobs: restrict it to pushes, or a manually dispatched workflow.

## 8. Phases

| Phase | Content | Size | Exit criterion |
|---|---|---|---|
| P1 | CMake gating, Clang policy, platform layer, gpu_limits stub, drop Accelerate | one package | Linux arm64 container: all non-Metal tests pass; macOS unchanged (225/225) |
| P1b | Platform traits: cache line, OS page, arena alignment from the backend (§11.1) | small | macOS bitwise unchanged; Linux 201/201 without the P1 trim path |
| P2 | Linux x86-64; `.pfsref` regenerated on Linux; the `isolver` CLI; CI matrix. **Done 2026-12-05**: the references are identical to macOS, so one set serves both (§10); CLI §6.1: a Linux solve opens through `solution_open` on the Mac and the reverse; CI §7 | one package | pfs checks pass on x86-64; a CLI solve on Linux opens in iSolver |
| P2b | SIMD lane width as a template parameter of the CPU kernels (§11.2) | one package + benchmarks on the Linux box | each width deterministic; AVX-512 gain measured on Zen 5 |
| P3 | `HybridSolver<Device>` split into orchestration + the `GpuDevice` concept; Metal behind it | one package, strict review | Metal hybrid bitwise unchanged; ms/iter within noise |
| P4 | `CudaDevice` with resident shards; CUDA kernels; tuning | one or two packages; needs NVIDIA hardware | CUDA hybrid passes the hybrid test suite (determinism, pfs convergence, rake); timings vs cpu on that box |
| P5 | **Deprioritized (2026-12-06); after P4 and the first Slint waves.** Windows: `platform_win.cpp` (VirtualAlloc, GlobalMemoryStatusEx, thread priority / naming / topology, `_aligned_malloc` for the pool scratch, `FlushFileBuffers` + `MoveFileExW` saves, UTF-8 paths), clang-cl build, `isolver` (UTF-8 `argv` and paths through `wmain` or a UTF-8 code-page manifest; Ctrl-C through the CRT's SIGINT; Windows versions of the POSIX `sh` tests `isolver_sigint` and `isolver_rescue`), CUDA with MSVC host; CI on GitHub's Windows runners | one package | Windows (the box's dual boot): tests green; CUDA hybrid green on the RTX 5070 |
| later | unified-memory CUDA mode (Grace/GB10); GPU best response | – | – |

Ordering with the GUI work (decided 2026-12-05): **P1–P4 come before Waves 2–3.** E5 (packaging and
wiring the engine into the facade) then starts from the split `GPUSOLVER_BUILD_API` and the refactored
`HybridSolver`, so it no longer conflicts with P1. P2 already registered the engine in the facade, because
`isolver` needed it (§6.1). E5's checklist gains one item: the facade's `hybrid`
backend must report which GPU device it uses (Metal or CUDA).

## 9. Open decisions

1. ~~Platforms~~: macOS, Linux and Windows (Windows re-added 2026-12-05 with the Slint GUI, then deprioritized 2026-12-06: GUI support there is still wanted eventually). Windows tests run on the Linux box's Windows install (dual boot, §5.6).
2. ~~Which NVIDIA hardware~~: the Linux box (§5.6). GPU benchmarks wait for the user's go-ahead.
3. ~~Order~~: P1–P4 before Waves 2–3 (2026-12-05).
4. ~~CLI name~~: `isolver` (2026-12-05). ~~Command set~~: final with P2 (§6).

## 10. P1 results (2026-12-05)

**Done:**

* CMake: macOS or Linux, Clang required, OBJCXX / Metal / Accelerate on macOS only, `-march=native` on
  x86-64. Accelerate is now linked only by the two AMX benchmarks. The xcframework, `gqos` and
  `thread_bench` are macOS-only.
* Platform layer:
  * `include/gpusolver/platform.hpp` (memory, machine model, monotonic clock, `cpu_pause`).
  * `src/platform/platform_{apple,linux}.cpp`, which also implement thread QoS, topology, naming and
    `current_thread_qos()` (new, for the tests).
  * The Linux QoS mapping is SCHED_OTHER / SCHED_BATCH (thread_pool.hpp). The topology respects the
    affinity mask, and memory respects the cgroup v2 limit.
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

* **Today.** `solver_cpu.cpp` and `terminal_eval.cpp` use a 4-wide `ext_vector_type(4)`. That is
  NEON's 128 bits, but only a quarter of an AVX-512 register on Zen 5.
* **The change.** Template the kernels on the width W (4 / 8 / 16 floats). Today's helpers
  (`ld4`, `st4`, `sel`, `pos`, the 4×4 transposes) become width-generic.
* **Width choice.**
  * At compile time from the target (`kSimdBytes`) when `GPUSOLVER_NATIVE` is on.
  * In portable x86-64 builds, at run time by CPUID, dispatching among instantiations compiled with
    target attributes.
* **Numerics.** A different W changes the summation order inside the terminal scans. Results are
  deterministic per W and differ in the last bits between widths, as the GPU's do from the CPU's.
  * The f64 `RefSolver` and the pfs-rounding terminals (check 3) are unaffected.
  * The f32 pfs checks keep their convergence tolerances.
  * Tests run every width the build machine supports.
* **Acceptance.** A measured gain on the Linux box's Zen 5 (CPU-only runs, interleaved A/B);
  otherwise W stays 4 there.

### 11.3 GPU backend: `HybridSolver<Device>` (P3)

* **Mechanism.** A C++20 concept `GpuDevice` (§5.4) and the orchestration as a class template.
* **Why a template.** Speed is the same either way: a few device calls per part per traversal. The
  template's gains are a compile-time check of the interface and a single concrete type per build.
* **Constraint.** The template lives in clang-compiled code. CUDA `.cu` files implement
  `CudaDevice`'s kernels behind a plain POD header (§5.5), so nvcc never sees the template.
* **What stays dynamic.** `Solver` stays a virtual base, because ref / cpu / hybrid are chosen at
  run time by the CLI and the GUI.

### 11.4 P1b results (2026-12-05)

* **`PlatformTraits`** (`platform.hpp`): `kCacheLine` (128 on Apple Silicon, 64 elsewhere),
  `kMinOsPage` (16 KiB / 4 KiB), `kSimdBytes` (16 / 32 / 64 from the target's vector extensions, for
  P2b), and `kVectorAlign` (64).
* **Arena.** `kArenaPageSize` = max(`kMinOsPage`, `kGpuArenaAlignment`), where `kGpuArenaAlignment` is
  16 KiB with Metal and 0 otherwise; P3 moves it into the `GpuDevice` concept. That gives 16 KiB on macOS
  and 4 KiB on Linux, so the P1 trim path is gone.
* **Alignment literals.** The two `alignas(64)` are vector-load alignment, not false-sharing padding, so
  they use `kVectorAlign` rather than the cache line.
* **Checks.**
  * macOS: the disassembly of every `gpusolver_core` object is identical to main's; 225/225.
  * Linux arm64 and x86-64: 201/201.
