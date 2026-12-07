# S3a: error paths, About dialog, packaging, and Slint timer bug report

Branch `s3/a`, from `main` at `391f5a5`. Implements the non-measurement items of `gui.md` §6.2 row **I1** (error paths, About box with license and third-party attributions, macOS and Linux packaging, CI package upload, and a minimal upstream bug report for the Slint 1.19.1 `TimerList` use-after-free). Engine numerics (`src/core`, `src/hybrid`, `src/metal`, `src/cuda`, `src/session/job_core.cpp`, `bench/`) were not modified, and no new third-party dependencies were added.

## What was built

### 1. Error paths (`b189328`, `df54fe7`)

* **1a. No GPU device / hybrid unavailable (`cpu` fallback).**
  * `present_estimate()` (`src/app/spot_estimate.cpp`) already reported `GPU buffer: no GPU (runs on the CPU)` and `backend: cpu` with the engine's warning note when no GPU is present.
  * `Workspace::build()` (`src/app/workspace.cpp`) now records the requested backend (`requested_backend_`, defaulting to `"hybrid"` when the backend setting is automatic). When the build finishes (`t.job.rebuilt`) on `"cpu"` despite `"hybrid"` having been requested, `Workspace::tick()` surfaces the engine's `"hybrid unavailable..."` log line directly in `status_message()`, and `TreeTab::push_job()` (`apps/isolver/tree_tab.cpp`) displays it in Tab 1's state strip alongside `"Ready — Go starts solving."` so the user sees the fallback in the estimate block, the log, the status line, and the Tree tab strip.
* **1b. Out of memory (preflight warning, `> 100%` refusal, and runtime `std::bad_alloc`).**
  * Added `MemoryCheck { kOk, kWarn, kExceeds }` and `check_memory(bytes, available, warn_fraction)` in `src/app/spot_estimate.hpp/.cpp`.
  * `present_estimate()` distinguishes `(warn_fraction, 100%]` (`"too much"` / `"too large for the available memory"`) from `> 100%` (`"exceeds RAM"` / `"exceeds available memory"`).
  * `Workspace::build()` runs a memory preflight (using a fresh cached estimate from `Workspace::note_estimate()` or `gs::api::estimate()` / injected `WorkspaceEnv::preflight_estimate` hook) before discarding any existing solve:
    * `<= memory_warning` (default 70%): builds immediately.
    * `> memory_warning` and `<= 100%`: returns `Outcome::Kind::kPrompt` with `Prompt::Kind::kBuildLargeMemory` (`"Cancel"` / `"Build Anyway"`). If an unsaved solve is present, `kRebuildUnsaved` runs first and chains cleanly into `kBuildLargeMemory`.
    * `> 100%`: refuses Build with `api::Code::kOutOfMemory` and actionable hints (fewer bet sizes, narrower ranges, enable isomorphism, or close other windows), preserving any prior finished solve.
  * When allocation fails during Build (`std::bad_alloc`, handled in `JobCore::do_build` as `Code::kOutOfMemory`), `Workspace::tick()` and `TreeTab::push_job()` surface the out-of-memory error with hints in the status line, log, and Tree state strip; the window stays usable and `tree.build` remains enabled for retrying a smaller tree.
  * Added a 1-line `_test_fail_oom` hook in `src/api/stub/stub_backend.cpp` (`StubBackend::build`) so unit tests exercise the real `JobCore::do_build` `std::bad_alloc` catch path without touching `src/session/job_core.cpp`.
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

### 2. About iSolver dialog (`49ee865`)

