# S3a: error paths, About dialog, packaging, and Slint timer bug report

Branch `s3/a`, from `main` at `391f5a5` (merged `main` at `d8f5d5b`). Implements the non-measurement items of `gui.md` §6.2 row **I1** (error paths, About box with license and full third-party attributions, portable macOS and Linux packaging, CI package upload, and a minimal upstream bug report for the Slint 1.19.1 `TimerList` use-after-free). Engine numerics (`src/core`, `src/hybrid`, `src/metal`, `src/cuda`, `src/session/job_core.cpp`, `bench/`, `cmake/GpusolverCuda.cmake`) were not modified, and no new runtime third-party dependencies were added.

## What was built

### 1. Error paths (`b189328`, `df54fe7`, `ff51864`)

* **1a. No GPU device / hybrid unavailable (`cpu` fallback).**
  * `present_estimate()` (`src/app/spot_estimate.cpp`) reports `GPU buffer: no GPU (runs on the CPU)` and `backend: cpu` with the engine's warning note when no GPU is present.
  * `Workspace::build()` (`src/app/workspace.cpp`) records the requested backend (`requested_backend_`, defaulting to `"hybrid"` when the backend setting is automatic). When the build finishes (`t.job.rebuilt`) on `"cpu"` despite `"hybrid"` having been requested, `Workspace::tick()` surfaces the engine's `"hybrid unavailable..."` log line directly in `status_message()`, and `TreeTab::push_job()` (`apps/isolver/tree_tab.cpp`) displays it in Tab 1's state strip alongside `"Ready — Go starts solving."` so the user sees the fallback in the estimate block, the log, the status line, and the Tree tab strip.
* **1b. Out of memory (preflight warning, `> 95%` refusal, host-side bytes, and runtime `std::bad_alloc`).**
  * Added `MemoryCheck { kOk, kWarn, kExceeds }`, `kMemoryRefuseFraction = 0.95` (matching `gui.md §3.7`), `check_memory(bytes, available, warn_fraction)`, and `estimate_host_bytes(const gs::api::Estimate&)` in `src/app/spot_estimate.hpp/.cpp`.
  * `estimate_host_bytes()` accounts for host-side allocations beyond the fp32 arena when reported in `details_json`: `gpu.host_bytes` (or `gpu.host_pinned_bytes` for CUDA pinned staging buffers), `tree_bytes`, `value_bytes`, and top-level `host_bytes`.
  * `present_estimate()` distinguishes `(warn_fraction, 95%]` (`"too much"` / `"too large for the available memory"`), `(95%, 100%]` (`"exceeds 95% limit"` / `"exceeds 95% of available memory"`), and `> 100%` (`"exceeds RAM"` / `"exceeds available memory"`).
  * `Workspace::build()` runs a memory preflight (using a fresh cached estimate from `Workspace::note_estimate()` or `gs::api::estimate()` / injected `WorkspaceEnv::preflight_estimate` hook) before discarding any existing solve:
    * If the estimate itself fails (for example, an `.ispot` containing engine options accepted by `HuBackend` such as `gpu_fraction` or test-only `_test_*` keys that `spot::parse_engine_json` rejects while `check_spot` only warns), Build **does not refuse**: it shows the estimate error as a warning in `status_message()` and lets Build proceed. Build refuses only on `check_spot` spot errors (`severity >= 2`) or a successful estimate above the 95% threshold.
    * `<= memory_warning` (default 70%): builds immediately.
    * `> memory_warning` and `<= 95%`: returns `Outcome::Kind::kPrompt` with `Prompt::Kind::kBuildLargeMemory` (`"Cancel"` / `"Build Anyway"`). If an unsaved solve is present, `kRebuildUnsaved` runs first and chains cleanly into `kBuildLargeMemory`.
    * `> 95%`: refuses Build with `api::Code::kOutOfMemory` and actionable hints, preserving any prior finished solve. The `"enable isomorphism"` hint is shown **only when isomorphism is off** (not when isomorphism is already enabled).
  * `EstimateWorker::on_result` (`src/app/spot_estimate.hpp/.cpp`) carries the completed request's `(spot_json, options)` through to `TreeTabModel` (`src/app/tree_tab_model.cpp`), which checks `estimate_cache_key(spot, opts) == estimate_key_` before caching via `ws_.note_estimate()` or updating `estimate_`. Stale results arriving during a newer edit's 150 ms debounce window are dropped and never cached under the new key.
  * When allocation fails during Build (`std::bad_alloc`, handled in `JobCore::do_build` as `Code::kOutOfMemory`), `Workspace::tick()` and `TreeTab::push_job()` surface the out-of-memory error with hints in the status line, log, and Tree state strip; the window stays usable and `tree.build` remains enabled for retrying a smaller tree.
  * Note on OOM test coverage: `app_error_build_oom_not_fatal` exercises the runtime OOM plumbing through a 1-line `_test_fail_oom` hook in `src/api/stub/stub_backend.cpp` (`StubBackend::build` throwing `std::bad_alloc`), driving `JobCore::do_build`'s real `std::bad_alloc` catch path without touching `src/session/job_core.cpp` or triggering actual OS memory exhaustion.
