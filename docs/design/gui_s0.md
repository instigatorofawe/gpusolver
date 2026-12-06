# GUI wave S0: Slint integration, contracts, prototype, feature gate (2026-12-06)

S0 is the first wave of gui.md revision 3 (R3.4). This file records what was built, what was measured
and which Slint features pass the gate, per platform. The S0 scope is macOS and Linux, since Windows is
deprioritized (gui.md decision 7). The contracts are in [gui_contracts.md](gui_contracts.md).

**Status.**

* **Build.** The GUI builds behind `GPUSOLVER_BUILD_GUI` on macOS arm64 and Linux arm64 (Docker), and CI
  builds it on macos-26 and ubuntu-24.04.
* **Prototype.** It renders the strategy grid live from a real solve on both platforms.
* **Gate.** Every checked feature passes on both platforms (§4).
* **Not measured: on-screen frame times on macOS.** The screen was locked during this session, so AppKit
  never redrew the window. §3.2 gives the offscreen numbers that stand in for them, and the command to
  rerun.

## 1. Build integration

| Item | Result |
|---|---|
| Option | `GPUSOLVER_BUILD_GUI`, default OFF, in `cmake/GpusolverGui.cmake`. `CMakeLists.txt` has a one-line `include(GpusolverGui)` |
| App core | `gpusolver_app` (C3′) and its tests are built **whenever the API is on**, with or without the GUI. They need no Rust and no Slint, so the normal CI jobs run them too (`gpusolver_app_tests`, `gpusolver_app_include_check`) |
| Slint | FetchContent, `GIT_TAG v1.19.1` (`GPUSOLVER_SLINT_TAG` overrides it), shallow, `SOURCE_SUBDIR api/cpp`, built with `SLINT_FEATURE_INTERPRETER`, `SYSTEM_TRAY` and `TESTING` off. It links **statically** (see below) |
| Target | `isolver_gui`: `iSolver.app` on macOS (bundle id `dev.gpusolver.isolver`, `apps/isolver/Info.plist.in`), `isolver-gui` on Linux. The `.slint` files compile through `slint_target_sources(... EDITION 1.19)` |
| Rust | Slint 1.19 needs Rust ≥ 1.95. Tested with rustc 1.96 (Mac) and 1.100.1 (Docker) |
| Build time (Slint from scratch) | macOS M-series, 12 cores: 1 min 48 s. Linux arm64 Docker, 4 CPUs at `-j4`: about 3.5 min for the whole project including Slint |
| Size | Release, unstripped: `iSolver` 34 MB on macOS and `isolver-gui` 65 MB on Linux arm64. Corrosion's target dir (`build/<dir>/cargo`) is 1.3–1.7 GB |
| Linux image | `apps/isolver/docker/Dockerfile` (`gpusolver-gui:24.04`, derived from `gpusolver-dev:24.04`) adds rustup, fontconfig, xkbcommon, Xvfb, Mesa and DejaVu fonts |
| CI | New job `gui` in `.github/workflows/ci.yml` on macos-26 and ubuntu-24.04. It installs Rust and the Slint dependencies and caches the cargo registry and `build/gui/cargo` (key: OS, arch, Slint tag, rustc version). It builds `isolver_gui` and `gpusolver_app_tests`, then runs `ctest -R gpusolver_app`. On Linux it also runs the gallery and the feature gate under Xvfb on the stub engine; the gate exits 1 on any failed check. No timing assertions |

**Static linking and its two link fixes.** Linking Slint statically keeps the `.app` and the Linux binary
self-contained: no `libslint_cpp.dylib` / `.so` to place and no rpath. Corrosion reports only the empty
crate's native libraries, and Slint's CMake adds the Rust dependencies' frameworks on iOS only. So
`GpusolverGui.cmake` adds the missing libraries itself:

* **macOS.** AppKit, CoreGraphics, CoreText, CoreVideo, Metal, OpenGL, QuartzCore and related
  frameworks, plus `objc` and `iconv`.
* **Linux.** `fontconfig` through pkg-config. X11, Wayland, xkbcommon and GL are dlopened at run time.

**Compiler flags.** `isolver_gui` uses `-Wall -Wextra` but not the project's `-Wpedantic` set, because
Slint's generated headers use anonymous structs. `gpusolver_app` keeps the full project flags.

## 2. Contracts

