# gpusolver

[![CI](https://github.com/instigatorofawe/gpusolver/actions/workflows/ci.yml/badge.svg)](https://github.com/instigatorofawe/gpusolver/actions/workflows/ci.yml)

A heads-up no-limit hold'em **postflop solver** for Apple Silicon and for Linux with NVIDIA GPUs, with a
PioSolver-style desktop GUI (iSolver). It started as a measurement: can the GPU beat a well-optimized
multithreaded CPU implementation in **wall-clock time to a target exploitability**?

* Algorithm: vector-form Discounted CFR over the public tree, without card abstraction; suit isomorphism; rake.
* Backends: `ref` (f64 correctness oracle), `cpu` (the optimized baseline, all cores), `hybrid` (the CPU plus a
  GPU that solves whole river subtrees for a share of the river boards: Metal on macOS, CUDA on Linux).
* Hand evaluation: [OMPEval](https://github.com/instigatorofawe/OMPEval), used to precompute river rank tables.

**Status (2026-12-06).**

* **Engine.** The proof of concept holds on an M4 Pro: `cpu` reaches 1 / 0.5 / 0.3% pot exploitability
  2.1–2.75× faster than postflop-solver (Desktop Postflop's engine) on the same spots, `hybrid` (Metal)
  2.45–3.4×, and `hybrid` is 1.07–1.36× faster than `cpu` ([docs/PLAN.md](docs/PLAN.md) §0).
* **Linux and CUDA.** The engine, the `isolver` CLI and the GUI build on Linux x86-64 and arm64. The CUDA
  hybrid backend (P4b) keeps the GPU's river boards resident in VRAM. On an RTX 5070 + Ryzen 7 9700X it runs
  S3 QsJh2d at 32.8 ms per iteration against `cpu`'s 154 ms (4.7×) and reaches 0.3% pot in 5.6 s against
  26.2 s, with best responses excluded as in the PoC. A best response copies back only the cumulative
  strategies now (S3: 158 ms per call instead of 271). Small trees that fit in the L3 cache are faster on
  `cpu`; the engine picks `cpu` for them when the options name no backend, but `isolver` and the GUI always
  name one ([docs/design/mp_p4b_tuning.md](docs/design/mp_p4b_tuning.md),
  [docs/design/eng_followups.md](docs/design/eng_followups.md),
  [docs/design/multiplatform.md](docs/design/multiplatform.md)). Windows is deprioritized (P5).
* **GUI.** iSolver (Slint, C++) is at wave S2, integrated 2026-12-06: document windows, menus, settings,
  the tree-building tab (spot editor, range editor, live estimate), card navigation with history, the Save
  Solution sheet and browse mode for opened solutions, and the browser views (VIEW column, NODE panel,
  combo detail, cell menu). S3 (I1: end-to-end gates on each platform, packaging) is next
  ([docs/design/gui.md](docs/design/gui.md) R3.4).

## Requirements

* macOS on Apple Silicon (developed on an M4 Pro, macOS 26): Xcode 26 or later (Apple Clang 17; Xcode 16's libc++ lacks floating-point
  `std::from_chars`), CMake ≥ 3.24
* or Linux (x86-64 or arm64): Clang ≥ 17 (GCC is not supported), CMake ≥ 3.24. For the CUDA hybrid backend
  also the CUDA toolkit ≥ 12.8 (nvcc; sm_120 needs it). See [docs/design/multiplatform.md](docs/design/multiplatform.md).
* Recommended: the offline Metal toolchain, `xcodebuild -downloadComponent MetalToolchain`. Without it, the
  shaders are embedded as source and compiled at runtime. Re-run CMake after installing it.
* Network access on first configure: CMake `FetchContent` pulls OMPEval, zstd and (unless an Eigen >= 5 is
  installed) Eigen at pinned versions, and Slint for the GUI. To build offline, point CMake at local copies,
  e.g. `-DFETCHCONTENT_SOURCE_DIR_OMPEVAL=/path/to/OMPEval`.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure    # or: ./build/tests/gpusolver_tests [name-filter]
./build/bench/hw_probe                          # bandwidth, dispatch overhead, GEMM vs sweep showdown
```

`bench/solve` is the benchmark driver (its options are listed at the top of `bench/solve.cpp`). Its RESULT
line carries `peak_rss_bytes`, which is correct on Linux since S2 (it was 1024× too small there). `--bits`
also prints every check's exploitability and the root values as hex floats and a hash of the arena, to
compare two builds bitwise.

On Linux, select Clang:

```sh
cmake -S . -B build -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Or with the presets in `CMakePresets.json` (`macos`, `linux-clang`, `linux-clang-cuda`; build tree
`build/<preset>`):

```sh
cmake --preset macos            # or linux-clang, linux-clang-cuda; add -G Ninja if you have it
cmake --build --preset macos
ctest --preset macos
```

`linux-clang-cuda` is `linux-clang` with `GPUSOLVER_ENABLE_CUDA=ON` (all five CUDA architectures; add
`-DCMAKE_CUDA_ARCHITECTURES=120` for a faster local build). Without a GPU or driver, `gpusolver_cuda_tests`
reports itself skipped and the hybrid backend falls back to `cpu`. The S2 postflop-solver reference is not in
the repository; tests that want it read `GPUSOLVER_PFS_REF_DIR` (without it they pass with a note).

CI (`.github/workflows/ci.yml`) runs on every push except docs-only ones:

| Job | Runners | What |
|---|---|---|
| `build-test` | macOS 26 arm64 (Metal), Ubuntu 24.04 x86-64 and arm64 (clang 18) | the presets, ctest, the schema validator, and a check that the C7 fixtures (`tests/fixtures/api`) reproduce |
| `cuda-compile` | Ubuntu 24.04 x86-64, CUDA 13.0 compiler and headers, no GPU | `linux-clang-cuda`: builds every CUDA architecture and runs ctest (CUDA tests skip without a device) |
| `gui` | macOS 26 arm64, Ubuntu 24.04 x86-64 | builds the GUI (`GPUSOLVER_BUILD_GUI=ON`), runs `ctest -R "gpusolver_app\|isolver"` (app core, shell, components, CLI); on Linux also the smoke run, the gallery and the feature gate under Xvfb (the gate's own limit is 300 s, CI's `timeout` 420 s) |

There is no GPU runner: the CUDA tests run by hand on the Linux box (decided 2026-12-06,
multiplatform.md §7).

CMake options:

| Option | Default | Meaning |
|---|---|---|
| `GPUSOLVER_ENABLE_METAL` | ON on macOS (macOS only) | Metal backend and shader embedding |
| `GPUSOLVER_ENABLE_ACCELERATE` | ON on macOS (macOS only) | Accelerate BLAS in the AMX benchmarks (`hw_probe`, `terminal_bench`) |
| `GPUSOLVER_BUILD_TESTS` | ON | Unit tests |
| `GPUSOLVER_BUILD_BENCH` | ON | Benchmarks and `hw_probe` |
| `GPUSOLVER_NATIVE` | ON | `-mcpu=native` (arm64) / `-march=native` (x86-64) |
| `GPUSOLVER_METAL_STD` | `metal3.2` | MSL standard for offline shader compilation |
| `GPUSOLVER_SIMD_WIDTH` | `0` | CPU kernel vector width in floats: 0 = automatic from the target (4 on NEON / SSE2, 8 on AVX2 / AVX-512), or 4, 8, 16. Every width gives bitwise identical results; see docs/design/mp_p2b.md |
| `GPUSOLVER_BUILD_API` | ON | `gs::api` facade, session layer, `isolver`, and the GUI's app core (`src/app`) |
| `GPUSOLVER_ENABLE_CUDA` | OFF (Linux only) | The CUDA hybrid backend: kernels (`gpusolver_cuda`), `CudaDevice` (`gpusolver_cuda_hybrid`) and `tests/cuda`; needs nvcc from CUDA >= 12.8. See docs/design/mp_p4a.md, mp_p4b.md, mp_p4b_tuning.md |
| `GPUSOLVER_BUILD_GUI` | OFF | The Slint GUI, `isolver_gui` (`iSolver.app` on macOS, `isolver-gui` on Linux). Fetches Slint and needs a Rust toolchain; needs `GPUSOLVER_BUILD_API` |

## Command line

`isolver` (built with the library, `build/<preset>/isolver`) solves a spot and saves a `.isol` solution that the
GUI opens. It drives the same `gs::api` facade as the GUI. Spots are gs.spot/1 JSON (`schemas/`) or `.ispot`
documents.

```sh
isolver check spot.json                     # validate; tree size and memory estimate (--json for scripts)
isolver solve spot.json -o out.isol         # hybrid backend (cpu without a GPU), 0.3% pot target, all cores
isolver solve spot.json -o out.isol --backend cpu --target 0.5 --max-iters 1000 --threads 8
isolver info out.isol                       # spot, settings, exploitability, EVs (--open: root strategy)
isolver pio import config.txt -o spot.json  # PioSOLVER tree configuration text -> gs.spot/1
isolver pio export spot.json -o config.txt  # and back
```

Progress goes to stderr. Ctrl-C stops at the next batch and still saves. Exit codes: 0 ok, 1 error, 2 usage
error. `isolver <command> --help` lists the options; docs/design/multiplatform.md §6 has the details.

## GUI

iSolver is written in Slint (C++ API) on top of a toolkit-free app core (`src/app`). Waves S1 and S2 are
done:

* S1: one window per document (a spot `.ispot` / gs.spot/1 `.json`, or a solution `.isol` in browse mode),
  the full menu bar from one command catalog (later items disabled, never hidden), Build / Go / Stop with the
  live grid, saving and reopening solutions, a close guard for unsaved solves, Settings, Keyboard Shortcuts,
  About (with the Slint attribution), file dialogs, window and session restore, and the browser components.
* S2: the tree-building tab (ranges with live parsing and a range editor sheet, the Ranges folder, board
  picker, bet sizes in Pio or engine syntax, options, templates, config copy / paste, the live tree and
  memory estimate with the backend and GPU share, Build / Go / Stop); navigation (history, node field,
  card picker, vertical browsing, number keys); the Save Solution sheet and the browse-mode window; and the
  browser views (view modes, grid player, units, NODE values with Refresh, action summary filter, combo
  detail, cell context menu, Show Folded Hands, the Log dock).

It needs Rust (rustc >= 1.95 for Slint 1.19; Slint is fetched at a pinned tag) and, on Linux, fontconfig and
xkbcommon headers. The first build compiles Slint (about 2 minutes on an M-series Mac).

```sh
cmake --preset macos -B build/gui -G Ninja -DGPUSOLVER_BUILD_GUI=ON
cmake --build build/gui
ctest --test-dir build/gui -R "gpusolver_app|isolver"
build/gui/iSolver.app/Contents/MacOS/iSolver      # Linux: build/gui/isolver-gui
```

`isolver-gui --help` lists the options. `--smoke` and `--engine hu_postflop_stub --gate DIR` are the
self-checks CI runs; both use their own settings and library folders. The gate quits after 300 s unless
`--auto-quit` says otherwise (it takes about 45 s on an M4 Pro). `--e2e DIR` runs the end-to-end scenario with
the real engine on a small flop (estimate, Build, Go, browsing, an isomorphic card, the value views, save and
reopen; about 11 s on the M4 Pro); it writes screenshots and `e2e_result.json` to DIR and is not in CI.
`isolver-components --test` runs the component input tests headless. Design:
[docs/design/gui.md](docs/design/gui.md); contracts:
[docs/design/gui_contracts.md](docs/design/gui_contracts.md); results: gui_s0.md, gui_s1_core.md,
gui_s1_shell.md, gui_s1_components.md, gui_s1_integration.md, gui_s2_u3.md, gui_s2_u4a.md, gui_s2_u4b.md,
gui_s2_integration.md (all in `docs/design/`).

## How the Metal shaders are built

`cmake/GpusolverMetal.cmake` compiles `src/metal/shaders/*.metal` into a `.metallib` and embeds it in the
binary with `.incbin`. Executables are self-contained and run from any directory. `gs::metal::Context`
(`src/metal/context.h`) loads the embedded library, caches compute pipelines by kernel name, and allocates
`MTLStorageModeShared` buffers. Those buffers sit in unified memory, so the CPU and GPU work on the same
arrays with no copies.

## Layout

```
include/gpusolver/      public headers; api/ is the gs::api facade (C1) the CLI and the GUI use
src/core/               platform-neutral C++ (cards, ranges, tree, CPU solvers)
src/platform/           per-OS services (memory, thread QoS, topology): platform_{apple,linux}.cpp
src/hybrid/             portable hybrid orchestration HybridSolver<Device> and the GpuDevice concept
src/metal/              Metal host code (Objective-C++), MetalDevice, and shaders/
src/cuda/               CUDA kernels, their launch API and CudaDevice (GPUSOLVER_ENABLE_CUDA)
src/api/, src/session/  the facade and the HU engine behind it (HuBackend, jobs, queries)
src/spot/, src/nav/     spot schema (gs.spot/1), estimates; node navigation
src/gsol/               .isol solution files (gs.sol/1)
src/app/                GUI app core (C3'): toolkit-free models over gs::api
apps/isolver/           Slint GUI (GPUSOLVER_BUILD_GUI): shell, ui/*.slint, components, gate
schemas/                JSON schemas and example spots (the GUI's templates)
cmake/                  build helpers
tests/                  unit tests (tests/app: app core, tests/cuda: CUDA, tests/cli: isolver)
bench/                  hardware probe and benchmarks (bench/solve: the benchmark driver)
tools/                  isolver CLI, pfs baseline and references, PoC driver, schema and fixture tools
docs/                   plan and design notes
```

## License

gpusolver is licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE.md): you may use, copy,
modify and share it for any noncommercial purpose (personal study, research, hobby projects, teaching,
noncommercial organizations). Commercial use is not permitted. Copies must keep the license and the
`Required Notice:` line at the top of [LICENSE.md](LICENSE.md).

Third-party components keep their own licenses:

| Component | How it is used | License |
|---|---|---|
| [OMPEval](https://github.com/instigatorofawe/OMPEval) (fork), with libdivide | fetched at configure time; hand evaluation | ISC; libdivide: zlib |
| [Eigen](https://eigen.tuxfamily.org) | fetched at configure time | MPL-2.0 |
| [zstd](https://github.com/facebook/zstd) | fetched at configure time; `.isol` compression | BSD-3-Clause |
| [nlohmann/json](https://github.com/nlohmann/json) | vendored in `third_party/json` | MIT |
| [Slint](https://slint.dev) | fetched when `GPUSOLVER_BUILD_GUI=ON`, linked statically into the GUI | Slint Royalty-free Desktop, Mobile, and Web Applications License 2.0 (requires the "About Slint" attribution, shown in the About box) |
| CUDA runtime (`cudart`) | from the installed CUDA toolkit when `GPUSOLVER_ENABLE_CUDA=ON`; linked, not included here | NVIDIA CUDA Toolkit EULA |

Slint is built from source with cargo, so the GUI binary also contains the Rust crates Slint depends on, under
their own licenses. They have not been audited one by one yet; a binary release needs that list. The platform
frameworks (Metal, Accelerate, AppKit; fontconfig on Linux) are system libraries.

[postflop-solver](https://github.com/b-inary/postflop-solver) (AGPL-3.0) is used only as an external
benchmark and reference: `tools/pfs_baseline` clones and builds it outside this repository, and none of its
code is included here.