* **1c. Invalid ranges and spot fields (typing, paste, file-open, non-JSON).**
  * `TreeTabModel::build_block_reason()` (`src/app/tree_tab_model.cpp`) formats the first failing field label and error message (including unmapped `check_spot` errors) so both Tab 1's blocked indicator and `Workspace::build()` refuse Build with the specific field error.
  * `Workspace::build()` validates the spot JSON via `gs::api::check_spot()` before starting the worker, refusing invalid spots (`severity >= 2`) with `api::Code::kInvalidArgument` and the field's message even if invoked directly through menu/shortcut paths.
  * `TreeTabModel::paste_config()` runs `gs::api::check_spot()` on parsed JSON and Pio configs and rejects invalid ranges/boards/fields without overwriting the working spot.
  * Opening a non-JSON `.ispot` fails cleanly (`Code::kParseError`, `"not valid JSON"`) without affecting existing windows; launch-time open errors are stashed in `App::pending_open_error_` (`apps/isolver/app.cpp`) and shown in the first window's status bar.
  * Opening an `.ispot` whose JSON is syntactically valid but contains an invalid range opens for editing, highlights the bad field in red, and refuses Build with the field's message until fixed.
* **1d. Corrupt or truncated `.isol` and unsupported versions.**
  * `Workspace::open_solution()` switches immediately to `Tab::kBrowser` so `OpenSolutionPanel` displays loading progress and failure messages directly instead of staying on the default Tree tab.
  * `file.edit_as_new` is disabled until `SolutionLoader::Phase::kOpen` is reached.
  * Failed browse windows report `"Cannot open <file>: <reason>"` in both the status line and `OpenSolutionPanel`, close without prompting, and leave the app usable to open valid files afterwards.

### 2. About iSolver dialog and full third-party notices (`49ee865`, `f3f9750`)

* Created `apps/isolver/about_info.hpp/.cpp` (in `isolver_shell`, unit-tested independently of Slint) and `packaging/THIRD_PARTY_NOTICES.txt`.
* **Build-time version header (`cmake/gen_version.cmake`, `cmake/GpusolverGui.cmake`):** `isolver_version_header` runs `git describe --tags --always --dirty` at build time and rewrites `generated/isolver_version.hpp` **only when its contents change**, so the About version stays fresh on incremental builds after commits or dirty edits while compiling 0 C++ files when unchanged. Falls back to `${PROJECT_VERSION}` when `.git` is unavailable.
* **Full verbatim license texts (`packaging/THIRD_PARTY_NOTICES.txt`):** ships the complete copyright notices and verbatim license texts for every bundled dependency, recording the source license file each came from:
  * **OMPEval (fork):** ISC (`Copyright (c) 2016, Timo A.`) — from `ompeval-src/LICENSE.txt`
  * **libdivide (in OMPEval):** zlib (`Copyright (C) 2010 ridiculous_fish`) — from `ompeval-src/LICENSE-libdivide.txt`
  * **Eigen 5.0.1:** MPL-2.0 (`Copyright (C) 2008 Gael Guennebaud`, `Copyright (C) 2007-2011 Benoit Jacob`, Eigen contributors; plus MPL-2.0 §3.2 source link) — from `Eigen/Core` and `eigen/COPYING.MPL2`
  * **Zstandard (zstd) 1.5.7:** BSD-3-Clause (`Copyright (c) Meta Platforms, Inc. and affiliates.`) — from `zstd-src/LICENSE`
  * **nlohmann/json 3.11.3:** MIT (`Copyright (c) 2013-2022 Niels Lohmann`; SPDX header `2013-2023`) — from `third_party/json/LICENSE.MIT`
  * **Slint v1.19.1:** Slint Royalty-free Desktop, Mobile, and Web Applications License 2.0 (`Copyright © SixtyFPS GmbH <info@slint.dev>`) — from `slint-src/api/cpp/include/slint.h` and `slint-src/LICENSES/LicenseRef-Slint-Royalty-free-2.0.md`
