# gpusolver

[![CI](https://github.com/instigatorofawe/gpusolver/actions/workflows/ci.yml/badge.svg)](https://github.com/instigatorofawe/gpusolver/actions/workflows/ci.yml)

A heads-up no-limit hold'em **postflop solver** for Apple Silicon. Its purpose is to measure whether the GPU
(Metal, MPS) and the CPU matrix units (Accelerate, AMX/SME) can beat a well-optimized multithreaded CPU
implementation in **wall-clock time to a target exploitability**.

* Algorithm: vector-form Discounted CFR over the public tree, without card abstraction.
* Backends (planned): `cpu_ref` (correctness oracle), `cpu` (optimized baseline), `accel`, `metal`, `hybrid`.
* Hand evaluation: [OMPEval](https://github.com/instigatorofawe/OMPEval), used to precompute river rank tables.

**Status:** early. The build system, Metal shader pipeline, test harness, and hardware probe are in place.
The solver itself hasn't been written yet. See [docs/PLAN.md](docs/PLAN.md) for the background research,
measured hardware numbers, design, and milestones.

## Requirements

* macOS on Apple Silicon (developed on an M4 Pro, macOS 26): Xcode 26 or later (Apple Clang 17; Xcode 16's libc++ lacks floating-point
  `std::from_chars`), CMake ≥ 3.24
* or Linux (x86-64 or arm64; CPU solvers only): Clang ≥ 17 (GCC is not supported), CMake ≥ 3.24.
  See [docs/design/multiplatform.md](docs/design/multiplatform.md).
* Recommended: the offline Metal toolchain, `xcodebuild -downloadComponent MetalToolchain`. Without it, the
  shaders are embedded as source and compiled at runtime. Re-run CMake after installing it.
* Network access on first configure (CMake `FetchContent` pulls OMPEval at a pinned commit). To build offline,
  point CMake at a local checkout with `-DFETCHCONTENT_SOURCE_DIR_OMPEVAL=/path/to/OMPEval`.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure    # or: ./build/tests/gpusolver_tests [name-filter]
./build/bench/hw_probe                          # bandwidth, dispatch overhead, GEMM vs sweep showdown
```

On Linux, select Clang:

```sh
cmake -S . -B build -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Or with the presets in `CMakePresets.json` (`macos`, `linux-clang`; build tree `build/<preset>`):

```sh
cmake --preset macos            # or linux-clang; add -G Ninja if you have it
cmake --build --preset macos
ctest --preset macos
```

CI (`.github/workflows/ci.yml`) runs the presets on every push: macOS arm64 (Metal) and Ubuntu 24.04
x86-64 / arm64 (clang 18). It runs ctest, the schema validator, and checks that the C7 fixtures
(`tests/fixtures/api`) reproduce. A separate `gui` job builds the Slint GUI on macOS and Ubuntu x86-64 and
runs the app-core tests (on Linux also the feature gate under Xvfb).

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
| `GPUSOLVER_ENABLE_CUDA` | OFF (Linux only) | CUDA kernels of the hybrid backend (`gpusolver_cuda`, `tests/cuda`); needs nvcc from CUDA >= 12.8. Standalone so far: the hybrid solver does not use them yet (P4b). See docs/design/mp_p4a.md |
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

## GUI (prototype)

The Slint GUI is at wave S0: a prototype Spot window that solves a spot and shows the strategy grid live.
It needs Rust (rustc >= 1.95 for Slint 1.19; Slint is fetched at a pinned tag) and, on Linux, fontconfig and
xkbcommon headers. The first build compiles Slint (about 2 minutes on an M-series Mac).

```sh
cmake --preset macos -B build/gui -G Ninja -DGPUSOLVER_BUILD_GUI=ON
cmake --build build/gui --target isolver_gui
build/gui/iSolver.app/Contents/MacOS/iSolver      # Linux: build/gui/isolver-gui
```

`isolver-gui --help` lists the options. Build details, measurements and the Slint feature gate are in
[docs/design/gui_s0.md](docs/design/gui_s0.md); the app-core and component contracts in
[docs/design/gui_contracts.md](docs/design/gui_contracts.md).

## How the Metal shaders are built

`cmake/GpusolverMetal.cmake` compiles `src/metal/shaders/*.metal` into a `.metallib` and embeds it in the
binary with `.incbin`. Executables are self-contained and run from any directory. `gs::metal::Context`
(`src/metal/context.h`) loads the embedded library, caches compute pipelines by kernel name, and allocates
`MTLStorageModeShared` buffers. Those buffers sit in unified memory, so the CPU and GPU work on the same
arrays with no copies.

## Layout

```
include/gpusolver/   public headers
src/core/            platform-neutral C++ (cards, ranges, tree, CPU solvers)
src/hybrid/          portable hybrid orchestration HybridSolver<Device> and the GpuDevice concept
src/metal/           Metal host code (Objective-C++), MetalDevice, and shaders/
src/cuda/            CUDA kernels and their launch API (GPUSOLVER_ENABLE_CUDA)
src/app/             GUI app core: toolkit-free models over gs::api
apps/isolver/        Slint GUI (GPUSOLVER_BUILD_GUI)
cmake/               build helpers
tests/               unit tests
bench/               hardware probe and benchmarks
tools/isolver/       the isolver command-line solver
docs/                design and plan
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
| [Slint](https://slint.dev) | fetched when `GPUSOLVER_BUILD_GUI=ON` | Slint Royalty-free Desktop, Mobile, and Web Applications License 2.0 (requires the "About Slint" attribution, shown in the About box) |

[postflop-solver](https://github.com/b-inary/postflop-solver) (AGPL-3.0) is used only as an external
benchmark and reference: `tools/pfs_baseline` clones and builds it outside this repository, and none of its
code is included here.