* Created `apps/isolver/about_info.hpp/.cpp` (in `isolver_shell`, unit-tested independently of Slint) and `packaging/THIRD_PARTY_NOTICES.txt`.
* `cmake/GpusolverGui.cmake` computes `GPUSOLVER_VERSION_DISPLAY` from `${PROJECT_VERSION}` plus `git describe --tags --always --dirty` (falling back to `${PROJECT_VERSION}` when `.git` is unavailable, such as in clean source exports or shallow builds).
* Updated `apps/isolver/ui/about_window.slint` and `App::show_about()` (`apps/isolver/app.cpp`) to display:
  * App name (`iSolver`), version (`0.1.0 (<git describe>)`), summary, and engine/build details.
  * License block: `PolyForm Noncommercial 1.0.0` with `Required Notice: Copyright 2026 Ran Liu`.
  * Slint's required attribution via `AboutSlint {}` from `std-widgets.slint` (Slint Royalty-Free Desktop/Mobile/Web License 2.0).
  * Scrollable Third-Party Notices list matching `README.md`'s third-party table (Slint, Eigen, OMPEval, nlohmann/json, Zstandard, C++20/Apple Accelerate/Metal/CUDA system notes).
* Accessible from `Help ▸ About iSolver` on Linux and from the macOS application menu (`iSolver ▸ About iSolver`, `role: about`) from every window (`DocumentWindow` and every secondary macOS window inheriting `ui/platform/macos/app_window_base.slint`).
* Verified in `isolver_shell_tests` (`shell_about_info`) and in the GUI gate (`GATE about`).

### 3. Packaging and CI (`ca77684`, `b4b3885`)

* Created `cmake/GpusolverPackage.cmake` (included from `CMakeLists.txt`). All packaged artifacts are installed under `COMPONENT isolver`, with `CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};${PROJECT_NAME};isolver;/"` so fetched FetchContent subprojects (zstd, Slint, Eigen, OMPEval) never leak headers or static libraries into distribution archives.
* **macOS (`ZIP`):**
  * `iSolver.app` bundle (`CFBundleIdentifier` `org.gpusolver.isolver`, `Info.plist` with `CFBundleShortVersionString` / `CFBundleVersion`, `LICENSE.md`, `THIRD_PARTY_NOTICES.txt`, and `Templates/*.ispot` in `Contents/Resources/`).
  * Also packages `bin/isolver` (CLI), top-level `LICENSE.md`, and `THIRD_PARTY_NOTICES.txt`.
  * Ad-hoc code signing by default via `GPUSOLVER_CODESIGN_IDENTITY` (cache variable, default `"-"`), with `GPUSOLVER_CODESIGN_HARDENED_RUNTIME` defaulting to `OFF` for ad-hoc signing (`ON` when signing with a Developer ID). Both `iSolver.app` (`--deep`) and `bin/isolver` are signed inside `install(CODE ...)` *after* CMake's install step runs `install_name_tool` to strip build RPATHs (which would otherwise invalidate a `POST_BUILD` signature).
  * Added documented notarization stub `packaging/macos/notarize.sh` explaining Developer ID signing, hardened runtime, `xcrun notarytool submit --wait`, and `xcrun stapler staple`.
* **Linux (`TGZ`):**
  * Relocatable tarball containing `bin/isolver-gui`, `bin/isolver`, `README.txt`, `LICENSE.md`, `THIRD_PARTY_NOTICES.txt`, `share/doc/isolver/*`, `share/applications/isolver.desktop`, and `share/isolver/templates/*.ispot`.
  * Both `isolver-gui` and `isolver` set `INSTALL_RPATH "$ORIGIN:$ORIGIN/../lib"`.
  * Updated `apps/isolver/shell_store.cpp` (and `isolver_shell_tests`) so Linux resolves templates relative to the executable (`../share/isolver/templates`) in addition to the build/source tree.
  * `packaging/linux/README.txt` lists runtime shared library expectations (`libfontconfig1`, `libfreetype6`, `libxkbcommon0`, `libxkbcommon-x11-0`, X11/Wayland client libs, OpenGL/Mesa or software renderer) and desktop integration instructions.
* **CI (`.github/workflows/ci.yml`):**
  * Extended the `gui` job on both macOS and Linux to run CPack (`ZIP` on macOS with `codesign --verify --deep --strict`; `TGZ` on Linux with extracted tarball `--smoke` under `xvfb-run`) and upload `build/gui/dist/iSolver-*.zip` / `build/gui/dist/iSolver-*.tar.gz` via `actions/upload-artifact@v4`.

### 4. Upstream Slint 1.19.1 TimerList bug report (`61cb818`)