The C3′ API (13 headers in `src/app/`, 36 unit tests) and the C10′ component interfaces (7 components, 3
windows) are in [gui_contracts.md](gui_contracts.md). In summary:

* **C3′ depends on `gs::api` and std only.** A ctest check enforces it.
* **JobModel** follows C8 and polls at 10 Hz while a job is active (D5).
* **BrowserModel** queries on its own thread, latest-wins with `cancel_before` (D7), with one
  `navigate` per request (D35). The 169-cell grid model is built on that thread.
* **C10′ components receive display-ready data.** The bands of all 169 cells are one flat model, updated
  in place.

## 3. Prototype

`isolver_gui` opens one Spot window and solves the S3 spot (`schemas/examples/S3_QsJh2h.ispot`, flop
QsJh2h, pot 55, stacks 975) through `gs::api`: Build, then Go. The solver runs on the engine's own threads.

* **Polling.** A `slint::Timer` polls the `JobModel` every 100 ms (D5).
* **Refresh.** When the iteration has moved and no query is outstanding, the controller asks the
  `BrowserModel` to refresh the current node.
* **Query thread.** The query waits for the next batch boundary, builds the `GridModel` there, and posts
  back with `slint::invoke_from_event_loop`.
* **UI thread.** `GridAdapter::apply` converts the grid model to `GridCellData` and `GridBandData` and
  calls `set_row_data` only for rows that changed.

The window also has:

* a menu bar generated from the command catalog;
* a toolbar with Build, Go, Stop, a status line, the node field and a Shortcuts button;
* the strategy grid, plus a node info panel, view-mode buttons, an action table, the combo detail, the
  action summary chips and bar, and a log strip.

Command-line options: `--measure S`, `--gate DIR`, `--gallery`, `--snapshot`, `--report`, `--auto-quit`,
`--backend`, `--threads` and `--engine`. `isolver-gui --help` lists them.

### 3.1 Method

`FrameProbe` (`apps/isolver/frame_probe.cpp`) uses `slint::Window::set_rendering_notifier`, which the
FemtoVG renderer supports and the software renderer does not. It records:

| Metric | What it measures |
|---|---|
| Frame interval | Time between consecutive `BeforeRendering` events. While measuring, the window shows an animated strip (`frame-probe`, driven by `animation-tick()`), so Slint redraws every frame and the interval shows whether the UI thread keeps up |
| Render (CPU) | `BeforeRendering` → `AfterRendering`: scene traversal and GL command submission. The buffer swap comes after it |
| Grid update (UI) | `GridAdapter::apply` plus the other property sets for one new snapshot, on the UI thread |
| Refresh latency | `BrowserModel` request → answer. It includes the wait for the solver's batch boundary |

* **Window.** The measurement starts 1 s after the solve enters Running and lasts 5 s (`--measure 5`,
  kept short as the task asked).
* **Stop target.** A near-zero target keeps the solver running throughout.
* **Offscreen fallback.** If no frame arrives within 300 ms, the window is not being composited (on
  macOS: a locked screen, a minimised window or one fully covered). The probe then renders through
  `take_snapshot()` every 16 ms and records that duration as well. The rendering notifier still fires for
  these renders, so "render (CPU)" stays comparable. The frame interval then only reflects the 16 ms pump.

### 3.2 Results (ms; 5 s windows while solving)

| Platform | Renderer | Solver | Frames/s | Frame interval p50 / p95 | Render CPU p50 / p95 | Grid update p50 / p95 | Refresh latency p50 / p95 |
|---|---|---|---|---|---|---|---|
| macOS 26.7.3, M-series (12 cores), **offscreen** | FemtoVG / OpenGL | hybrid (Metal), 12 threads, 36 ms/iteration | 53 (pump-bound) | 17.9 / 18.4 | **1.47 / 3.01** | 0.20 / 0.26 | 79 / 109 |
| Linux arm64 (Docker, 4 vCPU), Xvfb, Mesa llvmpipe | FemtoVG / OpenGL (software GL) | cpu, 4 threads, 129 ms/iteration | 52.3 | **18.5 / 24.8** | 5.35 / 8.98 | 0.28 / 0.45 | 85 / 155 |
| Same, solver at 3 threads | same | cpu, 3 threads | 50.2 | 20.5 / 23.4 | 3.91 / 6.81 | 0.30 / 0.41 | 71 / 119 |