* **Transitive Rust crate notices (`tools/packaging/rust_notices.sh`, `tools/packaging/about.toml`, `tools/packaging/about.hbs`):** optional build-time script using `cargo-about` (MIT/Apache-2.0). Automatically locates `cargo-about` on `PATH` or fetches a pinned, SHA-256-verified `cargo-about 0.9.3` prebuilt binary (`aarch64-apple-darwin`, `x86_64-unknown-linux-musl`, `aarch64-unknown-linux-musl`; Cargo fallback on other hosts) and generates `<build_dir>/THIRD_PARTY_NOTICES_RUST.txt` offline against Slint's `slint-cpp` crate with our exact feature set (`backend-winit,renderer-femtovg,renderer-software,accessibility,std`). Measured runtime: ~1.3 s binary fetch + ~5.2 s generation (**~6.5 s total** on macOS arm64; ~6 s in Linux arm64 Docker), well under 1 minute, so CI runs it directly in both packaging steps. `cmake/GpusolverPackage.cmake` installs `THIRD_PARTY_NOTICES_RUST.txt` (`OPTIONAL`) into the package root, macOS `iSolver.app/Contents/Resources/` (before `codesign`), and Linux `share/doc/isolver/`.
* **About window layout and full-notices access (`apps/isolver/ui/about_window.slint`, `apps/isolver/app.cpp`, `apps/isolver/shell_store.cpp`):**
  * Removed `alignment: start` from the outer `VerticalBox` so the scrollable Third-Party Notices container expands (`vertical-stretch: 1`) to fill all available height with no empty band below `OK`.
  * Displays app name (`iSolver`), build-time version (`0.1.0 (<git describe>)`), summary, engine/build details, PolyForm Noncommercial 1.0.0 license block with Required Notice, Slint's `AboutSlint {}` attribution, and third-party summary rows with copyright lines.
  * Includes **Full License Texts / Summary** toggle (rendering the full verbatim `THIRD_PARTY_NOTICES.txt` directly in the scrollable box) and **Show File…** (revealing `THIRD_PARTY_NOTICES.txt` in the OS file manager via `notices_file()`).
  * Verified in `isolver_shell_tests` (`shell_about_info`), GUI gate (`GATE about`), and visually via `s1_about.png`.

### 3. Portable packaging and CI (`ca77684`, `b4b3885`, `2710002`, `f3f9750`, `df9e0ab`)

* **Portable CPU baseline (`CMakeLists.txt`):** added `GPUSOLVER_PORTABLE_ARCH` (requires `-DGPUSOLVER_NATIVE=OFF`). Setting `-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto` selects:
  * macOS arm64: `-mcpu=apple-m1`
  * Linux x86-64: `-march=x86-64-v3` (AVX2 + FMA; avoids host-only AVX-512 SIGILL)
  * Linux arm64: `-march=armv8.2-a`
  * Configuring the CI `gui` job directly with `-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto` adds **0 s** extra CI build time (the `build-test` job covers native builds; the `gui` job builds, tests, and packages the portable binaries in one pass).
