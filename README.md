# gpusolver

[![CI](https://github.com/instigatorofawe/gpusolver/actions/workflows/ci.yml/badge.svg)](https://github.com/instigatorofawe/gpusolver/actions/workflows/ci.yml)

A heads-up no-limit hold'em **postflop solver** for Apple Silicon and for Linux with NVIDIA GPUs, with a
PioSolver-style desktop GUI (iSolver). It started as a measurement: can the GPU beat a well-optimized
multithreaded CPU implementation in **wall-clock time to a target exploitability**?

* Algorithm: vector-form Discounted CFR over the public tree, without card abstraction; suit isomorphism; rake.
* Backends: `ref` (f64 correctness oracle), `cpu` (the optimized baseline, all cores), `hybrid` (the CPU plus a
  GPU that solves whole river subtrees for a share of the river boards: Metal on macOS, CUDA on Linux).
* Hand evaluation: [OMPEval](https://github.com/instigatorofawe/OMPEval), used to precompute river rank tables.

**Status (2026-12-07).**

* **Engine.** The proof of concept holds on an M4 Pro: `cpu` reaches 1 / 0.5 / 0.3% pot exploitability
  2.1–2.75× faster than postflop-solver (Desktop Postflop's engine) on the same spots, `hybrid` (Metal)
  2.45–3.4×, and `hybrid` is 1.07–1.36× faster than `cpu` ([docs/PLAN.md](docs/PLAN.md) §0). **The v0.2 engine
  is complete** (engine and `gs::api`; the GUI windows for the new features are the v0.2 UI packages):
  * wave A ([docs/design/v02_wave_a.md](docs/design/v02_wave_a.md)): hand categories (E6), runout reports, tree
    outlines and line frequency (E9), Full saves with continuing, optional sections, browse-only open and the
    SQLite library `Store` (E7b);
  * wave B ([docs/design/v02_wave_b.md](docs/design/v02_wave_b.md)): Full saves continue on `cpu` or `hybrid`
    (bitwise on the same backend and board split), Save As of an opened solution (`Solution::save`), typed
    build errors, queries answered before the exploitability check (E7c); tree edits in the spot
    (`tree.edits`: add a size, remove an action, replace sizes, raise cap) and `describe_tree` (E8); "real"
    (card-removal weighted) frequency, EQR and automatic value refresh while solving (E2b);
  * node locking on every backend (E10, [docs/design/v02_e10_integration.md](docs/design/v02_e10_integration.md)):
    gs.locks/1 documents with combo masks and all-runout locks, Pio-2.0-style slider redistribution, lock-aware
    best responses with per-seat gains and a per-seat stop target, isomorphism conflicts with a rebuild offer,
    locks saved in `.isol` and restored on continue (capability `node_locking`); setting a strategy without
    locking it and exact lock symmetry under isomorphism (E10b), and bet-size provenance for the tree editor
    (E8b) ([docs/design/v02_e8b_e10b.md](docs/design/v02_e8b_e10b.md)).

  The Waugh-style multi-round canonicalizer, 1,755-flop weights, board textures and `spot_key` v2 are
  implemented (E14, [docs/design/e14_canon.md](docs/design/e14_canon.md)).
* **Linux and CUDA.** The engine, the `isolver` CLI and the GUI build on Linux x86-64 and arm64. The CUDA
  hybrid backend (P4b) keeps the GPU's river boards resident in VRAM, and CUDA best responses and evaluations
  run on those resident shards without copying back to the host ([docs/design/eng_gpu_br.md](docs/design/eng_gpu_br.md)).
  On an RTX 5070 + Ryzen 7 9700X (16 threads):
  * S3 QsJh2d `hybrid` runs at 32.85–33.0 ms per iteration against `cpu`'s 153.8–154.3 ms (4.7×), with a best
    response at ~21.5 ms per call (down from 138–164 ms before GPU best response; `cpu` is 43 ms). With the
    predicted check schedule, S3 `hybrid` reaches 0.3% pot in **6.40 s** wall time including checks (17.34 s
    before GPU best response; `cpu` 27.85–27.91 s: **4.35–4.36×** `cpu` with checks); S4 QsJh2h reaches 0.3%
    pot with checks in **51.6 s** (down from 120.4 s; best response 89 ms vs 569 ms).
  * Same-machine comparison against postflop-solver ([docs/design/pfs_box.md](docs/design/pfs_box.md), 16
    threads, faster of pfs fp32 and 16-bit compressed per cell): CUDA `hybrid` beats pfs by **4.1–5.3×** in
    solve time and **4.6–6.7×** including checks (S3 QsJh2d to 0.3% pot: 5.58 vs 25.96 s solve, 6.40 vs 37.34 s
    with checks; S4 QsJh2h: 46.5 vs 245.7 s solve, 51.6 vs 342.9 s with checks). On that x86 box our `cpu` path
    only ties pfs (153.8 vs 151.8 ms/it on S3 QsJh2d; 0.98–1.01× on S3, 0.85–1.16× on S4) while beating it
    2.1–2.75× on the M4 Pro. The reason is measured: on the box the `cpu` path is bound by DRAM bandwidth
    (about 48 GB/s; the M4 Pro has 237 GB/s), not by flags, kernels or threading
    ([docs/design/eng_cpu_x86.md](docs/design/eng_cpu_x86.md)). An opt-in 16-bit storage option for `cpu`, the
    lever there, follows after v0.2; f32 stays the default.
  * Small trees that fit in the L3 cache are faster on `cpu`; the engine picks `cpu` for them when the options
    name no backend, but `isolver` and the GUI always name one ([docs/design/mp_p4b_tuning.md](docs/design/mp_p4b_tuning.md),
    [docs/design/eng_followups.md](docs/design/eng_followups.md),
    [docs/design/multiplatform.md](docs/design/multiplatform.md)). Windows is deprioritized (P5).
* **GUI.** iSolver (Slint, C++) has completed waves S0–S2 and **S3a** ([docs/design/gui_s3a.md](docs/design/gui_s3a.md)):
  document windows, menus, settings, the tree-building tab (spot editor, range editor, live estimate), card
  navigation with history, the Save Solution sheet and browse mode, browser views (VIEW column, NODE panel,
  combo detail, cell menu), error paths (no GPU, OOM preflight and runtime recovery, invalid spots, corrupt
  `.isol`), the About box with full verbatim third-party notices, and portable macOS/Linux packaging in CI.
  **S3b / S3c** are measured on macOS ([docs/design/gui_s3b.md](docs/design/gui_s3b.md)): the GUI solves S3 and S4
  in the same iterations as `bench/solve` or within a few, with equal root EVs; since S3c it redraws only on change
  and keeps 0.98–1.02× of `bench/solve`'s throughput on S3; S4's ~40 ms frame p95 while solving is accepted (the
  Default profile keeps all cores). The Linux / CUDA half is open. **UX-2a** design tokens are merged
  ([docs/design/ux_tokens.md](docs/design/ux_tokens.md)): light and dark themes, a Warm action palette and a
  red–green heat scale sampled from public PioSolver screenshots, a type scale, and a token lint. Next are the
  **layout packages L1–L4** ([docs/design/ui_layout_plan.md](docs/design/ui_layout_plan.md)), which give the
  screens PioSolver's layouts for familiarity (Browser first, three-column Browser, the tree-building tab in
  Pio's order) and switch them to the tokens, then the v0.2 UI packages (Range Explorer, runouts, double grid,
  range editor, tree editor, node locking window, browser extras, library;
  [docs/design/gui.md](docs/design/gui.md) §6.3).
* **Roadmap.** Postflop GUI (L1–L4, then the v0.2 UI packages); after v0.2, the opt-in 16-bit `cpu` storage
  package. NLHE preflop MCCFR (`preflop_scope.md` M0–M5, [docs/design/preflop_scope.md](docs/design/preflop_scope.md);
  M0 waits for the decisions in its §9.1) → PLO starts after `preflop_scope.md` M0–M5 (user, 2026-12-06;
  [docs/design/plo_scope.md](docs/design/plo_scope.md) §8.4, §9.1).

## Requirements

* macOS on Apple Silicon (developed on an M4 Pro, macOS 26): Xcode 26 or later (Apple Clang 17; Xcode 16's libc++ lacks floating-point
  `std::from_chars`), CMake ≥ 3.24
* or Linux (x86-64 or arm64): Clang ≥ 17 (GCC is not supported), CMake ≥ 3.24. For the CUDA hybrid backend
  also the CUDA toolkit ≥ 12.8 (nvcc; sm_120 needs it). See [docs/design/multiplatform.md](docs/design/multiplatform.md).
* Recommended: the offline Metal toolchain, `xcodebuild -downloadComponent MetalToolchain`. Without it, the
  shaders are embedded as source and compiled at runtime (`GPUSOLVER_METAL_RUNTIME_SHADERS=ON` forces that
  path for testing). Re-run CMake after installing it.
* Network access on first configure: CMake `FetchContent` pulls OMPEval, zstd, SQLite (amalgamation) and
  (unless an Eigen >= 5 is installed) Eigen at pinned versions, and Slint for the GUI. To build offline, point
  CMake at local copies, e.g. `-DFETCHCONTENT_SOURCE_DIR_OMPEVAL=/path/to/OMPEval`.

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
| `gui` | macOS 26 arm64, Ubuntu 24.04 x86-64 | configures with the portable CPU baseline (`GPUSOLVER_NATIVE=OFF`, `GPUSOLVER_PORTABLE_ARCH=auto`), builds the GUI (`GPUSOLVER_BUILD_GUI=ON`), runs `ctest -R "gpusolver_app\|isolver"` (app core, shell, components, CLI); on Linux also runs the smoke run, gallery, feature gate (420 s timeout) and real-engine `--e2e` under Xvfb; generates Rust crate notices, builds and verifies the portable packages (macOS `.zip` `codesign` check; Linux `.tar.gz` `--smoke` with `ISOLVER_NO_SOURCE_FALLBACK=1`) and uploads them as artifacts |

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
| `GPUSOLVER_PORTABLE_ARCH` | `""` | Portable CPU baseline (requires `GPUSOLVER_NATIVE=OFF`): `auto` picks `-mcpu=apple-m1` (macOS arm64), `-march=x86-64-v3` (Linux x86-64), or `-march=armv8.2-a` (Linux arm64), or pass an explicit arch |
| `GPUSOLVER_METAL_STD` | `metal3.2` | MSL standard for offline shader compilation |
| `GPUSOLVER_METAL_RUNTIME_SHADERS` | OFF (macOS only) | Force embedding Metal shader source for runtime compilation (the fallback used when the offline Metal toolchain is missing) |
| `GPUSOLVER_SIMD_WIDTH` | `0` | CPU kernel vector width in floats: 0 = automatic from the target (4 on NEON / SSE2, 8 on AVX2 / AVX-512), or 4, 8, 16. Every width gives bitwise identical results; see docs/design/mp_p2b.md |
| `GPUSOLVER_BUILD_API` | ON | `gs::api` facade, session layer, `isolver`, and the GUI's app core (`src/app`) |
| `GPUSOLVER_ENABLE_CUDA` | OFF (Linux only) | The CUDA hybrid backend: kernels (`gpusolver_cuda`), `CudaDevice` (`gpusolver_cuda_hybrid`) and `tests/cuda`; needs nvcc from CUDA >= 12.8. See docs/design/mp_p4a.md, mp_p4b.md, mp_p4b_tuning.md |
| `GPUSOLVER_BUILD_GUI` | OFF | The Slint GUI, `isolver_gui` (`iSolver.app` on macOS, `isolver-gui` on Linux). Fetches Slint and needs a Rust toolchain; needs `GPUSOLVER_BUILD_API` |
| `GPUSOLVER_CODESIGN_IDENTITY` | `"-"` (macOS only) | Code-signing identity for `iSolver.app` and `bin/isolver`: `"-"` for ad-hoc signing (default), `""` to skip, or a `Developer ID Application: ...` identity |
| `GPUSOLVER_CODESIGN_HARDENED_RUNTIME` | OFF (macOS only) | Enable Hardened Runtime (`--options runtime`) during code signing; enabled automatically for non-ad-hoc identities |

## Command line

`isolver` (built with the library, `build/<preset>/isolver`) solves a spot and saves a `.isol` solution that the
GUI opens. It drives the same `gs::api` facade as the GUI. Spots are gs.spot/2 JSON (`schemas/`,
docs/design/spot_v2.md) or `.ispot` documents (gs.spotdoc/2). Spots and solutions made before MC0b (gs.spot/1,
gs.sol/1) no longer open: create the spot again and re-solve.

```sh
isolver check spot.json                     # validate; tree size and memory estimate (--json for scripts)
isolver solve spot.json -o out.isol         # hybrid backend (cpu without a GPU), 0.3% pot target, all cores
isolver solve spot.json -o out.isol --backend cpu --target 0.5 --max-iters 1000 --threads 8
isolver solve spot.json -o full.isol --save full          # Full save (includes regrets/cumulative state)
isolver solve --continue full.isol -o out.isol            # continue a Full save (same --backend options as a spot)
isolver info out.isol                       # spot, settings, exploitability, EVs, browse_bytes, resumable
isolver info out.isol --open --browse-only  # open without regret region (less accounted memory)
isolver pio import config.txt -o spot.json  # PioSOLVER tree configuration text -> gs.spot/2
isolver pio export spot.json -o config.txt  # and back
```

Progress goes to stderr. Ctrl-C stops at the next batch and still saves. Exit codes: 0 ok, 1 error, 2 usage
error. `isolver <command> --help` lists the options; docs/design/multiplatform.md §6 has the details.

## GUI

iSolver is written in Slint (C++ API) on top of a toolkit-free app core (`src/app`). Waves S1, S2 and S3a
are done, S3b / S3c are measured on macOS, and the UX-2a design tokens are in:

* S1: one window per document (a spot `.ispot` / gs.spot/2 `.json`, or a solution `.isol` in browse mode),
  the full menu bar from one command catalog (later items disabled, never hidden), Build / Go / Stop with the
  live grid, saving and reopening solutions, a close guard for unsaved solves, Settings, Keyboard Shortcuts,
  About (with the Slint attribution), file dialogs, window and session restore, and the browser components.
* S2: the tree-building tab (ranges with live parsing and a range editor sheet, the Ranges folder, board
  picker, bet sizes in Pio or engine syntax, options, templates, config copy / paste, the live tree and
  memory estimate with the backend and GPU share, Build / Go / Stop); navigation (history, node field,
  card picker, vertical browsing, number keys); the Save Solution sheet and the browse-mode window; and the
  browser views (view modes, grid player, units, NODE values with Refresh, action summary filter, combo
  detail, cell context menu, Show Folded Hands, the Log dock).
* S3a: error paths (no GPU / hybrid fallback, OOM preflight `> 70%` / `> 95%` with host-side byte accounting
  and runtime `std::bad_alloc` recovery, invalid ranges and spot fields, corrupt/unsupported `.isol`), the
  About dialog with full verbatim third-party notices, portable macOS and Linux packaging, CI package upload,
  and a bug report written for upstream (not filed yet) for Slint 1.19.1's `TimerList` use-after-free ([docs/design/slint_timer_bug.md](docs/design/slint_timer_bug.md)).
* S3b / S3c ([docs/design/gui_s3b.md](docs/design/gui_s3b.md)): measurement scenarios for the real engine
  (below) and their macOS results; the app redraws only when something changes (idle solving at the 10 Hz
  update rate) and passive live queries pause while the tree tab is shown.
* UX-2a ([docs/design/ux_tokens.md](docs/design/ux_tokens.md)): design tokens in `apps/isolver/ui/tokens/`
  (light and dark themes, Warm action palette with per-action label ink, red–green heat, type scale, one
  `ThemeSync` per window) and the ctest `isolver_token_lint` (`tools/isolver/lint_tokens.py`): raw colours and
  font sizes / weights outside the token files are errors (files present before UX-2a carry per-file baseline
  counts for these too, which may only go down and reach zero in L1–L4), raw layout `px` is ratcheted per
  file against `tools/isolver/token_lint_baseline.json`. Until the layout packages migrate the screens, the defaults keep
  today's look (Classic actions, standard heat, two-colour deck); Warm is selectable in Settings ▸ Appearance.

It needs Rust (rustc >= 1.95 for Slint 1.19; Slint is fetched at a pinned tag) and, on Linux, fontconfig and
xkbcommon headers. The first build compiles Slint (about 2 minutes on an M-series Mac).

```sh
cmake --preset macos -B build/gui -G Ninja -DGPUSOLVER_BUILD_GUI=ON
cmake --build build/gui
ctest --test-dir build/gui -R "gpusolver_app|isolver"
build/gui/iSolver.app/Contents/MacOS/iSolver      # Linux: build/gui/isolver-gui
```

`isolver-gui --help` lists the options. `--smoke`, `--engine hu_postflop_stub --gate DIR` and `--e2e DIR` are
the self-checks CI runs on Linux under Xvfb; each uses its own settings and library folders. The gate quits
after 300 s unless `--auto-quit` says otherwise (it takes about 45 s on an M4 Pro). `--e2e DIR` runs the
end-to-end scenario with the real engine on a small flop (estimate, Build, Go, browsing, an isomorphic card,
the value views, save and reopen; about 11 s on the M4 Pro) and writes screenshots and `e2e_result.json` to
DIR. `isolver-components --test` runs the component input tests headless.

Measurement scenarios (S3b; they need a display and real timing, so they are run by hand, not in CI):

* `--e2e DIR --e2e-spot FILE [--e2e-targets 1,0.5,0.3]`: the end-to-end scenario on a given spot (e.g.
  `schemas/examples/S4_QsJh2h.ispot`), solved to each target in turn, continuing the same solve; per target the
  iterations, exploitability, engine and wall time go to `e2e_result.json`.
* `--perf DIR [--perf-spot FILE] [--perf-window S]`: the responsiveness scenario (frame interval while solving,
  navigation latency while solving and stopped, bursts of ten ⌘↓, view switches, throughput); results with
  every sample in `perf_result.json`. `--perf-idle` measures solving with no input and no forced frames,
  `--perf-tab browser|tree` picks the tab for it.
* `--profile balanced|default|max|background` overrides the documents' performance profile (balanced is the
  Default).
* `isolver-components --gridbench S [--scale F] [--max-ms MS]`: GridBench, the strategy grid alone in a window
  redrawn with worst-case nodes; exits 1 when update p95 + render CPU p95 exceeds `--max-ms`.

`--gate`, `--e2e` and `--perf` are mutually exclusive. Design:
[docs/design/gui.md](docs/design/gui.md); contracts:
[docs/design/gui_contracts.md](docs/design/gui_contracts.md); results: gui_s0.md, gui_s1_core.md,
gui_s1_shell.md, gui_s1_components.md, gui_s1_integration.md, gui_s2_u3.md, gui_s2_u4a.md, gui_s2_u4b.md,
gui_s2_integration.md, gui_s3a.md, gui_s3b.md, ux_tokens.md (all in `docs/design/`); the layout plan for the
next packages: [docs/design/ui_layout_plan.md](docs/design/ui_layout_plan.md).

### Packaging and releases

Portable distribution packages build with `-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto` (`-mcpu=apple-m1`
on macOS arm64, `-march=x86-64-v3` on Linux x86-64, `-march=armv8.2-a` on Linux arm64), generate transitive
Rust crate notices via `tools/packaging/rust_notices.sh` (optional, uses `cargo-about`), and archive only the
`isolver` component via CPack (`ZIP` on macOS, `TGZ` on Linux; [docs/design/gui_s3a.md](docs/design/gui_s3a.md)):

```sh
# macOS (ZIP: iSolver.app + bin/isolver + notices)
cmake --preset macos -B build/gui -G Ninja \
  -DGPUSOLVER_BUILD_GUI=ON -DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto
cmake --build build/gui --target isolver_gui isolver -j4
tools/packaging/rust_notices.sh build/gui
cpack --config build/gui/CPackConfig.cmake -G ZIP -B build/gui/dist

# Linux (relocatable TGZ: bin/isolver-gui, bin/isolver, templates, .desktop, notices)
cmake --preset linux-clang -B build/gui -G Ninja \
  -DGPUSOLVER_BUILD_GUI=ON -DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto
cmake --build build/gui --target isolver_gui isolver -j4
tools/packaging/rust_notices.sh build/gui
cpack --config build/gui/CPackConfig.cmake -G TGZ -B build/gui/dist
```

On macOS, `iSolver.app` is ad-hoc signed by default (`GPUSOLVER_CODESIGN_IDENTITY="-"`) at build and
install/cpack time, and `bin/isolver` is signed at install/cpack time (not in the build tree). Ad-hoc packages
run on the build machine, while Gatekeeper rejects them on other Macs (`gui_s3a.md` open issue 2). For signed
and notarized Developer ID releases, configure with
`-DGPUSOLVER_CODESIGN_IDENTITY="Developer ID Application: ..."` and run `packaging/macos/notarize.sh` on the
CPack `.zip` after `cpack` with `GPUSOLVER_CODESIGN_IDENTITY` and `GPUSOLVER_NOTARY_PROFILE` set in the
environment (it unpacks, signs with Hardened Runtime + timestamp, submits to `notarytool`, staples
`iSolver.app`, and re-zips). Standard Linux packages are CPU-only (`GPUSOLVER_ENABLE_CUDA=OFF`).

## How the Metal shaders are built

`cmake/GpusolverMetal.cmake` compiles `src/metal/shaders/*.metal` into a `.metallib` and embeds it in the
binary with `.incbin`. Executables are self-contained and run from any directory. `gs::metal::Context`
(`src/metal/context.h`) loads the embedded library, caches compute pipelines by kernel name, and allocates
`MTLStorageModeShared` buffers. Those buffers sit in unified memory, so the CPU and GPU work on the same
arrays with no copies.

## Layout

```
include/gpusolver/      public headers; api/ is the gs::api facade (C1) the CLI and the GUI use
src/core/               platform-neutral C++ (cards, ranges, tree, CPU solvers, hand_categories; in gs_poker
                        also hand_eval, hand_indexer, showdown: MC2)
src/canon/              1,755-flop weights, board textures (E14); the Waugh canonicalizer moved to gs_poker
                        (hand_indexer, MC2; canonicalizer.hpp forwards)
src/platform/           per-OS services (memory, thread QoS, topology): platform_{apple,linux}.cpp
src/hybrid/             portable hybrid orchestration HybridSolver<Device> and the GpuDevice concept
src/metal/              Metal host code (Objective-C++), MetalDevice, and shaders/
src/cuda/               CUDA kernels, their launch API and CudaDevice (GPUSOLVER_ENABLE_CUDA)
src/api/, src/session/  the facade and the HU engine behind it (HuBackend, jobs, queries)
src/spot/, src/nav/     spot schema (gs.spot/2), estimates, spot key v3; node navigation, outline
src/gsol/, src/store/   .isol solution files (gs.sol/2); SQLite library index (Store, C11)
src/app/                GUI app core (C3'): toolkit-free models over gs::api
apps/isolver/           Slint GUI (GPUSOLVER_BUILD_GUI): shell, ui/*.slint, components, gate
packaging/              THIRD_PARTY_NOTICES.txt, macOS notarize.sh, Linux .desktop and README.txt
schemas/                JSON schemas, index SQL DDL and example spots (the GUI's templates)
cmake/                  build helpers
tests/                  unit tests (tests/app: app core, tests/cuda: CUDA, tests/cli: isolver)
bench/                  hardware probe and benchmarks (bench/solve: the benchmark driver)
tools/                  isolver CLI, pfs baseline and references, PoC driver, schema, fixture and packaging tools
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
| [OMPEval](https://github.com/instigatorofawe/OMPEval) (fork), with libdivide | fetched at configure time; hand evaluation and hand categories | ISC; libdivide: zlib |
| [Eigen](https://eigen.tuxfamily.org) | fetched at configure time (5.0.1) | MPL-2.0 |
| [zstd](https://github.com/facebook/zstd) | fetched at configure time (1.5.7); `.isol` compression | BSD-3-Clause |
| [SQLite](https://www.sqlite.org) 3.54.1 (amalgamation) | fetched at configure time via `cmake/GpusolverSqlite.cmake` (pinned URL + SHA-256 `0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9`; sqlite.org lists SHA3-256 next to downloads); library index (`gpusolver_store`), linked statically | Public domain |
| [nlohmann/json](https://github.com/nlohmann/json) | vendored in `third_party/json` (3.11.3) | MIT |
| [Slint](https://slint.dev) | fetched when `GPUSOLVER_BUILD_GUI=ON` (v1.19.1), linked statically into the GUI | Slint Royalty-free Desktop, Mobile, and Web Applications License 2.0 (requires the "About Slint" attribution, shown in the About box) |
| CUDA runtime (`cudart`) | from the installed CUDA toolkit when `GPUSOLVER_ENABLE_CUDA=ON`; linked, not included here | NVIDIA CUDA Toolkit EULA |

Verbatim license texts for the bundled components are shipped in `packaging/THIRD_PARTY_NOTICES.txt` and shown
in the About dialog. Slint is built from source with cargo, so the GUI binary also contains the Rust crates
Slint depends on; `tools/packaging/rust_notices.sh` uses the optional build-time tool `cargo-about`
(MIT/Apache-2.0) to generate `THIRD_PARTY_NOTICES_RUST.txt` for distribution packages (run by CI). The
platform frameworks (Metal, Accelerate, AppKit; fontconfig, freetype, xkbcommon on Linux) are system libraries.

[postflop-solver](https://github.com/b-inary/postflop-solver) (AGPL-3.0) is used only as an external
benchmark and reference: `tools/pfs_baseline` clones and builds it outside this repository, and none of its
code is included here.