On macOS, "snapshot (render + readback)" was 4.95 / 10.7 ms; the readback is the extra cost. The raw
reports are `measure.txt` in the screenshot folders (§5).

What this shows:

* **Rendering the grid is cheap.** 169 cells, their bands (at most 2 per in-range cell at this node, 8
  in general), labels and outlines take 1.5 ms of CPU
  per frame on the Mac (p95 3 ms), well inside a 16.7 ms frame. gui.md R3.3's fallback (drawing the
  grid into a `SharedPixelBuffer`) is not needed.
* **Applying a 10 Hz update costs 0.2–0.3 ms on the UI thread.** In-place `set_row_data` on the flat
  models is enough, and no diffing beyond equality checks is needed.
* **Linux under Xvfb with software GL holds about 52 fps, with p95 under 25 ms, while all 4 vCPUs
  solve.** That is the worst case: llvmpipe rasterises on the same CPUs the solver uses. Giving the
  solver one thread fewer barely changes it. On a GPU desktop the render cost is the Mac-like figure.
* **About 8 grid updates per second reach the UI.** The 10 Hz poll is capped by the query latency: a
  node query waits for the solver's next batch boundary, 36 ms on macOS hybrid and 129 ms on Linux cpu
  here.

**Not measured: on-screen frame intervals on macOS (vsync, ProMotion) and on a real Linux desktop.**

* **macOS.** The screen was locked for the whole session (`CGSSessionScreenIsLocked = Yes`). Run this in
  an unlocked session; the probe reports "on screen" when frames arrive:
  `build/gui/iSolver.app/Contents/MacOS/iSolver --measure 5`
* **Linux.** The task rules out running GUI programs on the Linux box, so a GPU Linux desktop was not
  available.

## 4. Feature gate (gui.md R3.4: multi-window, menus, shortcuts, tables, text input)