* **CPack layout (`cmake/GpusolverPackage.cmake`):** all packaged artifacts install under `COMPONENT isolver`, with `CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};${PROJECT_NAME};isolver;/"` so FetchContent subprojects never leak headers or static libraries into distribution archives.
* **macOS (`ZIP`):**
  * `iSolver.app` bundle (`CFBundleIdentifier` `dev.gpusolver.isolver`, `Info.plist` with `CFBundleShortVersionString` / `CFBundleVersion`, `LICENSE.md`, `THIRD_PARTY_NOTICES.txt`, optional `THIRD_PARTY_NOTICES_RUST.txt`, and `Templates/*.ispot` in `Contents/Resources/`).
  * Also packages `bin/isolver` (CLI), top-level `LICENSE.md`, `THIRD_PARTY_NOTICES.txt`, and optional `THIRD_PARTY_NOTICES_RUST.txt`.
  * Ad-hoc code signing by default via `GPUSOLVER_CODESIGN_IDENTITY="-"` (`GPUSOLVER_CODESIGN_HARDENED_RUNTIME=OFF`; enabled automatically for Developer ID identities). Both `iSolver.app` (`--deep`) and `bin/isolver` are re-signed inside `install(CODE ...)` *after* `install_name_tool` strips build RPATHs and *after* `THIRD_PARTY_NOTICES_RUST.txt` is installed into `Contents/Resources/`.
  * **Notarization script (`packaging/macos/notarize.sh`):** operates on the CPack `.zip` in the correct order: **`cpack` -> unpack staged `.zip` -> sign/verify staged `bin/isolver` and `iSolver.app` (Hardened Runtime + timestamp) -> `xcrun notarytool submit --wait` -> `xcrun stapler staple` on staged `iSolver.app` -> verify (`codesign`, `spctl`) -> re-zip with `ditto`**. (Notarizing `build/gui/iSolver.app` before `cpack` would be invalidated when `cpack`'s install re-signs.)
* **Linux (`TGZ`):**
  * Relocatable tarball containing `bin/isolver-gui`, `bin/isolver`, `README.txt`, `LICENSE.md`, `THIRD_PARTY_NOTICES.txt`, optional `THIRD_PARTY_NOTICES_RUST.txt`, `share/doc/isolver/*`, `share/applications/isolver.desktop`, and `share/isolver/templates/*.ispot`.
  * Both `isolver-gui` and `isolver` set `INSTALL_RPATH "$ORIGIN:$ORIGIN/../lib"`.
  * `apps/isolver/shell_store.cpp` resolves templates (`../share/isolver/templates`) and notices (`../share/doc/isolver/THIRD_PARTY_NOTICES.txt`) relative to the executable, and honors `ISOLVER_NO_SOURCE_FALLBACK=1` to disable `GPUSOLVER_SOURCE_DIR` fallback. `--smoke` fails with exit 1 if no bundled templates are found.
  * `packaging/linux/README.txt` states clearly that standard packages are CPU-only (no CUDA), explains that CUDA builds dynamically link `libcudart.so` (not bundled, so the matching CUDA Toolkit runtime is required on the loader path for the binary to start), provides a working per-user `.desktop` install command rewriting `Exec=` to the quoted extracted binary path (noting `Icon=` is intentionally omitted until artwork is added), and documents the portable CPU flags.
* **CI (`.github/workflows/ci.yml`):**
  * `gui` job configures with `-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto`.
  * `Package (macOS)`: runs `tools/packaging/rust_notices.sh build/gui`, runs `cpack -G ZIP`, unpacks the shipped `.zip` into `$RUNNER_TEMP/pkg-test` with `ditto -x -k`, and runs `codesign --verify --deep --strict --verbose=2` on the extracted `iSolver.app` and `codesign --verify --strict --verbose=2` on the extracted `bin/isolver`.
  * `Package (Linux)`: runs `tools/packaging/rust_notices.sh build/gui`, runs `cpack -G TGZ`, extracts into `$RUNNER_TEMP/pkg-test`, and runs `--smoke` with `ISOLVER_NO_SOURCE_FALLBACK=1` so a broken `share/isolver/templates` lookup fails CI.
  * Uploads `build/gui/dist/iSolver-*.zip` / `build/gui/dist/iSolver-*.tar.gz` via `actions/upload-artifact@v4`.

### 4. Upstream Slint 1.19.1 TimerList bug report (`61cb818`)

* Wrote [slint_timer_bug.md](slint_timer_bug.md) (not filed upstream) citing exact Slint `v1.19.1` (`5d235f5fbf237c74d18c1c6af4dd1821fe46acd0`) lines in `internal/core/timers.rs` (lines 390–393, 413–451, 512–520), minimal Rust and C++ reproduction outlines, suggested fix (skipping `t.removed` before invoking the callback in `activate_expired`), and both workarounds in `apps/isolver/app.cpp` and `apps/isolver/document.cpp`.

## Decisions and deviations

* **Memory refusal threshold matches `gui.md §3.7` (`> 95%`).** `<= memory_warning` (70% default) builds immediately; `(memory_warning, 95%]` warns and requires explicit `Build Anyway` confirmation; `> 95%` refuses Build with `Code::kOutOfMemory` and hints (comparing total host-side bytes including `gpu.host_bytes`, `tree_bytes`, `value_bytes` when reported; showing the isomorphism hint only when isomorphism is off).
* **AppImage omitted.** `appimagetool` is itself distributed as an AppImage that requires FUSE (unavailable inside Docker containers and many CI runners without `--appimage-extract-and-run`), and upstream bundling tools (`linuxdeploy`) publish unpinned rolling releases. Meanwhile, Slint and all solver libraries link statically into `isolver-gui`, so CPack's relocatable `.tar.gz` depends only on base desktop system libraries (`libc`, `libstdc++`, `libfontconfig`, `libfreetype`, X11/Wayland/xkbcommon) that AppImage explicitly excludes from bundling anyway.
* **No app icon yet.** No `.icns` or PNG icon asset exists in the repository yet, so `Info.plist` omits `CFBundleIconFile` and `isolver.desktop` omits `Icon=` (documented in `isolver.desktop` and `packaging/linux/README.txt`).
* **No new runtime third-party dependencies.** `cargo-about` is an optional build-time-only tool (MIT/Apache-2.0) fetched by `tools/packaging/rust_notices.sh` with pinned SHA-256 verification.

## Error-path table

| Path | Condition | User-facing message / UI behavior | Test |
|---|---|---|---|
| **1a. No GPU (estimate)** | `estimate()` reports `gpu_device == ""`, `gpu_used == false` | Tree estimate rows: `GPU buffer: no GPU (runs on the CPU)`, `backend: cpu`; warning note mentions `no GPU device` | `gpusolver_app_tests`: `app_error_hybrid_fallback_to_cpu`; Linux Docker gate: `u3-estimate` |
| **1a. Hybrid unavailable (build)** | Hybrid requested, GPU init fails (`_test_fail_hybrid`) | Falls back to `cpu`; log contains `hybrid unavailable (...); using cpu`; status line & Tab 1 state strip show `Hybrid unavailable ... — using cpu`; solve completes on `cpu` | `gpusolver_app_tests`: `app_error_hybrid_fallback_to_cpu` |
| **1b. Preflight estimate failure** | `estimate()` fails on unknown engine option (`gpu_fraction: 0.5`, `_test_*`), uncached or cached via `TreeTabModel` | Does **not** refuse Build; warns in status line (`Warning: memory estimate failed (...)`) and lets Build proceed to `kReady` | `gpusolver_app_tests`: `app_error_preflight_estimate_failure_warns_not_refuses` |
| **1b. Memory 70%–95%** | Host-side estimate `> memory_warning` (70%) and `<= 95%` of available RAM | Estimate headline `too large for the available memory`; Build shows confirmation prompt `kBuildLargeMemory` (`Cancel` / `Build Anyway`); isomorphism hint shown only when iso is off; chains cleanly after `kRebuildUnsaved` | `gpusolver_app_tests`: `app_error_memory_preflight_warn_and_refuse` |
| **1b. Memory `> 95%` (incl. host bytes)** | `estimate_host_bytes()` (arena + `gpu.host_bytes`/`host_pinned_bytes`, `tree_bytes`, `value_bytes`) `> 95%` of available RAM | Estimate marks `exceeds 95% limit` / `exceeds RAM`; Build refused (`Code::kOutOfMemory`) with hints (isomorphism hint only when iso is off); prior finished solve preserved | `gpusolver_app_tests`: `app_error_memory_preflight_warn_and_refuse` |
| **1b. Stale estimate cache race** | Old `EstimateWorker` answer arrives during a newer edit's 150 ms debounce window | Result carries its `(spot, opts)` key; mismatched result is dropped and not cached under the new key | `gpusolver_app_tests`: `app_tree_tab_stale_estimate_during_debounce_not_cached` |
| **1b. Build `std::bad_alloc`** | Stub backend `_test_fail_oom` throws `std::bad_alloc` inside `JobCore::do_build()` (exercises OOM plumbing) | Job transitions to `kFailed` (`Code::kOutOfMemory`); job status line, log, and window status bar report `out of memory` with hints; `tree.build` stays enabled and a subsequent Build succeeds | `gpusolver_app_tests`: `app_error_build_oom_not_fatal` |
| **1c. Typing invalid field** | Invalid range (`AA,KQx`), board, or bet size typed in Tab 1 | Field marked red; `can_build()` false; `build_block_reason()` reports field label and engine error (`OOP Range: ... KQx ...`); clearing error re-enables Build | `gpusolver_app_tests`: `app_error_invalid_ranges_and_spot_fields` |
| **1c. Paste invalid config** | Non-JSON garbage, wrong schema (`unknown/1`), invalid range (`AA,KQx`), or duplicate board (`QsQs2h`) pasted | Paste rejected with specific message (`gs.spot/1`, `OOP Range` + `KQx`, `Board`); working spot unchanged | `gpusolver_app_tests`: `app_error_invalid_ranges_and_spot_fields` |
| **1c. Open non-JSON file** | `File ▸ Open…` on non-JSON `.ispot` | Fails with `Code::kParseError` (`JSON` parse error message); existing windows unaffected (launch-time open errors shown in first window's status bar) | `gpusolver_app_tests`: `app_error_invalid_ranges_and_spot_fields` |
| **1c. Open `.ispot` with invalid range** | Valid JSON `.ispot` containing `AA,KQx` | Opens for editing with `range.oop` red; `can_build()` false; `tree.build` returns `Code::kInvalidArgument` with `KQx` in status bar and leaves job empty; fixing the range allows Build to succeed | `gpusolver_app_tests`: `app_error_invalid_ranges_and_spot_fields` |
| **1d. `.isol` wrong magic / truncated / corrupt / v99** | Wrong magic, truncated header/body, corrupt zstd chunk, corrupt tree fingerprint, or format version 99 | Opens browse window on Browser tab; `OpenSolutionPanel` & status bar show `Cannot open ... <reason>`; `file.edit_as_new` disabled; closes without prompt; app opens valid `golden_turn.isol` afterwards | `gpusolver_app_tests`: `app_error_corrupt_and_unsupported_isol` |

## Packaging commands

### macOS (portable Apple Silicon / Intel)

```sh
cmake --preset macos -B build/gui -G Ninja \
  -DGPUSOLVER_BUILD_GUI=ON \
  -DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto
cmake --build build/gui --target isolver_gui isolver -j4
tools/packaging/rust_notices.sh build/gui
cpack --config build/gui/CPackConfig.cmake -G ZIP -B build/gui/dist
```

* Signing identity override (for Developer ID release builds): pass `-DGPUSOLVER_CODESIGN_IDENTITY="Developer ID Application: ..."` and `-DGPUSOLVER_CODESIGN_HARDENED_RUNTIME=ON` at configure time.
* Notarization (runs **after** `cpack`, so the staged `.app` is notarized, stapled, and re-zipped without CPack re-signing):
  ```sh
  GPUSOLVER_CODESIGN_IDENTITY="Developer ID Application: <Name> (<TEAMID>)" \
  GPUSOLVER_NOTARY_PROFILE="isolver-notary" \
  ./packaging/macos/notarize.sh build/gui/dist/iSolver-0.1.0-macOS-arm64.zip
  ```

### Linux (portable relocatable tarball)

```sh
cmake --preset linux-clang -B build/gui -G Ninja \
  -DGPUSOLVER_BUILD_GUI=ON \
  -DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto
cmake --build build/gui --target isolver_gui isolver -j4
tools/packaging/rust_notices.sh build/gui
cpack --config build/gui/CPackConfig.cmake -G TGZ -B build/gui/dist
```

## Verification results

All checks below ran after the S3a follow-up fixes on branch `s3/a` (macOS host: Apple M4 Pro, macOS 26 / Darwin 25.6, AppleClang + Metal 3.2 offline shaders, Rust 1.96.0; Linux Docker: `gpusolver-gui:24.04` arm64 image, Clang 18.1.3, Rust 1.100.1, `xvfb-run`; `-j4`).

| Check | Command / scope | Result |
|---|---|---|
| **macOS native preset CTest** | `ctest --preset macos --output-on-failure` (`-mcpu=native`) | **21/21 passed, 1 skipped** (`gpusolver_schema_validate`), **54.81 s** (`gpusolver_tests`: 44.18 s; `gpusolver_app_tests`: **138/138 passed** in 4.22 s; `gpusolver_app_include_check`: passed) |
| **macOS portable GUI build CTest** | `build/gui` configured with `-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto` (`-mcpu=apple-m1`, 190 compile commands verified, 0 `-mcpu=native`), `ctest --test-dir build/gui --output-on-failure` | **24/24 passed, 1 skipped** (`gpusolver_schema_validate`), **53.29 s** (`gpusolver_tests`: 42.49 s vs 44.18 s native; `gpusolver_app_tests`: **138/138 passed**; `isolver_shell_tests`: **8/8 passed** including full license texts and `ISOLVER_NO_SOURCE_FALLBACK`; `isolver_components_input` & `gallery`: passed; build-time `isolver_version_header` recompiled 0 files on unchanged incremental build) |
| **macOS portable GUI smoke** | `build/gui/iSolver.app/Contents/MacOS/iSolver --smoke` | `SMOKE PASS  document window, 2 grid update(s), state running` |
| **macOS portable GUI gate (stub)** | `build/gui/iSolver.app/Contents/MacOS/iSolver --engine hu_postflop_stub --gate ...` | **96/96 PASS, 0 FAIL** (`GATE about PASS About iSolver (0.1.0 (df9e0ab), PolyForm + Required Notice, 6 third-party notices, full license texts 30298 B, Slint AboutSlint)`); `s1_about.png` visually confirmed notices panel fills free height with no empty band below OK |
| **macOS portable GUI e2e (real Metal/hybrid)** | `build/gui/iSolver.app/Contents/MacOS/iSolver --e2e ...` | **0 failures**; 450 iterations, `0.093%` pot, backend `hybrid (CPU + Apple M4 Pro)`, root EV OOP `30.6864` / IP `24.3136` (sum `55.0000`), saved `9,075,453` bytes, reopened max diff `0.000001` |
| **macOS portable package (`ZIP`)** | `tools/packaging/rust_notices.sh build/gui` (6.5 s total; 6,021 lines) + `cpack -G ZIP` -> `iSolver-0.1.0-macOS-arm64.zip` (**17 MB**) | Extracted with `ditto -x -k` into scratch dir `/tmp/s3a-mac-pkg-verify`: contains `iSolver.app` (with `Contents/Resources/{LICENSE.md,THIRD_PARTY_NOTICES.txt,THIRD_PARTY_NOTICES_RUST.txt,Templates/*.ispot}`), `bin/isolver`, `LICENSE.md`, `THIRD_PARTY_NOTICES.txt` (30,176 B), `THIRD_PARTY_NOTICES_RUST.txt` (337,209 B). `codesign --verify --deep --strict --verbose=2` passed (`valid on disk`, `satisfies its Designated Requirement`) on extracted `iSolver.app` and `bin/isolver`. Extracted `ISOLVER_NO_SOURCE_FALLBACK=1 iSolver.app --smoke`: `SMOKE PASS`. Extracted `bin/isolver --version`: `isolver 0.1.0`. |
| **Linux Docker portable CTest (arm64)** | `gpusolver-gui:24.04` (`-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto` -> `-march=armv8.2-a`, 172 compile commands verified, 0 `-mcpu=native`), `ctest -R "gpusolver_app\|isolver"` | **15/15 passed** |
| **Linux Docker portable package (`TGZ`, arm64)** | `tools/packaging/rust_notices.sh /tmp/build-gui` (8,655 lines, 489,774 B) + `cpack -G TGZ` -> `iSolver-0.1.0-Linux-aarch64.tar.gz` (**27 MB**) | Extracted into clean `/tmp/pkg-clean`: contains `bin/{isolver-gui,isolver}`, `README.txt`, `LICENSE.md`, `THIRD_PARTY_NOTICES.txt` (30,176 B), `THIRD_PARTY_NOTICES_RUST.txt` (489,774 B), `share/doc/isolver/*`, `share/applications/isolver.desktop`, `share/isolver/templates/*.ispot`. `readelf -d`: `RUNPATH: [$ORIGIN:$ORIGIN/../lib]` on both binaries. With `ISOLVER_NO_SOURCE_FALLBACK=1`: `--smoke` passed (`SMOKE PASS`); negative test with `share/isolver/templates` moved aside failed with exit 1 (`no bundled templates found`); `--gate` passed **94/94 PASS, 0 FAIL** (`GATE about PASS`, full license texts 30,303 B). |
| **Hygiene** | `~/Documents/iSolver`, process check, hard-rule diff check | `~/Documents/iSolver` does not exist; no `iSolver` process left running; zero edits to `src/core`, `src/hybrid`, `src/metal`, `src/cuda`, `src/session/job_core.cpp`, `bench/`, or `cmake/GpusolverCuda.cmake`. |

## Open issues

1. **Application icon.** `iSolver.app` and `isolver.desktop` do not ship a custom icon yet (`CFBundleIconFile` and `Icon=` are left unset until artwork is added).
2. **macOS notarization.** Currently ad-hoc signed (`GPUSOLVER_CODESIGN_IDENTITY="-"`), so Gatekeeper (`spctl`) reports `rejected`. Signed + notarized releases require an Apple Developer ID certificate and running `packaging/macos/notarize.sh` on the CPack `.zip`.
3. **Linux x86-64 tarball verification.** Local Docker testing ran on `aarch64` (`gpusolver-gui:24.04`, `-march=armv8.2-a`); x86-64 packaging (`-march=x86-64-v3`) and smoke are exercised by the GitHub Actions `ubuntu-24.04` `gui` job.
4. **Known S1 `tooltip` gate flake.** Unchanged from S2; occasionally reports `0 pixels changed` under CPU load on macOS (passed cleanly in this run).
5. **Remaining S3 / I1 items (out of scope for S3a).** Performance measurements, memory/FPS benchmarks, G-QoS, and S4 items belong to subsequent packages.

## Doc changes needed elsewhere

These files were intentionally not edited in S3a and should be updated when S3 integrates:

* **`README.md`:** add a Packaging / Releases subsection pointing to the portable CPack commands (`-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto`, `tools/packaging/rust_notices.sh`, `ZIP` on macOS, `TGZ` on Linux), note ad-hoc signing vs `GPUSOLVER_CODESIGN_IDENTITY`, and mention `packaging/macos/notarize.sh`.
* **`docs/design/gui.md`:**
  * Update §3.7 memory policy note to mention runtime `std::bad_alloc` handling during Build and host-side byte accounting (`gpu.host_bytes`, etc.) at the existing `> 70%` / `> 95%` thresholds.
  * Update §6.2 row **I1** and the R3.4 status table row **S3** to reflect S3a completion (error paths, About dialog with full notices, portable macOS `.app`/`.zip`, portable Linux `.tar.gz`, CI upload, and `slint_timer_bug.md`), leaving measurement items for S3b.
* **`docs/design/multiplatform.md`:** update §7 (CI) to note that the `gui` job builds portable packages (`GPUSOLVER_NATIVE=OFF`, `GPUSOLVER_PORTABLE_ARCH=auto`), runs `tools/packaging/rust_notices.sh`, verifies extracted signatures (macOS) and source-fallback-disabled smoke (Linux), and uploads macOS `.zip` and Linux `.tar.gz` artifacts.
* **`docs/design/gui_contracts.md`:** record the new `Prompt::Kind::kBuildLargeMemory` / `Answer::kBuildAnyway` prompt and `WorkspaceEnv::preflight_estimate` hook in the workspace contract.