* Wrote [slint_timer_bug.md](slint_timer_bug.md) (not filed upstream) citing exact Slint `v1.19.1` (`5d235f5fbf237c74d18c1c6af4dd1821fe46acd0`) lines in `internal/core/timers.rs` (lines 390–393, 413–451, 512–520), minimal Rust and C++ reproduction outlines, suggested fix (skipping `t.removed` before invoking the callback in `activate_expired`), and both workarounds in `apps/isolver/app.cpp` and `apps/isolver/document.cpp`.

## Decisions and deviations

* **Memory refusal threshold (`> 100%` vs `gui.md §3.7`'s `> 95%`).** `gui.md §3.7` originally wrote refusal at `> 95%` of available memory, whereas the S3a specification sets the warning/confirmation band at `> 70%` and asks to define and implement `> 100%`. Implemented: `<= memory_warning` (70% default) builds immediately; `(memory_warning, 100%]` warns and requires explicit `Build Anyway` confirmation; `> 100%` refuses Build with `Code::kOutOfMemory` and hints. Aligning `gui.md §3.7` to `> 100%` is listed under *Doc changes needed elsewhere*.
* **AppImage omitted.** `appimagetool` is itself distributed as an AppImage that requires FUSE (unavailable inside Docker containers and many CI runners without `--appimage-extract-and-run`), and upstream bundling tools (`linuxdeploy`) publish unpinned rolling releases. Meanwhile, Slint and all solver libraries link statically into `isolver-gui`, so CPack's relocatable `.tar.gz` depends only on base desktop system libraries (`libc`, `libstdc++`, `libfontconfig`, `libfreetype`, X11/Wayland/xkbcommon) that AppImage explicitly excludes from bundling anyway. A relocatable `.tar.gz` therefore achieves the same portability cleanly and reproducibly.
* **No app icon yet.** No `.icns` or PNG icon asset exists in the repository yet, so `Info.plist` omits `CFBundleIconFile` and `isolver.desktop` omits an icon path (a placeholder comment notes where to wire `Icon=isolver` once art lands).
* **No new third-party dependencies.** All S3a features use existing dependencies, so `README.md`'s third-party table required no additions.

## Error-path table

| Path | Condition | User-facing message / UI behavior | Test |
|---|---|---|---|
| **1a. No GPU (estimate)** | `estimate()` reports `gpu_device == ""`, `gpu_used == false` | Tree estimate rows: `GPU buffer: no GPU (runs on the CPU)`, `backend: cpu`; warning note mentions `no GPU device` | `gpusolver_app_tests`: `app_error_hybrid_fallback_to_cpu`; Linux Docker gate: `u3-estimate` |
| **1a. Hybrid unavailable (build)** | Hybrid requested, GPU init fails (`_test_fail_hybrid`) | Falls back to `cpu`; log contains `hybrid unavailable (...); using cpu`; status line & Tab 1 state strip show `Hybrid unavailable ... — using cpu`; solve completes on `cpu` | `gpusolver_app_tests`: `app_error_hybrid_fallback_to_cpu` |
| **1b. Memory 70%–100%** | Estimate `> memory_warning` (70%) and `<= 100%` of available RAM | Estimate headline `too large for the available memory`; Build shows confirmation prompt `kBuildLargeMemory` (`"Tree needs ... (80% of ... available memory)"`, buttons `Cancel` / `Build Anyway`); Cancel leaves job intact; `Build Anyway` proceeds (chains after `kRebuildUnsaved` when an unsaved solve exists) | `gpusolver_app_tests`: `app_error_memory_preflight_warn_and_refuse` |
| **1b. Memory `> 100%`** | Estimate `> 100%` of available RAM | Estimate row `available: ... exceeds RAM`, headline `exceeds available memory`; Build refused (`Code::kOutOfMemory`) with status message naming size/RAM and hints (`fewer bet sizes`, narrower ranges, isomorphism, close windows); prior finished solve is preserved | `gpusolver_app_tests`: `app_error_memory_preflight_warn_and_refuse` |
| **1b. Build `std::bad_alloc`** | Allocation throws `std::bad_alloc` inside `do_build()` (`_test_fail_oom`) | Job transitions to `kFailed` (`Code::kOutOfMemory`); job status line, log, and window status bar report `out of memory` with hints; `tree.build` stays enabled and a subsequent Build succeeds | `gpusolver_app_tests`: `app_error_build_oom_not_fatal` |
| **1c. Typing invalid field** | Invalid range (`AA,KQx`), board, or bet size typed in Tab 1 | Field marked red; `can_build()` false; `build_block_reason()` reports field label and engine error (`OOP Range: ... KQx ...`); clearing error re-enables Build | `gpusolver_app_tests`: `app_error_invalid_ranges_and_spot_fields` |
| **1c. Paste invalid config** | Non-JSON garbage, wrong schema (`unknown/1`), invalid range (`AA,KQx`), or duplicate board (`QsQs2h`) pasted | Paste rejected with specific message (`gs.spot/1`, `OOP Range` + `KQx`, `Board`); working spot unchanged | `gpusolver_app_tests`: `app_error_invalid_ranges_and_spot_fields` |
| **1c. Open non-JSON file** | `File ▸ Open…` on non-JSON `.ispot` | Fails with `Code::kParseError` (`JSON` parse error message); existing windows unaffected (launch-time open errors shown in first window's status bar) | `gpusolver_app_tests`: `app_error_invalid_ranges_and_spot_fields` |
| **1c. Open `.ispot` with invalid range** | Valid JSON `.ispot` containing `AA,KQx` | Opens for editing with `range.oop` red; `can_build()` false; `tree.build` returns `Code::kInvalidArgument` with `KQx` in status bar and leaves job empty; fixing the range allows Build to succeed | `gpusolver_app_tests`: `app_error_invalid_ranges_and_spot_fields` |
| **1d. `.isol` wrong magic** | File header lacks `GSOL` magic | Opens browse window on Browser tab; `OpenSolutionPanel` & status bar show `Cannot open ... not a gs.sol file`; `file.edit_as_new` disabled; closes without prompt | `gpusolver_app_tests`: `app_error_corrupt_and_unsupported_isol` |
| **1d. `.isol` truncated header** | File truncated to 24 bytes | `OpenSolutionPanel` & status bar show `Cannot open ... truncated header`; closes cleanly | `gpusolver_app_tests`: `app_error_corrupt_and_unsupported_isol` |
| **1d. `.isol` truncated body** | Header intact, payload truncated mid-file | `OpenSolutionPanel` & status bar show `Cannot open ... lies outside the file`; closes cleanly | `gpusolver_app_tests`: `app_error_corrupt_and_unsupported_isol` |
| **1d. `.isol` corrupt zstd section** | Bit-flipped zstd-compressed `strategy/*` chunk | `probe_solution` succeeds, `solution_open` fails decompression; shows `Cannot open ... zstd`; closes cleanly | `gpusolver_app_tests`: `app_error_corrupt_and_unsupported_isol` |
| **1d. `.isol` corrupt tree fingerprint** | Bit-flipped reserved byte in `tree` section | `solution_open` fails fingerprint verification; shows `Cannot open ... fingerprint`; closes cleanly | `gpusolver_app_tests`: `app_error_corrupt_and_unsupported_isol` |
| **1d. `.isol` future version** | Header format version set to `99` | Fails with `Cannot open ... unsupported gs.sol version 99`; app remains usable and opens valid `golden_turn.isol` afterwards | `gpusolver_app_tests`: `app_error_corrupt_and_unsupported_isol` |

## Packaging commands

### macOS (Apple Silicon / Intel)

```sh
cmake --preset macos -B build/gui -G Ninja -DGPUSOLVER_BUILD_GUI=ON
cmake --build build/gui --target isolver_gui isolver
cpack --config build/gui/CPackConfig.cmake -G ZIP -B build/gui/dist
```

* Signing identity override (for Developer ID release builds): pass `-DGPUSOLVER_CODESIGN_IDENTITY="Developer ID Application: ..."` and `-DGPUSOLVER_CODESIGN_HARDENED_RUNTIME=ON` at configure time.
* Notarization hook: `packaging/macos/notarize.sh build/gui/dist/iSolver-0.1.0-macOS-arm64.zip` (documented stub with `notarytool` / `stapler` steps).

### Linux (relocatable tarball)

```sh
cmake --preset linux-clang -B build/gui -G Ninja -DGPUSOLVER_BUILD_GUI=ON
cmake --build build/gui --target isolver_gui isolver
cpack --config build/gui/CPackConfig.cmake -G TGZ -B build/gui/dist
```

## Verification results

All checks below ran on branch `s3/a` (macOS host: Apple M4 Pro, macOS 26 / Darwin 25.6, AppleClang + Metal 3.2 offline shaders, Rust 1.96.0; Linux Docker: local `gpusolver-gui:24.04` arm64 image, Clang 18.1.3, Rust 1.100.1, `xvfb-run`).

| Check | Command / scope | Result |
|---|---|---|
| **macOS core + CLI + app CTest** | `ctest --preset macos --output-on-failure` | **21/21 passed, 1 skipped** (`gpusolver_schema_validate`, no python `jsonschema`), 52.42 s (`gpusolver_app_tests`: **136/136 passed** in 3.86 s; `gpusolver_app_include_check`: passed; 0 compiler warnings) |
| **macOS GUI build CTest** | `ctest --test-dir build/gui --output-on-failure` | **24/24 passed, 1 skipped** (`gpusolver_schema_validate`), 52.06 s (`isolver_shell_tests`: **8/8 passed** including `shell_about_info`; `isolver_components_input` & `gallery`: passed; `gpusolver_app_tests`: 136/136 passed) |
| **macOS GUI smoke** | `build/gui/iSolver.app/Contents/MacOS/iSolver --smoke` | `SMOKE PASS  document window, 2 grid update(s), state running` |
| **macOS GUI gate (stub)** | `build/gui/iSolver.app/Contents/MacOS/iSolver --engine hu_postflop_stub --gate /tmp/s3a-gate` | **96/96 PASS, 0 FAIL**, 44 s (`GATE about PASS About iSolver (0.1.0 (df54fe7), PolyForm + Required Notice, 6 third-party notices, Slint AboutSlint)`) |
| **macOS GUI e2e (real Metal/hybrid)** | `build/gui/iSolver.app/Contents/MacOS/iSolver --e2e /tmp/s3a-e2e` | **0 failures**, 12 s; 449 iterations, `0.093%` pot, backend `hybrid (CPU + Apple M4 Pro)`, root EV OOP `30.6864` / IP `24.3136` (sum `55.0000`), saved `9,082,559` bytes, reopened max diff `0.000001` |
| **macOS package (`ZIP`)** | `cpack -G ZIP` -> `iSolver-0.1.0-macOS-arm64.zip` (**17 MB**) | Extracted cleanly into `/tmp/s3a-mac-verify`: contains `iSolver.app` (with `Contents/Resources/{LICENSE.md,THIRD_PARTY_NOTICES.txt,Templates/*.ispot}`), `bin/isolver`, `LICENSE.md`, `THIRD_PARTY_NOTICES.txt`. `otool -L` links only Apple system frameworks/libs. `codesign --verify --deep --strict --verbose=2` passed (`valid on disk`, `satisfies its Designated Requirement`) on both `iSolver.app` and `bin/isolver`. `spctl -a -vv -t execute` reported `rejected` (expected for unnotarized ad-hoc signature). Extracted `iSolver.app --smoke`: `SMOKE PASS`. Extracted `bin/isolver --version`: `isolver 0.1.0`. |
| **Linux Docker CTest (arm64)** | `gpusolver-gui:24.04` (`/tmp/build-gui`, `ctest -R "gpusolver_app\|isolver"`) | **15/15 passed** |
| **Linux Docker package (`TGZ`, arm64)** | `cpack -G TGZ` -> `iSolver-0.1.0-Linux-aarch64.tar.gz` (**27 MB**) | Extracted into clean dir: contains only `bin/{isolver-gui,isolver}`, `README.txt`, `LICENSE.md`, `THIRD_PARTY_NOTICES.txt`, `share/doc/isolver/*`, `share/applications/isolver.desktop`, `share/isolver/templates/*.ispot`. `readelf -d`: `RUNPATH: [$ORIGIN:$ORIGIN/../lib]` on both binaries. `ldd`: standard system libs only (`libfontconfig`, `libfreetype`, `libstdc++`, `libgcc_s`, `libm`, `libc` + transitive font libs). Extracted `xvfb-run isolver-gui --smoke`: `SMOKE PASS`. Extracted `xvfb-run isolver-gui --engine hu_postflop_stub --gate`: **94/94 PASS, 0 FAIL** (`GATE about PASS`, `u3-estimate`: `GPU buffer no GPU (runs on the CPU); backend cpu`). |
| **Hygiene** | `~/Documents/iSolver` & process check | `~/Documents/iSolver` does not exist; no `iSolver` process left running |

*Note on the known S1 `tooltip` gate flake:* during an earlier macOS gate run in this session, `tooltip` failed once (`0 pixels changed`, the same timing flake recorded in [gui_s2_integration.md](gui_s2_integration.md)); re-running passed `tooltip` (`2514 pixels changed`) with 96/96 PASS.

## Open issues

1. **Application icon.** `iSolver.app` and `isolver.desktop` do not ship a custom icon yet (`CFBundleIconFile` and `Icon=` are left unset until artwork is added).
2. **Transitive Rust crate license audit.** `packaging/THIRD_PARTY_NOTICES.txt` covers all direct third-party dependencies from `README.md` (including Slint's Royalty-Free License 2.0). Before a public binary release, generating a full Cargo transitive crate attribution file (e.g. via `cargo-about` or `cargo-license`) for statically linked `libslint_cpp.a` dependencies is recommended.
3. **macOS notarization.** Currently ad-hoc signed (`GPUSOLVER_CODESIGN_IDENTITY="-"`), so Gatekeeper (`spctl`) reports `rejected`. Signed + notarized releases require an Apple Developer ID certificate and running `packaging/macos/notarize.sh`.
4. **Linux x86-64 tarball verification.** Local Docker testing ran on `aarch64` (`gpusolver-gui:24.04`); x86-64 packaging and smoke are exercised by the GitHub Actions `ubuntu-24.04` `gui` job.
5. **Known S1 `tooltip` gate flake.** Unchanged from S2; occasionally reports `0 pixels changed` under CPU load on macOS.
6. **Remaining S3 / I1 items (out of scope for S3a).** Performance measurements, memory/FPS benchmarks, G-QoS, and S4 items belong to subsequent packages.

## Doc changes needed elsewhere

These files were intentionally not edited in S3a and should be updated when S3 integrates:

* **`README.md`:** add a Packaging / Releases subsection pointing to the CPack commands (`ZIP` on macOS, `TGZ` on Linux), note ad-hoc signing vs `GPUSOLVER_CODESIGN_IDENTITY`, and mention `packaging/macos/notarize.sh`.
* **`docs/design/gui.md`:**
  * Update §3.7 memory policy refusal threshold from `> 95%` to `> 100%` (matching the `> 70%` warning + confirmation, `> 100%` refusal implementation) and note runtime `std::bad_alloc` handling during Build.
  * Update §6.2 row **I1** and the R3.4 status table row **S3** to reflect S3a completion (error paths, About dialog, macOS `.app`/`.zip`, Linux `.tar.gz`, CI upload, and `slint_timer_bug.md`), leaving measurement items for S3b.
* **`docs/design/multiplatform.md`:** update §7 (CI) to note that the `gui` job builds and uploads macOS `.zip` and Linux `.tar.gz` artifacts, and document the Linux relocatable tarball layout (`$ORIGIN` RPATH, `packaging/linux/README.txt`, why AppImage was not added).
* **`docs/design/gui_contracts.md`:** record the new `Prompt::Kind::kBuildLargeMemory` / `Answer::kBuildAnyway` prompt and `WorkspaceEnv::preflight_estimate` hook in the workspace contract.