`isolver-gui --gate DIR` drives the running prototype through Slint's public API: it creates windows,
dispatches key events with `Window::dispatch_key_press_event` and `dispatch_key_release_event`, dispatches
pointer clicks with `dispatch_pointer_move_event`, `dispatch_pointer_press_event` and
`dispatch_pointer_release_event` (at coordinates the windows export as `out` properties), and takes
snapshots. It checks the effects in C++. Every check goes through the real input path (hit-testing,
`TouchArea`, the std-widget's own handlers); none invokes a C++-registered callback directly. Slint's testing API (`SLINT_FEATURE_TESTING`)
is experimental, so the gate does not use it. One step runs per 400 ms timer tick, so Slint renders and
processes events between steps.

| Check | What is exercised | macOS 26 (arm64) | Linux arm64 (Xvfb) |
|---|---|---|---|
| Multiple windows | Two `ComponentHandle`s, SpotWindow and ShortcutsWindow, shown together. One is hidden and the other stays, with the event loop alive | PASS | PASS |
| Menu bar | `MenuBar` with 7 menus generated from the command catalog (`[[MenuEntry]]` models with sections and separators), plus `role: about / preferences / quit` items | PASS: a **native NSMenu**, built without errors after fix 2 below. Slint's muda adapter moves the role items into the app menu. The menu bar is outside the window, so it is not in the snapshot | PASS: drawn by Slint inside the window (`gate_spot.png`) |
| Menu shortcuts | `MenuItem.shortcut` from `Keys::from_parts`. Alt + Control + 3 is dispatched and reaches `view.mode.ev` | PASS for the synthetic key path. The real-keyboard path goes through NSMenu's key equivalent (⌥⌘3 shown in the menu) and needs an interactive session (§6) | PASS |
| Bare-key shortcuts | `KeyBinding` in the browser's `FocusScope`: `2` → `take-action(1)`, Backspace → `nav.up`, Escape → `browser.escape` | PASS | PASS |
| Table views | `StandardTableView` with 42 rows (the whole catalog) and column headers. The action table also runs in the Spot window | PASS | PASS |
| Table sort | A pointer click on the "Menu" header gives `sort-ascending(0)`, a second click `sort-descending(0)`; both reach C++ (`sort:0+`, `sort:0-`) | PASS | PASS |
| Text input | Tab focuses the Shortcuts filter `LineEdit`; typing `nav` filters to 12 rows. In the Spot window, `focus-node-field()`, then `X` and Return give `node-entered("X")`, which navigates to `r:0:c` | PASS | PASS |
| Pointer to C++ | A pointer click at the centre of AJs goes through `StrategyGrid`'s `TouchArea` and its `cell-at()` hit-test to `cell-clicked(3)`. The controller pins the cell (`pinned-cell` 3, accent outline in `gate_spot.png`) and fills the combo detail (4 rows). Escape then clears the pin (`pinned-cell` −1) | PASS | PASS |
| Dark theme | `Palette.color-scheme = dark` in `init` | PASS | PASS, after the fix below |

**Problems found, and the workarounds now in the code.**

1. **macOS: a static Slint does not link.** The Rust dependencies' frameworks are missing. Workaround:
   the list in `GpusolverGui.cmake` (§1).
2. **macOS: launch crash in `-[NSMenu insertItem:atIndex:]`** ("index <= [_itemArray count]").
   * The C++ code default-initialised a generated struct: `MenuEntry e;`.
   * `slint::Keys() = default` wraps a C struct with `bool` modifier flags, so default-initialisation
     leaves them indeterminate. The menu entry got a garbage, non-empty `Keys`.
   * muda could not convert it to an accelerator ("Couldn't recognize "" as a valid key"), so creating
     the native item failed.
   * Slint's `update_menu_branch` ignores that error (`let _ = menu.insert(..)`) and inserts the next
     items at positions past the end, which makes AppKit throw.
   * Workaround: value-initialise generated structs (`MenuEntry e{};`, gui_contracts.md §3.1 rule 4).
   * Upstream: the Slint C++ `Keys` default constructor should zero its flags, and the muda adapter
     should not skip failed inserts. Both are worth reporting to Slint.
3. **Linux: `fontconfig` is missing from the link of a static Slint.** Workaround: pkg-config (§1).
4. **Linux: light std-widgets on the dark theme.** Without an XDG desktop portal (Xvfb, containers,
   minimal window managers), Slint's Fluent style falls back to light. Every window now sets
   `Palette.color-scheme = ColorScheme.dark` in `init`. Slint also logs "Error watching for xdg desktop
   settings" once; this is harmless.
5. **Bare keys in menus.** A menu accelerator fires even while a text field has focus, which violates
   U1-4. So 1–9, ⌫ and Space are `KeyBinding`s in the browser's `FocusScope`, and their menu items show
   the key in the title text only ("Up One Node    ⌫").

Not checked in S0, for S1: context menus (`ContextMenuArea`), tooltips, drag and drop, file dialogs,
window state restore, and a real-keyboard pass over every menu shortcut on macOS. No file-dialog API
turned up in Slint's sources. S1 needs one for Open and Save, so it should plan for a platform dialog
or a small C++ helper.

## 5. Screenshots and raw reports

These are not committed. They are in `/private/tmp/claude-501/s/590796259784/scratchpad/s0/`.

| File | Contents |
|---|---|
| `mac/prototype_macos.png`, `linux/prototype_linux.png` | Spot window at the end of the 5 s measurement (S3 flop root, OOP to act, Bet 18 / Check bands) |
| `mac/gate_spot.png`, `linux/gate_spot.png` | Spot window after the gate's pointer click on AJs: the pin outline and the AJs combo detail. On Linux it also shows the in-window menu bar |
| `mac/gate_shortcuts.png`, `linux/gate_shortcuts.png` | ShortcutsWindow (StandardTableView), the second window |
| `mac/gallery_macos.png`, `linux/gallery_linux.png` | Gallery: every C10′ component with stub-engine data |
| `*/measure.txt`, `*/gate.txt`, `*/stub/gate.txt` | Raw probe and gate output (real solve; stub engine) |

To reproduce on macOS:

```
cmake --preset macos -B build/gui -G Ninja -DGPUSOLVER_BUILD_GUI=ON && cmake --build build/gui --target isolver_gui
build/gui/iSolver.app/Contents/MacOS/iSolver --measure 5 --snapshot /tmp/p.png
build/gui/iSolver.app/Contents/MacOS/iSolver --gate /tmp/gate
```

To reproduce on Linux, use the same commands under `xvfb-run -a -s "-screen 0 1600x1000x24"` with
`build/gui/isolver-gui`. The Docker image comes from `docker build -t gpusolver-gui:24.04
apps/isolver/docker`.

## 6. Deviations, doc issues and open items

* **gui.md R3.2 says Slint comes via FetchContent `release/1`.** That is a moving branch. S0 pins the tag
  `v1.19.1`, as the task asks, for reproducible builds and CI caches. gui.md should say "a pinned 1.x
  tag" (not edited here).
* **gui.md R3.4's S0 row still says "60 fps … on macOS, Linux and Windows" and "verified on all three
  platforms".** Decision 7 (2026-12-06) moved Windows out of S0–S2, so the row should read "macOS and
  Linux". gui.md was not edited here.
* **gui.md R3.2 says the Rust toolchain is "installed … on the Linux box".** S0 did not use the box: no
  GUI runs are allowed there. Linux was covered by the arm64 Docker image and by CI on ubuntu-24.04.
  Linux x86-64 is verified by CI only.
* **60 fps on screen.** The render cost supports it with a large margin (1.5 ms per frame). The on-screen
  vsync interval is unmeasured on macOS (locked screen) and on a GPU Linux desktop. Rerun
  `--measure 5` in an interactive session; it takes a few seconds.
* **Native menu shortcuts on macOS need a real-keyboard check.** The synthetic dispatch does not go
  through NSMenu key equivalents.
* **Slint attribution.** Slint's royalty-free licence asks for an "About Slint" notice. S1's About box
  has to include it (gui.md R3.4, S1).
* **G-QoS (R3.1, §3.6).** The probe here is the start of `tools/gqos`. Thread priorities (solver one
  level below the UI) are not set yet, because they are platform-layer work. The Linux numbers above show
  that even without them, a 4-thread solve on 4 vCPUs keeps the UI at about 52 fps under software GL.

## 7. Review fixes (round 1)

| Finding | Verdict | Fix |
|---|---|---|
| **BrowserModel: an in-flight answer overwrote a later view change** (`browser_model.cpp`) | Confirmed. A view change that needs no new fields (Strategy ↔ Range, grid seat, units, palette, band order) takes no new epoch, so the late answer, whose grid the query thread built with the old `GridOptions`, was still "latest" and replaced the re-derived grid. While solving a query is in flight most of the time, so such clicks flickered back, and after the last refresh the wrong grid stayed | `set_view` / `set_appearance` bump a view generation; an answer built under an older generation gets its grid re-derived on the UI thread when applied. A related case found while fixing it: a switch to a value mode while a strategy-only refresh was pending sent no query (it compared against the snapshot's fields), so the answer arrived without values. `set_view` now compares against the pending query's fields. Test `app_browser_view_change_during_query` (fails 6 checks without the fix) |
| **Gate: `table-sort` and `cell-click` invoked the C++ callbacks directly** (`gate.cpp`) | Confirmed: neither exercised the header click nor the grid's `TouchArea` / `cell-at()` | The gate now dispatches pointer events: two clicks on the table header (`sort-ascending(0)`, then `sort-descending(0)`) and a click at the centre of AJs, at coordinates the windows export (`table-x/y/width`, `grid-x/y/width/height`). `cell-click` also checks `pinned-cell`, and a new `cell-unpin` check presses Escape. §4 updated |
| **Pin outline never shown** (`spot_window.slint`) | Confirmed | `SpotWindow.pinned-cell` bound to the grid; the controller sets it on `cell-clicked` and clears it on `browser.escape`. Visible in `gate_spot.png` |
| **bb unit ignored the spot's big blind** (`controller.cpp`) | Confirmed (latent: every example spot has bb 2) | `gs::app::spot_big_blind()` reads `game.bb` (gs.spot/1 or gs.spotdoc/1). `BrowserModel::set_source` takes it from the solution's spot, and the controller seeds it from the loaded file. Tests `app_format_spot_big_blind`, `app_browser_big_blind_from_spot` |

Re-verification after the fixes:

* **macOS arm64, `macos` preset:** ctest 17 of 17 (schema validation skipped), app tests 36 of 36.
  `build/gui` (GUI on): `isolver_gui` builds, ctest `-R gpusolver_app` passes. Gate, real solve: 12 PASS,
  0 FAIL; stub engine: 12 PASS, 0 FAIL. Gallery runs.
* **Linux arm64, Docker `gpusolver-gui:24.04`, clang 18, GUI on:** ctest 17 of 17 (schema validation
  skipped), app tests 36 of 36. Under Xvfb: gate with a real solve (3 threads) 12 PASS, 0 FAIL, exit 0;
  gate on the stub engine (the CI configuration) 12 PASS, exit 0; gallery exit 0.
* No frame-time measurements were repeated: the changes do not touch the render path.

