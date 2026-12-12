# iSolver: GUI design (PioSolver UX, suite-ready)

Status: design, revision 3, 2026-12-05 (toolkit switched to Slint; see "Revision 3" below, which overrides the Swift-specific parts). Delivery: S0, S1, S2 and S3a done 2026-12-06; S3b / S3c measured on macOS and on Linux / CUDA 2026-12-07 (gui_s3b.md; the Linux half merged as 6fdbe1bd); UX-2a design tokens done 2026-12-07 (ux_tokens.md) (R3.4). The v0.2 engine is complete: wave A (W1, E6, E7b, E9; v02_wave_a.md), wave B (E7c, E8, E2b; v02_wave_b.md), E10 node locking (v02_e10_integration.md) and E8b / E10b (v02_e8b_e10b.md), plus E14 (e14_canon.md). The layout packages L1–L4 are done 2026-12-07 (ui_layout_plan.md, decision 16; integrations ui_l1_l3_integration.md and ui_l2_l4_integration.md): Pio's layouts, every screen on the design tokens, Light the default theme. The Browser follow-up (ui_browser_followup.md): combo tiles in Pio's 3 x 4 offsuit layout, no Pio name in app labels, and Pio 3.8's bet size in % of pot, action-box hover line, selection ring and S+R / Eq / Blockers labels. The v0.2 UI packages (§6.3) are done (merged 2026-12-08, b24a739b; ui_v02_integration.md), so v0.2 is complete; the unified app (UA1-UA7, unified_app.md, merged 2026-12-09 to 2026-12-11) builds on them. Not scheduled for the GUI: PLO views (PL7, designed and deferred; plo_ui.md). Revision 2: This document replaces docs/design/gui_scope.md (Slint scope) as the
GUI design. It keeps gui_scope's version split (v0.1 MVP, v0.2 Pio parity, v0.3+), switches the toolkit to
SwiftUI and re-plans the engine gaps and work packages. Research and design only; nothing in the repo was
changed. Revision 2 addresses an adversarial review; each finding and its resolution is in Appendix A.

**User decisions (2026-12-05), applied in this revision; they override anything below that disagrees:**
1. **Pio verification:** best guesses from screenshots and videos available on the web are enough. The
   §2.14 checklist is worked through from those in W0; no Windows VM.
2. **No speed/smoothness trade-off.** The main thread needs about 1% of one core. That is a scheduling
   priority problem, not a core-count problem. The solver uses all cores one QoS level below the UI (§3.6).
   G-QoS is a verification test, and a failure is a bug to fix, not a user choice.
   *Measured in S3b (gui_s3b.md):* it holds on S3-sized arenas; on S4 the frame interval while solving is
   about 40 ms at p95. **User decision 2026-12-07 (decision 19):** the Default profile keeps all cores and
   that is accepted for large arenas.
3. **Pio tree configuration in v0.1:** Pio's size expressions, Pio's "% of starting stack" all-in threshold,
   Pio's global tree options and import/export of Pio's tree configuration text (E4, E4b).
4. **Rake is supported:** % of pot with a cap, in every backend, validated against postflop-solver (E15).
5. **Name: iSolver.** URL scheme `isolver://`, file extensions `.ispot` (spot) and `.isol` (solution),
   library folder `~/Documents/iSolver`. Internal schema ids (`gs.spot/2`, `gs.sol/2` since MC0b; `/1` before)
   and the repo name stay as they are.

## Revision 3 (2026-12-05): Slint, on macOS, Linux and Windows

**User decisions (2026-12-05), which override everything below that disagrees:**

6. **Toolkit: Slint (C++ API), replacing SwiftUI.** The GUI ships on macOS, Linux and Windows. The
   user chose Slint over the alternatives considered (Qt 6, wxWidgets, Dear ImGui). The license is a
   non-issue for personal use (see gui_scope.md §2, in git history at `5de7846^`).
7. **Windows is supported**, for the engine and the GUI (docs/design/multiplatform.md). **Deprioritized 2026-12-06:** S0–S2 target macOS and Linux;
   Windows follows with multiplatform.md's P5, and the code avoids needless POSIX-only assumptions meanwhile.
8. **Order:** the multi-platform / CUDA phases (multiplatform.md §8) come before the GUI waves. **Changed
   2026-12-06:** S0 runs alongside P2b, P3 and P4a.

**User decisions (2026-12-06 / 2026-12-07), applied below; they override anything earlier that disagrees:**

9. **Browse-only open accepted for v0.2 memory criterion (§3.7, §6.3).** E7b's `kLoadBrowseOnly` cuts
   accounted / committed memory by 48% on S3 (969 MB vs 1,864 MB; probe 1,022 vs 2,007 MB, −49%), while
   resident memory (RSS) is unchanged (~991 vs 992 MB on macOS; Linux behaves the same by the same mmap
   argument, not measured) because a default open never touches the regret pages. Accepted as meeting the
   v0.2 ≥ 30% memory criterion.
10. **Full saves stay full-precision f32 (§3.8).** S3 Full save size (~730 MiB at 3 iterations, 937 MiB at 5)
    is expected. The streaming state writer for Full-save peak memory (S3 2.0 → 3.4 GB, `v02_e7b.md §3`, open
    issue 4) stays a wave-A follow-up, not scheduled. *Amended 2026-12-07 (decision 18):* an opt-in 16-bit
    storage option for the `cpu` path follows after v0.2; f32 stays the default, and the format will be recorded
    in saves.
11. **v0.2 scope additions: E7c and E10 (§4, §6.3, §6.4).** E7b's follow-ups are wanted in v0.2 as a new
    package **E7c** (0.5 cycles: hybrid continuation of Full saves ~0.25–0.3, public `Solution::save` / Save As
    ~0.125, `JobCore` `build_from_file` errors via `Progress` ~0.125; note that `Progress::iteration` showing
    the saved iteration at `kReady` was also requested and already landed in wave A integration `6114d2f`).
    **E10** (node locking engine) moves from v0.3 into **v0.2** per the user's order, and **U11** (Node Locking
    UI) moves with it (user, 2026-12-07), so v0.2 ships node locking usable from the app.
12. **UX consistency sprint after the current functional round (S3b and wave B), in parallel with wave B's
    later packages where files don't overlap (supersedes §2.13 and D31).** Build a three-tier design-token
    system (`primitive -> semantic -> component styles`; no raw `px` or `#hex` literals outside token files,
    enforced by a CI lint), a small fixed set of text levels, and colours consistent with PioSolver: Pio's
    actual action colours and heat maps, a Pio-like light theme as the default, and an optional dark theme
    (colours sourced from public screenshots). Reason: Pio users recognise the colours at first glance; tokens
    keep screens consistent and are lint-checked. This supersedes §2.13's "Pio's semantics, hues are ours" and
    D31's default palette; §2.13's table will be replaced by the sprint's token sheet.
    *Status 2026-12-07:* the token sheet is approved and step 2a (tokens, Warm palette with per-action label
    ink, red–green heat, type scale, `ThemeSync`, the `isolver_token_lint` ratchet) is merged
    ([ux_tokens.md](ux_tokens.md), whose §1 decisions supersede §2.13 and D31). Step 2b, the per-screen
    migration, is folded into the layout packages L1–L4 (decision 16), which also move the screens to the light
    chrome (the theme setting already defaults to light) and flip the palette, heat and deck defaults to Warm,
    Red–green and four-colour.
13. **Signing (§3.9, S3a).** Ad-hoc code signing (`GPUSOLVER_CODESIGN_IDENTITY="-"`) by default; Apple
    Developer ID signing and notarization later via `GPUSOLVER_CODESIGN_IDENTITY` and
    `packaging/macos/notarize.sh` (built in S3a). Reason: no Developer ID certificate yet; ad-hoc packages run
    on the build machine, while Gatekeeper rejects them on other Macs (`gui_s3a.md` open issue 2).
14. **Measurements (§3.6, §6.2; PLAN.md §6).** One run per configuration by default; repeated or interleaved
    runs only when close to a decision threshold, when a number fails or looks disturbed, or when a
    regression is suspected.
15. **Engine roadmap items (PLAN.md §10, multiplatform.md §8).** After S3b, add x86 CPU profiling and
    optimization (`eng/cpu-x86`, `pfs_box.md`). PLO starts after `preflop_scope.md` M0–M5 (user, 2026-12-06;
    `plo_scope.md` §8.4, §9.1). *Status:* `eng/cpu-x86` is done (eng_cpu_x86.md: the x86 `cpu` path is
    DRAM-bandwidth bound; one bitwise-identical change), and its follow-up is decision 18.

**User decisions (2026-12-07), applied below; they override anything earlier that disagrees:**

16. **Pio-familiar layout plan ([ui_layout_plan.md](ui_layout_plan.md)).** Six layout decisions: Browser first
    in a tab strip (⌘1 Browser, ⌘2 tree building; new spots still open on the tree tab); no global toolbar
    (Build / Go / Stop on the tree tab, a compact readout with Go / Stop in the status bar); Pio's 3.3+
    three-column Browser (no classic option); Pio's `OOP:` / `IP:` data buttons replace the Actor / OOP / IP /
    Both selector, with the double grid in View ▸ Double Grid (⌥⌘G); Pio's 2x2 combo tiles as the hover panel
    and our per-combo table in a Combos tab beside Range Explorer; "Same for both" and the "Pio syntax" choice
    dropped (engine syntax still accepted when typed). Package plan: **L1** shell (0.25) → **L2** Browser (1.25)
    ∥ **L3** tree building (1.1) → **L4** dialogs (0.5), each migrating its screens to the tokens (UX step 2b);
    then the v0.2 UI packages with revised specs and sizes (§6.3). Constraint: the layouts must extend to
    preflop and PLO without a rewrite (seat lists, a hand-grid component, street lists, a data-driven tab strip,
    engine choice per game variant; ui_layout_plan.md §1.3).
17. **Goal and IP rules.** Replicate PioSolver's UX so the app is familiar to Pio users: structure, workflow,
    control placement and short functional labels. Longer option sentences, help text and docs are written in
    our own words. No Pio name, logo, icons, card art or screenshots in the repository, docs or app, nothing
    suggesting affiliation, no look-alike title, icon or splash; file and script formats only from public
    docs. Design notes may cite Pio as the reference product (ui_layout_plan.md §1.2). *Decided (user,
    2026-12-07, Browser follow-up):* no Pio name in any app label; compatibility labels use generic wording
    (node id "r:0 form", save types by content, no reference key column). Where a file format must be named
    for import / export, the place is listed in ui_browser_followup.md.
18. **16-bit `cpu` storage, opt-in, after v0.2** (eng_cpu_x86.md §8 item 1). A follow-up package adds 16-bit
    strategy-state storage to the `cpu` path as an option; full precision (f32) stays the default (amends
    decision 10). Scope in eng_cpu_x86.md §8: cumulative strategies first, then regrets; accuracy checks
    against f32 and the pfs references; the format recorded in Full saves.
19. **Default profile keeps all cores; S4 frames accepted** (gui_s3b.md "Status of the other S3b S4
    findings"). The ≤ 20 ms frame-interval criterion while solving holds for S3-sized arenas; on large arenas
    such as S4 a p95 of about 40 ms is accepted. No N−1 thread rule for Default.

Slint is "desktop-ready" as of 1.17 (June 2026), with drag and drop, tray icons and tooltips. `MenuBar`
and context menus arrived in 1.10, and `MenuItem` shortcuts and keyboard shortcuts in 1.16. Multiple
windows and table views have to be checked against the current docs in S0 below (done: gui_s0.md §4).
"Drag and drop" in Slint 1.19.1 is in-app only with the winit backend: files dropped from other apps reach a
`DropArea` only with the Qt backend (S1 finding, gui_s1_shell.md §6).

### R3.1 What carries over unchanged

* **The UX (§2).** PioSolver mapping, screens, interactions, colours, the verification checklist.
  §2.12's menu and shortcut tables become Slint `MenuBar` / shortcut definitions. Shortcut glyphs
  follow the platform: ⌘ on macOS, Ctrl elsewhere.
* **Engine-side contracts and code.**
  * C1 `gs::api` facade: std-only C++, `noexcept`. The GUI now calls it directly, with no bridge.
  * C2 spot schema, C4 node paths, C5 NodeView, C6 presentation spec, C8 JobCore, C9 `.isol`.
  * C7 fixtures, now consumed by C++ tests and Slint previews instead of Swift.
* **Wave 1 engine work.** E1, E2, E3, E4/E4b, E7a, E15 and their appendices C–E.
* **§3.6 responsiveness.** The solver runs one level below the UI thread (platform layer:
  macOS QoS, Linux per-thread nice values, Windows thread priority). Linux since S2 (eng_followups.md §5,
  multiplatform.md §3): each class is a nice offset above the process's base (Max +0, Balanced +3,
  Background +10 with SCHED_BATCH), so Balanced is below the UI thread as on macOS. A Linux thread cannot
  raise its own priority without privileges, so a switch up (Background to Max, or a rebuild at a higher
  profile) runs on fresh threads: the job worker hands the job over and the pool respawns its workers, and
  the readout's class is the effective one. The G-QoS gate becomes
  cross-platform: `tools/gqos` measures frame times through the Slint event loop instead of
  CVDisplayLink-style ticks.

### R3.2 What is replaced

| Swift design (revision 2) | Slint design (revision 3) |
|---|---|
| §3.2 Swift packages `SuiteKit` / `EngineKit` | `apps/isolver/` (CMake target `isolver_gui`, behind `GPUSOLVER_BUILD_GUI`): `.slint` UI plus C++ glue |
| C3 `SuiteCore` Swift types, §3.4 protocols, §3.5 Swift state (`JobModel`, `BrowserModel`, settings, undo) | **C3′ app core**: a toolkit-free C++ library `src/app/`. It has the same responsibilities and is unit-tested without a UI. Suite-shared types live here (§5.1's contents, in C++) |
| C10 `PokerUI` SwiftUI components | **C10′ Slint components**: range grid, card picker, board, strategy cell bands, heat map, action summary, combo detail. Their `in` / `out` properties and callbacks are the contract |
| E5's xcframework, module map and SolverKit | Gone. E5 shrinks to the CMake target, preflight and fixture dumping |
| §3.9 Xcode build | CMake only. Slint comes via FetchContent at a pinned tag, `v1.19.1` (`GPUSOLVER_SLINT_TAG` in `cmake/GpusolverGui.cmake`; S0 replaced the moving branch `release/1` for reproducible builds and CI caches), `SOURCE_SUBDIR api/cpp`, linked statically, and needs a Rust toolchain (Slint 1.19: rustc >= 1.95). Installed on this Mac. The Linux box has rustc 1.95 for pfs (multiplatform.md §10), but S0 did not build the GUI there (its task ruled out GUI programs on the box), so that is unverified; Linux was covered by Docker arm64 and CI ubuntu-24.04 |
| The U1 / U2 Swift code (`apps/mac`, about 8,900 lines) | **Deleted 2026-12-05** (user decision), together with the xcframework packaging (`cmake/GpusolverXCFramework.cmake`, the module map). It stays in git history (last present at `b845c16`) as the behavioural reference for S1. The C7 fixtures moved to `tests/fixtures/api/` |

### R3.3 Architecture (summary; the details are S0's deliverable)

```
include/gpusolver/api/   C1 facade (unchanged)
src/app/                 C3′ app core: JobModel, BrowserModel, settings, undo, library paths, persistence
                         of UI state. Pure C++, depends on gs::api only, no Slint
apps/isolver/            (target isolver_gui; executable iSolver.app / isolver-gui) main.cpp, ui/*.slint (C10′ components + windows), adapters: app core <->
                         slint::Model / callbacks; slint::invoke_from_event_loop for worker -> UI updates
```

* **Grid rendering.** 169 cells × ≤ 8 bands ≈ 1.4k rectangles. Slint can draw them directly; if
  profiling disagrees, draw into a `SharedPixelBuffer` image. (S0: direct drawing costs 1.5 ms of CPU per
  frame on the Mac, so the fallback is not needed; gui_s0.md §3.2.)
* **Windows.** One Slint window per document, as in revision 2's document model. macOS uses the
  native menu bar; Linux and Windows get a per-window menu bar.

### R3.4 Delivery plan (replaces §6.2's Waves 2–3 for the UI)

| Wave | Packages | Notes |
|---|---|---|
| S0 | contracts C3′ (app-core API) and C10′ (component properties / callbacks); Slint build integration; a prototype that renders the strategy grid at 60 fps while S3 solves on macOS and Linux (Windows deferred, decision 7) | Gate: Slint features (multi-window, menus, shortcuts, tables, text input) verified on macOS and Linux. **Done 2026-12-06** on macOS arm64 and Linux (arm64 Docker; x86-64 by CI): every gate check passes on both; render 1.5 ms CPU per frame on the Mac. Results in gui_s0.md, contracts in gui_contracts.md. Gaps: on-screen macOS frame times not measured (locked screen; offscreen numbers stand in), and no measurement on a GPU Linux desktop (only Xvfb with software GL, about 52 fps while solving) |
| S1 | app core (port of the Swift `JobModel` / `BrowserModel` logic); shell (windows, menus, tabs, settings, About with Slint attribution); components (port of U2's PokerUI behaviour) | U1 / U2 Swift code (`git show b845c16:apps/mac/...`) and their review fixes (Appendix F) are the spec. **Done 2026-12-06**, verified on macOS arm64 and Linux arm64 (Docker); the CI `gui` job adds Linux x86-64: app core (`AppModel`, `Workspace`, documents, settings v2, G-QoS readout; gui_s1_core.md), shell (document windows, menu bar from one catalog, dialogs, settings, close guard, gate; gui_s1_shell.md), components (PokerUI behaviour in the C10′ components, `isolver-components` gallery and input tests; gui_s1_components.md), integration (the shell on `AppModel` / `Workspace`, components bound, Save Solution, CI; gui_s1_integration.md). At the merge: `gpusolver_app_tests` 85/85, `isolver_shell_tests` 7/7, gate 50 PASS on macOS and 48 on Linux arm64, 0 failures. Contracts: gui_contracts.md §2.2, §3.2. Accepted deviations: below the table |
| S2 | U3 tree building tab; U4a navigation; U4b views, in Slint | as §6.2, minus the Swift-specific items. **Done 2026-12-06** (branch `s2/integrate`, with the engine follow-ups of eng_followups.md), verified on macOS arm64, Linux arm64 (Docker) and the Linux x86-64 box with CUDA: gate 96 PASS on macOS and 94 on Linux arm64, 0 failures; the end-to-end scenario (`--e2e`, real engine) passes on macOS (hybrid, Metal) and Linux arm64 (cpu), with root EVs within 2e-4 chips of `bench/solve`; `gpusolver_cuda_tests` 33/33 on the RTX 5070. Results: gui_s2_u3.md, gui_s2_u4a.md, gui_s2_u4b.md, gui_s2_integration.md. As built and open: below the table |
| S3 | I1 integration: **S3a** (error paths, About dialog + notices, portable packaging, CI upload, timer bug report) + **S3b** (end-to-end S3 / S4 performance & latency measurements, memory/FPS benchmarks, G-QoS on macOS and Linux) | **S3a done 2026-12-06** (gui_s3a.md): error paths (no GPU fallback, OOM preflight `> 70%` / `> 95%` with host-side byte accounting + runtime `std::bad_alloc` recovery, invalid spot/ranges, corrupt `.isol`), About dialog with full verbatim third-party notices (SQLite added in wave A `f6e0097`), portable macOS `.app`/`.zip` (ad-hoc signed by default via `GPUSOLVER_CODESIGN_IDENTITY`, `notarize.sh` for Developer ID later) and Linux `.tar.gz` (`$ORIGIN` RPATH; AppImage omitted; no icon yet), CI portable packaging with signature / `--smoke` verification, and `slint_timer_bug.md`. **S3b measured on macOS 2026-12-07** (gui_s3b.md): end to end on S3 / S4 passes (same iterations as `bench/solve` or within a few, engine time 0.98–1.05×, root EVs within 1e-4 chips), GridBench, paused navigation and running navigation on S3 pass; S4 frames while solving (p95 ~40 ms) are accepted by decision 19; the S4 ⌘↓ burst and S4 `cpu` running navigation wait for a re-measure now that E7c answers queries before the check. **S3c** (redraw on change): idle solving redraws at the 10 Hz update rate and keeps ≥ 0.98× `bench/solve` throughput on S3. Open: the Linux / CUDA half (gui_s3b.md last section) and a Linux port of `tools/gqos` |
| UX | UX consistency sprint (decision 12): **UX-2a** tokens, palette, lint; **UX-2b** screen migration | **UX-2a done 2026-12-07** (ux_tokens.md); UX-2b is folded into L1–L4 |
| L | Pio-familiar layout (decision 16, ui_layout_plan.md): **L1** shell and chrome, **L2** Browser, **L3** tree-building tab, **L4** dialogs | next: L1, then L2 ∥ L3, then L4 (≈ 3.1 cycles); then the v0.2 UI packages in the order U7 / U10, U8, U6, U9, U11, U15, U5 (§6.3) |

**S1 inputs from S0** (gui_s0.md §4, §6), and what S1 resolved (gui_s1_shell.md §6, gui_s1_core.md §3):
* Not gated in S0, checked in S1:
  * Context menus (`ContextMenuArea`): pass in the Linux gate (the tree tab's log ▸ Copy Log). On macOS Slint opens a
    native NSMenu popup whose modal tracking loop the gate cannot drive; it works by hand.
  * Tooltips: pass on both platforms; the tooltips of the tab strip and of the status bar's Go / Stop show
    their shortcuts.
  * Drag and drop: in-window file drops are not possible with Slint's winit backend (accepted, below). On
    macOS, documents arrive through the kAEOpenDocuments Apple Event (Dock icon, Finder, `open -a`); on Linux
    on the command line (a `.desktop` file is packaging work).
  * Window state restore: passes on both platforms (frame per window kind, view and panels per document, in
    the app core's `state.json`).
  * Real-keyboard pass over the native macOS menu shortcuts: real keys could not be pressed. The macOS gate
    offers each shortcut as a Quartz-built key event to `NSApp.mainMenu performKeyEquivalent:` (59 of 59)
    and activates every enabled item as a click (50 of 50). A manual checklist for the user is in
    gui_s1_shell.md §7.
* File dialogs: one asynchronous interface; NSOpenPanel / NSSavePanel as sheets on macOS, zenity / kdialog
  on Linux, and an in-app path dialog as the fallback (the xdg-desktop-portal chooser is not built).
* The About box carries Slint's attribution (`AboutSlint`); the app windows inherit a base with their own
  macOS menu bar so that Quit always goes through the close guard.
* G-QoS: the engine sets thread priorities per profile (`HuBackend::qos_for`; `gpusolver/api/threads.hpp`
  reports the classes). S1 fixed the macOS query thread, which started below a Balanced solver. On Linux
  Balanced was not below the UI thread; S2's engine follow-ups fixed that (R3.1 above).
* Rules found in S0 are in gui_contracts.md §3.1 (one flat band repeater; value-initialise generated
  structs, `MenuEntry e{};`, after a launch crash on macOS; bare keys in a `FocusScope`, not in menus).

**Accepted S1 deviations** (user, 2026-12-06; to be revisited in a later UX pass):
* The app quits when its last document window closes, on macOS too (with no window there is no menu bar to
  open one again; Slint has no windowless menu).
* Save Spot As… is ⇧⌘S (Slint has no `DocumentGroup`, so there is no Duplicate / Rename; §2.12 File row).
* Enter Full Screen is ⌃⌘F on macOS and F11 on Linux and Windows.
* No in-window file drop with Slint's winit backend; files arrive through the Dock / Finder (macOS), the
  command line and File ▸ Open.

**S2 as built** (deviations from §2 recorded by the packages; the sections below carry them where the
text changed):
* Tab 1 (gui_s2_u3.md §4): the range caption counts live combos, not % of 1,326; an invalid token turns the
  whole field red with the engine's message (Slint has no text metrics to underline one token); templates
  are a combo plus **Use**; built-in setups keep the board and rake, file templates replace everything;
  config is Copy JSON / Copy Pio / Paste (no text area), and the JSON is the spot as written, not the
  normalized form. Overlays (range sheet, board picker, Load ▾, Save…) are drawn in the window, not as
  native popups, so they behave the same on every OS and the gate can click them.
* Browser (gui_s2_u4a.md, gui_s2_u4b.md): navigation state lives in the `BrowserNav` global and the views in
  `ViewsBridge` (gui_contracts.md §2.3, §3.3); value views colour whole cells (§2.6); the NODE panel shows EV
  in every view (§2.5).
* The live engine (E5's remainder, done in U4a) answers navigation through `src/nav`: isomorphic cards
  (relabelled to the display suits), Pio ids and `isolver://` links as node input, `action_freq_real`, EQR
  and `seat_eqr`.
* Not built in S2: the ⇧⌘N template chooser and §2.4's v0.2 parts; a time-to-target line (the engine's
  `est_ms_per_iteration` is still 0); D9's ⌃ option for vertical browsing (the setting exists, nothing
  reads it); the Save Solution sheet's Full (v0.2) and No rivers / No turns (v0.3) rows, shown disabled; a
  heat-palette control in the Settings window (`appearance.heat_palette` is read from the settings file);
  the "Both" grid player (v0.2).
* Open issues carried to S3: gui_s2_integration.md "Open issues" (NODE equity in the Strategy view, the
  Slint 1.19.1 timer bug and its two workarounds; resolved on `gem/s2-leftovers`: removed unused
  `ViewsBridge.loading` and added the Linux e2e scenario to CI).

### R3.5 Open questions

1. ~~Retiring the SwiftUI app~~: deleted now (user, 2026-12-05); see R3.2.
2. ~~Name clash on Windows~~: the GUI executable is `isolver-gui` on Linux and Windows and `iSolver.app`
   on macOS; the CLI is `isolver` (user, 2026-12-05).
3. ~~Windows test machine~~: the Linux box dual-boots Windows (multiplatform.md §5.6). Each reboot
   into Windows is scheduled with the user, since it stops the Linux side.
4. **Open: an "Automatic" backend choice.** Since S2 the engine picks `cpu` or `hybrid` itself when the
   engine options carry no `"backend"` key (multiplatform.md §5.7). The GUI always sends one (Settings ▸
   Solver, Solver ▸ Backend and Tab 1's Backend combo offer only Hybrid and CPU), as `isolver` does, so the
   automatic choice never applies. Whether to offer "Automatic" (omitting the key) in those three places,
   and whether it should be the default, is a UX decision not made yet.
5. **Open: NODE equity on a live solve.** The NODE panel's Eq and EQR show "–" in the Strategy view of a live
   solve (§2.5). Either §2.5 keeps tying them to the Equity view, or the engine caches range equity per node
   so every view can show it (R10: equity at flop nodes is expensive).

**How this document was made.** It is a synthesis of two competing proposals written from the same four
research reports:
- `proposal_pio_faithful.md` ("PF"): match PioSolver as closely as possible; suite second.
- `proposal_suite_first.md` ("SF"): design the solver as the first module of the suite; Pio feel on top.

Inputs (in `docs/design/gui_research/`; the two proposals and prototypes were scratch and are not kept): research_piosolver.md
**[R-pio]**, research_other_uis.md **[R-ui]**, research_swiftui_tech.md **[R-tech]** (prototypes in `proto/`),
research_engine_api.md **[R-eng]**. Repo files read: docs/PLAN.md §0, §4.3a, §9, §10; docs/design/gui_scope.md,
threading.md §3.5–3.6, m6.md §4 and §8; include/gpusolver/{solver,range,isomorphism,tree_config,
action_tree,tree_layout}.hpp.

**Conventions.**
- **[GK]** = a PioSolver detail from general familiarity, not confirmed by a source. Every [GK] item that
  affects a visual or behavioural default is on the verification checklist (§2.14) and sits behind a setting.
- **[Pio Sn]** refers to the source list of [R-pio]; **[GW Sn]** to [R-ui]'s; URLs are in §8.
- PioSolver's UI is described in our own words; no Pio assets, wording or graphics are used.
  postflop-solver / Desktop Postflop / TexasSolver are AGPL: behaviour studied from docs only, no code.
- Sizes are **agent-cycles** (gui_scope.md §5: one worktree, one interface contract, one adversarial review).
  All are untested estimates.

---

## 0. Synthesis: verdict and decision log

### 0.1 How the two proposals compare

| Criterion | PF (Pio-faithful) | SF (suite-first) | Taken from |
|---|---|---|---|
| Fidelity to PioSolver (top priority) | Stronger: two-tab flow kept step for step, Pio log wording, Pio-form node id field, full deviation register with reasons, a 14-item verification checklist, Pio-like library folders | Good, but adds a Pause button, a persistent runout strip and an app-managed store that Pio users do not have | **PF is the base for everything visible** |
| Suite expandability | Swift-side protocols only; the C++ facade is one `Session`, so a saved file cannot be browsed without a session | Seam on **both** sides of the language boundary (`Job` / `Solution` / `Store`); summary section in the file format from day one; tagged-union tree spec; named metrics; panel host | **SF's seams** grafted onto PF |
| Technical soundness | Sound; 169-class aggregation in C++ means every filter change waits for the worker (up to 0.3 s on S4 while solving) | Sound; aggregation and filters in Swift over 1326 arrays (µs), query epochs, node cache and prefetch | **SF's query pipeline and Swift-side aggregation** |
| Engine effort (v0.1) | 4.25 cycles (E1–E5) | 3.75 cycles (E1–E4) | Same work, PF's finer split (spot adapter separate from facade) |
| Incremental delivery | 4 waves; states ≈ 8 cycles but its own table sums to 9.0 | Phase 0 + 3 waves, ≈ 9.75; contracts each with an owner **and a verifying test** | PF's package granularity, SF's contract-verification column; re-totalled honestly (§6) |

**Verdict.** PF is the stronger base, because PioSolver's UX is the user's first requirement and PF is the
more careful about it. SF's suite seams are cheap if built now and expensive later, so they are grafted in
underneath, where they are invisible to a Pio user.

### 0.2 Decision log (every conflict between the proposals, resolved)

| # | Topic | PF | SF | **Decision** | Why |
|---|---|---|---|---|---|
| D1 | App structure | One app; Spot windows; later scenes | One app; Solve, Library, Jobs, Study scenes | **One app, several scenes**: Spot windows (v0.1), Library (v0.2), Job Queue (v0.3), Study (v0.4+) | Both agree; one process gives one library, one engine registry, one link scheme, one settings pane |
| D2 | Main window | Two tabs as toolbar segmented control, ⌘1/⌘2 | Same | **Same**. *Superseded 2026-12-07 (decision 16 / D44): a tab strip with Browser first, ⌘1 Browser, ⌘2 tree building; no toolbar (§2.1)* | Pio's "Tree building and calculation" / "Browser" split [Pio S1] |
| D3 | Run controls | Go / Stop (resumable) | Go / Pause / Stop | **Go / Stop only**; Stop is resumable; Go continues | Pio has only Go/Stop [Pio S1]; a resumable Stop makes Pause redundant |
| D4 | C++ facade shape | One `Session` reference type | `Job` + `Solution` + `Store` reference types | **`Job` + `Solution` (v0.1) + `Store` (v0.2)** | A saved `.isol`, the database and a live solve must answer the same queries; with one `Session` a file can only be browsed by building a session |
| D5 | Progress delivery | Polled at 10 Hz | Long-poll thread → `AsyncStream` | **Polled at 10 Hz** from the main actor (µs read); `wait_progress` also offered for the headless CLI | Simplest verified option [R-tech §1.3]; no extra thread; no C++→Swift calls |
| D6 | 169-class aggregation and filters | In C++ (`ClassGrid` in `NodeView`) | In Swift (`HandMath`) over 1326 arrays | **Swift** for the UI; C++ class tables exported for the CSV exporter and UPI; fixture test keeps both equal | A filter or view change must never wait for a solve batch (up to ~0.3 s on S4) |
| D7 | Stale queries | Swift latest-wins ticket | Epoch + `cancel_before(epoch)` in C++ | **Monotonic cancellation watermark** shared by Swift and C++: any query whose epoch is below it returns `kCancelled` at once, whether it is waiting in the C++ queue, waiting in SolverKit's dispatch queue, or submitted later (§3.3, §3.6) | A burst of ⌘↓ presses must cost one batch wait, not one per press (review finding 3) |
| D8 | Caching | none | `NodeCache` LRU + prefetch of children and ±1 rank/suit | **Adopt in v0.2**, prefetch only while stopped; v0.1 keeps only the snapshots on the Back/Forward history | Stopped navigation is already < 50 ms; the cache is polish, not a v1 must (review finding 2) |
| D9 | Vertical browsing keys | ⌘+arrows (⌃ optional) | ⌥+arrows (⌃ optional) | **⌘+arrows** (innermost chance card), **⇧⌘+arrows** (outer card, e.g. the turn while on the river), ⌃ by setting | ⌃↑/⌃↓ are Mission Control / app windows on macOS [Apple]; Windows Ctrl maps to Mac ⌘ by convention, so ⌘ keeps the Pio gesture; ⌘↑/↓ only clash inside text fields, where the browser does not take them |
| D10 | Root shortcut | ⌥⌘↑ (clashed with PF's own turn-stepping on ⌥⌘↑/↓) | ⌘↑ (clashes with D9) | **⌥⌘↑**; turn stepping moved to ⇧⌘+arrows | Resolves both clashes |
| D11 | Double grid shortcut | ⌥⌘D | key G | **⌥⌘G** cycles Actor → OOP → IP → Both. *Superseded 2026-12-07 (D44): the selector is dropped; ⌥⌘G is View ▸ Double Grid* | ⌥⌘D is the system-wide "show or hide the Dock" [Apple] |
| D12 | Tree editor shortcut | ⌥⌘T | – | **⌥⌘E** | ⌥⌘T is the standard "show or hide the toolbar" [Apple] |
| D13 | View-mode keys | ⌥⌘1–7 | single letters S, E, Q, R, W, C | **⌥⌘1–7** in the View menu | Single letters collide with typing a card ("8d") and with digits 1–9 for actions |
| D14 | Units toggle | ⌃⌘U | Space | **⌃⌘U** in the menu, **Space** as an extra when the browser has focus | Additive; GTO Wizard habit [GW S1] |
| D15 | Line view re-branching | Clicking an earlier action drops the rest of the line | "Line memory": keep the rest where still legal | **v0.1: cut the line (Pio-like [GK]); v0.2: line memory as an option, on by default** | Same rule as vertical browsing; not a v1 must, so it moves out of v0.1 (review finding 2); listed as a deviation once on |
| D16 | Frequencies in line boxes | Current box only | Every box | **Every box** (the line query returns range frequencies per node; µs) | Shows the whole line's story at a glance |
| D17 | Runout strip | Card picker; card colouring v0.2 | Persistent strip in v0.1 | **v0.1**: card picker popover showing dealt / isomorphic / dead cards; **v0.2**: Runouts ("hotness") panel, picker colouring and an optional strip | Strip colouring needs the runout query (E9); keeps v0.1 lean and Pio-like |
| D18 | Layout of the lower browser | Action summary row, combo detail, Range Explorer | Action table beside grid, tabbed dock | **PF's layout** (Pio's large layout [GK]) with SF's **tabbed dock** on the lower right. *Superseded 2026-12-07 (D44): Pio 3.3+ three-column Browser, no dock (ui_layout_plan.md §3.2)* | Pio feel; the dock is where GTO-Wizard-style panels go (guardrail (b) of [R-ui §3]) |
| D19 | Combo detail | Rows only | Suit matrix + rows | **Suit matrix on top, rows below**. *Superseded 2026-12-07 (D44): Pio's 2x2 tiles as the hover panel; the per-combo table in a Combos tab beside Range Explorer* | Both are useful; the matrix makes blockers visible |
| D20 | Node identity | Canonical path; Pio id shown and accepted | Canonical path; Pio id only at the edges | **Canonical path everywhere in data**; the node field **displays the Pio form by default** (setting) and accepts either | Pio users paste Pio ids; data stays engine-neutral |
| D21 | Where solutions live | Pio-like folders in `~/Documents/iSolver`, `index.sqlite` from v0.2 | App-managed store in Application Support | **User-visible library folders (Pio-like); `.isol` files are the source of truth; the SQLite index is a rebuildable cache** | Pio parity (folders, Finder) and the suite DB seed at the same time |
| D22 | Who owns the index | Swift `Library` module | C++ `gs::store` | **C++ `gs::api::Store`** | The headless batch pipeline (PLAN §10) must write the same index |
| D23 | Save format | `gs.sol/1` with summary section (from v0.2) | `.gssol` v1 = suite schema v1 with summaries from day one | **`gs.sol/1` is the suite schema v1**; summary section always written | Re-exporting every solution later would be expensive [R-ui §4.3] |
| D24 | Opening a solution file | `DocumentGroup(viewing:)`, browser only | Imported into the store, browse-mode window | **v0.1: a browse-mode Spot window opened in place**, through `DocumentGroup(viewing: .isol)` if the W0 prototype shows it does not read the file body, otherwise `WindowGroup(for: URL.self)` + `NSOpenPanel` + `NSDocumentController` recents; the index (v0.2) records the file, no copy. **W0 prototype result (2026-12-05, macOS 26.7.3, `apps/mac/Prototypes/DocViewingProbe`): route `DocumentGroup(viewing:)`.** A 1 GiB `.isol` opened through Launch Services reached `init(configuration:)` after 0.13 s with 0 bytes read from disk and 0 bytes of it mapped (footprint 16 MB); a positive control that touches `regularFileContents` read exactly its 256 MiB and was mapped by `FileWrapper`. Rule: the document's `init` never touches `regularFileContents`; the view takes `fileURL` and calls `probe_solution` / `solution_open` off the main actor | Pio: loading a `.cfr` goes straight to browsing [Pio S6]; a 100 MB–1 GB file must not be read through `FileWrapper` (review finding 6) |
| D25 | Auto-save on finish | – | On (Standard) | **Off by default**; closing a window with an unsaved solve asks (v0.1, via an `NSWindowDelegate` bridge, §3.5) | Pio does not auto-save; saves are 100–200 MB each; `DocumentGroup` has no should-close hook |
| D26 | Spot spec | `gs.spot/1` JSON | `gs.spot/1` with tree as a tagged union (`sizes` / `rules`) | **Tagged union**; only `sizes` implemented until an MCCFR engine exists | Keeps the rule layer (PLAN §10) in the schema without building a rule compiler now |
| D27 | Progress metrics | Fixed fields | Named metric list + capabilities | **Named metrics** with exploitability as the HU engine's primary metric | MCCFR engines report other metrics |
| D28 | Performance profiles | Quiet / Balanced (all cores, user-initiated) / Max | Background / Balanced (cores − 1, user-initiated) / Max | **Background (cores − 1, utility) / Balanced (cores − 1, user-initiated) / Max (all, user-interactive)**; Balanced is the default **if it passes gate G-QoS**. *Superseded by decision 2 (all cores) and decision 19 / D47 (2026-12-07: Default keeps all cores; ~40 ms frame p95 on S4 accepted)* | Keeps one core for the main thread and WindowServer; measurements conflict (§3.6) |
| D29 | Range editor container | Utility window | Sheet | **Sheet** with OK / Cancel and its own undo | Pio's range selector is a modal dialog [GK]; clear undo scope |
| D30 | Combo table (all 1,326 combos) | v0.2 | v0.1 dock | **v0.2**, with CSV export | Keeps v0.1 on the Pio core |
| D31 | Colours | Pio-like default; colour-blind preset | Same | **Superseded (2026-12-06/07, decision 12):** originally Classic (Pio-like semantics, our hues) default, Okabe–Ito preset, per-size overrides. Replaced by the UX consistency sprint: Pio's actual action colours and heat maps from public screenshots, Pio-like light theme default, dark theme optional, via design tokens | Pio familiarity on first glance; consistency across screens via tokens |
| D32 | Favorites naming | Favorites | Bookmarks | **Favorites** | Pio 3.12 menu name [Pio S12] |
| D33 | Saving in v0.1 | v0.2 | v0.2 | **v0.1 saves and opens `gs.sol/1` Standard** (spot, explicit tree, u16 strategies, summary with root values). Full / resumable, value sections, node and category summaries, and the SQLite index follow in v0.2. C9 (file format) freezes in W0 with the later sections marked optional | Pio's core loop is solve, save, reopen, browse [Pio S6]; research v1 item 11. The earlier reason (format depends on E2/E6) does not hold: those sections are optional and recomputable (review finding 1) |
| D34 | What "Build tree" does | Build, then allocate on Go | – | **Build constructs the solver and allocates the arena**; "Build tree OK!" is logged after allocation; the unsolved tree is browsable at Ready (uniform strategies); Go shows a "warming GPU" phase for Metal's first submission | Pio puts the tree in memory at Build [Pio S1]; one state machine for E1 and U3 (review finding 5) |
| D35 | Navigation round trips | `line` then `node` | same | **One combined `Solution::navigate(NodeQuery)`** returning the line headers and the node view in one worker round trip | Two queries meant two batch waits while solving (review finding 3) |
| D36 | Identity in favorites and links | SpotKey or SolutionID | SpotKey | **Favorites and links store `SolutionID` (+ file hint) and a canonical path**; `SpotKey` is versioned (`spot_key_v`) and used only as a rebuildable index column | SpotKey becomes canonical (Waugh boards) only in E14; stored keys must not break when it does (review finding 8) |
| D37 | Engine-specific options | Typed fields | Typed fields | **Generic fields typed** (engine id, threads, performance); **engine-specific options and estimate details as JSON** (`engine_json`, `details_json`) described by `EngineInfo` | Keeps backend, isomorphism and GPU limits out of the frozen shared contract (review finding 8) |
| D38 | Browse-only open (2026-12-06/07) | – | – | See **decision 9** under Revision 3 (accepted for v0.2 memory criterion, `v02_e7b.md` §3) | Cuts accounted / committed memory 48% on S3 (969 vs 1,864 MB); RSS was already low because a default open never faults the regret pages |
| D39 | Full-save precision (2026-12-06/07) | – | – | See **decision 10** under Revision 3 (full-precision f32 by default; amended by decision 18 / D46: an opt-in 16-bit `cpu` storage option after v0.2) | S3 ~730 MiB at 3 iterations is expected; 16-bit remains opt-in only anywhere; streaming state writer stays unscheduled |
| D40 | v0.2 engine scope (2026-12-06/07) | – | – | See **decision 11** under Revision 3 (add E7c 0.5 cycles; move E10 and U11 into v0.2) | User order (U11 with E10: user, 2026-12-07) |
| D41 | UX consistency & tokens (2026-12-06/07) | – | – | See **decision 12** under Revision 3 (supersedes §2.13 and D31) | Pio users recognise the colours at first glance; tokens keep screens consistent and are lint-checked |
| D42 | Signing (2026-12-06/07) | – | – | See **decision 13** under Revision 3 (ad-hoc default; Developer ID later) | No Developer ID certificate yet; ad-hoc packages run on the build machine, Gatekeeper rejects them on other Macs (`gui_s3a.md` open issue 2) |
| D43 | Measurement runs (2026-12-06/07) | – | – | See **decision 14** under Revision 3 (one run by default; PLAN §6, `poc_bench.md`) | Avoids unnecessary multi-run cost when numbers are well clear of thresholds |
| D44 | Screen layout (2026-12-07) | – | – | See **decision 16** (ui_layout_plan.md: six layout decisions, L1–L4, preflop / PLO extensibility) | Familiarity for Pio users; every screen touched once for the tokens |
| D45 | Goal and IP rules (2026-12-07) | – | – | See **decision 17** | Replicate the UX, not Pio's assets or text |
| D46 | 16-bit `cpu` storage (2026-12-07) | – | – | See **decision 18** (opt-in, f32 default, after v0.2) | The x86 `cpu` path is DRAM-bandwidth bound (eng_cpu_x86.md) |
| D47 | Default profile on large arenas (2026-12-07) | – | – | See **decision 19** (all cores; S4 frame p95 ~40 ms accepted) | S3b: the UI thread is idle; the missed frames are late wake-ups or late composition while the machine sweeps a 12.6 GB arena |

*(Full text of decisions 9–19 — including decision 15 for non-GUI engine roadmap items — lives under Revision 3 at the top of this document.)*

---

## 1. Goals, principles, non-goals

### 1.1 Goals

1. A desktop app (Slint since R3.2, which replaced the first SwiftUI plan; macOS and Linux, Windows later) that sets up, solves and studies one heads-up postflop
   spot with the `hybrid` or `cpu` backend.
2. **A PioSolver user can sit down and work without retraining**: same workflow (Build tree → Go → Stop →
   browse), same layout conventions (line view on top, grid in the centre, view buttons on the right,
   detail below), same interactions (hover browsing, hold ⌥ to freeze, vertical browsing of runouts,
   Strategy+EV, Pio range and size syntax, Pio node ids, copyable configs, save modes).
3. Make our speed visible: live exploitability with a sparkline, browsing while solving.
4. **First module of the suite** (PLAN §10): engine-neutral types, the query interface and the solution file
   format v1 are frozen in W0; v0.1 writes and reads the format's Standard mode, and v0.2 adds the optional
   sections and the index. The study browser, the solution database and MCCFR engines then plug in without
   rework.

### 1.2 Principles

1. **Pio in the visible layer, the suite in the types.** Where suite generality and Pio feel conflict, the Pio
   feel wins on screen and the generality goes underneath.
2. **Additions are view modes, panels or popovers**, never a different navigation model; they default to
   off or are purely additive ([R-ui §3] guardrails).
3. **Every deviation from Pio is written down with its reason** (§2.13).
4. **Every number has one definition, computed in one place**: values in C++ shared code, formatting in one
   Swift `NumberFormat`, colour in one `ActionPalette` keyed by (action kind, pot fraction).
5. **The UI never blocks.** Anything that can exceed 16 ms runs off the main actor; anything over ~150 ms
   shows progress; no engine call runs on Swift's cooperative pool.
6. **Everything has an address**: nodes, view states and solutions are strings, so history, favorites,
   deep links and the database share them.
7. **Interfaces for the suite now, implementations only when needed**: one implementation plus one mock per
   seam in v0.1.
8. **Every shortcut is in a menu** and in a ⌘/ cheat sheet (Pio's hidden shortcuts are a known complaint
   [Pio S20]).

### 1.3 Non-goals (v0.1–v0.3)

- Multiway postflop solving, the study browser, aggregate reports over many flops (suite, v0.4+). Preflop
  solving and browsing came early: MC7 and MC7b put preflop spots and saved preflop solutions in the document
  window, and UA1 made one browser for preflop and postflop nodes (unified_app.md).
- The trainer and hand-history analysis (study app territory).
- Windows builds (later; macOS and Linux since R3); the App Store, sandboxing and notarization (personal app).
- Copying PioSolver's look, icons or text; reading AGPL code.

---

## 2. UX

### 2.1 Concept mapping (PioViewer → this app)

**Window chrome (L1, 2026-12-07).** The window chrome follows the Pio-familiar layout decisions of 2026-12-07
(all six recommendations approved): a tab strip under the title bar with **Browser
first** (`Browser | Postflop Tree Building and Calculations`, ⌘1 / ⌘2 in that order), **no toolbar** (Build tree
/ Go / Stop on the tree-building tab, in the Tree / Solver menus and, Go / Stop, in the status bar), the
menus in PioSolver 3.12's order (§2.12) and a status bar with the engine where Pio names its solver process
(`Connected: hybrid (CPU + Apple M4 Pro), 12 threads, Balanced`), status messages in the middle, and the solve
readout (`it 439 · 0.10% pot · 4.7 s · Finished`), a small sparkline and compact Go / Stop on the right. A new
spot opens on the tree-building tab, a loaded solution on the Browser. The tab strip is a list of tabs
(`document_tabs()` in `apps/isolver/shell_catalog.hpp`), so a Preflop tab or a game-specific tree-building tab
is one more entry. Results: docs/design/ui_l1.md.

| PioSolver | gpusolver |
|---|---|
| One PioViewer instance, one tree | One **Spot window** per spot (`.ispot` document); macOS window tabs give several trees in one frame |
| Tab "Browser" (Pio's first tab) | Tab **Browser** (⌘1), first in the tab strip |
| Tab "Postflop Tree Building and Calculations" (3.x; 1.x "Tree building and calculation") | Tab **Postflop Tree Building and Calculations** (⌘2) |
| No toolbar; Build tree / Go / Stop on the tree-building tab | the same, plus Go / Stop, the readout and a sparkline in the status bar (browse while solving) |
| Status bar "Connected to <solver>" … "Done" | "Connected: <backend>, N threads, <profile>" … solve readout, Go / Stop |
| Tree-building config (TreeBuilding folder), copy config to clipboard | `.ispot` in `Library/Trees/`; Tree ▸ Copy Config (⇧⌘C) / Paste Config (⇧⌘V) |
| Ranges folder | `Library/Ranges/` (Pio-syntax `.txt`, folders) |
| `.cfr` saves: full / small / very small | `.isol`: Standard (v0.1), Full (v0.2), No rivers / No turns (v0.3) in `Library/Solutions/` |
| Build tree → "Build tree OK!" → Go → Stop | the same buttons, states and log lines |
| Tree view at the top of the browser | **Line view**: one box per node, plus a node id field |
| View buttons on the right | the same, as a vertical button group |
| Range Explorer | **Range Explorer**, the Browser's right column tab, with the graph in the middle column (U7) |
| Hotness / runout comparison | **Runouts** dock panel (v0.2), ⇧⌘H |
| Node locking window (interface 2.0) | **Node Locking** window (v0.2, U11; moved from v0.3 with E10) |
| PioViewer console (UPI) | **Console** window (v0.3) |
| Job queue / script generation | **Job Queue** window (v0.3; seed of the suite batch pipeline) |
| Favorites menu, URI links | **Favorites** menu, `isolver://` deep links (v0.2) |

### 2.2 Scenes and screen flow

Windows of the Slint app (R3; the first plan's SwiftUI scene names are gone, apps/isolver/app.cpp opens them):

```
App (one process)
 |- Document window (.ispot)       -> Spot window   [Tree building & calculation | Browser]      v0.1
 |     sheets: Range editor, Save Solution (v0.1 Standard; v0.2 Full), Tree editor (v0.2)
 |- Document window (.isol)        -> the same window in browse mode (Tree tab read-only)         v0.1
 |- Window "Library"   (⌥⌘L)      -> library index over the folders                               v0.2
 |- Window "Node Locking"          -> per Spot window, Pio 2.0 workflow                            v0.2
 |- Window "Console"   (⌥⌘C)      -> UPI-like commands against the key Spot window                v0.3
 |- Window "Job Queue" (⌥⌘J)      -> boards x template batches                                    v0.3
 |- Study window                   -> GTO-Wizard-style study browser over the library              v0.4+
 |- Window "Keyboard Shortcuts" (⌘/)                                                               v0.1
 `- Settings (⌘,)                  -> Appearance, Data presentation, Solver, Files, Shortcuts      v0.1
```

```
 File > New Spot (⌘N) / New from Template (⇧⌘N)        File > Open (⌘O), Finder, isolver:// link
          |                                                 |.ispot                  |.isol (v0.1)
          v                                                 v                         v
 [Postflop Tree Building ...] <------- ⌘2 / ⌘1 -------> [Browser] <----------- loaded solution
   edit ranges / board / sizes                            line view, grid, panels
   Build tree (⌘B) -> "Build tree OK!"                      ^  browse while solving
   Go (⌘R) / Stop (⌘.) ---- auto-stop at target -----------+  (data stamped with iteration)
   Tree > Copy Config (⇧⌘C)                                 File > Save Solution (⌥⌘S): Standard (v0.1) | Full (v0.2)
```

- **Stale tree.** Editing the setup after a build shows a bar: "Setup changed since the tree was built.
  Rebuild (⌘B) to apply; the current solution stays browsable until then." Go is disabled until rebuilt.
  Rebuilding over an unsaved solve asks first.
- **Browse mode** (a `.isol` opened): the Tree tab is read-only, with **Edit Spot as New…**, which writes a
  new `.ispot` with the same setup. Go is disabled for a Standard file: as with Pio's non-full saves, the
  regrets are not stored, so the solve cannot be continued exactly; a Full file (v0.2) can continue.
- **Opening costs memory.** In v0.1 a `.isol` is opened by rebuilding the solver (E7a), so it needs the
  same arena as solving it (S3 ≈ 1.7 GiB, S4 ≈ 12–15 GiB) even though the file is 100–200 MB. The open
  progress sheet says so ("Opening needs 11.9 GB"), the memory preflight and the registry budget (§3.7)
  apply, and v0.2/v0.3 shrink it (§3.7).

### 2.3 Tab 1: Postflop Tree Building and Calculations

Three columns in the order and placement Pio users know (L3, after the approved layout study §3.3): **Tree
building parameters** (left, scrolls) with the button row and the exploitability line under it, **Save
current parameters** over the **Trees** list (centre), and **stop conditions, engine and tree, sparkline and
log** (right). Labels of controls are the short functional ones (Bet sizes, Raise sizes, Donk sizes, Add
allin, Don't 3-bet, Build tree, Estimate tree size, Go, Stop, Calculate Results, Betting cap, Starting Pot,
Effective Stacks, Preview Tree); option sentences and every help text are our own wording.

```
+--------------------------------------------------------------+----------------------+---------------------------+
| Tree building parameters             S3 SRP BB vs BTN - QsJh2h| [Save current param.]| Stop conditions           |
| [13x13] OOP (BB) 372.0 combos   Edit… Load ▾ Save…           | ▾ Templates          | [x] Stop at [0.3] % of the|
|         [99-22,AJs-A2s,...                            ]      |    SRP BB vs BTN     |     pot exploitability    |
| [13x13] IP (BTN) 483.0 combos   Edit… Load ▾ Save…           |    3-bet pot SB vs.. |     = 0.17 chips          |
|         [22+,A2s+,...                                 ]      |    S3 SRP ... (spot) | [ ] Stop after [  ] sec   |
| <> Swap  Copy to clipboard  Paste  Copy JSON                 | ▾ <Library/Trees>    | Max iterations [5000]     |
| Board: [QsJh2h] [Q♠][J♥][2♥][ ][ ]                select…    |    my tree           | Engine and tree           |
| Starting Pot: [55] Effective Stacks: [975] SPR 17.7 Clear all|                      | Backend [Hybrid (GPU) v]  |
| [ ] Load only the betting structure ...   Setting betsizes   |                      | Threads [auto]            |
| +Flop IP-------+ +Turn IP-------+ +River IP------+           |                      | Profile [Balanced v]      |
| |Bet sizes  [ ]| |Bet sizes  [ ]| |Bet sizes  [ ]|           |                      | [x] Suit isomorphism      |
| |Raise sizes[ ]| |Raise sizes[ ]| |Raise sizes[ ]|           |                      | 1.80 GB, fits             |
| |[ ]Add allin  | |[ ]Add allin  | |[ ]Add allin  |           |                      |  decisions / boards /     |
| |[ ]Don't 3-bet| |[ ]Don't 3-bet| |[ ]Don't 3-bet|           |                      |  memory / GPU / backend   |
| [Copy from IP to OOP]    [Copy from OOP to IP]               |                      | [sparkline, log y]        |
| +Flop OOP------+ +Turn OOP------+ +River OOP-----+           |                      | ▸ Run details             |
| |Bet / Raise   | |Bet/Donk/Raise| |Bet/Donk/Raise|           |                      | Log      Clear log  Copy  |
| [Preview Tree] (hidden until U9)                             |                      | +-----------------------+ |
| All-in threshold [ ] % of the starting stack                 |                      | | Build tree OK!  ...   | |
| Add allin only below [ ] % of the pot                        |                      | | t= 1.0 s it 124 ...   | |
| Minimum bet (chips) [ ]                                      |                      | +-----------------------+ |
| [ ] After an earlier raise, bet only [ ]                     |                      |                           |
| [ ] After an earlier raise, raise only [ ]                   |                      |                           |
| [x] Merge sizes closer than [10] %  how does it work?        |                      |                           |
| Betting cap: [ ] Limit ... Flop [ ] Turn [ ] River [ ] bets  |                      |                           |
|              (o) NL: the last raise goes all-in ( ) LHE      |                      |                           |
| Force flop actions: [ ] Force OOP Bet [ ] Force OOP Check/IP Bet|                   |                           |
| Extra lines: (hidden while empty; Edit… hidden until U9)     |                      |                           |
| ▸ More (iSolver): big blind, rake, SPR rules, per-seat stacks|                      |                           |
|--------------------------------------------------------------|                      |                           |
| [Build tree][Estimate tree size][Go][Stop][Calculate Results]| Click a configuration|                           |
| Solving: Stop pauses at the next iteration boundary.         | to load it.          |                           |
| Exploitable for 0.669 % of the pot per hand   it 124 · 1.0 s |                      |                           |
+--------------------------------------------------------------+----------------------+---------------------------+
```

**Built from the model.** The seat rows come from the setup's seat list and the street boxes from its streets ×
seats (one row of boxes per seat, the last to act on top, Copy buttons between the first two rows), so a
preflop or PLO tab adds rows and boxes without a new layout (TreeState.seats / size-rows,
apps/isolver/tree_tab.cpp `push_layout`). Boxes of streets before the board's are greyed (not in the tree).

**Field rules**
- **Ranges.** The text field accepts standard solver range syntax with `:w` weights (`AKs:0.5`), which is
  what range.hpp parses. Bracket-weight text syntax (`[w]hand,hand[/w]`) and colon percentages (`AKs:50%`) are
  accepted by the range editor's clipboard importer (U6, §2.4). It is parsed live through `gs::api::parse_range`; an invalid text turns the field red,
  the message names the token, the document keeps its range and Build is blocked. The caption counts the
  combos the board leaves live ("412.0 combos (31.1%)"); one typing burst is one undo step. The 13×13
  thumbnail and **Edit…** open the range editor sheet (§2.4); **Load ▾** lists `Library/Ranges/` (plain
  Pio-syntax `.txt`, subfolders as folders), **Save…** writes one there (asking before it replaces a file);
  **<> Swap** exchanges the two ranges.
- **Board.** A text field ("QsJh2h") beside the five slots; **select…** (or a click on a slot) opens the board
  picker (4×13 cards, click order, text field). 3 / 4 / 5 cards = flop / turn / river solve.
- **Starting Pot, Effective Stacks.** Effective Stacks is the smaller stack and sets every seat's stack; when
  the seats' stacks differ its caption says so and the per-seat fields are under More (iSolver). The SPR
  (effective stack / pot) follows them.
- **Clear all** empties every bet, raise and donk size box (one undo step). **Load only the betting structure**
  makes a click in the Trees list (and a pasted spot) replace only the tree: ranges, board, pot and stacks stay.
- **Sizes.** One field per street × seat × kind (Bet sizes, Raise sizes, Donk sizes on OOP's turn and river),
  comma-separated. Pio syntax: a bare `33` = 33% pot, `20c` chips, `3x` raise multiple, `e` geometric, `a`
  all-in; the engine syntax (`33%`, `NcMr`, `NeM%`) is still read when typed. Each field validates as it is
  typed through `parse_sizes`; its tooltip shows the engine form and the syntax help; **Setting betsizes**
  opens the same help as a sheet. There is no "same sizes" mirroring and no syntax switch: each box is its
  own, and **Copy from IP to OOP** / **Copy from OOP to IP** copy a whole row in one undo step.
- **Per-box flags.** **Add allin** in every box, **Don't 3-bet** in the boxes of the player who acts last
  (IP), stored per entry (`tree.sizes.<street>[].add_allin / dont_3bet`) against the global defaults.
- **Options** (in this order, our wording):
  - *All-in threshold* in % of the starting stack (`allin_threshold_pct_stack`);
  - *Add allin only below* N % of the pot (`add_allin.max_pot_pct`; typing a limit leaves every box's Add
    allin as it was);
  - *Minimum bet* in chips (`min_bet`);
  - *After an earlier raise, bet only* / *raise only* a formula, each with its checkbox
    (`one_size_after_raise.bet / raise`);
  - *Merge sizes closer than* N % (`merging` = N / 100), with **how does it work?**;
  - **Betting cap**: a checkbox, the number of bets per street (Flop / Turn / River; N bets = `raise_cap`
    N − 1, empty = unlimited) and NL (the last raise goes all-in) or LHE (after the last bet only a call;
    `cap_mode limit`);
  - **Force flop actions**: Force OOP Bet / Force OOP Check / IP Bet, at most one on (`force_flop`; greyed
    when the tree starts after the flop);
  - **Extra lines**: the count of the per-node edits the spot carries (E8: "2 added, 1 removed"); hidden while
    empty, and **Edit…** / **Preview Tree** are hidden until the tree editor (U9) flips `Feature::kTreeEditor`.
  - A checkbox turned off keeps its text (greyed) and writes the off value; on again restores it. Typing a
    value turns the checkbox on; committing an empty field or 0 turns it off.
- **More (iSolver)** (collapsed): Big blind, Rake % and cap (E15; a cap of 0 = no rake, `check_spot` warns
  when % > 0 and cap = 0), Add all-in SPR and Force all-in SPR (the engine's rules), and each seat's stack.
- **Stop conditions.** *Stop at* N % of the pot exploitability (the chips equivalent under it; off = no
  accuracy stop), *Stop after* N seconds (`targets.max_seconds`), Max iterations. They are the document's
  targets block, taken by the next Go.
- **Engine and tree.** Backend, Threads, Profile (§3.6), Suit isomorphism (chosen at Build), then the live
  estimate (Pio's memory feedback while editing): `estimate()` runs on every valid edit, debounced 150 ms, on
  a worker: decisions and boards per street, fp32 memory, available RAM, the GPU check and the backend that
  will run. Red when memory > 70% of available or over the GPU limit for `hybrid`. As built (S2,
  `present_estimate`), with hybrid selected: **GPU buffer** (Metal: the arena against `maxBufferLength`) or,
  on a resident device (CUDA), **GPU memory** ("90% of the river boards, 180.0 MB of 11.00 GB free"); and
  **backend** ("hybrid (CPU + Apple M4 Pro)", or "cpu" with the reason in the notes). No time-to-target
  line yet (the engine's `est_ms_per_iteration` is 0). **Estimate tree size** shows the same as a sheet. The
  tab's sheets (Setting betsizes, how does it work?, Estimate tree size, Save current parameters) close with
  Escape.
- **Buttons.** Build tree / Go / Stop as the menu commands; **Calculate Results** is View ▸ Refresh (⇧⌘R: the
  EVs, equities and exploitability of the current strategies, enabled whenever a solution exists). Under
  them the job-state strip (Empty / Building / Ready / Running / Stopping / Done, the current one filled),
  the job's state sentence and, once measured, the large **exploitability line** ("Exploitable for
  0.251 % of the pot per hand", with iteration, time and stop reason).
- **Trees list.** **Save current parameters** writes the setup to `Library/Trees/<name>.ispot` (subfolders
  with `/`, asks before replacing; the stop conditions and engine settings are saved with it, the solution
  and view state are not). The list shows a
  **Templates** folder (the built-in setups, which keep the current board and rake, and the bundled spot
  files) and the library's Trees folder (`.ispot`, and Pio tree configuration `.txt` files read by the
  importer). A click loads one in one undo step ("Load Tree Configuration", which also restores the saved
  stop conditions and engine settings the file has, or "Load Betting Structure", the tree only). The list is
  rescanned whenever the tab is shown and on every library reload (all windows), so files saved elsewhere
  appear.
- **Clipboard.** **Copy to clipboard** is Tree ▸ Copy Config (Pio's tree configuration text), **Copy JSON**
  copies the spot as written, **Paste** takes gs.spot/2, gs.spotdoc/2 or a tree configuration text in one
  undo step, logging every importer note.
- **Log.** The window's log (the same lines as Copy Log), with Clear log and Copy, in the right column.

**Calculation state machine** (`JobModel`, mirroring the engine's `JobState`; contract C8/C1, D34):

```
 Empty --Build--> Building --ok--> Ready --Go--> Running --Stop--> Stopping --> Stopped --Go--> Running
            (phase: "tree",  |         |          (phase "warming GPU" until the first   \--target / max iter--> Finished --Go--> Running
             "allocating")   |         |           Metal batch completes; hybrid only)        (Go after Finished: lower the target first)
                             +--error--+---------> Failed
 any state --setup edited--> stale flag (Go disabled until Build)
```

- **Build** parses the spot, builds the tree, constructs the solver and allocates the arena, as Pio's
  Build puts the tree in memory [Pio S1]. Progress carries a `phase` string ("tree", "allocating") for the
  log and the stats block. "Build tree OK!" is logged only after allocation succeeded.
- **Ready** means the tree is browsable with the initial (uniform) strategies, so the line view, card
  picker and node ids can be checked before Go. Value views show "not solved".
- **Go** from Ready shows the phase **"warming GPU"** until the first `hybrid` batch completes: Metal maps an
  11.7 GiB arena in ~1.65 s on first submission (m6.md §8). It is a phase of Running, not a state.
- **What `Job::solution()` returns per state:** Empty / Building / Failed / Closed: `nullptr` (Swift `nil`);
  Ready / Running / Stopping / Stopped / Finished: the live `Solution` (the same object for the life of the
  build; queries while Running are served between batches; after a rebuild or close the old object answers
  every query with `kStale`).
- **Stop** ends at the next batch boundary, then runs one value pass (E2) in Stopping, then enters Stopped;
  "Finished" does the same when the target or the iteration cap is reached.

**Log** (Pio-style lines; content mirrors UPI `calc_results` [Pio S5], wording ours):

```
Building tree... 18 flop / 162 turn / 1,412 river decisions; 1,980 river boards
Allocating 1.72 GB (hybrid, 11 threads, Balanced)... done in 0.9 s
Build tree OK!
Go: target 0.30% pot (0.17 chips), max 1000 iterations
Warming GPU... done in 0.3 s
t=   4.1 s  it  100   exploitable for 0.665 chips (1.21% pot)   EV OOP 24.71  IP 30.29
t=  10.9 s  it  262   exploitable for 0.163 chips (0.30% pot)
Stopped: required accuracy reached.
Results: 10.9 s | EV OOP 24.60 | EV IP 30.40 | MES OOP 24.77 | MES IP 30.55 | exploitable for 0.163 chips (0.30% pot)
```

Above the log, the **sparkline** (exploitability % pot vs seconds, log y axis, the target line) and the
collapsed **Run details** (iteration, elapsed, it/s, exploitability in % pot and chips with the iteration it
was measured at, ETA, memory, backend, threads, profile). MES is `best_response_values()` + starting pot / 2
(the pot-share convention of the EVs, nodeview.md §5), shown at stop. While the Browser tab is showing, a compact readout and Go/Stop stay in the status bar (L1; there is no toolbar).

### 2.4 Range editor (sheet; v0.1 core, L4 frame, U6 full)

Built in L4 (ui_layout_plan.md §3.4, ui_l4.md) and completed in U6 (`ui_u6.md`). The grid's column is as wide as
the square 13×13 grid; the editing column takes the rest of the width:

```
+-- Range: OOP (BB) -------------------------------------------------------------------------------------+
| File v  Copy / Paste v  Preflop orders v  Selection v  View v  Range Arithmetic v                       |
| Select: [All] [None] [More presets… v]      Arithmetic: [+] [-] [Max] [Min]                             |
| +-- 13 x 13 RangeGrid (square) -------------+  [♣][♦][♥][♠]  Suits  [Reset]                            |
| | AA 1 | AKs  | AQs 1| ...                    |  [♣][♦][♥][♠]                                            |
| | AKo  | KK   | KQs 1| ...  weight number at  |  Weight for selection: [0.55] [-] [+]                    |
| | ...                         bottom right    |  [=========o----]   [0] [25] [50] [75] [100]              |
| |                                             |  [Save current range]    Preflop hand orders             |
| |                                             |  gate /                  best .. worst                   |
| |                                             |    u3 oop                Built-in                        |
| |                                             |    u3 pairs                Default                       |
| |                                             |                            Equity vs Random              |
| |                                             |  AA (6/6)              [Pin] [Lock]                      |
| |                                             |  [A♦A♣ 1.00][A♥A♣ --][A♠A♣ 1.00]                         |
| +---------------------------------------------+  [A♥A♦ --  ][A♠A♦ 1.00][A♠A♥ 1.00]                       |
| [From clipboard]   Top [100] % [-] [--------o] [+]  [ ] From–To                                         |
| [AA,QQ-99,KQs                                                                                    ]      |
| 30.0 combos (2.7%)   [Invert] [Swap with IP (BTN)] [Undo] [Redo]                        [Cancel] [OK]   |
+--------------------------------------------------------------------------------------------------------+
```

- **Working since v0.1:** paint with click / drag / ⌥-drag / ⇧-rectangle and the keys 0–4, the weight for
  the selection (field, −/+ by 0.05, slider, presets 0 / 25 / 50 / 75 / 100), the text box synced both ways
  (C++ formatter, exact round trip, range.hpp), combo count, Invert, the sheet's own undo / redo. Range entry
  tedium is a top complaint about the reference solver [Pio S23], so painting is in v0.1.
- **Added in L4:** the pull-down menus (File, Copy / Paste, Selection, View), Select All / None, weight numbers
  in the cells, the library's Ranges folder as a list beside Save current range (a click loads the file into the
  editor as one undo step; Save current range saves the editor's range, not the document's), the hovered class's
  combo tiles (every combo at once: suited 2 × 2, pairs 3 × 2, offsuit 3 × 4), From clipboard, and board-blocked
  cell backgrounds (`GridColors.blocked`) under the hatch.
- **Completed in U6 (`ui_u6.md`):**
  - **Select presets**: `More presets… ▾` popover with `Replace` / `Add` mode toggle and 12 hand-class presets
    (`Pocket Pairs (22+)`, `Suited Hands`, `Offsuit Hands`, `Broadways (T+)`, `Suited Broadways`, `Offsuit Broadways`,
    `Suited Connectors`, `Suited 1-Gappers`, `Suited Aces (A2s+)`, `All Aces (Ax)`, `All Kings (Kx)`, `No Pairs`),
    painted with the current brush weight (falling back to `1.0` when brush is `0`, preserving higher existing weights
    in `Add` mode) and respecting cell/combo locks and active suit filters.
  - **Range arithmetic**: inline `+`, `−`, `Max`, `Min` buttons and `Range Arithmetic ▾` menu combining the
    working range with the clipboard range (clamped to `[0, 1]`, respecting locks).
  - **Suit toggles & interactive combo tiles**: two 4-suit rows (1st / 2nd card; click toggles, Shift-click
    solos, Reset restores all 4 suits) filtering grid paints, plus interactive `2×2` / `3×2` / `3×4` combo tiles
    with pin-to-paint (right-click or Cmd/Ctrl-click a grid cell, or `Pin`), per-combo weight painting (left-click
    paints brush weight, Alt-click clears), and per-combo / per-class locking (right-click tile, `Lock` button, or
    `Selection ▾` lock commands; dashed amber perimeter + padlock badge on locked cells and tiles).
  - **Preflop hand orders & Top-X % / From–To slider**: `Preflop orders ▾` menu (Save / Copy / Paste / Reset to
    Default), `Preflop hand orders` tree listing 4 built-in 169-class rankings (`Default`, `Equity vs Random`,
    `Playability (Suited & Connected)`, `Pairs & High Cards`) and user-saved orders under
    `Library/PreflopOrders/*.txt`, plus the bottom `Top [X] %` slider (synced field, `−/+` step buttons, and slider
    with undo coalescing) and an optional `From–To` percentile band (two synced fields and sliders with undo
    coalescing).
  - **Swap with the other seat**: stages a swap of both seats' ranges inside the sheet's undo stack (`Cancel`
    leaves the document untouched; `OK` commits both seats atomically in one document undo step).
  - **Clipboard importer**: `From clipboard`, `Copy / Paste ▾ ▸ Paste Range`, and range arithmetic accept standard
    range syntax, colon percentages (`AKs:50%`), whitespace/semicolon/newline separators, and bracket-weight
    syntax (`[w]hand,hand[/w]`, auto-detecting percentage vs fraction scale).
- The grid is the shared `RangeGrid` component (§5.2), later the suite's preflop chart editor; the tiles
  take any number of combos per class, so another hand space (PLO) supplies its own grid and keeps the frame.

### 2.5 Tab 2: Browser (large layout)

Revised by L2 (2026-12-07; ui_layout_plan.md §3.2, results in ui_l2.md): Pio's three-column layout on the
design tokens. Before L2 the Browser had a line strip on top, the grid with NODE and VIEW columns beside it,
the action summary below and a combo detail and dock at the bottom.

```
+--------------------------------------------------------------------------------------------------------------------+
| [ Browser ] [ Postflop Tree Building and Calculations ]                                                  (tab strip) |
+-------------------------+-------------------------------------------------------+-----------------+-----------------+
| OOP (BB) Decision       | [Root] OOP 55     IP 55      TURN    OOP 91           | Frequencies vs  | Frequency across|
| r:0:c:b18:c:8d  (click) | [Bet 18 (32.7%)] [Bet 18 (32.7%)] [8♦] [Bet 30 (33%)] | one combo       | runouts         |
| [Board] Q♠ J♥ 2♥ 8♦     |        [Check  ]  [Call   ]  | 8♦ |  [Check  ]        | (U10)           | (U10)           |
| Pot 91 (OOP 0 · IP 0)   |        taken = yellow        +----+                   |                 |                 |
| Stacks OOP 943 · IP 943 |  hint / notice / error line                           |                 |                 |
| strategy @ it N · values @ it N            [Refresh]   |                       |                 |                 |
+-------------------------+-------------------------------------------------------+-----------------+-----------------+
| OOP (BB) to act  Strategy  287.3 combos   | Select data to display          | [Bet 30 (33%)] [Check        ]   |
|      A    K    Q    J    T  ...           | [Strategy][Strategy+EV][S+R][Compare] | 127.7 combos   214.6 combos   |
|  A [AA  ][AKs ][AQs ] ...                 | OOP (BB): [Range][Eq][EV][Blockers] | 31.0%           52.1%        |
|  K [AKo ][KK  ] ...                       | IP (BTN): [Range][Eq][EV][Blockers] | [=========|=============]    |
|  ...  13 x 13, near-square cells,         | [ ] Update the tiles on click only  +-----------------+-------------+|
|       x 0-47 % of the window              | [ ] Square size / Normalize / Bar width (v0.2) | Range Explorer | Combos ||
|                                           | 1st card  ♠ ♥ ♦ ♣   2nd card ♠ ♥ ♦ ♣ (U7)  +-------------------------+|
|                                           | IP EQ: 44.46  OOP EQ: 55.54     | [Clear] [ ] Full bars [ ] %      |
|                                           | 100 |         ..::  [x] OOP     | OOP          Made hands       IP |
|                                           |     |   ..::''    [x] IP      |  ===  6.0c   Set       3.0c  =   |
|                                           |   0 +----------   [x] Equity    | ==== 12.0c  Overpair  12.0c ===  |
|                                           |     0   50  100   [ ] EV        | ...  Draws, Equity, EV, Custom   |
|                                           | AKs                             | OOP: -           IP: -           |
|                                           | [A♠K♠][A♥K♥]   all combo tiles  | [filter expression  ][Copy][Cu…] |
|                                           | [A♦K♦][A♣K♣]  at once, ⌥ freezes|                                  |
+-------------------------------------------+---------------------------------+----------------------------------+
| status bar: engine | messages | it N · exploitability · time · state   sparkline [Go] [Stop]                       |
+--------------------------------------------------------------------------------------------------------------------+
```

- **Arrangement** follows Pio's large layout [Pio S8][GK]: the node info box top left, the line beside it,
  two framed regions top right (hidden until U10 flips `Feature::kRunouts`); under them the grid (default x 0–47 %,
  or 0–56 % in Double Grid), a middle column (default x 47–74 %, or 56–78 % in Double Grid) and a right
  column. View ▸ Panels hides the graph slot, the combo tiles and the right column's tabs. Persistent draggable
  splitters separate the three columns and the middle column's graph and combo tiles (U8; double-click resets
  a splitter to its default).
- **Node info box** (top left). The decision ("OOP (BB) Decision", or the street being dealt at a chance
  node), the node id as text (the r:0 form `r:0:c:b18:c:8d` by default, canonical `X/B18/C/D8d` by setting; a
  click or ⌘L turns it into a field that accepts either form; a right click copies it in either form or as
  an `isolver://` link to a saved solution), the Board button and the board's cards in the deck's colours
  (the button and a card dealt on this line open the card picker at that deal; a card of the spot's own
  board points to the tree-building tab; with no deal above, the Board button says so), the pot with each
  seat's chips in front on this street (0 · 18 after a bet of 18; `gs::app::street_chips`), the stacks, and the muted
  stamps "strategy @ it N · values @ it N" with [Refresh] (⇧⌘R). Seats and cards come from the model.
- **Line view** (beside the node info box): a `Root` chip, then one column per node of the line with each
  action as a chip, the taken action yellow. A bet's, raise's or all-in's chip carries its size in % of the
  pot, "Bet 18 (32.7%)" (Pio 3.8; one decimal, a whole number kept whole; nothing added in % pot units,
  where the label already is the share); columns are five control heights wide. No frequencies on chips.
- **Data buttons** ("Select data to display"): Strategy, Strategy+EV, S+R (Strategy+React, U15), and Compare (U15), then one row per seat of the node with Range, Eq, EV, and (hidden until built) Blockers
  (the short labels; the tooltips carry the long names). A seat's button shows that seat's
  grid in that view; Strategy and Strategy+EV (buttons, ⌥⌘1–2 or the View menu) go back to the actor. The action
  boxes keep the actor's actions in every view. ⌥⌘1–7 and the View menu stay. Units
  (Space, View ▸ Units), View ▸ Frequencies (U15: Combo / Real) and View ▸ Show Folded Hands are menu and key commands only.
- **Options.** "Update the tiles on click only" (the refresh-on-hover setting, inverted); square size, normalize and bar width by weight (C6 weight modes, U15). The suit rows (one per hole card, `suit_filter_rows`) are the hand filter's (U7, §2.9).
- **Graph** (U7, ui_u7.md): per shown seat and metric, the seat's range as a sorted-value curve. The x axis is
  the combo's position in the range by matchup weight (0–100, ticks every 10, or 25 when narrow). The y axis
  is equity in %, or EV in % of the node's pot; above 100 it grows in steps of 25, coarser (50, 100, 250, …)
  past 12 ticks. Every combo is a round marker.
  - Show boxes on the right: one per seat of the node, then Equity (on) and EV (off). They persist in
    Settings.
  - Legend above the plot, in-position seat first, EQ before EV: "IP EQ: 44.46", "IP EV: 88.31" (current
    units), each with its series swatch. The tooltip gives the combos, EQR and the values stamp. In a value view, the legend row also
    shows the grid seat's readout ("OOP Equity: 50.14", or "172.4 combos · 14.66 %" in Range).
  - Markers carry the selection and the curves never re-sort:
    - a hand filter thins the curves and marks only the passing combos;
    - a selected action box sizes the actor's markers by frequency (other curves thin);
    - a hovered explorer row marks its combos in the highlight colour;
    - hovering the grid or the graph does nothing.
  - Notes: "No equity at this node", "No values yet: Refresh (⇧⌘R)". The node values per seat that L2 showed
    here are the legend and its tooltip.
- **Combo tiles.** Every combo of the hovered (or pinned) class at once, no paging (L2 + L4 integration):
  suited 2 × 2, pairs 3 × 2, offsuit 3 wide × 4 high, as Pio (the app core's `gs::app::tile_grid`: at most
  three columns, otherwise as square as it can be; the shape depends only on the combo count, and a hand
  space with many combos per class will need another view). Each tile: the cards, the
  strategy bar and the per-action frequencies (plus EV in Strategy+EV, EV / equity / EQR / weight in the
  value views). The tiles share the panel and shrink with it, stepping the type down (Body, then Caption);
  a line too narrow for its label shows the short label (the action's token: B18, X), and an action's line
  too narrow for that shows the swatch alone, never a bare "…"; lines that still do not fit end in a "+N"
  mark with the full text in the tile's tooltip; a tile too short for every line leaves its strategy bar out
  first when that shows more lines. Tile order (`gs::app::tile_slot`, Pio's): suited ♠♠ ♥♥ / ♦♦ ♣♣; pairs by
  the second suit, then the first (Q♠Q♥ Q♠Q♦ Q♥Q♦ / Q♠Q♣ Q♥Q♣ Q♦Q♣); offsuit one row per suit of the high card,
  its columns the low card's other suits. ⌥ freezes them; blocked combos are hatched with the reason. The
  range editor's tiles follow the same rule and order.
- **Right column.** Size grouping strip (`Sizes: All | Bucket | Simple`, U15) above the action boxes (filled with the action colour: label with the size in % of the pot as
  on the chips, combos, frequency, EV in Strategy+EV) with the range's strategy bar under them; a click
  filters the grid, ⌘-click adds, and a selected box gets a green ring outside it (`Accent.selection`),
  apart from the keyboard focus border. While the pointer is on a box, its line replaces the strategy bar (wrapping cleanly in narrow columns, B7):
  "Bet 18 (32.7%)  195.4 combos (52.54%)  ·  real 52.54%" (combos, frequency, and the matchup-weighted
  frequency, including for filtered and action-weighted ranges since U15 / U7-b7). A selected box also weights the range by the
  action's frequency (U7): the boxes show the weighted range's strategy, the explorer weights the actor's rows
  and blanks the other side, and the graph sizes the markers. While an explorer row is hovered, the boxes show
  that row's strategy. A right click on a box copies the range taking that action. Under them the tabs Range
  Explorer (U7, the default tab; §2.9) | Combos (the per-combo table, §2.6).
- **Log.** The Browser has none; Solver ▸ Show Log brings up the tree-building tab, whose right column holds
  it.
- **Browsing while solving** is allowed. Strategy and range data carry an iteration stamp; the browser
  re-queries on navigation and on Refresh (⇧⌘R), with an LRU `NodeCache` and stopped-only child / ±1-card prefetch (D8, U15). **Values while solving** come from the last value
  pass: one runs automatically at Stop / Finish, Refresh requests one while running, and automatic value passes run while solving when enabled in Settings (`Job::set_value_refresh`, U15; the stamps show
  "values @ it N", "(stale)", "≈ … (estimated)", "no values yet: Refresh computes them", "not solved yet").
  EV is shown in every view; equity and EQR need the Equity / EQR view or equity panel on a live solve (they are expensive at flop
  nodes), so in the Strategy view they show "–". Stale EQR shows "–" until refreshed (E2b, U15).

**Line view (Pio's chip line)**

```
 [Root]  OOP 55     IP 55      TURN     OOP 91        header: actor and pot before acting
         [Bet 18 ]  [Bet 18 ]  +----+   [Bet 30 ]     one chip per action, no frequencies;
         [Check  ]  [Call   ]  | 8♦ |~  [Check  ]     the action taken on this line in yellow
                    [Raise  ]  +----+                 card chip: the dealt card ("~" = solved as an
                                                       isomorphic card); click opens the card picker (§2.8)
```

- Click any action in any column to re-branch there (line memory keeps legal downstream steps when enabled, D15, U15; columns size to their widest label, B7); the Root chip goes to
  the root. Labels: "Check", "Call", "Fold", "Bet 18", "Raise to 54", "All-in 975"; size suffix per View ▸
  Units. **View ▸ Line Frequency Overlay** (U10, `ui_u10.md`) requests `kLineFreq` and overlays cumulative
  line frequencies on column captions plus per-action frequencies on chips. To the right of the line view sit
  the two top-right frequency boxes (**Frequencies vs one combo**, card-removal-adjusted acting frequencies
  against the hovered/pinned class, and clickable **Frequency across runouts**, weighted average across the
  current line's runouts). Long lines scroll horizontally and keep the current column in view. Back / Forward
  are ⌘[ / ⌘] and the Navigate menu (no on-screen buttons since L2).
- Keyboard: 1–9 take action *n*; ⌫ up one node; ⌥⌘↑ root; at a chance node, typing a card ("8d") deals it.
  **Esc** clears one level per press: first the pinned cell and the keyboard focus cell, then the
  multi-selection, then the action filter (`GridInteraction::clear()`, then the filter). An Esc with nothing
  to clear goes on.

### 2.6 Strategy grid, action summary, combo detail

**Cell anatomy**

```
 full cell (default, Pio's)       fill height ∝ weight (ours)      square size / band width ∝ weight (Pio options)
 +------------------+             +------------------+             +------------------+
 |AKs           3.5c|  label;     |AKs           3.5c|             |  +------------+  |
 |DDD|RRRRR|GGGGGGG |  optional   |                  |             |  |AKs         |  |
 |DDD|RRRRR|GGGGGGG |  value      |DDD|RRRRR|GGGGGGG |             |  |DD|RRR|GGGG |  |
 |B91 .2 B30 .5 X .3|  overlay    |DDD|RRRRR|GGGGGGG |             |  +------------+  |
 +------------------+             +------------------+             +------------------+
   bands = reach-weighted action mix of the class's live combos, vertical, full height;
   band order = Pio's: largest bet/raise first, then check/call, fold last (setting: engine order)
   v0.1 ships full cell + fill height; Pio's square-size and band-width options are v0.2 (U15)
```

Settled by the W0 checklist (§2.14 items 1–2; contract C6, docs/design/gui_presentation.md §5–6).

- **Data.** Computed in Swift (`SuiteCore.HandMath`) from the node's 1326 arrays: per class the
  reach-weighted mix, combos in range and live combos. Weight = combos in range / live combos (used by the
  weight modes). Fully board-blocked classes are hatched; zero-reach classes are dark grey with their label,
  as in Pio ("Show folded hands" outlines them).
- **Band order** is Pio's (aggressive first: all-in, bets/raises by size descending, check/call, fold),
  verified from screenshots (§2.14 item 1); the engine's action list is passive-first, so views permute.
  A setting switches to engine order.
- **Overlays (v0.1).** *Strategy+EV*: bands plus the class EV in the corner, per-action EV in the detail
  and the action summary; tutorials rate it Pio's most useful view [Pio S19]. *EV / Equity*: heat maps with
  the number in the cell. *Range*: weight in range at the node, either player. **v0.2:** *EQR* heat map and
  *Compare EV* (diverging colour by EV(A) − EV(B) [GW S1]). As built (S2): in the value views an in-range
  cell is coloured whole (a heat colour at weight height was unreadable for small weights; Pio colours EV
  and Equity cells fully); the strategy views keep the fill-by-weight height. Not in range, and the part of an in-range cell above
  its weight, are the grid greys (`GridColors.nir` / `nir-pair`, pairs lighter; ux_tokens.md decision 9).
- **Interaction.** Hover highlights and drives the combo detail and summary preview ("refresh on click" is
  Pio's alternative, a setting [Pio S7]). Click pins; ⇧/⌘-click multi-select (copy, export, later locking).
  Hold ⌥ to freeze the detail [Pio S3]. Arrow keys move a focus cell when the grid has focus. ⌘+ / ⌘− zoom.
- **Rendering.** One `Canvas` with manual hit testing (`onContinuousHover`): 3.1 ms per full redraw versus
  29.6 ms for one view per segment, and robust under solver load [R-tech §4.1]. Hover state lives in a tiny
  observable, so hovering never rebuilds the grid data.
- **Accessibility.** `accessibilityChildren`: one element per cell ("AKs: check 38%, bet 30 62%, 4 combos").

**Action summary.** One chip per action in its colour: label and size (chips and % pot), range frequency
(combo-weighted; the box's hover line also shows the "real", card-removal-adjusted frequency since the Browser
follow-up, §2.5; the "real" mode in the boxes and the grid, View ▸ Frequencies, is v0.2, research v2 item 4
[Pio S4]), combos and average EV of the hands taking it. A thin bar shows the whole range's mix. Clicking a
chip filters the grid to hands that take that action (others at 25%), ⌘-click adds actions, Esc clears
it once the pin, focus and selection are cleared (§2.5) [GW S1] (first item on the cut list, §6.2).

**Combo detail** (hover panel)

```
 AKs at r:0:c:b18:c:8d   OOP to act   (frozen: ⌥)                       sort [EV v]   [Copy] [CSV v0.2]
        Ks        Kh        Kd        Kc          <- suit matrix (6 pair / 4 suited / 12 offsuit cells)
 As  [GGRRRD]     -         -         -              each cell = combo's mix; blocked = greyed with reason
 Ah     -      [GRRRRD]     -         -
 ...
 combo   strategy bar               Check  Bet30  Bet91    EV    EV·X  EV·B30 EV·B91   Eq    EQR   Weight
 AsKs    [GGGGG|RRRRRRRRR|DDDD]     28%    52%    20%     51.2   50.1  51.6   51.3    71%   112%   1.00
 AhKh    [GGGG|RRRRRRRRRR|DDDD]     25%    55%    20%     50.9   ...
 class   [GGGGGG|RRRRRRRR|DDD ]     38%    49%    13%     50.3                        70%   111%   3.50
```

### 2.7 Ranges at the node; EV, equity and EQR

- **Range** view = reach at the node (initial weight × own strategy along the path), as a heat map with
  combos per cell; node totals (combos, EV, equity for both players; EQR from v0.2) under each grid.
- **EV**: chips the hand expects to win from the pot as it stands at this node, fold = 0 (Pio's convention
  [Pio S7]); **Equity**: showdown share against the opponent's range at the node, with card removal
  ("matchups" [Pio S4]); **EQR** (v0.2) = EV / (equity × pot). Value heat maps use a palette distinct from
  action colours, so a value map is never read as a strategy.
- **v0.2 Ranges dock panel**: OOP and IP side by side with an equity-distribution chart (Swift Charts;
  percentile vs equity [GW S2]) and "Copy range" in Pio text, per action too.

### 2.8 Runout selection and vertical browsing

```
+-- Turn card  (after X, B18, C)   next: OOP to act -------------------------------------------+
|        A    K    Q    J    T    9    8    7    6    5    4    3    2                         |
|  s   [As ][Ks ][## ][Js ][Ts ][9s ][8s ][7s ][6s ][5s ][4s ][3s ][2s ]                     |
|  h   [Ah ][Kh ][Qh ][## ][Th ][9h ][8h ][7h ][6h ][5h ][4h ][3h ][## ]                     |
|  d   [Ad ][Kd ][Qd ][Jd ][Td ][9d ][8d*][7d ][6d ][5d ][4d ][3d ][2d ]                     |
|  c   [Ac~][Kc~][Qc~][Jc~][Tc~][9c~][8c~][7c~][6c~][5c~][4c~][3c~][2c~]                     |
|  ## dead   * current   ~ isomorphic: solved through its representative (shown on hover)     |
|  Colour by: [Off | action freqs | EV / Eq / Range per seat]   (U10, off by default)            |
|  Type a card: [8d]    ⌘↑/⌘↓ rank   ⌘←/⌘→ suit   (⇧⌘ for the outer card)                    |
+----------------------------------------------------------------------------------------------+
```

- **Every live card is selectable**, including isomorphic ones; the engine resolves them to the solved
  representative and permutes every per-hand vector, so the user always sees the suits chosen (E3).
- **Vertical browsing** (Pio's most praised navigation [Pio S7][Pio S19]): ⌘↑/↓ change the rank and ⌘←/→
  the suit of the card at the nearest chance node above the current node, keeping the action line below it.
  ⇧⌘+arrows do the same for the outer chance node (the turn while on the river; Pio's behaviour here is
  [GK]). If the line does not exist under the new card, navigation stops at the deepest common node and the
  status bar says so. Keys are active when focus is not in a text field. As built (S2, `card_nav.hpp`,
  `BrowserModel`), the deepest common node has two cases: the new card is dealt later on the line (turn
  8c → 9c while the river is 9c), and the path stops at that later chance node; or an action does not exist
  under the new card, and the path is cut before it. The note shows under the node field and in the status
  bar. A burst of keys moves one card per press before any answer arrives. ⌃ instead of ⌘ (D9 "⌃ by
  setting") is not built: Settings ▸ Shortcuts offers the choice (`shortcuts.vertical_browsing_ctrl`), but
  nothing reads it, so the keys stay ⌘.
- **Runouts (Hotness) window (U10, ⇧⌘H, `ui_u10.md`)**: dedicated window opened from Analysis ▸ Runouts
  (Hotness) or by clicking the Browser's "Frequency across runouts" box. Shows all next cards in a 13 × 4
  (`2..A` × `♣ ♦ ♥ ♠`) strategy/heat grid with per-suit and overall average cells, per-player and per-action
  metric tabs, board-relative and text filters, highest/lowest shortlists, Follow Browser, and a sortable
  `Table` tab with a pinned `Average` row and TSV copy. Clicking any available card jumps the Browser there.
  The card picker also offers an optional `"Colour by:"` dropdown (off by default) for scalar metrics, and
  **View ▸ Runout Strip** toggles a compact horizontal runout strip in the Browser (off by default).

### 2.9 Range Explorer and filters (U7, as built; ui_u7.md)

- **Range Explorer**, the right column's first and default tab (Analysis ▸ Range Explorer ⇧⌘X shows it).
  - Header: Clear, Full bars, c / % (combos or share).
  - Groups in one scrolling list:
    - Made hands, strongest first (`category_defs`).
    - Draws: combo, nut flush, flush, open-ended, gutshot, backdoor flush with 2 cards, with 1 card, backdoor
      straight, overcards, no draw. The backdoor split is in the app core.
    - Equity 75+ / 50-75 / 25-50 / 25-.
    - EV 100+ / 75-100 / 50-75 / 25-50 / 25- (% of the pot).
    - The user's custom groups.
    - The buckets' visibility and edges are in Settings ▸ Data presentation. Groups without their data (no
      categories preflop, no equity) are left out.
  - Rows:
    - With two seats, two-sided: seat 0's bar grows leftward, then its amount ("6.0c" or "15.4%"), the
      name, seat 1's amount, and seat 1's bar. With another seat count, one line per seat.
    - The acting seat's bar is split into the action colours; others are grey. Bars scale to the seat's
      largest row as counted; Full bars fills every non-empty bar.
    - Rows empty in the unfiltered range are hidden; rows a filter empties stay at 0.0c.
  - Footer: "OOP: 34.1c (12.0%)   Filtered   IP: …"; the amounts read "-" without a filter.
  - Under the footer:
    - the expression field: it applies as it parses, and an error keeps the last good filter with a red
      border and the column;
    - Copy: the filtered range of the grid's seat as range text;
    - Customize…: custom groups as "Name; expression" lines, where errors block OK;
    - ?: shows or hides the syntax help under the field.
  - A picked or typed custom group that no longer exists turns the filter off; the field's error line says
    so ("Filter off: no custom group named …") until the filter changes.
- **Hand filter** (`gs::app::FilterSet`, part of the view state, so it persists across navigation).
  - Picking rows:
    - A click on a row selects it (green outline); a right click excludes it (red outline).
    - Rows OR within a group, negated rows AND, and groups AND:
      `(two_pair || top_pair) && (flush_draw)`, `(!third_pair && !low_pair)`.
    - A typed expression replaces the picks and outlines no row. The grammar: names, `eq > 75`,
      `ev <= 25`, `A` / `AKs` / `QQ+`, quoted custom names, `!`, `&&`, `||`, parentheses.
  - The suit rows add one clause each and stay out of the expression. A click keeps one suit, clicking it
    again returns to any, and ⌘-click adds a suit.
  - Every group counts the hands passing the whole filter (not faceted; user decision Q3).
  - Where the filter shows:
    - the grid aggregates the passing combos, and a class with none draws as out of range;
    - tiles and the Combos table mark the rest "filtered";
    - the action boxes show the filtered range, with its own matchup-weighted real frequency (U15, U7-b7);
    - the graph marks the passing combos.
  - Hovering a row previews it in the boxes and the graph.
  - Esc clears the filter after the pin, the selection and the action filter; so do Clear and Edit ▸ Clear
    Hand Filter.
  - The cell menu's "Show AJs in Range Explorer" filters to the hand.
  - Not built: faceted counts, a grid overlay on row hover, suit-specific grid labels (ui_u7.md §5).
- **Combos** tab: sortable table of the hovered class's combos (§2.6). File ▸ Export ▸ Node as CSV… (⇧⌘E) writes
  every combo of every seat at the node, with the filter column.
- **Blockers** panel (v0.3): how holding each card changes the opponent's response frequencies [GW S1].

### 2.10 Adaptive small layout and Double Grid (U8, done 2026-12-08, `ui_u8.md`)

Below 1,280 × 800 logical px (when **View ▸ Layout** / **Settings ▸ Appearance ▸ Browser layout** is `Auto`, or forced via `Small`), the Browser switches to its compact layout: compact node info and line chips on top; a compact header bar with `[Grid | Explorer]` main tabs, compact data buttons (`Strat`, `S+EV`, `Rng`, `Eq`, `EV`), and a `2× Grid` toggle; on `Grid`, the grid(s) alongside the Action Summary, Options/Suits, and collapsible `Combo Tiles`; on `Explorer`, Options/Suits + Distribution Graph alongside `Range Explorer | Combos`. **View ▸ Double Grid** (`⌥⌘G`) shows both players' grids side by side in either layout (one data selection applied per player; Strategy/Strategy+EV shows Strategy for the acting player and Range for the non-acting player), with hovering or clicking either grid driving Combo Tiles, Combos, and the cell context menu for that player. Main tab, dock tab, draggable splitters (with separate single-grid and double-grid presets, double-click to reset), and panel visibility persist separately per layout in `state.json`.

### 2.11 Later screens (sketches, to show the components slot in)

**Tree editor (U9, done 2026-12-08, `ui_u9.md`)**

Dedicated `TreeEditorWindow` opened by Tab 1's **Preview Tree**, **Extra lines ▸ Edit…**, or **Tree ▸ Tree Editor…** (`⌥⌘E`). Reuses the Browser's `LineView` chip strip on the cardless template tree (`gs::api::describe_tree`, E8) with sizes + `% pot` and `D*` chance placeholders, shows E8b bet-size provenance (`OutlineNode::action_provenance`) for the selected bet/raise/all-in chip with a **Remove** button, edits all four E8 operations (`add_size`, `remove_action`, `replace_sizes`, `raise_cap`) with live base → edited decision/node/memory diffs, displays the ordered `tree.edits` list with `All / Added / Removed / Other` filters and click-to-jump / dependency-safe delete, and commits on **Apply** as one undoable step (`Edit Tree Lines`) that syncs Tab 1's `Extra lines:` summary row. Edits live in the spot (`tree.edits`, keyed by template path), so they survive rebuilds, saves and paste.

**Preflop Tree Editor (MC21b, done 2026-12-12, `mc21.md` §8, §14)**

`PreflopTreeEditorWindow` (a preflop document's **Tree ▸ Tree Editor…** `⌥⌘E`, routed by document kind; the setup
tab's **Preview Tree** and the Tree edits row's **Edit tree…**; a size field's "edited at N spots" mark; the
browser node id's context menu **Edit this spot…**). U9's model for a rules tree: the seat strip and the actor's
action chips walk the tree (Back, Root, Spots ▾ over the edited tree); the node's actions as checkable rows with
their provenance in words ("Rule 6 · Facing an open, BB · 5x", "Edit #2 · this spot", "Every BB · facing an open ·
from BTN · heads-up (edit #1)"), removed rows struck through, the cap's Call and limps while open limps are off as
disabled rows with the reason ("Turn on open limps"); **Add size** with its preview; the scope (this spot, every
similar spot in this line from an anchor, every similar spot) with droppable term chips and the match count; what
lies below each action against the document's tree; the edit list (badges Menu / Add / Remove / Pattern, statuses,
filters All / This spot / Patterns / Stale, click to jump, Delete asking about the edits below, stale edits'
Re-anchor ▾ and Remove). Undo / Redo inside the window; **Apply** writes the list in the normal form with fresh
`hint`s as one document undo step "Edit Preflop Tree". Read-only in browse mode. The setup tab keeps its fields
editable with edits present and asks before a change that would strand them (Re-anchor / Remove Them / Cancel), a
seat count over node edits (they go, patterns stay) and a preset over edits (Discard).

**Node Locking and Compare Nodes (v0.2, U11 — built, [ui_u11.md](ui_u11.md))**

```
+-- Node Locking: OOP (BB) · r:0:c:b18:c:8d  [Util v] [Select v] [View v] [Settings v] [Copy] [Paste] -+
| [Adjusted][Original][Equity][EV][EV mistakes]   | Selection: [All][Unlocked][Locked]   34.2/287.3c   |
| Highlight: [x] Selected [x] Locked [ ] Unlocked | [13x13 mini] [Filter expr] [Apply] [?]             |
| [Whole-range ActionSummary + mix bar]           | [Select All][Clear][Invert][Browser][Categories v] |
+-------------------------------------------------+----------------------------------------------------+
| 13x13 StrategyGrid                              | Strategy Sliders (Mix <= 1.0% pot)                 |
|  - selected = outline                           |  Bet 68 [=======|---] [45.0%] [ ] Don't touch      |
|  - locked = dashed amber border + padlock       |  Check  [====|------] [55.0%] [ ] Don't touch      |
|  - heat legend in Equity / EV / EV mistakes     | [Selection preview bar]   EV cost: -0.14 chips     |
|                                                 | Lock on: [This card][All runouts]                  |
|                                                 | [Lock Selected] [Unlock Selected] [Revert]         |
|                                                 | Combo Tiles (2x2 / 3x2 / 3x4, click to toggle)     |
+-------------------------------------------------+----------------------------------------------------+
| [Lock All] [Unlock All]  Locked: 34.2c · Changed (unlocked): 4 combos   [Compare...] [Cancel] [Save] |
+------------------------------------------------------------------------------------------------------+
```

Changes apply at **Save and Close** through `Job::check_locks` and `Job::apply_locks`, then Go re-solves (with
optional per-seat stop-on-gain via `Targets::target_seat` on the Tree tab). Moving sliders uses
`adjust_lock_strategy` (smallest EV loss first within the mixing threshold). Modifying sliders without clicking
**Lock Selected** writes `"lock": false` (E10b); locked combos write `"lock": true`. Locking an isomorphic
runout opens the **Suit Isomorphism Conflict** sheet listing affected runouts and the memory delta, offering
`Apply to Whole Class` (disabled for board-symmetry conflicts) or `Rebuild Without Isomorphism (+X MB)`.
Opened `.isol` files open Node Locking in read-only mode. **Compare Nodes** (`Analysis ▸ Compare Nodes…`, or
`Compare…` inside Node Locking) shows before / after `Strategy`, `EV`, `EV Diff`, and `Strategy Diff` views
with synchronized hover and a per-combo delta table. Locked nodes carry padlocks in the Browser's line view,
Node Info box, and StrategyGrid cells.

**Library (U5, done 2026-12-08, `ui_u5.md`)**: a three-pane window (`Window ▸ Library`, `⌥⌘L`) over `gs::api::Store`: sidebar (All Solutions, Recent, Full Saves, Spots Without Solution, Older Version, Folders, Tags), search grammar (`board:K72 tag:srp mode:full explo<0.5`) with inline errors, sort, `spot_key` grouping (MC0b), explicit **"Made by an older version"** listing for legacy `gs.sol/1` / `gs.spot/1` / `gs.spotdoc/1` files, and an inspector with provenance, convergence sparkline, root EVs/equities/MES, tags editor, and actions (**Open**, **Continue…**, **Re-solve…**, **Copy Link**, **Reveal**, **Delete…**).

**Job Queue (v0.3)**: boards × one `.ispot` template, accuracy, save mode, output folder; per-job progress,
ETA and memory; jobs run one at a time (one solving arena); a dry run shows how many boards are already in
the library [GW S23].

**Study (v0.4+, GTO-Wizard style)**

```
+-- Study . Cash 6max 100bb -------------------------------------------------------------------------+
| SPOT SELECTOR  UTG[F] HJ[F] CO[F] BTN[R2.5>] SB[F] BB[C>] | FLOP [K♠7♦2♣ v | All flops]  LINE ...    |
+---------------------------------------------+---------------------------------+--------------------+
| StrategyGrid (same component)               | NODE / ActionSummary (same)     | VIEW + ComboDetail |
+---------------------------------------------+---------------------------------+--------------------+
| DOCK [Range Explorer] [Ranges] [Combos] [Reports: ReportTable / ReportChart over 1,755 flops]        |
+----------------------------------------------------------------------------------------------------+
```

**Deviation (MC7, 2026-12-08):** the first preflop browser does not open a Study window. It lives in the
document window: a preflop spot's Tab 1 is "Preflop Setup and Calculations", and the SpotSelector (seat chips,
Spots ▾) is a strip above the Browser tab's top row, over the same grid, data buttons, line and Range Explorer.
A Study window can host the same strip later (docs/design/mc7.md §4, deviation 1; open question 1 there).

### 2.12 Interaction model: menus and shortcuts

Menus follow Pio 3.12's task grouping [Pio S12] mapped onto the macOS menu bar. **Hidden until built (user
decision 2026-12-07, `ui_hide_unbuilt.md`)**: unbuilt features are hidden from menus, dialogs, tabs, and the
shortcuts window rather than shown as disabled placeholders, and no user-visible text carries version labels
(`"v0.2"`, `"v0.3"`, `"coming in"`, `"later version"`). Every unbuilt item stays in the catalog behind a single
`gs::app::Feature` switch (`src/app/features.hpp`) so its shortcut stays reserved and inert (no status-bar
message) until its owning package flips the switch on. Built items remain visible and are enabled or disabled by
state as before.

**Menu order (L1, decisions of 2026-12-07)**: Pio 3.12's order. macOS: `iSolver | File | Edit |
Favorites | View | Navigate | Tree | Solver | Analysis | Window | Help` (Edit and Window because macOS expects
them; Settings… in the app menu; `Favorites` is visible since U5). Linux, drawn in the
window: `File | Edit | Favorites | View | Navigate | Tree | Solver | Analysis | Settings | Help` as Pio (Settings
holds Settings… and Theme ▸ Light / Dark; the Window items sit in View ▸ Window, since Pio has no Window menu).
The gate checks the native order on macOS (`menu-order`).

| Menu | Items (shortcut) |
|---|---|
| iSolver (app menu, macOS) | About iSolver; Settings… ⌘,; Hide ⌘H (system); Quit iSolver ⌘Q. On Linux About sits in Help, Settings… in Settings and Quit in File |
| File | New Spot ⌘N; New from Template ▸ (the bundled templates; the unbuilt ⇧⌘N chooser item is hidden behind `Feature::kTemplateChooser` until built: S2's U3 put templates in Tab 1); Open… ⌘O; Open Recent ▸ (Clear Menu); Close ⌘W; Save Spot ⌘S; Save Spot As… ⇧⌘S; Revert to Saved; Save Solution… ⌥⌘S (Standard and Full since U5; works on live solves and as Save As on opened `.isol` files; v0.3 smaller modes hidden); Edit Spot as New…; Load Range ▸ (the library's ranges, Show Ranges Folder); Save Range As… (U3); Export ▸ Node as CSV… ⇧⌘E (U7), Grid Image… (U15: RGBA8 PNG of the grid column). Changed in S1 for the Slint shell: no `DocumentGroup`, so no Duplicate / Rename, and Save Spot As… takes ⇧⌘S (accepted, R3.4); a bare gs.spot/2 `.json` is never overwritten: Save goes through Save As with `<stem>.ispot` |
| Edit | Undo / Redo (setup, range painting, tree edits); Cut / Copy / Paste (in range fields: range text; in the browser: Copy = the selected action's range at the node in range text); Copy Node Table (TSV, U15); Clear Hand Filter (U7: the Range Explorer's filter); Select All |
| Favorites (U5) | Add Current Node ⌘D; Add Current Spot; the dynamic favorites list (`SolutionID`-based, D36); Manage Favorites… |
| View | Browser ⌘1; Postflop Tree Building and Calculations ⌘2 (the tab strip's order, L1); Strategy ⌥⌘1; Strategy+EV ⌥⌘2; EV ⌥⌘3; Equity ⌥⌘4; EQR ⌥⌘5 (U15); Range ⌥⌘6; Compare ⌥⌘7 (U15; diverging EV(A) − EV(B) with action selectors and Swap); Double Grid ⌥⌘G (U8, checkable; replaced the pre-L2 Grid Player submenu per D44); Units ▸ Chips / % Pot / bb ⌃⌘U (Space in the browser); Frequencies ▸ Combo / Real (U15); Show Folded Hands; Cell Fill ▸ Range height / Full / Opacity (U15, plus weight checkboxes in the Browser); Panels ▸ Graph, Combo Tiles, Range Explorer and Combos (L2; persisted per layout since U8); Line Frequency Overlay (U10, checkable); Runout Strip (U10, checkable); Layout ▸ Auto / Large / Small (U8, synced with Settings); Zoom In ⌘+ / Out ⌘−; Enter Full Screen ⌃⌘F (F11 on Linux / Windows) |
| Navigate | Back ⌘[; Forward ⌘]; Up One Node ⌫; Root ⌥⌘↑; Take Action 1–9; Next / Previous Rank ⌘↑ / ⌘↓; Next / Previous Suit ⌘→ / ⌘←; Outer Card Rank / Suit ⇧⌘+arrows; Choose Card… ⌘K; Go to Node… ⌘L; Refresh Values ⇧⌘R |
| Tree | Build Tree ⌘B; Tree Editor… ⌥⌘E (U9; a preflop document: the Preflop Tree Editor, MC21b); Copy Config ⇧⌘C; Paste Config ⇧⌘V; Templates ▸ |
| Solver | Go ⌘R; Stop ⌘.; Reset Solution; Performance ▸ Background / Balanced / Max (also the status bar's profile link; the toolbar combo is gone, L1); Backend ▸ hybrid / cpu; Show Log (brings up the tree-building tab, whose right column holds the log, L3; the Browser has no log since L2) |
| Analysis | Runouts (Hotness) ⇧⌘H (U10); Range Explorer ⇧⌘X (U7: shows the Browser's explorer tab); Node Locking… ⇧⌘L (U11); Compare Nodes… (U11); Solve Subtree from Here… (v0.3); Round Strategies… (v0.3); Console ⌥⌘C (v0.3) |
| Window (macOS; Linux: View ▸ Window) | Minimize ⌘M; Zoom; the open document windows; Library ⌥⌘L (U5); Job Queue ⌥⌘J (v0.3) |
| Settings (Linux) | Settings… Ctrl+,; Theme ▸ Light / Dark |
| Help | gpusolver Help; Keyboard Shortcuts ⌘/; What the Numbers Mean |

- **Routing** (Slint shell): every item calls the window's `Workspace::can` / `is_on` / `perform` with the
  catalog id; app-level ids (`kUnhandled`) go to the shell (gui_contracts.md §2.2). The SwiftUI design used
  `.focusedSceneValue` / `@FocusedValue`.
- **Cheat sheet (⌘/)** lists everything, grouped like the menus (Menu, Command, Shortcut). The reference
  product's keys where ours differ (Ctrl+↑ / ↓ / ← / → for rank and suit, Ctrl+H for runouts) are listed
  here only: the app names no other product, so the window has no column for them (Browser follow-up).
- **Esc**: one level per press: unpin the cell and drop the focus cell, then clear the selection, then
  clear the action filter (§2.5), then the hand filter (U7, §2.9). **Context menus** on cells (copy combos / class range, show in
  Range Explorer, lock… v0.2) and on line boxes (§2.5). The cell menu as built (S2, U4b): Copy Range of AJs
  (range text); Copy Range of AJs Taking `<filtered actions>` (only while a filter is set and the grid shows the
  actor); Copy Combos of AJs; Pin / Unpin; Add to / Remove from Selection; Clear Selection; Show AJs in Range
  Explorer (U7: filters to the hand and shows the tab); Lock Strategy… (U11: opens Node Locking with the targeted hands pre-selected). A right click inside the multi-selection applies to
  all of it.
- **Drag and drop**: `.ispot`/`.isol` on the Dock icon open (S1: through the kAEOpenDocuments Apple Event).
  Drops into a window are not delivered by Slint's winit backend (accepted, R3.4), which also limits "range
  text dropped on a range field" (U3) to text dragged inside the app.
- **Undo** covers setup, range painting and tree edits; browser navigation uses Back/Forward history.
- **State restoration**: tab, view mode, node path and panels per document, a frame per window kind, and
  splitters, so reopening restores the last node (Pio 3.7 offers this [Pio S13]). Built in S1 as the app
  core's `UiStateStore` (`state.json` in the settings directory), not `@SceneStorage`. Restored frames are
  cascaded but not yet fitted to the current screens (Slint has no screens API).
- **Duplicate shortcuts.** The SwiftUI concern (`DocumentGroup` binding ⇧⌘S / ⌥⇧⌘S) is gone with the Slint
  shell. `isolver_shell_tests` and the gate check the merged catalog for repeated shortcuts, including the
  macOS system items ⌘H and ⌥⌘H, and the macOS gate audits the native NSMenu.

### 2.13 Colours, numbers, settings

> **Superseded (2026-12-06/07, decision 12 / D31 / D41):** "Pio's semantics, hues are ours" and the palette
> table below are **to be replaced by the UX consistency sprint's design-token sheet** (scheduled after the
> current functional round (S3b and wave B), in parallel with wave B's later packages where files don't
> overlap). That sprint introduces three-tier tokens (`primitive -> semantic -> component styles`, with a CI
> lint forbidding raw `px` or `#hex` literals outside token files), a small fixed set of text levels, and
> colours consistent with PioSolver: Pio's actual action colours and heat maps sourced from public
> screenshots, a Pio-like light theme as the default, and an optional dark theme. The table below is kept as
> the S0–S2 baseline until the token sheet lands.

**Action palette (S0–S2 baseline; to be replaced by the UX sprint token sheet).** Pio's semantics: green =
check/call, red family = bet/raise, darker = larger, blue = fold [Pio S24][GK]. Hues were ours in S0–S2.
Colour is a function of **(action kind, size as a fraction of the pot)**, never of list position, so a 75%
bet has the same colour at every node, in every solution and in both suite apps [R-ui §3.3(21)].

| Action | Classic (the default until L2; Warm since, ux_tokens.md) | Colour-blind preset (Okabe–Ito based) |
|---|---|---|
| Fold | blue `#3B78C9` | blue `#0072B2` |
| Check | green `#3DA35D` | bluish green `#009E73` |
| Call | darker green `#2C8048` | `#00745A` |
| Bet/raise ≤ 25% pot | salmon `#F09A7A` | light orange `#F5C27A` |
| 25–50% | coral `#E5674A` | orange `#E69F00` |
| 50–80% | red `#D13A33` | dark orange `#D55E00` |
| 80–125% | crimson `#A8212B` | brown `#9E4A00` |
| > 125% (overbet) | maroon `#7A1420` | dark brown `#6B3300` |
| All-in | near-black red `#4A0A12` | near-black `#3A2200` |

- Raises use the same ramp keyed by raise-to as a fraction of the pot after calling. Users can override any
  bucket or exact size (Pio 3.8 [Pio S10]).
- **Size buckets for grouping and suite reports** (separate from colour shades): small < 40%, medium 40–80%,
  large 80–125%, overbet > 125%, all-in; editable (Settings ▸ Data presentation ▸ Size buckets). One reference names buckets but not edges [R-ui §4.4].
- **Value heat maps**: sequential (dark blue → teal → yellow) for Range; diverging (purple ← grey → green)
  for EV (centred 0), Equity (50%), EQR (1.0) and Compare EV (0). Scale per node by default, fixed by option.
- **States**: not in range = empty; board-blocked = diagonal hatch; hover = 2 pt white outline; pinned = 2 pt
  accent outline; filtered out = 25% opacity; locked (v0.2) = padlock + dashed border. All swatches ≥ 3:1
  contrast on light and dark backgrounds. Optional four-colour deck for cards.

**Numbers** (Help ▸ What the Numbers Mean, our own text after Pio's numbers page [Pio S4]):

| Quantity | Definition |
|---|---|
| EV (chips) | Chips the hand expects to win from the pot as it stands at this node, counting future bets; fold = 0. Range EVs of the two players sum to the pot (with rake: the pot minus the expected rake). The engine normalizes this way at the root (solver.hpp `RootValues`); E2 must pin it at inner nodes, including the uncalled-bet bias |
| EV (% pot) | EV / pot at the node |
| Equity | Showdown share against the opponent's range at the node, with card removal |
| EQR | EV / (equity × pot) |
| Frequency (combo) | Reach-weighted share of combos taking the action |
| Frequency (real) | The same weighted by each combo's opponent matchups (card removal); labelled when active |
| Exploitability | (MES_OOP − EV_OOP + MES_IP − EV_IP) / 2, chips and % of the starting pot [Pio S4]; engine `exploitability_pct()` |
| Combos | Weighted combos (a 0.5 weight counts half) |

Formatting: chips 2 decimals for EV, 1 for amounts; percentages 1 decimal; one shared `NumberFormat`.

**Settings** (Pio's grouping [Pio S12]; as built in L4, ui_l4.md, UIHIDE, ui_hide_unbuilt.md, U8, ui_u8.md, and U15, ui_u15.md): *Appearance* opens with the theme
(Light / Dark), then the browser layout (Auto / Large / Small, U8, schema 6, synced with `View ▸ Layout`), then the
colours: action colours with their swatches, size shading, band order, cell fill (Range height / Full / Square size / Bar width / Opacity, plus Normalize squares, U15), EV, equity and range maps (Standard
/ Red–green), cards (two- or four-colour deck); per-size overrides stay in the settings file. *Data
presentation* (units, frequencies Combo-weighted / Real, combo tiles refresh on hover / click, node id form, folded hands, line memory, auto-refresh values while solving (U15, schema 6), the Range Explorer's
equity and EV buckets with their edges (U7; the graph's show boxes, full bars, % and the custom groups are
stored there too)); *Solver* (backend, profile, threads, accuracy, max iterations,
isomorphism, memory warning threshold); *Files* (library location with Choose… / Reveal / Default, the folder
layout, and the default save mode: Standard / Full, U5);
*Shortcuts* (number keys for actions on/off; the ⌘ vs ⌃ choice for vertical browsing is hidden behind
`Feature::kVerticalBrowsingCtrl` until menu/shortcut binding honours it, §2.8).

**Save Solution names** (Browser follow-up, by content): Standard; Full, v0.2; No rivers (small), v0.3; No turns
(very small), v0.3. Pio's full save is our Full, its small save drops the rivers and its very small save the
turns; Standard (every strategy, no regrets) has no Pio equivalent. No product name in the labels (decision
17).

### 2.14 PioSolver mapping: deviation register and verification checklist

**Deviation register** (Pio behaviour → ours, and why)

| Pio behaviour | Ours | Justification |
|---|---|---|
| Ctrl+↑/↓ rank, Ctrl+←/→ suit (vertical browsing) | ⌘+arrows; ⌃ by setting; ⇧⌘ for the outer card | ⌃↑ = Mission Control, ⌃↓ = app windows [Apple]; ⌃←/→ switch Spaces by default [GK]; ⌘ is the Mac counterpart of Ctrl |
| Ctrl+H runout comparison | ⇧⌘H | ⌘H hides the app [Apple] |
| Ctrl+T trainer | not offered | ⌘T = new tab [Apple]; trainer is out of scope |
| Settings menu in the menu bar | macOS: App menu ▸ Settings… ⌘,; Linux: a Settings menu as Pio (L1) | macOS convention [Apple]; Pio's grouping kept inside |
| Windows tab strip; **Browser is the first tab** (W0 checklist, screenshots) | **Same since L1** (decision of 2026-12-07): tab strip `Browser \| Postflop Tree Building and Calculations`, ⌘1 Browser / ⌘2 tree building; a new spot opens on the tree-building tab, a loaded solution on Browser | Superseded the S1 toolbar segmented control (Tree building first) for Pio familiarity |
| No toolbar; Build tree / Go / Stop only on the tree-building tab | **Same since L1** (toolbar removed, 2026-12-07), plus compact Go / Stop, the solve readout and a sparkline in the status bar, and Build Tree ⌘B / Go ⌘R / Stop ⌘. in the Tree / Solver menus | Watching and stopping a solve while browsing is ours (additive) |
| Menu bar `File Favorites View Navigate Tree Solver Analysis Trainer Settings Help` (3.12) | same order (L1); macOS adds the app menu, Edit and Window; Linux keeps Settings and puts the window list in View ▸ Window; no Trainer | Platform conventions; the trainer is out of scope |
| Status bar `Connected to <solver executable>` … `Done` | `Connected: <backend>, N threads, <profile>` (profile is a link to Solver ▸ Performance) … `it N · x% pot · t s · State` | The engine runs in-process; the readout replaces "Done" |
| Size shading relative to the sizes at the node (W0 checklist item 4) | absolute by pot fraction (C6); "relative (Pio)" as a setting | One colour per size across nodes, solutions and apps (§2.13) |
| EV heat red → yellow → green (W0 checklist item 4) | S0–S2: diverging purple ← grey → green; "Pio heat" preset (**superseded 2026-12-06/07, decision 12 / D41:** UX sprint adopts Pio's actual action colours and heat maps as default) | Originally avoided red colliding with bets; superseded for Pio consistency |
| Text log only | log **plus** stats block and exploitability sparkline | Speed is our advantage; the log is kept |
| Accuracy in chips or % pot | % pot field with chips shown live | Both units visible |
| Range-level action summary | same, and clicking an action filters the grid | Additive; inactive until clicked [GW S1] |
| Views Strategy, Strategy+EV, EV, Equity, Range | same plus EQR and Compare EV | Additive; PLAN §9 asks for EQR |
| Card picker | same, colourable by a scalar runout metric via `"Colour by:"` (U10, `ui_u10.md`) | Additive, off by default |
| Clicking an earlier action re-branches [GK] | line memory: keep the rest where legal (setting) | Same rule as vertical browsing |
| Mouse-only action taking [GK] | plus 1–9 keys | Additive, in the Navigate menu |
| "Add all-in" / all-in threshold as % of stack [Pio S2] | Same, Pio semantics (E4, decision 3); the engine's SPR thresholds stay under Advanced | Pio configs transfer one to one |
| Floating tool windows | range editor = sheet; tree editor = dedicated Preview Tree window (U9, `ui_u9.md`); runouts = dedicated Runouts window with `Grid` \| `Table` tabs (U10, `ui_u10.md`); node lock = window; Range Explorer, Combos, Log = docked / tab panels | Pio 3.3+ itself moved to docked panels [Pio S8]; Preview Tree and Runouts as separate windows match the established desktop workflow and keep the full 13 × 4 runout matrix readable alongside the Browser |
| Classic and modern menu layouts | one task-oriented layout | Nothing to stay compatible with |
| Windows-only, dated look [Pio S20] | native, dark mode, HiDPI, adaptive layout | The reason the app exists |
| Action box label "B 96 (51.9%)" (3.8) | the line chip's label, "Bet 18 (32.7%)" (Browser follow-up) | One label for chips and boxes; it fits our boxes. The abbreviated form for narrow boxes is backlog B1 (ui_browser_followup.md) |
| Action box hover line "CALL 242.9 combos (61.08%) real 59.58 %" (3.8) | "Call  242.9 combos (61.08%)  ·  real 59.58%" in the strategy bar's place; elided when the column is narrow | Our wording, the box's label; the narrow case is backlog B7 |
| Selected action box: a lighter green outline on the box's edge (3.8) | a 2 px ring a hairline outside the box in `Accent.selection` (green), apart from the keyboard focus border | An outline on the edge would vanish on our green Check box |
| Bet size in % of pot for raises (3.8; how it is computed is not visible in the footage) | the engine's `pot_fraction` (raise-to ÷ pot after calling), as the chips' tooltips | Backlog B6 checks it against a frame with a raise |
| Box labels in chips with the % share | box labels follow View ▸ Units like the chips; in % pot units "Bet 33%", with no chip amount and no share added | One units setting for chips and boxes; the share would repeat the label |
| Combo tiles draw the strategy as the tile's background | a strategy bar per tile; at the default window the offsuit tiles (108 × 56) leave the bar out so every action's line shows | Each line's swatch and frequency carry the mix; suited and pair tiles keep the bar |
| Blockers data button per seat (3.8) | hidden until built (`Feature::kBlockersView`) | The view's semantics are not public (backlog B3); unbuilt features are hidden (2026-12-07 user decision) |
| Save types full / small / very small; node ids "Pio form"; a Pio key column in the shortcuts | Full, No rivers (small), No turns (very small) (unbuilt modes hidden until built); "r:0 form"; no reference key column | Decision 17: no other product's name in app labels; 2026-12-07 user decision: hide unbuilt features |
| Compact layout view buttons as custom icons | Compact text buttons (`Strat`, `S+EV`, `Rng`, `Eq`, `EV`) with full titles and shortcuts in tooltips; separate single-grid and double-grid splitter presets (U8, `ui_u8.md`) | Avoids replicating third-party icon artwork, stays immediately readable, and preserves single-grid proportions when toggling Double Grid |
| Separate "Set strategy" and "Lock" tools; implicit rebuild on isomorphism conflict | Unified Node Locking window (`"lock": false` for unlocked edits, `"lock": true` for locked combos), explicit isomorphism conflict sheet with memory delta, data-driven `Stop on` selector (`Targets::target_seat`) (U11) | E10/E10b contract (`gui_contracts.md` §4.13), memory safety policy (§3.7), and multi-seat readiness |
| Separate modal range-editor window with immediate swap and plain Top-X % slider | In-window modal sheet with staged Swap (undone inside the sheet and committed atomically on OK), `Replace`/`Add` toggle in `More presets…`, `From–To` percentile band option, pin-to-paint + per-combo right-click locks, and auto-scaled bracket-weight clipboard importer (U6) | Matches iSolver's sheet undo contract (D29), keeps Cancel non-destructive, and covers common third-party text formats cleanly |
| Separate size-grouping dialogs and Compare glyph swap | Inline `Sizes: All \| Bucket \| Simple` strip above the action boxes, plain ASCII `Swap` button in the Compare bar, optional `Opacity` cell-fill mode, and direct PNG snapshot of the grid column for Grid Image export (U15, `ui_u15.md`) | Keeps grouping one click away beside the boxes it merges, avoids missing Unicode glyphs across fonts, and exports crisp HiDPI grid PNGs without a separate sizing dialog |
| Per-grid view modes in Double Grid (`ui_layout_plan.md` U8) | One data selection drives both grids; on 3+ seat spots the pair is the actor and one opponent (the selected seat, else the next seat in the hand) (U8, review round) | A shared selection keeps the two grids comparable; per-grid modes are in the U8 backlog. Awaiting the user's confirmation |
| Every live solve can be parked | Only Finished solves are parked (to the cache, Standard: strategies only); a reloaded parked solve is browse-only, read-only for locks, and Build solves again (U5, review round) | A Running or Stopped job has state a Standard cache file cannot keep; parking it would lose the solve |
| Links open any file a link names | A link's `file=` hint is used only when it is a relative path inside the Library; otherwise the SolutionID is looked up in the Library (off the UI thread). On Linux each link starts a new process (U5, review round) | A web page must not make the app open or probe files outside the Library |

Deviations from our own sketches (not from Pio) are recorded beside the sketch: the preflop browser in the
document window instead of the Study window is noted under §2.11.

**Verification checklist** (decision 1: settle each item from screenshots and videos available on the web, in
W0, before U3/U4a/U4b freeze their visuals; record the source per item; each item keeps a setting so a wrong
guess is cheap to fix). **Settled in W0**; full results with a source per item (Pio's classic-layout
screenshots, official video frames, the tree-building manual's screenshots, the docs) are in
docs/design/gui_presentation.md §7. Summary:

| # | Item | Blocks | W0 result |
|---|---|---|---|
| 1 | Strategy cell: band order and orientation | U2, U4b, C6 | **Settled**: vertical full-height stripes, aggressive first (largest bet → check/call → fold); per-action numbers printed in the cell |
| 2 | In-range weight: fill height vs opacity; partial weights | U2 (v0.1 default), U15, C6 | **Settled**: the reference's default is a full cell (no weight encoding; not-in-range dark grey); options "square size ∝ weight", "bars width ∝ weight". Opacity is not the reference's default; we ship it as an extra Cell Fill option (§2.12, U15) |
| 3 | Browser view-button set, order, default view after Stop | U4b | **Set settled** (Range, Equity, EV per player; Strategy + EV; Strategy); default after Stop open (ours: Strategy) |
| 4 | Default action colours and the size-to-shade mapping | C6 (relative semantics) | **Settled**: green check/call, blue fold, salmon → dark red bets, shading relative within the node; EV heat red → yellow → green |
| 5 | Tree view box contents (pot, stack, frequencies?) and re-branch behaviour | U4a | **Boxes settled** (action columns, taken action highlighted, size + % pot labels; node info with committed / pot / stacks; no frequencies in boxes); re-branch open |
| 6 | Vertical browsing with both turn and river on the line; behaviour when the line breaks | U4a | **Partly**: Ctrl+↑/↓ rank, Ctrl+←/→ suit; edge cases open (our §2.8 rule stands) |
| 7 | Hover panel contents; Alt-freeze; hover vs click refresh default | U4b | **Settled**: per-suit combo tiles with action bands and per-action frequency / EV; "refresh on new selection" option. Alt documented for the lock window only (we keep ⌥ freeze) |
| 8 | Range text weight syntax and the suit-selection UI | U3, U6 | Syntax **open** (no public source; we accept `AKs:0.5`); suit UI **settled** (two rows of suit toggles) |
| 9 | Tree-config clipboard text format (for a possible importer) | U3 (optional) | **Open** (format not public); importer stays optional |
| 10 | Tree building tab: field order, "Build tree OK!" flow (does Build allocate? D34), what is greyed when; browsing during a solve | U3, U4a, C8 | **Settled**: pot, stacks; IP boxes (flop/turn/river) above OOP boxes with "Copy from IP to OOP"; bet / raise / donk sizes, Add allin, Don't 3-bet; Preview Tree; all-in threshold (% of initial effective stack) and "Add allin only if less than … % of pot". Build runs the memory check (consistent with D34). Greying / browsing while solving open |
| 11 | Full hotkey list from the 3.12 menus | U1 menus | **Open** (no public list) |
| 12 | Raise-size semantics of bare numbers, `c`, `x`, `e` | E4 | **Settled**: % pot, chips, multiple of the bet faced (2x minimum), geometric, all-in |
| 13 | Range Explorer category names and grouping | E6 | **Settled** in W1 (`gui_contracts.md §4.2` table; Pio's published names flagged, ours in the same style elsewhere) and implemented unchanged by E6 (`v02_e6.md`) |
| 14 | Node locking window details | U12 | **Settled** from the manual |

---

## 3. Architecture

### 3.1 Repository layout (additive; existing directories unchanged)

```
include/gpusolver/api/types.hpp, engine.hpp, poker.hpp, threads.hpp, canon.hpp   C1 facade (std-only, noexcept; threads.hpp S1, canon.hpp E14)
src/core/         platform-neutral core + hand_categories.cpp (E6; header include/gpusolver/hand_categories.hpp; not a separate src/poker/)
src/canon/        (E14) Waugh-style multi-round canonicalizer, 1,755-flop weights, board textures
src/session/      gs::JobCore: worker thread, batches, command/query queues, progress (UI-agnostic; CLI/UPI use it)
src/spot/         gs.spot/2 JSON parse + checks + HU adapter -> TreeConfig (spot key v3 since MC0b; TreeEdits in E8)
src/api/          gs::api facade: noexcept wrappers, solver-order <-> 1326 scatter, iso remap, Status mapping
src/gsol/         .isol writer/reader (v0.1 Standard; v0.2 Full, values, summaries; E7a/E7b)
src/store/        SQLite library index (v0.2 E7b, C11: SQLite 3.54.1 amalgamation via CMake FetchContent, public domain, not system libsqlite3)
third_party/json/ vendored MIT single-header JSON (v0.1); zstd (BSD) and SQLite (public domain) via FetchContent
schemas/          gs.spot.v1.json, gs.spotdoc.v1.json, gs.store.v1.json, gs.index.v1.sql (+ examples/S3_QsJh2h.ispot, S4_QsJh2h.ispot, S3_QsJh2d.ispot);
                  docs/design/gsol_format.md (C9) and golden .isol files under tests/fixtures/gsol/
cmake/GpusolverXCFramework.cmake   (removed with SwiftUI in R3.2; Slint packaging is cmake/GpusolverPackage.cmake)
tests/api/        facade C++ tests;  tests/fixtures/{spot,path,jobstate,gsol,api,categories,store}/  shared fixtures
tools/dump_fixtures/   run a spot, dump NodeView/ChanceView/Line/Progress/v0.2 fixtures as JSON
tools/gsupi/      (v0.3) UPI-like CLI
apps/isolver/     Slint GUI (R3.2, replacing the retired SwiftUI layout in apps/mac/, last at b845c16)
```

### 3.2 Swift modules (packages `SuiteKit` and `EngineKit`)

W0 split the modules over two local packages (Appendix B, W0-1): `apps/mac/Packages/SuiteKit` holds every
pure-Swift module (it builds, tests and previews without the engine), `apps/mac/Packages/EngineKit` holds
`SolverKit`, `AppComposition` and the `SolverKitSmoke` binding test, plus the `GpusolverAPI` binaryTarget.

| Module | Content | Depends on | C++ interop |
|---|---|---|---|
| `SuiteCore` | Value types (§5.1), protocols (§3.4), `HandMath` (class aggregation, summaries over 1326 arrays; filters in v0.2), `NumberFormat`, `ActionPalette` model, `NodePath` codec and Pio-form display (v0.1), deep-link / `ViewState` / `FilterSet` codecs (types in W0, codecs in v0.2), `SpotSpec` Codable | – | no |
| `SuiteCoreTesting` | `MockEngine`, `MockSolution` over JSON fixtures; simulated progress | SuiteCore | no |
| `PokerUI` | Components (§5.2): StrategyGrid, RangeGrid, CardPicker, BoardSlots, LineView, ActionSummary, ComboDetail, HeatLegend, Sparkline, (v0.2) ComboTable, CategoryTable, ReportTable, EquityChart | SuiteCore | no |
| `SpotSetupFeature` | Tab 1: HU postflop spot editor, range editor sheet, calculation column | PokerUI, SuiteCore | no |
| `BrowserFeature` | Tab 2: `BrowserModel`, panel host, line view, grid area, dock; generic over `SolutionSource` | PokerUI, SuiteCore | no |
| `LibraryFeature` (v0.2) | Library window, favorites, deep links (v0.1 uses the system's Open Recent) | SuiteCore | no |
| `NodeLockFeature`, `ConsoleFeature`, `JobsFeature` (v0.3) | | PokerUI, SuiteCore | no |
| `StudyFeature` (v0.4+) | spot selector, reports; hosts BrowserFeature panels | BrowserFeature, PokerUI | no |
| `SolverKit` (EngineKit) | **The only module with `.interoperabilityMode(.Cxx)`**: wraps `GpusolverAPI` (binaryTarget) into SuiteCore conformers (`HUPostflopEngine`, `CxxJob`, `CxxSolution`, `CxxStore`, `PokerServices`; W0: `CxxEngine`, `CxxJob`, `CxxSolution`); public API uses SuiteCore types only; `internal import GpusolverAPI` + library evolution so importers need no interop (verified in W0) | SuiteCore, GpusolverAPI | **yes** |
| `AppComposition` (EngineKit) | wires SolverKit into features; `SolverRegistry`; `DeepLinkRouter` (v0.2); **AppKit bridges** (v0.1, U1): `SplitContainer` (`NSSplitViewController` with `autosaveName`), `WindowCloseGuard` (finds the hosting `NSWindow` through an `NSViewRepresentable` and installs an `NSWindowDelegate` whose `windowShouldClose` asks about an unsaved solve), `MenuAudit` (repeated key equivalents test) | all | no (imports SolverKit's pure-Swift API) |

Rules (checked in CI by `apps/mac/scripts/check_imports.sh`, which greps imports and interop flags): feature modules never import `SolverKit`; no module
other than `SolverKit` enables C++ interop (interop is viral to dependents [R-tech §2.1]); SwiftUI previews
run on `MockEngine` and never compile the C++ importer.

### 3.3 The C++ facade (contract C1, concrete)

Rules (from the verified interop findings [R-tech §1] and the engine report [R-eng §3]):
1. Every function is `noexcept`; each body is a catch-all that returns a `Status`. A C++ exception reaching
   Swift aborts the process (verified SIGABRT).
2. Headers include only std headers and `<swift/bridging>` (guarded). No Eigen, OMPEval, Metal, ObjC++ or
   `gpusolver/*` engine headers. A CTest compiles each header alone and greps its include closure.
3. Three reference types (`Job`, `Solution`, `Store`) via `SWIFT_SHARED_REFERENCE` with **global**
   retain/release functions (namespaced ones fail, verified). Each has a private constructor and declares
   its factories as friends (`job_create`; `solution_open` and `Job` for `Solution`; `store_open`), so the
   header compiles and nothing else can construct one (the first version lacked these; verified with a stub
   and a Swift 6.4 smoke target in review, Appendix A, finding 4). Everything else is a plain value struct
   with named vector specializations (Swift cannot spell `std.vector<Float>`). No field may be named after a
   Swift keyword (`where`, `in`, `func`, …).
4. Per-hand arrays in the **fixed 1326-combo order** of combos.hpp, flat row-major, with a `present` mask.
   Nothing returns pointers or spans into engine memory. No callbacks from C++ into Swift.
5. Small structured data (spot, locks, provenance, store records) crosses as versioned JSON; hot data as flat
   vectors.
6. Additive changes only after v1 (new fields at the end, new functions). Additive headers added after W0:
   `include/gpusolver/api/threads.hpp` (S1, thread QoS/priority classes; `gui_contracts.md §2.2`) and
   `include/gpusolver/api/canon.hpp` (E14, board canonicalizer, 1,755-flop weights, board textures &
   transitions, `spot_key_v3` since MC0b (was `spot_key_v2`); `docs/design/e14_canon.md §6`), both covered by `gpusolver_api_header_check_*`
   and `gpusolver_api_noexcept_check`.

```cpp
// include/gpusolver/api/types.hpp  (C1 v1)
#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace gs::api {
using FloatVec = std::vector<float>;    using DoubleVec = std::vector<double>;
using I32Vec = std::vector<int32_t>;    using I64Vec = std::vector<int64_t>;
using U8Vec = std::vector<uint8_t>;     using U16Vec = std::vector<uint16_t>;
using StringVec = std::vector<std::string>;

inline constexpr int32_t kApiVersion = 1, kNumCombos = 1326, kNumClasses = 169;

enum class Code : int32_t { kOk, kInvalidArgument, kParseError, kOutOfMemory, kMetalUnavailable, kNotFound,
                            kBusy, kStale, kCancelled, kUnsupported, kIo, kFormat, kInternal };
struct Status {
  Code code = Code::kOk;
  std::string message;   // engine wording, e.g. RangeParseError's token message
  std::string location;  // JSON pointer into the spot ("/tree/sizes/flop/0/bet") or a path token
  bool ok() const noexcept { return code == Code::kOk; }
};

enum class Street : uint8_t { kPreflop, kFlop, kTurn, kRiver };   // preflop for the suite; HU adapter rejects it
enum class NodeKind : uint8_t { kDecision, kChance, kTerminalFold, kTerminalShowdown };
enum class ActionKind : uint8_t { kFold, kCheck, kCall, kBet, kRaise, kAllIn };
enum class SizeBucket : uint8_t { kNone, kSmall, kMedium, kLarge, kOverbet, kAllIn };

struct Action {
  ActionKind kind = ActionKind::kCheck;
  int32_t seat = 0;              // actor
  int64_t street_to = 0;         // street "bet-to" chips (engine token amount)
  int64_t total_commit = 0;      // cumulative chips since the spot root (Pio node-id amount)
  double pot_fraction = 0;       // bet: size / pot before; raise: raise-to / pot after calling. Drives colour
  SizeBucket bucket = SizeBucket::kNone;
  std::string token;             // canonical: "X", "C", "F", "B18", "R54", "A975"
  std::string pio_token;         // Pio form: "c", "f", "b18" (cumulative)
  std::string label;             // "Bet 18", "Raise to 54", "All-in 975"
};
using ActionVec = std::vector<Action>;
struct Seat { int32_t index = 0; std::string id; std::string role; };   // id "BB", role "OOP"
using SeatVec = std::vector<Seat>;

struct Capabilities { bool exact_values = true, exploitability = true, node_locking = false,
                      tree_editing = false, resumable = true, isomorphism = true, runouts = false,
                      multiway = false, preflop = false; int32_t max_seats = 2; uint32_t save_modes = 0; };
struct MetricDef { std::string id, label, unit; bool lower_is_better = true; };
using MetricDefVec = std::vector<MetricDef>;
struct EngineInfo { std::string id, name, version; Capabilities caps; MetricDefVec metrics;
                    std::string primary_metric;
                    std::string options_schema_json; };   // JSON Schema of EngineOptions::engine_json
using EngineInfoVec = std::vector<EngineInfo>;

enum class Performance : uint8_t { kBackground, kBalanced, kMax };
struct EngineOptions {               // generic part only (D37)
  std::string engine_id = "hu_postflop";
  int32_t threads = 0;               // 0 = profile default
  Performance perf = Performance::kBalanced;
  std::string engine_json;           // engine-specific, e.g. HU: {"backend":"hybrid","isomorphism":true}
};
struct Targets { double target_metric = 0.3; uint32_t max_iterations = 0; double max_seconds = 0; };

struct StreetCount { Street street = Street::kFlop; int64_t decisions = 0, boards = 0; };
using StreetCountVec = std::vector<StreetCount>;   // one entry per street present in the tree
struct Estimate {
  Status status;
  StreetCountVec streets;                          // exact with isomorphism for the HU engine
  uint64_t bytes = 0, bytes_available = 0; bool fits_ram = false;
  double est_ms_per_iteration = 0;                 // 0 = unknown
  StringVec warnings;                              // human-readable, e.g. "hybrid disabled: exceeds GPU buffer"
  std::string details_json;                        // engine-specific, e.g. HU: {"gpu_max_buffer":..., "fits_gpu":true}
};

enum class JobState : uint8_t { kEmpty, kBuilding, kReady, kRunning, kStopping, kStopped,
                                kFinished, kFailed, kClosed };            // D34: Build allocates; no kAllocating
struct Metric { std::string id; double value = 0; uint32_t at_iteration = 0; };
using MetricVec = std::vector<Metric>;
struct Progress {
  uint64_t seq = 0; JobState state = JobState::kEmpty; uint32_t iteration = 0;
  std::string phase;          // kBuilding: "tree" | "allocating"; kRunning: "warming GPU" or empty
  double elapsed_s = 0, ms_per_iteration = 0, eta_s = -1;
  MetricVec metrics;          // HU: exploitability_pct, exploitability_chips, ev_seat0/1, mes_seat0/1
  FloatVec trace_iteration, trace_seconds, trace_value;    // primary metric, for the sparkline
  uint32_t values_iteration = 0;                           // last value pass
  uint64_t memory_bytes = 0; std::string backend; int32_t threads = 0; Performance perf = Performance::kBalanced;
  std::string stop_reason;    // "accuracy reached" | "max iterations" | "user" | "memory pressure"
  Status error;               // when kFailed
  StringVec log;              // lines after the caller's log cursor (see Job::progress)
  uint64_t log_cursor = 0;
};

// Node data
struct NodeHeader {                 // cheap, no per-hand data
  std::string path;                 // canonical display path ("-" = root), e.g. "X/B18/C/D8d"
  std::string pio_id;               // "r:0:c:b18:c:8d"
  NodeKind kind = NodeKind::kDecision; Street street = Street::kFlop;
  int32_t actor = -1;               // -1 for chance / terminal
  I32Vec board;                     // card indices in DISPLAY suits
  int64_t pot = 0; I64Vec stacks, committed;    // per seat
  ActionVec actions;
  DoubleVec action_freq;            // range frequency per action (line view)
  int32_t taken = -1;               // in a line: index of the action taken on the path
};
using NodeHeaderVec = std::vector<NodeHeader>;
struct LineResult { Status status; NodeHeaderVec nodes; };    // root .. path inclusive

// Unscoped on purpose (bit flags); Swift uses Fields.kStrategy.rawValue (verified in review).
enum Fields : uint32_t { kStrategy = 1, kReach = 2, kValues = 4, kActionValues = 8, kEquity = 16,
                         kMatchups = 32 /* v0.2 */, kCategories = 64 /* v0.2 */ };
struct NodeQuery { std::string path; uint32_t fields = kStrategy | kReach; uint64_t epoch = 0;
                   bool allow_stale_values = true;   // false: run a value pass first if stale (~1 iteration)
                   bool with_line = true; };          // navigate(): also return the line headers
struct NodeView {
  Status status;
  NodeHeader header; SeatVec seats;
  std::string resolved_path;        // solved instance (differs under isomorphism)
  uint32_t iteration = 0, values_iteration = 0;
  bool values_stale = false, values_estimated = false;
  U8Vec present;                    // seats x 1326
  FloatVec reach;                   // seats x 1326 (initial weight x own strategy along the path)
  FloatVec strategy;                // actions x 1326 (actor)
  FloatVec ev, equity, eqr;         // seats x 1326, empty unless requested
  FloatVec action_ev;               // actions x 1326 (actor)
  FloatVec matchups;                // seats x 1326, opponent reach compatible with the hand ("real" freq)
  DoubleVec seat_combos, seat_ev, seat_equity, seat_eqr;          // range level, per seat
  DoubleVec action_freq, action_freq_real, action_combos, action_ev_avg;   // range level, per action
  U8Vec made_category; U16Vec draw_flags;                        // 1326 each (kCategories, v0.2)
};
struct NavResult { Status status; NodeHeaderVec line; NodeView node; };   // one worker round trip (D35)
enum class CardState : uint8_t { kDealt, kIsomorphic, kDead };
struct CardOutcome { int32_t card = 0; CardState state = CardState::kDead; int32_t representative = -1; };
using CardOutcomeVec = std::vector<CardOutcome>;
struct ChanceView { Status status; std::string path; Street street = Street::kTurn; CardOutcomeVec cards; };

struct RunoutRow { int32_t card = 0; bool available = false; DoubleVec action_freq, seat_ev, seat_equity; };
using RunoutRowVec = std::vector<RunoutRow>;
struct RunoutReport { Status status; std::string template_path; ActionVec actions; RunoutRowVec rows;
                      RunoutRow average; };                           // v0.2
struct OutlineNode { std::string path; NodeKind kind; int32_t actor = -1; int64_t pot = 0; ActionVec actions;
                     int32_t depth = 0; };
using OutlineNodeVec = std::vector<OutlineNode>;
struct TreeOutline { Status status; OutlineNodeVec nodes; };       // template paths, no cards

enum class SaveMode : uint8_t { kFull, kStandard, kNoRivers, kNoTurns };
struct SaveResult { Status status; std::string solution_id, file; uint64_t bytes = 0; };
}  // namespace gs::api
```

```cpp
// include/gpusolver/api/engine.hpp  (C1 v1)
#pragma once
#if __has_include(<swift/bridging>)
#include <swift/bridging>
#else
#define SWIFT_SHARED_REFERENCE(retain, release)
#define SWIFT_RETURNS_RETAINED
#define SWIFT_UNCHECKED_SENDABLE
#endif
#include "gpusolver/api/types.hpp"

namespace gs::api { class Job; class Solution; class Store; }
// Retain/release must be at global scope (verified [R-tech §1.1]).
void gs_api_job_retain(gs::api::Job*) noexcept;            void gs_api_job_release(gs::api::Job*) noexcept;
void gs_api_solution_retain(gs::api::Solution*) noexcept;  void gs_api_solution_release(gs::api::Solution*) noexcept;
void gs_api_store_retain(gs::api::Store*) noexcept;        void gs_api_store_release(gs::api::Store*) noexcept;

namespace gs::api {
EngineInfoVec engines() noexcept;                                        // registry: ["hu_postflop"] today
Estimate estimate(const std::string& spot_json, const EngineOptions&) noexcept;   // tens of ms worst case

Job* job_create(const std::string& engine_id, Status& out) noexcept SWIFT_RETURNS_RETAINED;
Solution* solution_open(const std::string& file, int32_t load_mode, Status& out) noexcept SWIFT_RETURNS_RETAINED;
Store* store_open(const std::string& library_root, Status& out) noexcept SWIFT_RETURNS_RETAINED;   // v0.2

// One spot, one worker thread, owns the arena (pimpl; the worker co-owns Impl, so the last release on any
// thread only signals stop and never joins from that thread).
class SWIFT_SHARED_REFERENCE(gs_api_job_retain, gs_api_job_release) SWIFT_UNCHECKED_SENDABLE Job {
 public:
  // Commands never block: they enqueue to the worker; outcomes appear in progress().
  Status build(const std::string& spot_json, const EngineOptions&) noexcept;
      // Empty/Ready/Stopped/Finished/Failed -> kBuilding (phases "tree", "allocating") -> kReady / kFailed.
      // Build constructs the solver AND allocates the arena (D34). A rebuild makes the old Solution kStale.
  Status go(const Targets&) noexcept;               // kReady/kStopped/kFinished -> kRunning (Pio "Go");
                                                    // phase "warming GPU" until the first hybrid batch completes
  Status stop() noexcept;                           // stop at the next batch boundary; resumable (Pio "Stop");
                                                    // the worker then runs one value pass (E2) before kStopped
  Status set_performance(Performance, int32_t threads) noexcept;   // applied between batches
  Status close() noexcept;                          // free the arena now (does not wait for Swift's release)
  Progress progress(uint64_t log_cursor) const noexcept;           // atomic snapshot, microseconds
  Progress wait_progress(uint64_t after_seq, int32_t timeout_ms, uint64_t log_cursor) const noexcept;  // CLI, v0.3
  Solution* solution() noexcept SWIFT_RETURNS_RETAINED;
      // kReady..kFinished: the live Solution (same object for the life of this build).
      // kEmpty / kBuilding / kFailed / kClosed: nullptr (Swift: nil).
  SaveResult save(const std::string& file, SaveMode) noexcept;
      // v0.1: kStandard only, when Stopped/Finished; runs on the worker; blocking, seconds. v0.2: kFull.
  Status set_locks(const std::string& locks_json) noexcept;        // v0.3
  std::string command(const std::string& upi_line) noexcept;       // v0.3, UPI-like
  ~Job();
 private:
  Job(); struct Impl; Impl* impl_;
  friend Job* job_create(const std::string&, Status&) noexcept;
  friend void ::gs_api_job_retain(Job*) noexcept; friend void ::gs_api_job_release(Job*) noexcept;
};

// Live (from a Job) or loaded (file / store). Same query API for both, and later for the database.
class SWIFT_SHARED_REFERENCE(gs_api_solution_retain, gs_api_solution_release) SWIFT_UNCHECKED_SENDABLE Solution {
 public:
  std::string spot_json() const noexcept;
  std::string provenance_json() const noexcept;
  Capabilities capabilities() const noexcept;
  // Queries. Live + running: served by the worker at the next batch boundary; all pending queries are
  // drained together there, so a caller waits at most one batch (S3 ~0.12 s, S4 ~0.3 s) plus a value pass
  // only if it asked for one (allow_stale_values = false). Stopped or loaded: microseconds to milliseconds.
  // Blocking; call off the main thread.
  NavResult navigate(const NodeQuery&) noexcept;   // line headers + node view in ONE round trip (D35)
  LineResult line(const std::string& path) noexcept;
  NodeView node(const NodeQuery&) noexcept;
  ChanceView chance(const std::string& path) noexcept;
  RunoutReport runouts(const std::string& path_template, uint32_t fields) noexcept;   // "X/B18/C/D*/X", v0.2
  TreeOutline outline(const std::string& from_path, int32_t depth) noexcept;          // v0.2
  std::string canonical_path(const std::string& any_form, Status& out) noexcept;    // Pio id / path / link
  // Cancellation watermark (monotonic: a lower value is ignored). Every query whose epoch < watermark
  // returns kCancelled immediately: one already waiting in the worker queue is woken and answered at once,
  // one submitted later is answered without being queued. epoch 0 = never cancelled. Thread-safe, µs.
  void cancel_before(uint64_t epoch) noexcept;
  uint64_t cancel_watermark() const noexcept;
  uint64_t memory_bytes() const noexcept;          // arena held by this Solution (0 for a live view)
  ~Solution();
 private:
  Solution(); struct Impl; Impl* impl_;
  friend class Job;
  friend Solution* solution_open(const std::string&, int32_t, Status&) noexcept;
  friend void ::gs_api_solution_retain(Solution*) noexcept; friend void ::gs_api_solution_release(Solution*) noexcept;
};
// v0.1: Standard files; rebuilds the solver and bulk-loads strategies, so it allocates the full arena
// (E7a, §3.7). Call probe_solution first for the memory preflight. load_mode: 0 = default.
struct SolutionProbe { Status status; std::string header_json; uint64_t open_bytes = 0; bool fits_ram = false; };
SolutionProbe probe_solution(const std::string& file) noexcept;   // reads the JSON header only, ms

// v0.2: index over library folders (SQLite cache; files are the source of truth).
class SWIFT_SHARED_REFERENCE(gs_api_store_retain, gs_api_store_release) SWIFT_UNCHECKED_SENDABLE Store {
 public:
  std::string list_json(const std::string& query_json) noexcept;     // records as JSON
  Status add_file(const std::string& path) noexcept;                  // index an existing .isol
  Status rescan() noexcept;                                           // rebuild index from folders
  Status set_tags(const std::string& solution_id, const StringVec& tags) noexcept;
  Status remove(const std::string& solution_id, bool delete_file) noexcept;
  ~Store();
 private:
  Store(); struct Impl; Impl* impl_;
  friend Store* store_open(const std::string&, Status&) noexcept;
  friend void ::gs_api_store_retain(Store*) noexcept; friend void ::gs_api_store_release(Store*) noexcept;
};
}  // namespace gs::api
```

```cpp
// include/gpusolver/api/poker.hpp  (C1 v1): stateless, cheap, any thread, never blocks on a job
#pragma once
#include "gpusolver/api/types.hpp"
namespace gs::api {
struct RangeParse { Status status; FloatVec weights; /*1326*/ std::string normalized; double combos = 0; };
RangeParse parse_range(const std::string& text) noexcept;           // Pio / postflop-solver syntax, ":w" weights
std::string format_range(const FloatVec& weights) noexcept;          // exact round trip (range.hpp to_string)
struct SizeParse { Status status; std::string normalized; int32_t error_pos = -1; };
SizeParse parse_sizes(const std::string& text, bool for_raise, bool pio_syntax) noexcept;
struct Diagnostic { int32_t severity = 2; std::string pointer, message; };   // 0 info, 1 warn, 2 error
using DiagnosticVec = std::vector<Diagnostic>;
struct SpotCheck { Status status; DiagnosticVec diagnostics; std::string normalized_json, spot_key; };
SpotCheck check_spot(const std::string& spot_json) noexcept;          // < 5 ms typical
I32Vec class_of_combo() noexcept;                                     // 1326 -> 0..168 (grid order)
StringVec class_names() noexcept;                                     // "AA", "AKs", ..., "32o"
std::string convert_path(const std::string& spot_json, const std::string& path, int32_t from_fmt,
                         int32_t to_fmt, Status& out) noexcept;       // canonical <-> Pio r:0:c:b30
struct Categories { Status status; StringVec made_names, draw_names; U8Vec made; U16Vec draws; };
Categories classify_board(const I32Vec& board) noexcept;              // v0.2
}  // namespace gs::api
```

**Implementation rules for `src/api`**
- `try { … } catch (const RangeParseError&) … catch (const std::invalid_argument&) … catch (const
  std::bad_alloc&) … catch (...)` around every body. The worker also catches everything and publishes
  `kFailed`.
- Solver hand order → 1326 scatter, the isomorphic suit permutation (E3) and the Pio-id conversion happen in
  C++, never in Swift.
- A `hybrid` construction failure (no Metal, arena > `maxBufferLength`) falls back to `cpu` and logs why.
- `JobCore` (C8) is the internal interface between the facade and the worker, so E1–E4, E7a and E5 build
  in parallel against stubs; each engine package writes its own `src/api` slice.

**Swift side** (inside `SolverKit` only):

```swift
import GpusolverAPI                                       // the xcframework's module; C++ interop ON here only
import Synchronization                                    // Atomic

final class CxxSolution: SolutionSource, @unchecked Sendable {
    private let raw: gs.api.Solution                      // ARC -> gs_api_solution_retain / release
    private let queue = DispatchSerialQueue(label: "solverkit.query", qos: .userInitiated)  // not the coop pool
    private let nextEpoch = Atomic<UInt64>(0)
    private let watermark = Atomic<UInt64>(0)             // mirrors the C++ watermark (D7)

    /// Newest navigation wins: everything older is cancelled in Swift and in C++.
    private func supersede() -> UInt64 {
        let e = nextEpoch.add(1, ordering: .relaxed).newValue
        watermark.max(e, ordering: .relaxed)
        raw.cancel_before(e)                              // wakes a query already waiting for a batch
        return e
    }

    func navigate(_ r: NodeRequest) async throws(SolverError) -> NavSnapshot {
        let epoch = supersede()
        let res: Result<NavSnapshot, SolverError> = await withTaskCancellationHandler {
            await withCheckedContinuation { cont in
                queue.async {
                    // Superseded while waiting in this queue: answer without entering C++.
                    if epoch < self.watermark.load(ordering: .relaxed) { return cont.resume(returning: .failure(.cancelled)) }
                    let v = self.raw.navigate(r.cxx(epoch: epoch))   // line + node, one round trip (D35)
                    cont.resume(returning: v.status.ok() ? .success(NavSnapshot(copying: v))
                                                         : .failure(SolverError(v.status)))
                }
            }
        } onCancel: {                                     // Swift Task cancellation reaches C++ too
            self.watermark.max(epoch + 1, ordering: .relaxed); self.raw.cancel_before(epoch + 1)
        }
        return try res.get()
    }
}
extension NodeSnapshot {
    init(copying v: gs.api.NodeView) {                    // memcpy via __dataUnsafe(), never Array(cxxVector)
        strategy = HandMatrix(rows: Int(v.header.actions.size()), copying: v.strategy)   // ~7 µs per node
        // ...
    }
}
```

This pattern, with the revised C1 headers above (friend factories, `location`, `navigate`, `engine_json`),
was compiled and run in Swift 6 mode (`-cxx-interoperability-mode=default`) against a C++ stub during the
revision (a scratch prototype, not kept). A burst of N ⌘↓ presses therefore costs: the in-flight query is
woken and cancelled, the N−2 queued ones return in microseconds, and only the newest waits for a batch.

Conversions always go through the data pointer: `Array(cxxVector)` costs 68.5 ms at 16M floats against
1.2 ms by memcpy [R-tech §1.4]. A node is ~100 KB, so copying a snapshot is free at interactive rates and
gives consistency (the snapshot is taken between batches). The fallback, if a direct-interop bug blocks us,
is an Objective-C++ shim inside `SolverKit`; nothing above it changes [R-tech §1.5].

### 3.4 Engine-neutral Swift protocols (part of C3)

```swift
public protocol EngineProvider: Sendable {
    var info: EngineInfo { get }                                      // id, capabilities, metric defs, backends
    func check(_ spec: SpotSpec) async -> SpotCheckResult             // @concurrent, ms
    func estimate(_ spec: SpotSpec, _ o: EngineOptions) async throws(SolverError) -> TreeEstimate
    func makeJob() throws(SolverError) -> any SolveJob
    func probe(_ url: URL) async throws(SolverError) -> SolutionProbeInfo         // header + memory needed, ms
    func open(_ url: URL) async throws(SolverError) -> any SolutionSource          // v0.1 (Standard)
}
public protocol SolveJob: AnyObject, Sendable {
    func build(_ spec: SpotSpec, _ o: EngineOptions) throws(SolverError)          // non-blocking
    func go(_ t: SolveTargets) throws(SolverError)
    func stop() throws(SolverError)
    func setPerformance(_ p: PerformanceProfile, threads: Int?)
    func close()
    func progress(logCursor: UInt64) -> ProgressSnapshot                          // µs, MainActor-safe
    var solution: (any SolutionSource)? { get }                                    // nil before Ready (D34)
    func save(to url: URL, mode: SaveMode) async throws(SolverError) -> SolutionRef     // v0.1 Standard, v0.2 Full
    func setLocks(_ locks: [LockSpec]) throws(SolverError)                          // v0.3, capability-gated
}
public protocol SolutionSource: AnyObject, Sendable {
    var info: SolutionInfo { get }               // spot, seats, capabilities, provenance
    func navigate(_ r: NodeRequest) async throws(SolverError) -> NavSnapshot       // line + node, one round trip
    func line(_ path: NodePath) async throws(SolverError) -> [NodeHeaderSnapshot]
    func node(_ r: NodeRequest) async throws(SolverError) -> NodeSnapshot
    func chance(_ path: NodePath) async throws(SolverError) -> ChanceSnapshot
    func runouts(_ template: NodePath, fields: NodeFields) async throws(SolverError) -> RunoutSnapshot
    func outline(from: NodePath, depth: Int) async throws(SolverError) -> TreeOutlineSnapshot  // v0.2
    func canonical(_ text: String) async -> NodePath?
}
public protocol SolutionLibrary: Sendable {      // v0.2, over gs::api::Store
    func list(_ q: LibraryQuery) async throws(SolverError) -> [SolutionRecord]
    func open(_ id: SolutionID) async throws(SolverError) -> any SolutionSource
    func add(_ url: URL) async throws(SolverError)
    func setTags(_ id: SolutionID, _ tags: Set<String>) async throws(SolverError)
}
```

### 3.5 Swift-side state

```
 App (one process)
  |- SolverRegistry (@MainActor): live arenas, memory budget, one-solving-job rule, memory-pressure source
  |- Preferences (@AppStorage-backed @Observable), ActionPalette, LibraryService (v0.2), DeepLinkRouter
  |- per Spot window: Workspace (@MainActor @Observable)
       |- SpotDocument   ReferenceFileDocument: SpotSpec, engine options, targets, solution refs; UndoManager
       |- SetupModel     live SpotCheck / Estimate (debounced, @concurrent)
       |- JobModel       state machine, stale flag, log lines
       |- ProgressModel  tiny @Observable: 10 Hz ticks invalidate only stats / sparkline / toolbar readout
       |- BrowserModel   NodePath, history, line headers, NodeSnapshot, ViewState, FilterSet, GridRenderModel
       |- HoverModel     tiny @Observable: hovered / pinned cell, frozen flag (never re-renders the grid)
       |- NodeCache      v0.1: snapshots on the Back/Forward history only; v0.2: LRU keyed by
       |                 (source id, path, iteration, fields) + prefetch while stopped
       `- source: any SolveJob & SolutionSource (CxxJob or MockEngine)
```

- **Observation.** `@Observable` models isolated to `@MainActor` (default MainActor isolation on UI
  targets, SE-0466); worker-side helpers are `nonisolated`. The grid's `Canvas` reads only the cached
  `GridRenderModel` (band rectangles, colours), recomputed once per snapshot, view or filter change.
- **Navigation pipeline.** `BrowserModel.go(to:)` cancels the previous task, checks the history snapshots
  (v0.1) or `NodeCache` (v0.2), otherwise awaits one `navigate(request)` (D35), then assigns. Hover never
  calls the engine: a snapshot holds all per-combo data of the node for both players.
- **Prefetch** (v0.2, only when stopped or loaded): the children of the current node and the ±1 rank/suit
  neighbours at the nearest chance node, so vertical browsing feels instant.
- **AppKit bridges** (U1): the three main splitters are `SplitContainer` (`NSSplitViewController`,
  `autosaveName` per window kind); `WindowCloseGuard` intercepts closing a window whose job is
  Stopped/Finished with an unsaved solve ("Save Solution…", "Don't Save", "Cancel") or still Running /
  Stopping ("Stop and Save…", "Don't Save", "Cancel"), and Quit goes through `applicationShouldTerminate`
  with the same question for all such windows, minimized ones included (U1-5).
- **Progress.** A MainActor task polls `job.progress(logCursor:)` at 10 Hz while a job exists (1 Hz when
  idle); it updates `ProgressModel` only.
- **Errors.** `Status` → typed `SolverError`; shown inline at the field (JSON pointer), in the status bar for
  navigation, in the log for solve failures; modal alerts only for data loss.

### 3.6 Concurrency and responsiveness while solving

```
 main thread (user-interactive)     SwiftUI, Canvas drawing, 10 Hz progress poll (µs); no blocking engine calls
 solverkit.query queue (serial,     blocking Solution queries; one at a time; the watermark drops stale work
   userInitiated)                   before it enters C++ (D7)
 @concurrent tasks (coop pool)      parse_range / parse_sizes / check_spot / estimate: pure, ms; never block on a job
 Job worker (std::thread)           owns ActionTree / Solver / caches; loop: drain commands + epoch-filtered queries
   = pool participant 0             -> iterate(k) -> exploitability on schedule -> value pass on demand -> publish
 gs::ThreadPool workers (N-1)       QoS per profile; never touched by Swift
 Metal submission                   hybrid only; settle() frees a core around submission (m6.md §4)
```

- **Batches.** k = max(1, round(120 ms / ms_per_iteration)). S3 QsJh2h (35–43.5 ms/iteration): k = 3; S4
  (237–302 ms/iteration, PLAN §0): k = 1. At each batch boundary the worker drains **all** pending queries
  before the next batch.
- **Latency bound per navigation while running** = the wait for the current batch to end (≤ one batch:
  S3 ≤ ~0.13 s, S4 ≤ ~0.3 s) + the query itself (ms; a river node's values are computed on demand per board,
  E2) + **a value pass only if one was requested** (Refresh, or v0.2's automatic refresh: about one more
  iteration, S4 ≤ ~0.3 s). One navigation is **one** round trip (`navigate`, D35), so a click on S4 costs
  ≤ ~0.3 s, or ≤ ~0.6 s with a value refresh; a burst of keypresses costs the same as one press (D7).
  Stopped or loaded: well under 1 ms in C++, ≤ 50 ms end to end. These numbers are I1 acceptance criteria
  (§6.2). **UX rule:** a navigation over 150 ms shows a thin progress bar in the line view and keeps the
  previous grid visible, dimmed; the browser never shows an empty grid.
- **Values while solving.** A value pass costs ~one iteration (E2) and fills values for every flop and turn
  node; river nodes are computed per board on demand. **v0.1:** a pass runs at Stop / Finish (eagerly, so
  browsing afterwards is instant) and on explicit Refresh (⇧⌘R); value views show "values @ it N".
  **v0.2 (E2b):** while running, the worker also refreshes when a value view is visible **and** the last pass
  is older than 10 s or 10% of iterations; throughput drops ≤ ~10%.
- **Performance profiles** (switchable live, applied between batches; needs `ThreadPool::set_qos` and
  `Solver::set_num_threads`, E1):

  | Profile | Threads | Pool + worker QoS | Use |
  | --- | --- | --- | --- |
  | **Default** | all cores | user-initiated, one level below the main thread; the hybrid Metal submitter at user-interactive | always, unless the user picks Background |
  | Background | all cores | utility | other apps first, e.g. long Job Queue runs |

  **Decision 2: there is no speed/smoothness trade-off to make.**
  - The UI needs about 1% of one core: drawing a Canvas grid takes ≤ 5 ms per frame. The stutter in
    threading.md §3.6 came from twelve workers at the **same** QoS as the main thread.
  - With the workers one level lower, the scheduler preempts a worker whenever the main thread or the Metal
    submitter becomes runnable. The cost to the solve is the UI's own few milliseconds.
  - user-initiated still runs on the P-cores at full clock. Only utility is steered towards the E-cores, which
    is why utility cost 30–50% under external load, and why it is only a user-chosen Background option.
  - The bench CLI keeps user-interactive for benchmarking.

- **Why measure anyway.** The evidence conflicts: 12 user-interactive workers starve other user-interactive
  threads (threading.md §3.6) and drop a view-based grid to 47 fps, a Canvas grid to p95 20 ms; utility had
  no frame cost and no throughput cost on an idle machine [R-tech §4.1]; but under external load utility
  cost 30–50% throughput, and the hybrid submitter is latency-sensitive (m6.md §4).
- **Gate G-QoS (in I1).** S4 QsJh2h on `hybrid`, idle machine, scripted browsing (one navigation per
  second plus continuous hover), frame-interval probe (`NSView.displayLink`). QoS and thread count are
  measured **separately**, so neither hides the other:
  1. *QoS cost* = throughput (iterations/s over a fixed 60 s window) of 11 threads at user-initiated ÷ 11
     threads at user-interactive.
  2. *Thread cost* (information only) = 11 threads ÷ 12 threads, both user-interactive. Its ceiling is
     ~92% with perfect scaling, so it is reported, not gated.
  3. One run per configuration by default (decision 14 / D43, 2026-12-06/07). Repeat or interleave runs (e.g.
     3, report median, min and max) only when a result is within reach of a threshold, fails or looks
     disturbed, or a regression is suspected.

  (Superseded by decision 2, kept for the record:) Accept **Balanced = 11 threads, user-initiated** if UI p95 frame interval ≤ 20 ms **and** the QoS cost
  leaves ≥ 95% (median). Otherwise try **11 threads at utility** with the same two thresholds. There is no
  10-thread step: its thread-count ceiling (~83%) cannot be compared on equal terms, and dropping a second
  core only helps if the first already failed on frames, which the probe will show. Record all runs in
  docs/design/gui.md. For the Default profile (all cores, user-initiated), measure UI p95 frame interval ≤ 20 ms and throughput
  ≥ 97% of all cores at user-interactive. A failure is a bug to diagnose, not a reason to give up a core or
  ask the user. Likely fixes: raise the main thread's or the submitter's priority, make batches shorter, or
  check that no worker holds a lock the main thread waits on.
- **GPU.** River kernels are short; I1 re-checks frame times during river batches with Metal System Trace.
- **Results (S3b and S3c on macOS, 2026-12-07; numbers in gui_s3b.md).** End to end on S3 / S4 passes (the GUI
  stops at the same iterations as `bench/solve` or within a few, engine time 0.98–1.05×, root EVs within 1e-4
  chips); GridBench, paused navigation and running navigation on S3 pass; the harness puts Default at 1.006–1.041×
  Max (one round each). S4 frames while solving are about 40 ms at p95: **accepted by decision 19** (Default
  keeps all cores; the ≤ 20 ms criterion holds for S3-sized arenas). The S4 ⌘↓ burst and S4 `cpu` running
  navigation failed once each; since E7c (wave B) the worker answers queries that arrive during a batch before
  that batch's exploitability check (jobcore.md §3), so the bound is one iteration plus the query; **re-measure
  pending** (v02_wave_b.md §7 item 1). S3c made the app redraw only on change: idle solving redraws at the
  10 Hz update rate and keeps 0.98–1.02× `bench/solve` throughput on S3, which meets "the cost to the solve is
  the UI's own few milliseconds". Not yet measured: Metal System Trace, a 60 Hz / ProMotion panel, the Linux /
  CUDA half (`tools/gqos` has no Linux port yet).

### 3.7 Memory policy

- **Before Build (implemented in S3a, `gui_s3a.md`):** `estimate_host_bytes()` compares total host-side bytes
  (arena plus `gpu.host_bytes` / `host_pinned_bytes`, `tree_bytes`, `value_bytes` when reported in
  `details_json`) against available memory (`host_statistics64` free + inactive + purgeable + speculative
  pages on macOS; `/proc/meminfo` on Linux). `> memory_warning` (default 70%) and `<= 95%`: warning and
  confirmation (`Prompt::Kind::kBuildLargeMemory`, `"Build Anyway"`); `> 95%`: refused with
  `Code::kOutOfMemory` and hints (the isomorphism hint shown only when isomorphism is off). If `std::bad_alloc`
  still occurs during Build (`JobCore::do_build`), the job transitions to `kFailed` (`Code::kOutOfMemory`),
  the error and hints surface in the status bar, log and Tree tab strip, and the window stays usable to retry
  a smaller tree. `hybrid` above `maxBufferLength` (Metal) or when free VRAM holds no river board (CUDA):
  falls back to `cpu` with a warning.
- **`SolverRegistry`:** at most **one job solving at a time** (Go in a second window offers to stop the
  first). Finished arenas may stay alive within a budget (default 60% of RAM); beyond it the user is asked to
  close one (v0.1), or the oldest unfocused one is **parked** (saved Standard to a cache, arena freed,
  reloaded on focus; v0.2). Only Finished solves are parked; a reloaded one is browse-only and Build solves
  again. The gate and e2e harnesses set the budget to 0 (no automatic parking) outside the parking steps.
- **Continue Solving (v0.2):** runs the same preflight as Build on the file's spot (`probe_solution()`'s
  `open_bytes` against available memory): warning with Open Anyway, or refused above 95%.
- **Opening a solution costs a full arena** (review finding 10). The v0.1 load path (E7a) rebuilds a
  `CpuSolver` from the stored spot and bulk-loads the strategies, so the arena (regrets included) is
  allocated although only strategies and value scratch are needed: S3 ≈ 1.7 GiB, S4 ≈ 12–15 GiB for a
  100–200 MB file. Rules: `probe_solution()` reads the header and returns `open_bytes`; the same preflight
  thresholds as Build apply; a loaded solution counts against the registry budget like a finished solve; the
  open sheet shows the memory ("Opening needs 11.9 GB"). Shrinking it is planned work, not a promise:
  - **v0.2 (E7b, done 2026-12-06): browse-only arena.** `LayoutOptions::alias_regrets` / `kLoadBrowseOnly`
    omits the regret region and aliases regret rows to the cumulative strategy (`CpuSolver` refuses `iterate`
    and `current_strategy`). Measured on S3 QsJh2h (`v02_e7b.md §3`): **accounted / committed memory drops
    48%** (`Solution::memory_bytes` 969 MB vs 1,864 MB; probe `browse_bytes` 1,022 MB vs `open_bytes` 2,007 MB,
    −49%), while resident memory (max RSS) is unchanged (991 vs 992 MB on macOS; Linux behaves the same by the
    same mmap argument, not measured) because the arena is an anonymous `mmap` and a default open never faults
    the regret pages. **User decision (2026-12-06/07, decision 9 / D38):** accepted as meeting the v0.2 memory
    criterion.
  - **v0.3 (E12): strategy-only `SolutionModel`** with a standalone value evaluator, ~1/4–1/8 of the arena
    [R-eng §2.6]; this is also the database browsing path.
- **Pressure:** `DispatchSource.makeMemoryPressureSource([.warning, .critical])`; on critical the running
  solve is stopped (resumable) with a banner. macOS swaps rather than kills, and a swapping solve is orders of
  magnitude slower, so stopping is better [R-tech §5.2].
- **Close:** closing a window calls `close()`, which frees the arena immediately; retain cycles between
  models and closures are avoided by construction (the job is owned only by the Workspace).
- Xcode's memory graph and malloc stack logging are disabled in the app scheme (10+ GiB processes).

### 3.8 Persistence

| Artifact | Format | Who reads / writes | Pio analogue |
|---|---|---|---|
| `.ispot` spot document (UTI `local.gpusolver.spot`, conforms to `public.json`) | `gs.spotdoc/2` (since MC0b; `/1` before): `{spot: gs.spot/2, engine, targets, solutions: [{file, solution_id, mode, metric}], ui: {last_path, view}}` | SwiftUI `ReferenceFileDocument` (undo, autosave, Versions, recents, window tabs) | tree-building config |
| `.isol` solution (UTI `local.gpusolver.solution`) | `gs.sol/2` since MC0b (C9, below; `gs.sol/1` frozen in W0, no longer opens) | C++ only (`Job::save`, `probe_solution`, `solution_open`); Swift opens it in a browse-mode window (D24): `DocumentGroup(viewing:)` only if the W0 prototype shows that a 1 GB `.isol` reaches `init(configuration:)` without its body being read or mapped through `FileWrapper`; otherwise `WindowGroup(for: URL.self)` + `NSOpenPanel` + `NSDocumentController.noteNewRecentDocumentURL` (Open Recent) + `onOpenURL` for Finder opens | `.cfr` saves |
| Ranges | Pio-syntax `.txt` in `Library/Ranges/**` | Swift via `parse_range` | Ranges folder |
| Templates | `.ispot` files in `Library/Trees/` + built-in S3/S4 templates | Swift | TreeBuilding folder |
| Library index (v0.2, C11; **implemented in E7b**) | `Library/.index/index.sqlite` (tables `spots`, `solutions`, `files`, `solution_seats`, `nodes`, `tags`, `documents`, `scan_errors`; `schemas/gs.index.v1.sql`, SQLite 3.54.1 amalgamation via FetchContent); rebuildable from the files; `spot_key` and `spot_key_v` are plain columns, so a key change is a rescan | C++ `gs::api::Store` (real since E7b, `v02_e7b.md`; `add_file` after save / open as planned) | – (suite DB seed) |
| Favorites (v0.2), recents (v0.1: system Open Recent) | JSON in `Library/`; each favorite = `SolutionID` + file hint + canonical path + `ViewState` (D36) | Swift | Favorites menu |
| Deep links (v0.2) | `isolver://open?sol=<solution_id>&file=<hint>&path=<canonical>&v=<ViewState>`; `isolver://solve?spec=<base64url gs.spot JSON>`; never a `SpotKey` (D36) | Swift `onOpenURL` → `DeepLinkRouter` | PioViewer URI links [Pio S2b] |

- **Library root** defaults to `~/Documents/iSolver/` (Pio-like visible folders, Finder-editable; Settings
  ▸ Files can move it). Solutions may also be saved anywhere; they are added to the index when saved or
  opened.
- **Why spot and solution are split.** `FileDocument`/`ReferenceFileDocument` write the entire file on every
  save, so a 100 MB–1 GB solution cannot be the document. The macOS 27 incremental `ReadableDocument` /
  `WritableDocument` APIs cannot run on the macOS 26 host [R-tech §0]; revisit when the minimum OS is 27.
- **`gs.sol/1` layout** (suite schema v1, contract C9, frozen in W0; layout after [R-eng §2.6] and
  [R-ui §4.3]). Sections are **required** or **optional**; readers skip unknown optional sections, so v0.2+
  adds sections without a version bump. v0.1 writes exactly the required ones (Standard mode):

```
magic "GSSOL\0" | u32 version | u64 header_len | JSON header {
   schema "gs.sol/2", game "hu_postflop", seats 2 (MC0b), spot (gs.spot/2), provenance {engine, version, git, backend, options, iterations, metrics, trace, wall,
   machine, created}, spot_key, solution_id (UUIDv7), tree {fingerprint, section ref},
   layout {board-instance fingerprint, isomorphism}, sections [{name, offset, length, codec, street}] }
sections:                                                                     written from
   tree              REQUIRED compact node list (parent, kind, actor, action       v0.1
                     token, pot): explicit, verified by fingerprint on load
   strategy/<street> REQUIRED u16 (Standard) or u8 (small), k-1 actions,          v0.1
                     presence-packed, zstd per chunk
   summary/root      REQUIRED root values per seat (EV, equity, MES), exploit.    v0.1
   summary/nodes     optional top-K node summaries (per-action freq / EV,         v0.2 (E7b)
                     per-seat EV / eq / EQR)
   summary/turns     optional every turn card at the first decisions              v0.2 (E7b)
   summary/categories optional per-category freq and share                        v0.2 (hook in E7b; contract open, v02_wave_a.md §3.7)
   values/<street>   optional i16 + per-node scale EV, u16 equity (flop / turn)   v0.2 (E7b, done)
   state/<street>    optional, Full only: regrets + cumulative strategy (f32)     v0.2 (E7b, done)
```

  Optional summaries are recomputable from the required sections (R8), so a v0.1 file gains them by being
  opened and re-saved, or by the v0.2 indexer, without a format change. **Loading** in v0.1 checks the tree
  fingerprint against a tree rebuilt from the stored spot (no tree edits exist yet); from v0.2 (E8) the
  stored tree section is the source of truth.

  Save modes follow Pio [Pio S6]: Standard (v0.1: strategies; browse; re-solve via Edit Spot as New),
  Full (v0.2, done in E7b: resumable; **full-precision f32 by user decision 2026-12-06/07**, decision 10 / D39:
  f32 by default; an opt-in 16-bit `cpu` storage option follows after v0.2 (decision 18 / D46,
  eng_cpu_x86.md §8 item 1); a streaming state writer for peak
  memory — S3 2.0 → 3.4 GB, `v02_e7b.md §3` open issue 4 — stays a wave-A follow-up, not scheduled), No rivers
  (v0.3: rivers re-solved on demand, Pio's ~200 ms recalc behaviour [Pio S7]), No turns (v0.3).
  Measured sizes (S3 QsJh2h): Standard 110.8 MB at 100 iterations (E7a) / 33.7 MiB at 3 iterations (E7b); Full
  730 MiB at 3 iterations (`state/river` 725 MB) / 937 MiB at 5 iterations (E7b, `v02_e7b.md §3`); No rivers
  (estimate) a few to tens of MB.

### 3.9 Build integration

| Step | What happens |
|---|---|
| CMake (primary, engine unchanged) | `option(GPUSOLVER_BUILD_API ON)` adds `gpusolver_session`, `gpusolver_spot`, `gpusolver_api`, `gpusolver_gsol`, `gpusolver_store` (SQLite 3.54.1 amalgamation via CMake FetchContent in `cmake/GpusolverSqlite.cmake`, public domain — not system `libsqlite3`), `gpusolver_canon_api` (E14; `gpusolver_canon` itself is always built by `cmake/GpusolverCanon.cmake`). Hand categories live in `gpusolver_core` (`src/core/hand_categories.cpp`), not a separate `gpusolver_poker`. Engine built Release (`-O3`, native by default; `-DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto` for portable release packages) |
| Packaging (Slint, S3a) | `cmake/GpusolverPackage.cmake` (replaces the removed `GpusolverXCFramework.cmake`): CPack `ZIP` on macOS (`iSolver.app` + `bin/isolver` + notices) and relocatable `TGZ` on Linux (`bin/isolver-gui`, `bin/isolver`, templates, `.desktop`, notices). macOS signing defaults to ad-hoc (`GPUSOLVER_CODESIGN_IDENTITY="-"`; decision 13); Developer ID signing and notarization later via `GPUSOLVER_CODESIGN_IDENTITY` and `packaging/macos/notarize.sh` (`gui_s3a.md`) |
| Swift packages | `apps/mac/Packages/SuiteKit` (pure Swift) and `apps/mac/Packages/EngineKit` with `.binaryTarget(name: "GpusolverAPI", path: "../../../../build/xcf/GpusolverAPI.xcframework")` (W0: the path is relative to the package directory, four levels below the repo root); only `SolverKit` (and the `SolverKitSmoke` test executable) get `.interoperabilityMode(.Cxx)`, C++20 via `cxxLanguageStandard`; SolverKit also `-enable-library-evolution` so its `internal import GpusolverAPI` hides C++ from importers; Swift 6 mode; `.defaultIsolation(MainActor.self)` on UI modules only. Verified with `swift build` / `swift test` / `swift run SolverKitSmoke` in W0 |
| Xcode app | thin project; a Run Script pre-build phase calls `scripts/build-engine.sh` with the xcframework declared as output (skipped when up to date). Deployment target macOS 26.0 (host 26.7.3; Xcode 27 SDK); a lint forbids `@available(macOS 27)` APIs. Signing: free personal team "Apple Development" (stable identity, so TCC grants survive rebuilds); no sandbox, no hardened runtime [R-tech §5.3]. Ignore xcodebuild's harmless CoreDevice errors |
| CI / no-Xcode fallback | `GPUSOLVER_BUILD_MAC_APP` builds the `.app` with CMake + Ninja (Swift enabled, `-parse-as-library`; verified) for headless smoke tests; `swift test` for SuiteKit |
| Hygiene | CTest compiles each `api/*.hpp` alone with `-fsyntax-only` and greps its include closure for Eigen / OMPEval / Metal / `gpusolver/` engine headers; a script checks every `gs::api` function is `noexcept` |

### 3.10 Testing

| Layer | Tests |
|---|---|
| C++ session / api | state machine (D34: Build allocates; `solution()` per state); stop/continue equivalence (k batches == one `iterate(n)`, iterate is deterministic); queries between batches; epoch cancellation; no exception escapes (fuzz `check_spot`, `parse_range`, `node` with garbage paths); hybrid → cpu fallback; 1326 scatter round trip; header hygiene |
| Values (C5) | root == `root_values()`; inner nodes == brute force on `RefSolver(chunk 0, ring 0)`; comparisons with postflop-solver at non-root nodes via tools/pfs_baseline; range EVs sum to the pot (with rake: the pot minus the expected rake) |
| Navigation (C4) | every live turn × river on a two-tone flop resolves; remapped strategy == non-isomorphic solve within tolerance; Pio id ↔ path round trip vectors; `navigate` == `line` + `node`; watermark: a query below it returns `kCancelled` in < 1 ms while a batch is running, queued or new |
| Save / load (C9) | Standard round trip: every node's strategy within u16 quantization (≤ 1/65535 per action) and root values within 1e-4 pot; tree fingerprint mismatch → `kFormat`; truncated / corrupt file → error, never a crash (fuzz); golden v0.1 file stays readable by every later reader |
| Swift ↔ C++ agreement | `HandMath` class grid, filtered summaries and range totals equal the C++ class helpers on recorded fixtures |
| Swift | Swift Testing for SuiteCore (paths, links, filters, palette, formats) and SolverKit (smoke on an S3 river spot) |
| UI | `ImageRenderer` snapshots of StrategyGrid / cells / palettes, light and dark; XCUITests on MockEngine (build → go → browse → vertical browse → ⌥ freeze → save → close prompt → reopen) |
| Performance | G-QoS gate (§3.6); `GridBench` (Canvas full redraw ≤ 5 ms at 2×); paused navigation ≤ 50 ms end to end; running navigation (S3 ≤ 0.2 s, S4 ≤ 0.4 s p95, no value refresh); keypress burst of 10 ⌘↓ on S4 settles ≤ 0.4 s after the last press. **As built (S3b, gui_s3b.md):** `iSolver --perf DIR` (frames, navigation, bursts, throughput; `--perf-spot`, `--perf-window`, `--perf-idle`, `--perf-tab`, `--profile`), `iSolver --e2e DIR --e2e-spot FILE [--e2e-targets LIST]` (end to end on S3 / S4) and `isolver-components --gridbench S [--scale F] [--max-ms MS]` (update + render CPU p95 against `--max-ms`). They need a display and real timing, so they are run by hand, not in CI |

---

## 4. Engine work packages (gaps) with sizes

From [R-eng §2], merged across both proposals and renumbered. "Cycle" = agent-cycle.

| ID | Package | Content | For | Depends | Size |
|---|---|---|---|---|---|
| E1 | `JobCore` worker | `src/session`: worker owning `ActionTree` (stable address) / `Solver`; **Build = tree + solver + arena allocation** with phases (D34); batched `iterate`; Go / Stop / continue; "warming GPU" phase; exploitability schedule (bench/solve check-every logic, BR ≤ ~10% of time); atomic progress snapshot with trace, ETA, log cursor; command queue; query queue drained at every batch boundary with the **cancellation watermark** (D7); **runtime threads and QoS** (`Solver::set_num_threads` rebuilding the pool between batches; `ThreadPool::set_qos`; worker sets its own QoS as participant 0); hybrid → cpu fallback; every exception caught; its facade slice (`Job`). *Deferred:* build cancellation, `wait_progress` (v0.3 with the CLI) | v0.1 | – | 0.75 |
| E2 | Node values | Engine-internal `Solver::node_values(NodeRef, player)` (raw cfv, reach, opponent mass, per-action child cfv, normalizer); `CpuEngine::capture_values()` (flop/turn scratch rows under the average profile, one iteration of work); `river_values()` on demand; shared EV / per-action EV / equity (generalized `root_equities` with a cached non-isomorphic `RiverTerminalIndex`); value pass at Stop/Finish and on request; MES at stop; pins the inner-node EV convention and uncalled-bet bias (C5). *Deferred to E2b:* matchups ("real" frequency), EQR fields, automatic refresh while running | v0.1 | – (E1 for scheduling glue) | 0.75 |
| E2b | Values, v0.2 part (**done 2026-12-07**, `v02_e2b.md`, wave B) | `kMatchups` ("real" frequency), EQR fields, automatic in-run value refresh (§3.6) | v0.2 | E2 | 0.25 |
| E3 | Navigation | `resolve()` through isomorphic cards (composed suit permutations, per-player hand permutations); solver order → 1326 scatter; public `hand_classes.hpp` (expose range.cpp's internal class helpers); `line()` headers with labels, pot fractions, buckets and range frequencies; **`navigate()`** (D35); `ChanceView`; Pio node id ↔ canonical path converter (cumulative amounts via `TreeNode::commit`); its facade slice. *Moved to E9:* runout templates `D*`, `outline()` | v0.1 | – | 0.5 |
| E4 | Spot spec + HU adapter | `gs.spot/1` / `gs.spotdoc/1` parse (vendored JSON); `check_spot` with JSON-pointer diagnostics (incl. `allin_threshold_pct_stack`, `start.committed`); Pio size-expression grammar in full (% pot, `c`, `x`, `e`, `a`) and Pio's % starting-stack all-in threshold (decision 3); import/export of Pio tree configuration text with line-by-line diagnostics; compile `tree.kind = "sizes"` to `TreeConfig`; per-seat stacks checked equal; HU `engine_json` (backend, isomorphism) and `details_json` (GPU limits); river-root solve if missing; `estimate()` per street with exact iso board counts and RAM checks (time model only once measured); `spot_key` v1 (hash of the normalized spot, `spot_key_v = 1`); engine registry | v0.1 | – | 0.75 |
| E5 | Packaging + SolverKit | xcframework target and module map; hygiene and noexcept tests; stubs returning `kUnsupported` for v0.2+ functions; `tools/dump_fixtures` (C7); **SolverKit**: conversions, query queue with watermark, typed errors, `SolverRegistry` preflight and pressure source, Swift smoke test that calls every factory. Facade bodies live in E1–E4 and E7a (each owns its `src/api/*.cpp` slice against C1) | v0.1 | C1, C8; E1–E4, E7a as they merge | 0.5 |
| E7a | Solution file, Standard | `gs.sol/1` writer for the required sections (tree, strategy u16 + zstd, summary/root) on the worker; `probe_solution`; `solution_open`: rebuild a `CpuSolver` from the stored spot (cpu backend), verify the tree and board-instance fingerprints, bulk `set_average_strategies`, one value pass; `Solution` from file; round-trip and fuzz tests | v0.1 | E1 (worker), E3 (instances) | 0.75 |
| E7b | Solution file, rest + index (**done 2026-12-06**, `v02_e7b.md`) | Full mode (regrets + cumulative strategy, f32, CRC-32) with continue-solving on `cpu`; optional sections (`summary/nodes`, `summary/turns`, `values/flop`, `values/turn`, unwired `summary/categories` hook); per-node values on opened files; **browse-only arena** (`alias_regrets`, −48% accounted/committed memory on S3, accepted decision 9); `gs::api::Store` (SQLite 3.54.1 amalgamation via FetchContent, C11) | v0.2 | E7a | 0.75 |
| E7c | E7b follow-ups (added 2026-12-06/07, decision 11; **done 2026-12-07**, `v02_e7c.md`, wave B) | Hybrid continuation of Full saves (~0.25–0.3: state import + iteration setter in `src/hybrid`, plus `JobCore::run_batch` warm-up check fixed from `it0 == 0` to "first batch of this build"); public `Solution::save` (~0.125: W-level C1 addition for Save As of an opened file); `JobCore` `build_from_file` error propagation through `Progress::error` (~0.125; note `Progress::iteration` at `kReady` already landed in wave A `6114d2f`) | v0.2 | E7b | 0.5 |
| E6 | Hand categories (**done 2026-12-06**, `v02_e6.md`) | public `hand_rank()` over OMPEval; `classify()` / `classify_all()` (`include/gpusolver/hand_categories.hpp`, `src/core/hand_categories.cpp`); `kCategories` in `NodeView`; `classify_board`; blocker masks; all 38 W1 vectors + brute-force cross-check | v0.2 | E3 | 1.0 |
| E4b | Pio tree options | Global tree-builder rules in `TreeConfig` / `ActionTree`: Don't 3-bet, Force flop actions, Min bet, One size after a raise, raise cap. Moved from E8, which keeps per-node edits. Golden node counts against hand-built trees; default options reproduce today's trees bit for bit | v0.1 | E4 | 0.5 |
| E15 | Rake | Rake % and cap at fold and showdown terminals in RefSolver, CpuSolver (fold/showdown scans with separate win and lose weights) and HybridSolver (GPU river kernels); best response, values and postflop-solver's raked exploitability definition; `.pfsref` references made with rake by `tools/pfs_baseline`; f64 RefSolver bit-identical to pfs with rake; cpu/hybrid within the f32 criteria (PLAN §5); no slowdown at rake 0 | v0.1 | – | 1.0 |
| E8 | Tree edits (**done 2026-12-07**, `v02_e8.md`, wave B) | `TreeEdit` ops (add bet, remove action, replace sizes below, raise cap below) in `TreeConfig`; `describe_tree()`; (Pio global options moved to E4b); load path switches to the stored tree section; **an empty edit list reproduces today's trees bit for bit** | v0.2 | E4, E7a | 1.25 |
| E9 | Runouts, outline, line frequency (**done 2026-12-06**, `v02_e9.md`) | `runouts()` (first decision below each next card: range mix, EV, equity; isomorphic cards queried via E3; joint-reach-weighted average row); runout templates `D*`; `outline()` and `spot_outline()` (for the tree editor); **line frequency** (`kLineFreq`, for U10's overlay); `Capabilities.runouts` true | v0.2 | E2, E3 | 0.75 |
| E10 | Node locking (moved to v0.2, 2026-12-06/07, decision 11; **done 2026-12-07**, `v02_e10.md`, `v02_e10_integration.md`) | regret fix-up after each traverser's `traverse<kTrain>` in `CpuEngine`, `RefSolver` and `HybridSolver` (no kernel change [R-eng §2.8]); `set_locks` with combo masks and all-runout locks; EV-aware redistribution helper (Pio 2.0 slider semantics); lock-aware stop rule (per-player BR, iteration / time caps); isomorphism-conflict detection with a rebuild offer; ordering test for CPU writes vs the next Metal command buffer (hazard-untracked buffers) | v0.2 | E1, E2, E3 | 1.25 |
| E8b | Bet-size provenance (added 2026-12-07 by the layout plan; **done 2026-12-07**, `v02_e8b_e10b.md`) | which inputs produced each bet / raise / all-in size (`SizeSource`, `OutlineNode::action_provenance`), the optional gs.sol `tree_provenance` section (gui_contracts.md §4.11.1) | v0.2 (U9) | E8 | 0.25 |
| E10b | Unlocked strategy writes, exact symmetry (added 2026-12-07 by the layout plan; **done 2026-12-07**, `v02_e8b_e10b.md`) | per-lock `"lock": false` (set rows without locking: Pio's change-strategy function), exact orbit symmetrization of locks under isomorphism (`max_symmetry_adjustment`), the errors-only `LockResult`; schemas `gs.locks.v1.json`, `gs.tree_provenance.v1.json` (gui_contracts.md §4.13) | v0.2 (U11) | E10 | 0.25 |
| E11 | UPI-like interpreter | `gs::upi::Interpreter` over `gs::api`; `gsupi` CLI (+ `wait_progress`); Pio hand order (sorted by the higher card) and node-id conversion; core command subset [R-eng §2.9] | v0.3 | E5 (+ E7b, E8, E10 for their commands) | 1.0 |
| E12 | Small saves + lazy model | No rivers / No turns with on-demand re-solve of dropped streets; strategy-only `SolutionModel` with a standalone value evaluator (~1/4–1/8 of the arena; the DB browsing path) | v0.3 | E2, E7b | 1.5 |
| E13 | Subtree re-solve + rounding | "Solve Subtree from Here…" (new spot from the node's reach, pot, stacks, `start.committed`; Pio's subtree configs [Pio S19]); strategy rounding to 0/25/50/75/100 with the EV cost via `set_average_strategy` + `best_response_values` | v0.3 | E2, E4, E7b | 1.0 |
| E14 | Suite core extras (**done 2026-12-06**, `e14_canon.md`) | Waugh-style multi-round canonicalizer (`src/canon/`); board-set texture tags and street-transition tags; 1,755-flop multiplicity weights; `spot_key` v2 (`gs::api::spot_key_v2`, canonical boards; Store rescan integration deferred to open issue 2 of `v02_wave_a.md`); nothing stored outside the index changes, because favorites and links hold `SolutionID`s (D36) | v0.4 (done early) | – | 1.0 |

Engine totals: **v0.1 3.75** pre-decision (5.5 with E4+0.25, E4b 0.5, E15 1.0; all done), **v0.2 6.25, all
done 2026-12-07** (E2b 0.25, E6 1.0, E7b 0.75, E7c 0.5, E8 1.25, E9 0.75, E10 1.25 moved from v0.3, E8b 0.25
and E10b 0.25 added by the layout plan), **v0.3 3.5**
(E11 1.0, E12 1.5, E13 1.0), **v0.4 1.0** (E14, done). The v0.1 engine sizes are smaller than revision 1's
because scope moved out (outline, runout templates, matchups, in-run value refresh, build cancellation, the
CLI wait) and the facade bodies are written by the package that owns the behaviour, not by a separate wrapper
package; save and load (0.75) moved in.

Engine WPs must leave the PoC numbers unchanged when GUI features are unused (`bench/solve` before/after),
and keep `gs::api` std-only.

---

## 5. Suite readiness

### 5.1 Shared data model (`SuiteCore`, contract C3)

| Type | Shape | Notes |
|---|---|---|
| `Card`, `Combo`, `HandClass` | `UInt8` card (cards.hpp numbering); combo 0..1325 (combos.hpp order); class 0..168 | identical to C++, so arrays cross unchanged |
| `HandMatrix`, `HandMask` | rows × 1326 `[Float]`; 1326-bit set | strategies, EVs, reach |
| `SeatInfo` | `index, id ("BB"), role ("OOP")` | **seats are arrays everywhere**; HU = 2 |
| `Street` | `.preflop, .flop, .turn, .river` | preflop exists now; the HU engine rejects it |
| `ActionDescriptor` | `kind, seat, streetTo, totalCommit, potFraction, bucket, token, pioToken, label` | colour and grouping from kind + potFraction; cross-tree matching by (kind, bucket) |
| `NodePath` | canonical string, grammar below; renders to Pio form | the only node identity in saved state, favorites, links, locks |
| `NodeAddress` | `SolutionID` + optional file hint + `NodePath` | favorites and deep links store it with a `ViewState`; never a `SpotKey` (D36) |
| `NodeHeaderSnapshot`, `NodeSnapshot`, `ChanceSnapshot`, `RunoutSnapshot`, `TreeOutlineSnapshot` | Swift mirrors of C1 | produced by any `SolutionSource` |
| `ProgressSnapshot` | state, iteration, elapsed, **named metrics**, primary-metric trace, log | MCCFR engines publish e.g. `avg_regret`, `samples` |
| `SpotSpec` | Codable `gs.spot/1` | engine-neutral; tree is a tagged union |
| `GameSpec`, `SpotKey`, `SolutionID`, `Provenance` | game rules; `SpotKey` = (`spot_key_v`, hash): v1 hashes the normalized spot, v2 (E14, `e14_canon.md §5`) the canonical-board spot, engine options excluded; `SolutionID` = UUIDv7 drawn **per save** (`JobCore::save`), with lineage via `provenance.parent_solution_id` (W1, `gui_contracts.md §4.6`) | game / spot / solution kept separate [R-ui §4.1]; SpotKey is an index column only, so its version can change by rescan |
| `FilterSet` | made / draw categories, high / low suits, actions, equity range, exact combo, `texture` (reports: E14 order-free board-set tags from `gs::api::board_texture` — suitedness `monotone`/`four-flush`/`three-flush`/`double-suited`/`two-tone`/`rainbow`, pairedness `quads`/`full-house`/`trips`/`two-pair`/`paired`/`unpaired`, connectedness `highly-connected`/`connected`/`semi-connected`/`disconnected`, high-card `a-high`..`low`, wetness `dry`/`medium`/`wet`, board-set flags `flush-possible`/`four-to-flush`/`flush-draw`/`straight-possible`/`four-to-straight`/`straight-on-board`; street-ordered transitions `turn-*`/`river-*` from `gs::api::board_transitions`; `e14_canon.md §4`) | Codable, encodable into deep links; same type in both apps |
| `ViewState` | tab, view mode, grid selection (`actor` \| `all` \| seat index), units, `FilterSet`, dock tab | compact query string; never encodes "OOP"/"IP" |
| `Capabilities` | exactValues, exploitability, nodeLocking, treeEditing, resumable, isomorphism, runouts, multiway, preflop, saveModes | UI enables / hides by capability, never by engine id |
| `EngineOptions`, `TreeEstimate` | generic fields (engine id, threads, performance; bytes, fits, per-street counts as `[Street: (decisions, boards)]`) + engine JSON (`engine_json`, `details_json`) | the HU calculation column decodes its own JSON (backend, isomorphism, GPU limits) (D37) |

**Path grammar** (extends solver.hpp's syntax; backward compatible with `.pfsref` paths):

```
path  := "-" | step ("/" step)*
step  := [seat ":"] act | "D" card+         ; D8d (turn); DQsJh2h (a flop deal inside a preflop-rooted path)
act   := "F" | "X" | "C" | ("B" | "R" | "A") chips    ; chips = street "bet-to", integer chip units
seat  := seat id from the SpotSpec (e.g. BTN)          ; optional when the actor is implied (HU postflop)
```

Paths always use the **displayed** suits; sources resolve them (isomorphic permutation for live and file
sources; canonical-board permutation for the database later). Pio ids are converted at the edges only (node
field, paste, UPI, export).

**`gs.spot/1`** (C2, W0; **replaced by gs.spot/2 in MC0b**, docs/design/spot_v2.md: `players` and `ranges` became
`seats[] {id, stack, committed, range}` in postflop action order, `in_hand` / `to_act` / `role` went away, `ante`
became an object. The W0 text below is kept as the record of decision D26):

```json
{ "schema": "gs.spot/1",
  "game": { "variant": "nlhe", "bb": 10, "ante": 0, "rake": { "pct": 0, "cap": null }, "chip_unit": 1 },
  "players": [ { "id": "BB", "role": "OOP", "stack": 975 }, { "id": "BTN", "role": "IP", "stack": 975 } ],
  "start": { "street": "flop", "board": "QsJh2h", "pot": 55, "in_hand": ["BB", "BTN"], "to_act": "BB",
             "committed": { "BB": 27.5, "BTN": 27.5 } },
  "ranges": { "BB": "22-99,A2s+,...", "BTN": "..." },
  "tree": { "kind": "sizes",
            "sizes": { "flop": [ { "seat": "BB", "bet": "33,75", "raise": "3x" }, { "seat": "BTN", "bet": "33,75", "raise": "3x" } ],
                       "turn": [ ... ], "river": [ ... ], "donk": { "turn": "", "river": "" } },
            "syntax": "pio", "add_allin_spr": 1.5, "force_allin_spr": 0.15, "merging": 0.1,
            "allin_threshold_pct_stack": null,
            "raise_cap": [3, 3, 3], "edits": [] } }
```

- **`start.committed`** (optional): chips each seat has put into `pot` so far. Default: equal halves. Dead
  money = `pot − Σ committed`. The HU postflop engine only checks it (payoffs depend on the pot alone), but
  preflop blinds, antes, dead money, rake and "Solve Subtree from Here…" (E13) need it, so it is in the
  frozen schema now.
- **`allin_threshold_pct_stack`** (`null` = off): Pio's "% of starting stack" all-in threshold [Pio S2],
  implemented in v0.1 (E4, decision 3).
- **Engine options are not in the spot**: backend, isomorphism and threads live in `gs.spotdoc/1`'s
  `engine` block (`EngineOptions`), so `SpotKey` never depends on them.

`"tree": {"kind": "rules", "rules": [...]}` (e.g. `{"when": {"players_in_pot_gte": 3, "street": "preflop"},
"allow": ["fold", "allin"]}`) is **reserved**: its schema is written in C2 now and implemented with the first
MCCFR engine.

### 5.2 Shared components (`PokerUI`)

| Component | Inputs (values only) | Solve app (now) | Suite (later) |
|---|---|---|---|
| `StrategyGrid` (Canvas) | class cells (mix, fill, value), mode, palette, filter mask, hover / selection bindings | browser grid(s), node lock | study browser pre- and postflop, compare views |
| `RangeGrid` (Canvas) | 1326 weights, editable, locks, brush | range editor, setup previews, Range view | preflop chart editor / viewer |
| `LineView` | `[NodeHeaderSnapshot]` + taken indices | browser line | postflop part of the study line, after `SpotSelector` |
| `ActionSummary` | `[ActionDescriptor]`, freq, combos, EV, selection | browser, node lock | study browser |
| `ComboDetail` | per-combo rows + suit matrix for one class | browser | study browser |
| `CardPicker`, `BoardSlots`, `RunoutStrip` | card states (dealt / iso / dead), optional per-card values | setup, chance nodes, runouts | flop picker, report drill-down |
| `HeatLegend`, `Sparkline` | scale; series | browser, calculation | reports, Job Queue, Library |
| `ComboTable`, `CategoryTable`, `BreakdownTable` (v0.2) | per-combo / per-category rows | dock panels | study browser, Analyze-style review |
| `EquityChart` (v0.2) | per seat (percentile, equity) | Ranges panel | study browser |
| `ReportTable` / `ReportChart` (v0.2) | rows (card or flop), weights, per-action stats | Runouts panel | 1,755-flop aggregate reports (Metal reserved for big heat maps [R-tech §4.1]) |
| `ActionPalette`, `NumberFormat`, `KeyCommands` | palette, units | everywhere | everywhere |

**Rules:** no component imports `SolverKit`; none assumes two players (`seats: [SeatInfo]` + `actor` index);
none hard-codes action order or colour by index.

**Panel host.** A `BrowserPanel` is a view taking a `BrowserContext` (current `NodeSnapshot`, `ViewState`,
navigation and filter callbacks). Panels sit in slots (top, centre, right, dock). The Spot window and the
future Study window are two hosts of the same panels; Study adds `SpotSelector` and report panels.

### 5.3 How the suite plugs in

```
 StudyFeature (v0.4+) ---> BrowserFeature panels (unchanged) ---> PokerUI ---> SuiteCore
        |                         ^
        |                         | any SolutionSource
        v                         |
 LibrarySource (gs::api::Store) --+---- CxxJob.solution (live) / CxxSolution (.isol file)
                                  +---- future: MCCFR preflop / multiway engines (own interop module or the same
                                        gs::api registry), each a SolutionSource with its own capabilities
```

- **Study browser**: a new scene in the same app; replaces Tab 1 with a spot selector (seats row, preflop
  line, flop picker or "All flops") and reuses Browser panels over the library. Rule layer made visible: 3+
  players preflop → only all-in or fold, so those branches end in showdown nodes [R-ui §4.2].
- **"Solve this spot…"**: builds a `SpotSpec` from the preflop node's reach (ranges), pot and stacks, and
  opens `isolver://solve?spec=…` in a Spot window; the finished solve is saved into the library the study
  browser reads (GTO Wizard's "Prefill" pattern [GW S7]).
- **Save = export**: `.isol` with its summary section is the database payload; aggregate reports read
  summaries only.
- **New engines** register in `engines()` / `EngineProvider` and bring a spot editor for `tree.kind = "rules"`
  (`SpotEditorFactory` keyed by engine id). Capabilities drive the UI: `exactValues = false` → "≈ estimated"
  badge; `exploitability = false` → progress shows the engine's named metrics and the target field becomes
  iteration / time caps; `multiway = true` → the grid player selector becomes a seat list; `nodeLocking =
  false` → menu item disabled.
- **Out of process later** (XPC helper for crash and memory isolation): every facade type is a value type and
  there are no callbacks, so it is mechanical (~1 cycle, optional).

### 5.4 Deliberately HU-postflop-specific (kept out of shared layers)

| Part | Where | Why |
|---|---|---|
| Size grid street × OOP/IP × bet/raise/donk, SPR thresholds, raise caps | `SpotSetupFeature.HUPostflopEditor` | Pio's postflop builder; preflop/multiway use the rule layer |
| Tree editor over template paths | `SpotSetupFeature` + E8 | tree edits are engine-specific |
| OOP/IP double grid as the default comparison | Browser layout preset | multiway needs n panes; the panel takes `[SeatInfo]` |
| Vertical browsing of turn/river cards | Browser + CardPicker | postflop chance nodes only |
| Exploitability target and sparkline axis | engine `MetricDef` + calculation view | exact two-player games only (capability-gated) |
| Isomorphic card resolution | inside the engine / `CxxSolution` | the database uses canonical boards instead |
| Backend choice, isomorphism flag, GPU buffer limits, arena memory preflight | HU `engine_json` / `details_json` and the HU calculation column (D37) | backend detail; the shared `EngineOptions` / `Estimate` carry only generic fields |
| Exact values via value pass; "values @ it N" staleness | engine | MCCFR values are estimates |
| Node locking by regret fix-up; Pio 2.0 window; lock-under-iso rebuild prompt | E10, NodeLockFeature | needs exact vector-form CFR |
| Save modes No rivers / No turns with river re-solve | E7b, E12 | depends on a HU river solver |
| UPI dialect, Pio hand order and node ids | E11 and the node field | compatibility layer only; the core never uses Pio formats |

---

## 6. Delivery plan

Method (as M1–M6): one worktree and branch (`gui/<wp>`) per work package, cut from `main` after its
dependencies merge; interface contracts frozen before parallel work; an adversarial review per WP; contract
changes go first as a small PR to the contract, then dependants rebase.

### 6.1 Interface contracts

| ID | Contract | Artifact | Owner | Consumers | Verified by |
|---|---|---|---|---|---|
| C1 | Facade API v1 | `include/gpusolver/api/{types,engine,poker}.hpp` (as §3.3, compilable, with friend factories) + stub library returning fixtures; **v0.2 additions frozen by W1** (`gui_contracts.md §4`, implemented by E6/E9/E7b); additive `threads.hpp` (S1) and `canon.hpp` (E14); wave B, E10, E8b / E10b additions (`gui_contracts.md §4.10–§4.13`) | W0, W1 | E1–E5, E6, E7a/b/c, E8, E8b, E9, E2b, E10, E10b, E14, app core | hygiene + noexcept checks (`gpusolver_api_header_check_*`, `gpusolver_api_noexcept_check`) and facade tests |
| C2 | Spot schema | `schemas/gs.spot.v1.json`, `gs.spotdoc.v1.json`, golden `examples/*.ispot` (S3/S4 QsJh2h, S3 QsJh2d), list of diagnostic pointers, reserved `rules` kind, `start.committed`, `allin_threshold_pct_stack`; **`tree.edits` ops reserved by W1** (`gui_contracts.md §4.7`) | W0, W1 | E4, E8, SpotSetupFeature, Library | C++ parser and schema validator (`tools/schemas/validate.py`) round-trip goldens and validate `tree.edits` |
| C3 | Swift core | `SuiteCore` types (§5.1) and protocols (§3.4), `SolverError` (replaced by C3′ `src/app/` in R3.2, `gui_contracts.md §2`) | W0 | every UI module | `gpusolver_app_tests`, `gpusolver_app_include_check` |
| C4 | Node paths and links | `docs/design/node_paths.md`: grammar, display-suit rule, Pio-form mapping (`r:0:` prefix, cumulative amounts, cards), runout templates, deep-link and `ViewState` grammar | W0 | E3, E11, app core, Library | `tests/fixtures/path/*` vectors (path → resolved path + permutation; Pio ↔ canonical) |
| C5 | NodeView semantics | units (chips relative to the spot root), EV convention, 1326 order, `present`, stale / estimated flags, per-action EV, real vs combo frequency | W0 (text) + E2 (numbers) | U4a, U4b, E7a/b, HandMath | numeric fixtures from a small river spot solved by `RefSolver` |
| C6 | Presentation spec | `docs/design/gui_presentation.md`: palette, buckets, number formats, cell anatomy, band order; colours, heat ramps, label ink and themes superseded by `docs/design/ux_tokens.md` (UX-2a, decision 12) | W0, UX-2a | components, features | component and gate tests |
| C7 | Fixtures | `tests/fixtures/api/README.md`: JSON for NodeView / ChanceView / Line / Progress mirroring C1, dumped by `tools/dump_fixtures`; **v0.2 seeds and category vectors added by W1** (`gui_contracts.md §4.8`), E6 real categories fixture and E9 live queries | W0, E5, W1 | Mocks, UI tests, previews | CI fixture reproduction check (`dump_fixtures` diff) |
| C8 | Internal `JobCore` | C++ interface between worker and facade: state machine of §2.3 (Build allocates, D34; `solution()` per state), command / query queue API with the watermark, value-pass request, iso resolver, save hook | W0 | E1, E2, E3, E7a/b ↔ E5 | state-machine table test shared by `JobCore` and `JobModel` |
| C9 | Solution file | `docs/design/gsol_format.md` (`gs.sol/1`): magic, header JSON, section table, required sections (tree, strategy, summary/root) and the optional ones of §3.8 with their encodings (v0.2 adds `tree_provenance` (E8b) and `locks` (E10)) | **W0** | E7a, E7b, E7c, E8b, E10, E12, Library, Study | golden files read back and reproduced byte for byte; E7b Full/optional sections tested |
| C11 | Library index | **Frozen by W1** (`gui_contracts.md §4.6`, `schemas/gs.index.v1.sql`, `schemas/gs.store.v1.json`); **implemented by E7b** (`v02_e7b.md`, `src/store/`) | W1 | E7b, U5, Study | `gpusolver_index_schema`, `test_store.cpp`, `validate.py` |
| C10 | PokerUI component APIs | public initializers of §5.2 components | U2 | U3, U4a, U4b, later features | previews on `MockSolution` |

### 6.2 v0.1: Pio-familiar solve, browse, save and reopen one spot (single grid)

**Suite seams: what is W0-only and what is implementation.** Most of the suite work in v0.1 is *frozen
text and types*, written once in W0 and costing nothing afterwards: the `gs.spot/1` schema with the
reserved `rules` kind, `start.committed` and the Pio threshold field (C2); the `gs.sol/1` format with its
optional sections (C9); the path, link and `ViewState` grammar (C4); the engine-neutral Swift types and
protocols (C3); `EngineInfo` / `Capabilities` / named metrics in C1. **Implementation work in v0.1** is only
what the HU app itself uses: one engine behind the protocols, the facade, the spot adapter, the Standard
writer/reader, and the path codec with Pio display. Deep-link and `FilterSet` codecs, the index, the engine
registry UI and multi-seat layouts are not built until v0.2+.

| WP | Branch | Content | Depends (start / finish) | Contracts | Size |
|---|---|---|---|---|---|
| W0 | `gui/w0-contracts` | C1–C9 as code and docs (C9 with a hand-made golden `.isol`); repo skeleton (`src/session`, `src/spot`, `src/api`, `src/store`, `apps/mac` package with empty modules); CMake option and xcframework target producing the stub framework; Swift smoke target calling the factories; **prototype: open a 1 GB `.isol` through `DocumentGroup(viewing:)` and record whether the body is read** (decides D24's route); this design copied to `docs/design/gui.md` (replacing gui_scope.md); Pio checklist (§2.14) settled (gui_presentation.md §7) | – | produces C1–C9 | 0.75 |
| E1 | `gui/e1-jobcore` | §4 E1 | W0 | C8 | 0.75 |
| E2 | `gui/e2-values` | §4 E2 | W0 / E1 for scheduling glue | C5 numbers | 0.75 |
| E3 | `gui/e3-nav` | §4 E3 | W0 | C4 vectors | 0.5 |
| E4 | `gui/e4-spot` | §4 E4 | W0 | C2 goldens | 0.75 |
| E4b | `gui/e4b-pio-tree` | §4 E4b | W0 / E4's normalized config | C2 goldens | 0.5 |
| E15 | `gui/e15-rake` | §4 E15 | W0 (engine only; no UI dependency) | C5 numbers with rake | 1.0 |
| E7a | `gui/e7a-gsol` | §4 E7a | W0 / E1, E3 | C9 golden | 0.75 |
| E5 | `gui/e5-packaging` | §4 E5 | W0, then E1–E4 and E7a as they merge | C1 (smoke), C7 (real fixtures), C8 | 0.5 |
| U1 | `gui/u1-shell` | Xcode app, scenes (incl. the `.isol` viewer scene by the W0-chosen route), two-tab window, v0.1 menus, cheat sheet, Settings scene (v0.1 panes incl. library root), `.ispot` `DocumentGroup` with `SpotSpec` Codable; **AppKit bridges**: `SplitContainer` with autosave, `WindowCloseGuard` + quit check for unsaved solves, `MenuAudit` test; `SuiteCore` v0.1 implementation (path codec + Pio display, palette, formats, `HandMath` class aggregation); `SuiteCoreTesting` (MockEngine over C7 fixtures, simulated progress) | W0 | C3, C6, C7 | 0.5 |
| U2 | `gui/u2-pokerui` | `PokerUI` v0.1: StrategyGrid (Canvas, **Pio's full cell + range-height fill** (§2.6, C6), EV / Equity / Range heat maps, hit testing, accessibility), RangeGrid (paint), CardPicker, BoardSlots, LineView, ActionSummary, ComboDetail, HeatLegend, Sparkline; previews on fixtures; GridBench | W0 | C6, produces C10 | 0.75 |
| U3 | `gui/u3-treebuild` | Tab 1 (§2.3–2.4 v0.1): range fields with live parse, previews, range editor sheet (v0.1 scope), **Ranges folder: Load ▾ / Save over `Library/Ranges/` (plain `.txt`)**, board picker, size grid with diagnostics, options, built-in templates, live estimate block, Build / Go / Stop state machine (C8 table), stats, log, sparkline, config copy / paste, stale bar, undo | U1, U2 / E5 for real data | C2, C3, C6, C8, C10 | 1.0 |
| U4a | `gui/u4a-navigation` | Browser frame and navigation (§2.5, §2.8): `BrowserModel`, line view with frequencies (cut on re-branch), node field (Pio / canonical), history with snapshots, card picker, vertical browsing (⌘ / ⇧⌘ arrows), 1–9 / ⌫ / ⌥⌘↑ keys, progress-bar-and-dim rule; **files**: Save Solution sheet (Standard), browse-mode window for an opened `.isol` (probe, memory line, read-only Tree tab, Edit Spot as New) | U1, U2 / E5 | C3, C4, C9, C10 | 0.75 |
| U4b | `gui/u4b-views` | Browser content (§2.6–2.7): grid area and view column (Strategy, Strategy+EV, EV, Equity, Range), grid player Actor / OOP / IP, units toggle, action summary (+ click filter, cut-list item 1), combo detail with suit matrix and ⌥ freeze, node values panel with "values @ it N" and Refresh, Log dock tab, context menus on cells | U1, U2 / E5; U4a's `BrowserModel` surface (frozen in C3) | C3, C5, C6, C10 | 0.75 |
| I1 | `s3/a` (done), `s3/b` + `s3/c` (macOS done) | **S3a done 2026-12-06 (`gui_s3a.md`):** error paths (no GPU fallback, OOM preflight `> 70%` / `> 95%` + runtime `std::bad_alloc`, invalid ranges/spots, corrupt `.isol`), About box with full verbatim third-party notices (SQLite added in wave A `f6e0097`), portable macOS `.app`/`.zip` (ad-hoc signed by default, `notarize.sh`) and Linux `.tar.gz` packaging, CI package upload and verification, `slint_timer_bug.md`. **S3b / S3c measured on macOS 2026-12-07 (`gui_s3b.md`):** end-to-end S3/S4 measurements, GridBench, navigation latency, G-QoS; redraw on change (S3c). Open: the Linux / CUDA half and the S4 latency re-measure after E7c | all above | – | 0.5 |

**Status (Slint, R3.4).** U1 and U2 became S1. U3, U4a and U4b were built in S2 (`s2/u3`, `s2/u4a`,
`s2/u4b`) and integrated on 2026-12-06 (gui_s2_integration.md), with E5's remainder done in U4a: the live
engine navigates through `src/nav` (isomorphic cards, Pio ids, `action_freq_real`, EQR). I1 split into S3a
(**done 2026-12-06**, `gui_s3a.md`) and S3b / S3c (measurements, G-QoS and redraw on change; **macOS done
2026-12-07**, `gui_s3b.md`; the Linux / CUDA half is open).

**v0.1 total ≈ 10.5 cycles of work after the 2026-12-05 decisions** (+0.25 Pio threshold and config text in E4, +0.5 E4b, +1.0 E15 rake, all parallel engine work in Wave 1 off the critical path, so elapsed time stays ≈ 3 cycles). The pre-decision breakdown was 8.75: engine 3.75 (E1 0.75, E2 0.75, E3 0.5, E4 0.5, E5 0.5, E7a 0.75), UI
3.75 (U1 0.5, U2 0.75, U3 1.0, U4a 0.75, U4b 0.75), contracts and integration 1.25 (W0 0.75, I1 0.5).
Revision 1 was 10.25 without saving; this one cuts 2.25 of non-essential scope and adds 0.75 for save and
load. **With the cut list below applied it is ≈ 8.0.**

The review's 7–8 target is therefore met only at its upper end and only with the cut list. It is not met by
the plan as written because every remaining item is either a research v1 must-have ([R-pio §7] items 1–11, including
saving) or a W0 seam, and the engine itself needs ~3.75 for v0.1 by [R-eng §5]'s own estimate (3.5–4 plus
save). gui_scope.md's 3–4 cycles did not include a spot adapter, a std-only facade for Swift, Pio syntax,
range painting, or saving; that is the remaining gap.

**Cut list** (applied in this order if the Wave 1 re-estimate overruns; no contract changes):
1. Action-summary click filter → v0.2 with `FilterSet` (U4b, −0.1).
2. Runtime profile switching mid-run → profile applies at the next Go (E1, −0.15).
3. Range editor sheet → text field + Invert + read-only preview grid; painting moves to U6 (U3, −0.25;
   research v1 item 2 lists painting, so this is the most visible cut).
4. Config text paste (copy stays) → v0.2 (U3, −0.1).
5. Exploitability sparkline → stats block only (U3, −0.1).
6. Built-in templates → one S3 template (U3, −0.05).

**Waves and critical path**

```
Wave 0 : W0 ---------------------------------------------------------------------------------- (0.75)
Wave 1 : E1 | E2 | E3 | E4 (+E4b) | E15 | E7a (starts on C8/C9 stubs) | U1 | U2   (all parallel)              (<= 0.75)
Wave 2 : E5 (wires E1-E4, E7a as they merge) | U3 | U4a | U4b   (UI on Mock)                      (<= 1.0)
Wave 3 : I1 (real engine, gates, packaging)                                                       (0.5)
 critical path: W0 0.75 -> U2 0.75 -> U3 1.0 -> I1 0.5  =  ~3.0 cycles elapsed
                engine path: W0 0.75 -> E1 0.75 -> E7a finish + E5 0.5 -> I1 0.5  = ~2.5
```

**v0.1 acceptance**
- Set up S3/S4 QsJh2h from templates or by hand; ranges loaded from and saved to `Library/Ranges/`; Build
  tree (allocates; "Build tree OK!" with memory; the unsolved tree is browsable); Go ("warming GPU" on
  hybrid) / Stop / continue with log and sparkline; auto-stop at the target; both backends.
- Browse every node, including isomorphic turn and river cards, by mouse and keyboard (⌘-arrow vertical
  browsing, 1–9, ⌫, history).
- Strategy, Strategy+EV, EV, Equity and Range views; action summary; combo detail with ⌥ freeze; Pio node
  ids shown and accepted; config copy / paste.
- **Save Solution (Standard), quit, reopen the `.isol` and browse without solving**: every strategy within
  u16 quantization and root EVs within 1e-4 pot of the live solve; the open sheet shows the memory needed;
  closing or quitting with an unsaved solve asks.
- Root EVs equal `root_values()`; inner-node EVs equal the RefSolver brute force (C5).
- **Latency** (measured in I1 and recorded): stopped or loaded navigation ≤ 50 ms end to end; running
  navigation p95 S3 ≤ 0.2 s and S4 ≤ 0.4 s without a value refresh, S4 ≤ 0.7 s with one; a burst of 10 ⌘↓
  on S4 settles ≤ 0.4 s after the last press.
- G-QoS passed (or the fallback chosen per §3.6), recorded (S3b / S3c on macOS: §3.6 "Results"; S4 frames
  while solving accepted at ~40 ms p95 by decision 19; measurement policy updated 2026-12-06/07, decision
  14 / D43: one run per configuration by default; repeated / interleaved runs only when close to a threshold,
  on a failure or disturbed run, or when a regression is suspected).
- Splitter positions survive relaunch; the menu bar has no repeated key equivalents (`MenuAudit`).
- No feature module imports `SolverKit`; no exception can cross the facade (fuzz test green, including
  corrupt `.isol` files).
- Not in v0.1: Full / resumable saves, the library index and window, favorites and links, double grid, EQR
  and Compare EV, real frequencies, Range Explorer, tree editor, line memory, node cache and prefetch,
  alternative cell fills.

### 6.3 v0.2: Pio parity on study features; library and full saves

Revised 2026-12-07 by the layout plan (decision 16, [ui_layout_plan.md](ui_layout_plan.md) §4–§5): the
layout packages L1–L4 come first and carry the token migration (UX step 2b); the U packages follow with
Pio-shaped specs and new sizes. The v0.2 engine is complete.

| WP | Branch | Content | Depends | Contracts | Size |
|---|---|---|---|---|---|
| W1 | `v02/w1` (**done 2026-12-06**, `v02_w1.md`) | C11 (index); C1 additions (categories, runouts, outline, Store bodies, browse-only open mode); C2 additions (`tree.edits`); C7 additions; `CategoryDefs` names and ids | v0.1 merged | C1+, C2+, C7+, C11 | 0.25 |
| E2b | `v02/e2b` (**done 2026-12-07**, `v02_e2b.md`; wave B, `v02_wave_b.md`) | §4 E2b: `kMatchups` and real frequency, EQR fields (empty when values are stale), automatic in-run value refresh (`Job::set_value_refresh`) | W1 | C5+ | 0.25 |
| E7b | `v02/e7b` (**done 2026-12-06**, `v02_e7b.md`) | §4 E7b (Full saves, cpu continuing, optional sections, per-node values on open, browse-only arena, SQLite `Store`) | W1 | C9 (optional sections), C11 | 0.75 |
| E7c | `v02/e7c` (**done 2026-12-07**, `v02_e7c.md`; wave B) | §4 E7c: hybrid continuation of Full saves, `Solution::save` (Save As), typed build errors through `Progress::error`, queries answered before the check | E7b | C1+, C8 | 0.5 |
| E6 | `v02/e6` (**done 2026-12-06**, `v02_e6.md`) | §4 E6 (acceptance: all 38 `tests/fixtures/categories/vectors.json` + brute-force cross-check) | W1 | C1+ | 1.0 |
| E8 | `v02/e8` (**done 2026-12-07**, `v02_e8.md`; wave B) | §4 E8: `TreeEdit` ops, `describe_tree`, canonical edits in `spot_key`, stored-tree load; `tree_editing` true | W1 | C2+ | 1.25 |
| E9 | `v02/e9` (**done 2026-12-06**, `v02_e9.md`) | §4 E9 (acceptance: `tests/api/test_api_e9.cpp` against `tools/dump_fixtures/compose_v02.cpp`) | W1 | C1+ | 0.75 |
| E10 | `v02/e10` (moved from v0.3, decision 11; **done 2026-12-07**, `v02_e10.md`, `v02_e10_integration.md`) | §4 E10: `check_locks` / `apply_locks` / `clear_locks` / `get_locks`, `adjust_lock_strategy`, lock-aware best responses and per-seat gains, `Targets::target_seat`, isomorphism conflicts with the rebuild offer, the gs.sol `locks` section | E1, E2, E3 | C1+, C8, C9+ | 1.25 |
| E8b | `v02/e8b-e10b` (**done 2026-12-07**, `v02_e8b_e10b.md`) | §4 E8b: bet-size provenance for U9 | E8 | C1+, C9+ | 0.25 |
| E10b | `v02/e8b-e10b` (**done 2026-12-07**, `v02_e8b_e10b.md`) | §4 E10b: `"lock": false`, exact symmetrization, errors-only `LockResult`, lock and provenance schemas | E10 | C1+, C9+ | 0.25 |
| L1 | `ui/l1-shell` (**done**, `ui_l1.md`, `ui_l1_l3_integration.md`) | shell and chrome: tab strip (Browser first), no toolbar, status bar with backend, readout and compact Go / Stop, menu order; gui.md §2.1 / §2.12 / §2.14 (ui_layout_plan.md §3.1, §5) | UX-2a | C10′ | 0.25 |
| L2 | `ui/l2-browser` (**done**, `ui_l2.md`, `ui_l2_l4_integration.md`, `ui_browser_followup.md`) | Browser layout: node info with Board button and cards, chip line view, three columns, data buttons, Pio checkboxes and suit rows, 2x2 tiles, action boxes, Combos tab, empty U7 / U10 frames (ui_layout_plan.md §3.2) | L1 | C3, C6, C10′ | 1.25 |
| L3 | `ui/l3-tree` (**done**, `ui_l3.md`, `ui_l1_l3_integration.md`) | tree-building tab: the six bet-size boxes, options in Pio's order, More (iSolver), bottom button row and exploitability readout, Estimate tree size, Trees folder column, right column with stop conditions, engine group and log (ui_layout_plan.md §3.3) | L1 | C2, C3, C10′ | 1.1 |
| L4 | `ui/l4-dialogs` (**done**, `ui_l4.md`, `ui_l2_l4_integration.md`) | dialogs: range editor frame, pickers, Settings tabs, Save Solution, Numbers, Shortcuts, About, path dialog; end of the token migration (aliases deleted, lint T1–T3 and T5 at zero, layout `px` stays a per-file ratchet) (ui_layout_plan.md §3.4–§3.7) | L2, L3 | C6, C10′ | 0.5 |
| U7 | `ui/u7-range-explorer` (**done**, `ui_u7.md`) | Range Explorer as the Browser's right column (groups, two-sided rows, filter expression), the equity / EV **graph** in the middle column, Combos tab, suit toggles wired to `FilterSet`, CSV / clipboard export, copy range per action. Grid image export and size grouping moved to U15 (user decision Q1) | L2 / E6 | C1+, C3 | 1.25 |
| UIHIDE | `ui/hide-unbuilt` (**done 2026-12-08**, `ui_hide_unbuilt.md`) | Hide all unbuilt UI features behind single-switch `gs::app::Feature` flags (`src/app/features.hpp`), remove all user-visible version placeholders, make hidden shortcuts inert, and update §2.12 / §2.14 (user decision 2026-12-07) | L4, U7 | C3 | 0.25 |
| U10 | `ui/u10` (**done 2026-12-08**, `ui_u10.md`) | runout window (per player and metric, 13 × 4 `2..A` × `♣ ♦ ♥ ♠` heat/strategy cells, filters, shortlists; sortable `Table` tab with pinned `Average` row and TSV copy), card-picker colouring (off by default), the Browser's two top-right boxes (frequencies vs one combo, frequency across runouts), the **line frequency overlay** on the chips (View ▸ Line Frequency Overlay), and the optional **Runout Strip** (View ▸ Runout Strip) | L2 / E9 | C1+ | 0.6 |
| U8 | `ui/u8` (**done 2026-12-08**, `ui_u8.md`) | double grid (two side-by-side grids, one data selection per player, `View ▸ Double Grid ⌥⌘G`), compact small layout (`[Grid \| Explorer]` main tabs, compact data bar, collapsible Combo Tiles), Auto/Large/Small layout selection synced with Settings, persistent draggable splitters, per-layout panel toggles and tabs | L2 | C6 | 0.6 |
| U6 | `ui/u6` (**done 2026-12-08**, `ui_u6.md`) | full range editor in L4's frame: select presets, range arithmetic, preflop orders and hand-orders tree, top-X % slider (From–To as an option), suit toggles + interactive 2×2 / 3×2 / 3×4 combo tiles (pin/paint/lock), Swap, clipboard importer (incl. bracket weights `[w]hand,hand[/w]`) | L4 | C3 | 1.0 |
| U9 | `ui/u9` (**done 2026-12-08**, `ui_u9.md`) | the line-editor window opened by Preview Tree (chip view of the tree with sizes and % pot, size sources from E8b, remove / add lines + `replace_sizes` / `raise_cap`, the edit list stored as `tree.edits`); the summary row on the tree tab comes from L3 | L3 / E8, E8b | C2+ | 0.75 |
| U11 | `ui/u11` (**done 2026-12-08**, `ui_u11.md`; moved from v0.3 with E10, user 2026-12-07) | Node Locking window mapped onto E10 / E10b (ui_layout_plan.md §3.6): presentation choice incl. EV mistakes, selection block, slider rows via `adjust_lock_strategy`, preview, Lock / Unlock / Revert, change without locking (`"lock": false`), Save and Close through `check_locks` and the rebuild offer, read-only mode for opened files, re-apply after a rebuild, locked-node marks in the Browser, the stop-on-gain control (`Targets::target_seat`), Compare Nodes (before / after) | L2, L3 / E10, E10b | C1+ | 1.75 |
| U15 | `ui/u15` (**done 2026-12-08**, `ui_u15.md`) | EQR and `Compare` views, **Strategy+React** (app core), real frequency (E2b + U7-b7), weight checkboxes and cell fills, size grouping (`All / Bucket / Simple`), Copy Node Table (TSV) and Grid Image PNG export (from U7, user decision Q1), line memory (D15), `NodeCache` + stopped-only prefetch (D8), auto-refresh while solving (`Job::set_value_refresh`), re-query after an applied lock, and B7 / U7-b6 polish | L2 / E2b | C5+, C6 | 1.0 |
| U5 | `ui/u5` (**done 2026-12-08**, `ui_u5.md`) | Save Full; Library window over `Store` (incl. MC0b `"Made by an older version"` listing); favorites (⌘D, `SolutionID`-based, D36) and `isolver://` links with `DeepLinkRouter`; registry parking (the Trees and Ranges folder lists moved to L3 / L4) | W1 / E7b | C4, C9, C11 | 0.6 |

**v0.2 total ≈ 17.4 cycles** (engine `6.25`, contracts `0.25`, layout `3.1`, UI `7.8`), up from 13.5 by
E8b and E10b (0.5), the layout packages (3.1; they absorb the UX-2b migration, so they add about one cycle over
it), UIHIDE (0.25), and the U size changes (+0.05). **All v0.2 engine, contract, layout, and UI packages are complete and integrated (`ui/int-v02`, `ui_v02_integration.md`).** Engine
follow-ups outside the package sizes: wave A's `summary/categories` and `Store` indexing of `spot_key` v2 /
textures, the unscheduled streaming state writer for Full-save peak memory, and the open issues of
v02_wave_b.md §7, v02_e10_integration.md §6 and v02_e8b_e10b.md §8.2.

**v0.2 acceptance:** save Full (f32; decision 10 / D39) and continue solving after reopening (**met** on cpu
(E7b) and hybrid (E7c)); a v0.1 Standard file opens unchanged and gains optional summaries when re-saved;
opening a Standard file with the browse-only arena meets the ≥ 30% memory criterion (**accepted
2026-12-06/07**, decision 9 / D38: −48% accounted/committed memory on S3, 0% RSS); library index rebuilds from
folders; favorites and links survive moving the Library folder (they resolve by `SolutionID`); the Pio-familiar
layouts of ui_layout_plan.md (each L package: light and dark snapshots, every §2.12 shortcut still works, the
token lint's colour, font and weight counts (T1–T3) and T5 entries at zero after L4, layout `px` (T4) a per-file
ratchet per ux_tokens.md decision 15); double grid (Pio 3.5) and small layout (Pio 3.12); Range Explorer categories
match `tests/fixtures/categories/vectors.json` (done in E6); tree edits with an empty list reproduce v0.1 trees bit
for bit (done in E8); runouts equal per-card node queries (`tests/api/test_api_e9.cpp`, done in E9); the
node-locking engine passes regret fix-up, lock-aware stop and isomorphism-conflict checks (done in E10 / E10b);
locks set in the Node Locking window (U11) change the solve as the engine tests specify; EQR, Compare and
Strategy+React views.

### 6.4 v0.3 and later

| WP | Content | Depends | Size |
|---|---|---|---|
| E11 + U12 | UPI interpreter, `gsupi` CLI, Console window | v0.2 | 1.0 + 0.5 |
| E12 | No rivers / No turns saves with on-demand re-solve; strategy-only `SolutionModel` | E7b | 1.5 |
| E13 + U13 | Solve Subtree from Here…; Round Strategies… with EV cost | E7b | 1.0 + 0.5 |
| U14 | Job Queue window (boards × template, dry run, overnight batches) and Blockers panel | E7b, E11 | 1.0 |
| 16-bit `cpu` storage | opt-in 16-bit strategy-state storage for the `cpu` path, f32 stays the default (decision 18; scope in eng_cpu_x86.md §8 item 1: cumulative strategies, then regrets; accuracy against f32 and the pfs references; format recorded in Full saves; hybrid f32 or 16-bit shards decided in the package) | after v0.2 (E7b format) | not sized |

**v0.3 ≈ 5.5 cycles** (engine 3.5, UI 2.0; was 8.25 before moving E10's 1.25 and U11's 1.5 to v0.2). **v0.4+ (suite,
rough):** E14 canonicalizer, textures, 1,755-flop weights and `spot_key` v2 (**done 2026-12-06**, 1.0,
`e14_canon.md`); Study module (library source, spot selector, aggregate reports, compare reports) ≈ 3–4;
first MCCFR engine with a `rules` spot editor: its own plan (PLAN §10, `preflop_scope.md`, followed by PLO
after `preflop_scope.md` M0–M5 per `plo_scope.md` §8.4, §9.1); optional XPC engine process ≈ 1.

### 6.5 Rules for work packages

- **UI WPs** run on `MockEngine` in previews and UI tests (never blocked by engine WPs); include light and dark
  snapshots of new views in the PR; name the Pio behaviour they emulate with its source tag or checklist item.
- **Engine WPs** leave PoC benchmark numbers unchanged with GUI features unused; keep `gs::api` std-only and
  `noexcept`; add fixtures for anything the UI reads.
- **Every WP** states which contract items it implements and links their verifying tests.

---

## 7. Risks and open questions

### 7.1 Risks

| # | Risk | Likelihood / impact | Mitigation |
|---|---|---|---|
| R1 | **Unverified Pio details** ([GK]: band order, fill vs opacity, button set, hotkeys, two-chance-node browsing). A "faithful" UI that is subtly wrong feels worse | high / medium | checklist §2.14 settled from web screenshots and videos in W0 (decision 1); every such default behind a setting; v0.1 ships one cell-fill mode, so a wrong guess there is a one-setting fix |
| R2 | **Query latency while solving big spots**: one batch plus an optional value pass (S4: ≤ ~0.3 s per navigation, ≤ ~0.6 s with a value refresh; §3.6) | certain / medium | one round trip per navigation (D35); cancellation watermark so bursts cost one wait (D7); dimmed previous grid + progress bar after 150 ms; values at Stop and on request only in v0.1; cache and prefetch when stopped (v0.2); filters in Swift; I1 latency acceptance numbers |
| R3 | **UI stutter while solving** | low / high | workers one QoS level below the main thread on all cores (decision 2); the G-QoS verification test (one run by default, repeated only near a threshold or on disturbance: decision 14 / D43); a failure is a bug, not a trade-off |
| R4 | **Swift/C++ interop fragility** (Swift 6.4 newer than its docs; exceptions abort) | medium / high | std-only `noexcept` facade, hygiene and noexcept checks, fuzzing; W0 smoke import from day one; Objective-C++ fallback inside SolverKit |
| R5 | **Memory**: 2–19 GiB arenas across windows; swapping; **opening a saved S4 solution allocates a full 12–15 GiB arena in v0.1** | medium / high | estimate gates and `probe_solution` preflight, registry budget counting loaded solutions, one solving job, pressure stop; browse-only arena (v0.2, E7b) and strategy-only model (v0.3, E12) shrink loads; parking from v0.2 |
| R6 | **Our numbers differ from Pio's** (inner-node EV convention, SPR vs % stack thresholds, raise-size meaning, combo vs real frequency) | medium / medium | C5 pins the conventions; honest labels; Help ▸ What the Numbers Mean; Pio threshold field reserved in C2; Q3 |
| R7 | **Isomorphism shows through** (displayed vs solved suits; locking one card) | medium / medium | E3 always remaps to displayed suits; E10 offers a no-isomorphism rebuild with its memory cost |
| R8 | **Schema churn** in `gs.spot/1` and `gs.sol/1` before the suite exists | high / medium | versioned schemas; required vs optional sections in C9, so additions need no version bump; readers accept N−1; summaries recomputable from payloads; `spot_key_v` + favorites and links by `SolutionID`, so a key change is an index rescan (D36) |
| R9 | **Suite seams slow v0.1** | medium / medium | seams are W0 text and types (§6.2), implementation only where the HU app uses it; `rules` kind and N-seat UI deferred; W0 timeboxed to 0.75; cut list |
| R10 | **Equity at flop nodes is expensive** | medium / low | cached per node, computed only when an equity view is visible; measured on S4 in E2 |
| R11 | **Swift and C++ disagree** on aggregates | low / medium | shared fixtures (C5, §3.10) |
| R12 | **GPU contention with WindowServer** | low / medium | short command buffers (already); re-check in G-QoS with Metal System Trace |
| R13 | **Legal**: copying Pio assets or wording, or AGPL code | low / high | own palette, wording, icons; behaviour-only study; reviewers check |
| R14 | **Effort estimates** are untested and larger than gui_scope.md's (v0.1 8.75, 8.0 with cuts) | medium / medium | ordered cut list; v0.1 critical path ~3.0 cycles elapsed; re-estimate after Wave 1 |
| R15 | **`DocumentGroup(viewing:)` reads a 1 GB `.isol`** through `FileWrapper` before our code runs | medium / low | W0 prototype decides; `WindowGroup(for: URL.self)` fallback costs a custom open panel and recents (U1) |
| R16 | **Standard files cannot be continued** (no regrets stored), which surprises users who expect Go to work after opening | medium / low | Go disabled with a tooltip, Edit Spot as New…; Full saves in v0.2; same as Pio's non-full saves [Pio S6] |

### 7.2 Open questions (decisions for the user)

Revision 3's open questions are in R3.5. None of revision 2's is open: Q1–Q5 were decided on 2026-12-05
(see the decision list at the top):
- Pio details are settled from web screenshots.
- There is no speed/smoothness trade-off.
- Pio's tree configuration is in v0.1.
- Rake is in v0.1.
- The name is iSolver.

Decided here and not asked again (reverse any of them if you disagree): one app for the whole suite (D1);
Go / Stop without Pause (D3); ⌘+arrows for vertical browsing (D9); visible library folders in
`~/Documents/iSolver` with a rebuildable index (D21); Pio-consistent colours and light theme default via the
UX sprint (decision 12 / D41, superseding D31); range painting in v0.1 (third on the cut list); Standard save
and open in v0.1 (D33); Build allocates (D34). Later decisions (2026-12-06/07): D38–D47 and decisions 9–19
under Revision 3.

Decided (user, 2026-12-07, Browser follow-up): no in-app label names Pio. Copy Node ID says "r:0 form",
Settings ▸ Node id "r:0 form (r:0:c:b18)", the Save Solution types are named by content, the shortcuts list
has no reference key column and the grid menu says "Copy Range of AJs (range text)". The places that still
name the configuration text format (the importer's diagnostics) are listed in ui_browser_followup.md.

---

## 8. Sources

**Research inputs** (`docs/design/gui_research/`):
research_piosolver.md, research_other_uis.md, research_swiftui_tech.md (prototypes in `proto/`),
research_engine_api.md; proposals proposal_pio_faithful.md and proposal_suite_first.md.

**Repository (read only):** docs/PLAN.md §0, §4.3a, §9, §10; docs/design/gui_scope.md; docs/design/threading.md
§3.5–3.6; docs/design/m6.md §4 and §8; include/gpusolver/solver.hpp (Solver interface, path syntax,
`RootValues`), tree_config.hpp (size syntax, SPR thresholds), action_tree.hpp (node-id renumbering, amount
conventions, `kMaxActions`), range.hpp, isomorphism.hpp, tree_layout.hpp.

**Checked in this session**
- [Apple] Mac keyboard shortcuts (⌥⌘D Dock, ⌥⌘T toolbar, ⌃↑ Mission Control, ⌃↓ app windows, ⌘H hide, ⌘T new
  tab, ⌘, settings, ⌃⌘F full screen, ⌘↑/⌘↓ in Finder and text): https://support.apple.com/en-us/102650

**PioSolver** (behaviour described in our own words; tags [Pio Sn] from research_piosolver.md)
- S1 Quick Start Guide: https://piosolver.com/docs/
- S2 Postflop tree building: https://piosolver.com/docs/viewer/postflop_tree_building
- S2b User manual index (URI links): https://piosolver.com/docs/viewer/
- S3 Node locking interface: https://piosolver.com/docs/viewer/node_locking
- S4 Meaning of numbers: https://piosolver.com/docs/viewer/numbers_in_piosolver
- S5 UPI commands and node ids: https://piosolver.com/docs/upi/commands/ , https://piosolver.com/docs/upi/
- S6 Saving trees: https://piosolver.com/docs/viewer/saving_trees
- S7 Feature overview: https://piosolver.com/docs/feature_overview
- S8 3.3 new browser layout: https://piosolver.com/blog/2024-07-03-new-browser-layout
- S9 3.5 double grid: https://piosolver.com/blog/2025-03-14-double-grid
- S10 3.8 size colours: https://piosolver.com/blog/2025-09-19-localization
- S11 3.9 flop aggregation: https://piosolver.com/blog/2026-02-04-flop-aggregation-reports
- S12 3.12 menus, saves, adaptive layout: https://piosolver.com/blog/2026-10-28-piosolver-3.12
- S13 3.7 quality of life: https://piosolver.com/blog/2025-08-15-small-qol-update
- S17 ICMIZER review: https://www.icmizer.com/en/blog/piosolver-review/
- S18 FAQ: https://piosolver.com/docs/faq/
- S19 Study guide: https://bitbcash.com/2019/04/02/the-ultimate-guide-to-gto-poker-solvers-6-six-ways-to-study-more-efficiently-with-piosolver/
- S20 VIP-Grinders review: https://www.vip-grinders.com/poker-tools/piosolver-review/
- S23 LiquidPoker forum: https://www.liquidpoker.net/poker-forum/1177308/GTO_Wizard_vs_POI_Solver_.html
- S24 Colour key (third party): https://elitepokerguide.io/how-to-use-piosolver-in-real-games/

**GTO Wizard and others** (tags [GW Sn] from research_other_uis.md)
- S1 Study mode: https://help.gtowizard.com/study-mode/
- S2 Ranges tab: https://help.gtowizard.com/ranges-tab/
- S3 Breakdown tab: https://help.gtowizard.com/breakdown-tab/
- S4 Aggregate reports: https://help.gtowizard.com/aggregate-reports-guide/
- S7 Custom solutions (prefill, tags): https://help.gtowizard.com/how-to-build-custom-solutions/
- S8 Node locking: https://help.gtowizard.com/how-to-use-nodelocking/
- S9 Range Builder: https://help.gtowizard.com/how-to-use-the-range-builder/
- S23 Poker Academy aggregated reports: https://poker.academy/blog/post/aggregated-reports-guide
- Desktop Postflop README / releases (AGPL; behaviour only): https://github.com/b-inary/desktop-postflop

**Apple and Swift** (from research_swiftui_tech.md)
- Swift C++ interop guide, status, build setup, safe interop: https://www.swift.org/documentation/cxx-interop/ ,
  https://www.swift.org/documentation/cxx-interop/status , https://www.swift.org/documentation/cxx-interop/project-build-setup/ ,
  https://www.swift.org/documentation/cxx-interop/safe-interop/
- Canvas: https://developer.apple.com/documentation/swiftui/canvas
- Observations (SE-0475): https://developer.apple.com/documentation/observation/observations
- SE-0466 default isolation: https://forums.swift.org/t/se-0466-control-default-actor-isolation-inference/78321
- Swift concurrency behind the scenes (WWDC21 10254): https://developer.apple.com/videos/play/wwdc2021/10254/
- WWDC26 SwiftUI guide (macOS 27 document protocols): https://developer.apple.com/wwdc26/guides/swiftui/
- Memory pressure source: https://developer.apple.com/documentation/dispatch/dispatchsource/makememorypressuresource(eventmask:queue:)
- Tuning for Apple silicon (QoS, P/E cores): https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon
- Developer ID: https://developer.apple.com/developer-id

---

## Appendix A. Review resolution (revision 2)

| # | Severity / area | Finding (short) | Resolution |
|---|---|---|---|
| 1 | major / ux | v0.1 could not save or reopen a solve; goal 4 contradicted C9 freezing only in W1 | **Fixed.** Standard save and open in v0.1 (D33; E7a 0.75; U4a's Save sheet and browse-mode window); C9 frozen in W0 with required vs optional sections (§3.8); goal 4 reworded; Q2 removed; acceptance includes save → quit → reopen → browse |
| 2 | major / scope | v0.1 ≈ 10.25 cycles with non-essential work and no saving | **Fixed, target met only with cuts.** Deferred to v0.2: Compare EV, EQR, line memory, NodeCache + prefetch, favorites, two extra cell fills, real frequencies, in-run value refresh, outline / runout templates, build cancellation (new U15, E2b, E9 growth). U4 split into U4a / U4b. Re-totalled: **8.75**, **8.0** with an ordered cut list (§6.2). The remaining gap to 7 is explained: every item left is a research v1 must-have or a W0 seam. §6.2 states which seams are W0-only and which are implementation |
| 3 | major / architecture | Two queries per navigation and an underspecified `cancel_before`; ~0.6–0.9 s per click on S4 | **Fixed.** `Solution::navigate()` returns line + node in one round trip (D35); `cancel_before` is a monotonic watermark that also wakes a query already waiting and answers later ones at once; SolverKit checks a mirrored watermark before entering C++ and maps Task cancellation onto it (§3.3, compiled and run against a stub in Swift 6 mode); worker drains all pending queries per batch. Bound restated as one batch + optional value pass (§3.6); I1 acceptance numbers added (S4 ≤ 0.4 s p95 without refresh, ≤ 0.7 s with, burst settles ≤ 0.4 s) |
| 4 | minor / engine-api | C1 not implementable: private constructors, no friend factories; `where` is a Swift keyword | **Fixed.** Factories declared before the classes and befriended (`job_create`; `solution_open` and `Job` for `Solution`; `store_open`); `Status::where` → `location`; rule added against keyword field names; C1's W0 smoke target must call every factory. Revised headers extracted from this document compiled with clang++ -std=c++20 against a stub, and the Swift wrapper pattern ran (`rev2_check/`) |
| 5 | minor / engine-api | Contradiction on when the arena is allocated; `solution()` validity | **Fixed.** D34: Build allocates (Pio model), "Build tree OK!" after allocation, Ready is browsable with uniform strategies, Go has a "warming GPU" phase; `kAllocating` removed, `Progress::phase` added; `solution()` per state specified in §2.3 and C1; C8 carries a state table test shared by E1 and U3 |
| 6 | minor / swift-tech | Splitter persistence, close prompt, ⇧⌘S clash, `DocumentGroup(viewing:)` reading 1 GB files need AppKit or a plan | **Fixed.** U1 owns `SplitContainer` (`NSSplitViewController` + `autosaveName`), `WindowCloseGuard` (`NSWindowDelegate.windowShouldClose` + `applicationShouldTerminate`) and `MenuAudit`; custom "Save Spot As ⇧⌘S" dropped in favour of the system Duplicate / Save As; W0 prototypes opening a 1 GB `.isol` and picks `DocumentGroup(viewing:)` or `WindowGroup(for: URL.self)` + `NSOpenPanel` + recents (D24, R15) |
| 7 | minor / ux | Unowned or overstated setup features | **Fixed.** (a) U3 owns a minimal Ranges folder (Load ▾ / Save, plain `.txt`) and the library-root setting. (b) GTO+ claim dropped; bracket weights come with U6's importer. (c) `allin_threshold_pct_stack` reserved in C2 now, so Q3 (formerly Q4) no longer blocks W0. (d) Line frequency overlay → E9 + U10; grid image export → U7 |
| 8 | minor / suite | HU assumptions in frozen contracts; SpotKey planned to change | **Fixed.** `Estimate` uses a per-street list plus `details_json`; `EngineOptions` keeps generic fields plus `engine_json`, described by `EngineInfo::options_schema_json` (D37); grid selection is `actor` / `all` / seat index; `start.committed` added; SpotKey versioned (`spot_key_v`), used only as an index column, and favorites and links store `SolutionID` + path, so E14's canonical key is a rescan (D36). The Waugh canonicalizer stays in E14 (building it in E4 would add ~0.5 to v0.1 for no v0.1 user benefit) |
| 9 | minor / architecture | G-QoS ladder could not pass by construction; single runs | **Fixed.** QoS cost measured against the same thread count at user-interactive; thread cost reported separately (not gated); ≥ 3 runs with median and spread; threshold 95% for the QoS-only comparison; 10-thread step dropped with the reason (§3.6); Q2 reworded |
| 10 | minor / engine-api | *(text truncated in the review input; read as:)* opening a saved solution rebuilds a full `CpuSolver`, so the whole arena including regrets is allocated for a 100–200 MB file | **Addressed.** Stated plainly where users meet it (§2.2 browse mode, open sheet) and in §3.7: `probe_solution()` returns the memory needed, the Build preflight and the registry budget apply to opened files; v0.2 E7b adds a browse-only arena without the regret region (measured, kept only if safe); v0.3 E12's strategy-only model is the real fix and the database path. R5 updated. If the truncated part asked for something else, it is not covered here |


---

## Appendix B. W0 implementation notes and deviations

Recorded by W0 (`gui/w0-contracts`). Each item says what differs from the text above and why; §0's decision
list still overrides.

| # | Area | Deviation | Reason |
|---|---|---|---|
| W0-1 | Swift packages (§3.2, §3.9) | Two packages: `apps/mac/Packages/SuiteKit` (SuiteCore, SuiteCoreTesting, PokerUI, the features) and `apps/mac/Packages/EngineKit` (SolverKit, AppComposition, SolverKitSmoke; depends on SuiteKit by path). The binaryTarget path is `../../../../build/xcf/GpusolverAPI.xcframework` (relative to EngineKit; the `../../../build/xcf` of §3.9 pointed outside the repo root) | SwiftPM rejects a whole package when a local binaryTarget is missing (verified), so one package would make SuiteKit unbuildable, untestable and unpreviewable before the engine is built |
| W0-2 | Interop containment (§3.2) | SolverKit uses `internal import GpusolverAPI` **and** `-enable-library-evolution` (an unsafe flag, allowed for local packages) | Without library evolution, clients of SolverKit still load its C++ module (stored properties of C++ type) and fail dependency scanning without interop (verified: "module 'GpusolverAPI' requires feature 'cplusplus'"). With it, AppComposition builds with no interop |
| W0-3 | C1 (§3.3) additions | `kPathCanonical` / `kPathPio` constants for `convert_path`; `OutlineNode::kind` has a default; `ChanceView.cards` documented as all 52 cards in card-index order; `Capabilities::save_modes` documented as a `1 << SaveMode` bitmask; Job commands return the C8 table's code (`kBusy`, `kInvalidArgument` or `kStale`), not only `kBusy` | completeness of the frozen header; the table is the contract (docs/design/jobcore.md) |
| W0-4 | C1 gap | `gs::api::Job` has no `request_value_pass()` although JobCore implements it and `SolveJob.requestValuePass()` (added to the §3.4 protocol for Refresh ⇧⌘R) needs it. SolverKit throws `.unsupported` and the UI uses `NodeRequest(allowStaleValues: false)` until E5 adds `Status Job::request_value_pass() noexcept` | adding a facade method is a C1 change; left to E5 to do with its review |
| W0-5 | SolverKit query pattern (§3.3 sketch) | `CxxSolution` keeps no Swift-side watermark and runs blocking calls on a concurrent `DispatchQueue`; superseded queries are refused by the C++ queue without being queued (C8), which is equivalent | less duplicated state; the C++ watermark answers in µs |
| W0-6 | C9 (§3.8) | Two more **required** sections: `hands` (solver hand order, combo indices, initial weights) and `boards` (board instances; only when the tree has chance nodes); section offsets are relative to the first 64-byte boundary after the header; `strategy/<street>` carries its own chunk table with a per-chunk codec (raw below 4096 bytes); tree fingerprint = FNV-1a 64 over the `tree` section; all JSON canonical | makes files self-describing (readable without rebuilding the solver) and byte-reproducible; docs/design/gsol_format.md |
| W0-7 | CMake (§3.9) | `cmake/GpusolverAPI.cmake` (session + facade libraries, hygiene CTests, schema CTest, `dump_fixtures`, `make_gsol_golden`) includes `cmake/GpusolverXCFramework.cmake` (packaging) and `cmake/GpusolverZstd.cmake` (`gpusolver_zstd`, always the pinned zstd 1.5.7 via FetchContent with a SHA-256 check, never a system libzstd, so compressed gs.sol bytes are reproducible; for E7a). The xcframework merges api + session + core + OMPEval; `spot`, `store`, zstd and Metal join when E4/E7a/E5 add them | the stub needs nothing else |
| W0-8 | Tests | The api / session / contract C++ tests compile into `gpusolver_tests` (names `api_*`), not a separate executable | reuses the existing test runner and CTest entry |
| W0-9 | §2.6, §2.14 | Band order and default cell fill changed to Pio's (aggressive first; full cell, weight options), tab-order and shading deviations added, after the checklist (C6) | decision 1 |
| W0-10 | C2 | Spot-key digest left to E4 (only the `<version>:` prefix is contract); `rake` is `{pct, cap}` with `cap` null = none; Pio global options are real fields (`allin_threshold_pct_stack`, `add_allin`, `raise_cap` + `cap_mode`, `dont_3bet`, `force_flop`, `min_bet`, `one_size_after_raise`) | schemas/README.md |
| W0-11 | C4 | Pio node ids use cumulative amounts since the spot root, confirmed by the UPI documentation (`add_line 0 30 30 30 90` = check, bet 30, call, check, bet 60 with 90 invested); the ViewState string grammar is `key=value;…` (node_paths.md §6) | node_paths.md |
| W0-12 | Swift types (§5.1) | `SolverError` is a struct `{code, message, location}` whose `Code` raw values equal `gs::api::Code`; `SpotDocument` is the Codable `.ispot`; `JSONValue` keeps engine options losslessly | typed throws need one concrete error type; `location` carries the JSON pointer |
| W0-13 | Stub backend | The W0 stub's tree is a subset of the engine's S3 tree (one raise per street), so 57% of the C4 vectors exist on it; all of those agree. E3 must pass every vector | the stub is scaffolding only |
| W0-14 | C4 (§2 of node_paths.md) | Isomorphic resolution is the engine's rule (`isomorphism.hpp`): a suit swap is a symmetry only if it maps the **root** board to itself and fixes every card dealt after the root; equal rank sets on the board so far are not enough (rainbow QsJh2d + turn 2c has none). The vectors cover every turn with rivers and are checked against `next_card_outcomes` (`api_path_vectors_engine_resolution`) | review: the first C4 text and the stub used the board-so-far rule, which reads river data from a non-equivalent subtree |
| W0-15 | C5 / C9 values | Range-level values (`seat_ev`, `seat_equity`, `seat_eqr`, `action_ev_avg`) weight combos by reach × opponent matchups (pfs / `RootValues` normalization), `action_freq` by reach alone; MES everywhere (Progress metrics, gs.sol `summary/root`) is the pot share `best_response_values() + pot / 2`; gs.sol u16 strategies use largest-remainder rounding (every action within 1/65535) | review: plain reach weights do not sum to the pot under card removal (98.99 of 100 on the golden); the golden mixed two MES conventions; the last action could collect (k−1)/2 units of rounding error |
| W0-16 | Determinism hooks | `JobCoreOptions::fixed_batch` / `simulated_ms_per_iteration` and the internal engine id `hu_postflop_fixtures` make `dump_fixtures` byte-reproducible (fixed 10-iteration batches, simulated time); the stub rejects malformed spot JSON (Build → Failed) and `MockJob` fails builds on an invalid board / player count | review: fixture diffs were timing noise; U3's error path could not be exercised before E4 |

## Appendix C. E4 / E4b implementation notes and deviations

Recorded by `gui/e4-spot`; details in docs/design/spot_adapter.md (§9 lists the deviations E4-1 … E4-7).

| # | Area | Deviation | Reason |
|---|---|---|---|
| E4-1 | C1 (additive) | `Diagnostic::line`; `export_pio_config` / `import_pio_config` in poker.hpp | Tree > Copy / Paste Config (§2.3, decision 3) needs a facade entry with line diagnostics |
| E4-2 | C2 (additive) | optional per-seat `add_allin` / `dont_3bet` in `tree.sizes.<street>[]`; donk size `"none"` | Pio's flags are per street and player, and its empty donk field means "no donk" while our `""` already meant "regular sizes" |
| E4-3 | diagnostics.md | a range with every combo blocked by the board is an error | no solver can be built |
| E4-4 | §2.3 options | `cap_mode` defaults to `nl` (schema); the engine's former `max_raises` behaviour is `limit` | the schema is the contract; goldens have no cap |
| E4-5 | `Estimate` | `decisions` = template decision nodes per street; `bytes` = arena only | matches the tree block and the build log; workspaces depend on the thread count |
| E4-6 | §2.14 item 9 | the Pio tree configuration format (`#Key#Value`, `#TreeBuilding#V2`) is taken from public saved-config examples | no official specification is published |

## Appendix D. E3 / E7a implementation notes and deviations

Recorded by the navigation + Standard-save package (`gui/e3e7a-navsave`). Code: `src/nav` (E3),
`src/gsol` (E7a), `include/gpusolver/hand_classes.hpp`; tests `tests/api/test_nav.cpp`,
`tests/api/test_gsol_e7a.cpp`.

| # | Area | Deviation / note | Reason |
|---|---|---|---|
| N-1 | E7a / E4 seam (**resolved after the merge**: `compile_hu_spot` now delegates to `gpusolver_spot`, and so does the session's `compile_hu_spot`; both interim adapters are gone) | `solution_open` needs gs.spot/1 → `TreeConfig` before E4 lands, so `src/gsol/hu_spot.cpp` is an **interim adapter** (kind `sizes`, Pio or engine size syntax, donk sizes, add / force all-in SPR, merging, `raise_cap` with `cap_mode` nl). Every other non-default option (Pio all-in threshold, add all-in, don't 3-bet, force flop, min bet, one size after a raise, rake, edits, unequal stacks) is **rejected**, never ignored. E5 swaps in E4's adapter with one assignment to `solfile::hu_spot_compiler()`; the loader's tree fingerprint check catches any disagreement | E7a is built in parallel with E4 (gui.md §6.2) |
| N-2 | Values (C5) | Until E2's value pass, values exist at the spot root only (`nav::RootValueSource` over `Solver::root_values()`); E2 implements `nav::ValueSource` (per-instance values in solver hand order) and the navigator does the scatter, permutation and aggregates. The loaded solution's "one value pass" is that root pass | E2 is parallel work; the seam keeps its slice to one class |
| N-3 | E7a reader | Besides the tree fingerprint, the loader compares the `hands` section with the hands rebuilt from the stored ranges and the `boards` section with the rebuilt layout (byte for byte); any mismatch is `kFormat` | a changed range parser or isomorphism rule would otherwise load strategies into the wrong hands or boards silently |
| N-4 | C9 text | The chunking rule is now byte-exact (greedy fill to 1 MiB of whole records); a second golden `golden_turn.isol` (boards, isomorphic instances, zstd chunks) is written by the production writer and pinned by a test | gsol_format.md §4.4, §7 |
| N-5 | C4 vectors | Runout chance nodes (after an all-in call before the river) are `chance` nodes in headers and accept `D` steps; the vectors label them `T` because `tree_info --dump` prints them as terminals. The E3 test accepts either for `T` | the engine tree deals runouts; the dump follows pfs |
| N-6 | C5 | `NodeHeader.taken` is -1 at chance nodes (nodeview.md §7); the W0 stub set 0. `action_freq_real` is filled from v0.1 (the matchup weights are computed anyway) | follow the frozen text; free data |
| N-7 | Facade | `solution_open` / `probe_solution` use the real loader for every gs.sol/1 file except the header-only files the W0 stub writes (`"stub": true`); `probe_solution` maps a stored spot or tree that cannot be rebuilt to `kFormat`; `convert_path` walks the engine's tree (interim adapter) instead of the stub's | live jobs stayed on the stub until P2 (2026-12-05) registered `HuBackend` as `hu_postflop` and wired its save hook; the stub serves the test ids `hu_postflop_stub`, `hu_postflop_stub_warmup`, `hu_postflop_fixtures` (multiplatform.md §6) |
| N-8 | E7a | A loaded Standard solution can be saved again (Standard, same provenance, and the stored `summary/root` copied unchanged so iteration and metrics stay those of the solve); `capabilities().resumable` is false and Go stays disabled. **Internal only in v0.1**: the path is `SolveBackend::save` on the loaded backend; `gs::api::Solution` has no save method (only `Job::save`), and adding one is a facade change left to a later package | re-save is free (the writer only needs the solver) and lets a reopened file be copied or re-quantized; recomputing `summary/root` from the rebuilt solver would record iteration 0 and metrics of the dequantized strategy |
| N-10 | E7a chunks | Chunk 0's `first_record` is always 0 and zero-byte records never open a chunk (leading ones included); a street whose records are all empty writes one empty raw chunk, as W0's writer does. The first E7a writer opened chunk 0 at the first non-empty record, which the reader rejected (`bad chunk 0`): a single-combo range blocked by river instance 0 saved and then never reopened. Fixed; `api_gsol_e7a_leading_empty_records` | gsol_format.md §4.4 |
| N-11 | E7a save | `save_standard` makes the temp file durable (`F_FULLFSYNC`, falling back to `fsync`) before the rename and fsyncs the directory after it (best effort). **Later (not v0.1 blockers):** the writer keeps every section in memory before writing (~165 MB for S3 at 30 iterations, more for S4 on top of the arena) and quantizes / compresses on one thread (~2 s on S3, queries wait meanwhile); stream sections to the file and compress chunks in parallel | crash safety; the memory and time are acceptable for S3 and recorded for S4 |
| N-9 | Measured | S3 QsJh2h Standard file 110.8 MB (100 iterations), save 1.75 s, open 0.76 s with a 1.72 GiB arena; `probe_solution` estimates 1.85 GiB from the header in under a millisecond | gsol_format.md §7 |

## Appendix E. E1 / E2 implementation notes and deviations

Recorded by `gui/e1e2-session`.

| # | Area | Deviation | Reason |
|---|---|---|---|
| E1-1 | Progress metrics (§3.6, nodeview.md §5) | `ev_seat0/1` come from the last **value pass** (their `at_iteration` = `values_iteration`), not from every measurement; exploitability and MES from a best response cached per iteration. The final measurement after Stop / Finish follows the pass, so finished jobs report EVs of the last iteration | an EV per measurement would cost one extra average-profile traversal every check; JobCore now keeps a metric's non-zero `at_iteration` |
| E1-2 | Exploitability schedule (§3.6) | Near the target (≤ 1.5 × target) JobCore measures only while measurements have used ≤ 10% of the run time (`measure_budget`) **and** once the predicted check is due (`JobCoreOptions::predict_checks`, default true, `src/session/check_schedule.hpp`; `eng_gpu_br.md`); a time-sized batch near the target ends at that predicted check so it cannot cross a DCFR 4^k restart. `elapsed_s` and `max_seconds` include measurement time; `eta_s` from a power-law fit of the trace | bench's per-iteration rule would spend ~50% of the time in best responses near the target on S4; the predicted schedule skips ~52% of checks without overshooting restarts (measured on 17 runs / 466 crossings, not guaranteed); the UI clock must be wall time |
| E1-3 | Metal submitter QoS (§3.6 Default row) | No engine change: the hybrid commits command buffers from the pool participant that reaches the GPU slice (running at the profile's QoS); Metal's own submission and completion threads are user-interactive, so they stay above a user-initiated pool | Metal owns those threads; raising a participant's QoS per command buffer would add a syscall per commit for no measured gain. G-QoS (I1) checks it with Metal System Trace |
| E1-4 | Engine profiles | `Performance::kMax` = all cores at user-interactive (bench's setting) is kept as a third, hidden profile for benchmarking; Default = `kBalanced` | C1 already has the enum value; decision 2 has two user-visible profiles |
| E1-5 | Interim spot adapter and queries | `HuBackend` takes an injectable `HuSpotCompiler`; E1 ships a minimal gs.spot/1 reader (Pio sizes: a bare number is % pot; thresholds default to 0 when absent; empty donk = the regular sizes; `raise_cap` applied as `max_raises` with `cap_mode` "limit"; other Pio options warned and ignored) and canonical-path-only queries (`hu_queries.cpp`). E4 and E3 replace them; E3 keeps `HuBackend::fill_values()` | E1/E2 need the real engine behind JobCore before E3 / E4 land; the seams avoid merge conflicts |
| E1-6 | Hybrid fallback (§3.7) | Only at Build: any `std::runtime_error` from `HybridSolver` (no device, buffer limit) falls back to `cpu` with a log line; spot errors and out of memory fail the build; a GPU failure while iterating fails the job | a mid-solve switch would need a profile copy between arenas; not in v0.1 |
| E1-7 | G-QoS harness | `tools/gqos` (CLI) and `api_gqos_harness_smoke` (test hook) simulate the UI with a user-interactive 60 Hz thread (`mach_wait_until`) doing 1 ms of work per frame and report each wake-up's **lateness against its deadline** (p95 / max) next to the frame interval, with an **idle baseline row** per round (same probe and queries, solver stopped). Timer jitter alone gives a few ms of lateness and a ~20 ms interval p95 on a shared machine, so the probe only ranks configurations against the idle row; the I1 gate (frame p95 ≤ 20 ms) uses the app's `NSView.displayLink` probe and S4 | no app in E1; the harness switches profiles live (no rebuild between configurations) |
| E2-1 | Value pass on cpu / hybrid | `Solver::average_cfv(player, sink)` (new virtual, default `false`) runs the engine's own average-profile traversal and hands every flop / turn instance's cfv row to the evaluator; one top-down sweep then turns them into **EV rows and weight rows (reach × matchups) of the pass's profile**; river nodes are evaluated per board on demand. `ValueEvaluator` keeps two floats per hand and player for every flop / turn instance (allocated at Build, so the "Allocated" number includes them), plus the lazily built equity indexes; `Progress.memory_bytes` is republished whenever the backend's bytes change (after value passes and queries) | the cheapest exact pass (~one iteration); river values on demand avoid storing every river instance |
| E2-4 | Stale values (C5, nodeview.md §6) | A stale read (`allow_stale_values`, flop / turn nodes) returns exactly the pass's `ev`, `action_ev`, `seat_ev` and `action_ev_avg`: all are computed from the stored EV and weight rows of the pass, never from cfv divided by the current matchups (that mixed two profiles and could be off by orders of magnitude). `reach`, `matchups`, `equity`, `seat_equity` and the strategy stay current. `api_values_stale_read_is_the_pass` | one profile per value field; seat EVs still sum to the pot |
| E2-5 | C5 verification scope | Done: brute force on RefSolver / CpuSolver (river, turn, flop), `root_values()` at the root, capture vs generic under isomorphism on cpu **and hybrid at every flop / turn instance**, `fill_values` with a suit permutation (exact relabelling, and a non-iso solve's 8c / 8d mirror nodes). **Deferred:** (a) a direct postflop-solver comparison at non-root nodes via tools/pfs_baseline (§3.10): RefSolver f64 is bit-identical to pfs and the evaluator is checked against brute force on RefSolver's strategies, so the comparison is implied; the explicit run goes to E5 with the real-engine fixtures; (b) the numeric C5 fixture for `HandMath` / U4 (nodeview.md status line) is produced by E5 (`dump_fixtures` against the real engine, which E5 registers; `HuBackend` has no RefSolver option) | the fixture's consumer (U4 / HandMath) and the engine registration land with E5 |
| E2-2 | C5 with no pass | With `allow_stale_values = true` and no pass yet, EV fields are empty (as nodeview.md §6); equity and matchups are always filled (they depend only on reach) | equity needs no pass |
| E2-3 | Rake | **Resolved after the merge:** the generic evaluator's fold / showdown payoffs follow the engines' raked terminals (`api_values_raked`); flop / turn values come from the engines' raked traversal | E15 was parallel work |


## Appendix F. U1 / U2 implementation notes and deviations

Recorded by `gui/u1u2-macui`.

| # | Area | Deviation | Reason |
|---|---|---|---|
| U1-1 | Modules (§3.2) | New SuiteKit module `AppShell` (scenes, menus, Spot window, documents, Settings, cheat sheet, and the AppKit bridges `SplitContainer`, `WindowCloseGuard`, `MenuAudit`, `ISolverAppDelegate`). It takes `any EngineProvider`; the app target only calls `AppComposition.engine()` and returns `ISolverScenes(engine:)` | the shell then builds and tests with `swift test` without the xcframework; the bridges are unit-tested on plain NSWindows / NSMenus |
| U1-2 | Xcode project (§3.2 layout, §6.2) | `apps/mac/iSolver.xcodeproj` (not `GpuSolver.xcodeproj`), hand-written: a file-system-synchronized `iSolver/Sources` group, local package references to SuiteKit and EngineKit, settings in `iSolver/iSolver.xcconfig`. The Run Script phase calls `build-engine.sh` (skipped with `ISOLVER_SKIP_ENGINE_BUILD=1`), but Xcode resolves EngineKit before any phase runs, so the first build needs the xcframework: `apps/mac/scripts/build-app.sh` runs both. The `isolver://` scheme is not declared until U5 adds `DeepLinkRouter` | name decision 5; no project generator on the machine; an unhandled URL scheme would open stray windows |
| U1-3 | Signing (§3.9 table) | Ad-hoc (`CODE_SIGN_IDENTITY = -`) by default; an optional git-ignored `iSolver/Local.xcconfig` switches to Automatic + Apple Development + `DEVELOPMENT_TEAM` | the build machine has no signing identity; ad-hoc builds anywhere |
| U1-4 | Menus (§2.12) | Bare keys (⌫, 1–9, Esc, Space) are handled by the browser, not menu key equivalents: a local `NSEvent` key-down monitor (`BrowserKeys`, installed while the browser tab is in a window) sees the key before the responder chain and takes it only for its own window, with no sheet attached, no `NSText` first responder and `Workspace.textInputActive` off, and only when the command applies (`ws.can`); otherwise the key goes on (e.g. Esc with nothing to clear). SwiftUI `onKeyPress` does not work here: the panes are separate `NSHostingController`s inside `SplitContainer`, so keys the focused grid leaves unhandled never reach a SwiftUI ancestor, and a focusable sibling never gets focus. U4a reuses `BrowserKey` / `BrowserKeys` for its own bare keys; menu titles and the cheat sheet still show them. Cycle Units is ⌃⌘U in the menu and Space in the browser. New (⌘N), Open… (⌘O) and Save (⌘S) are the DocumentGroup's own items; the custom File items sit in the import/export slot because `CommandGroup(after: .saveItem)` is not shown for document apps (verified). New from Template is a submenu of the bundled templates; its ⇧⌘N chooser comes with U3 | a menu key equivalent fires inside text fields; DocumentGroup already binds ⌘N/⌘O/⌘S |
| U1-4 (S1) | Menus (§2.12), Slint shell | Replaces the Swift mechanism above. Bare keys are `KeyBinding`s in the browser's `FocusScope` (gui_contracts.md §3.1 rule 3); the menu titles and the cheat sheet show them, but they are not menu shortcuts. While a text field has focus (`TextInputInterface.text-input-focused`) the shell removes the text-editing shortcuts (⌘C, ⌘V, ⌘X, ⌘A, ⌘Z, ⇧⌘Z, ⌘ and ⇧⌘ with the arrows) from the menu models, so the field gets them, and calls `Workspace::set_text_input_active(true)`, which makes `can()` false for the bare-key commands. 1–9 go through `Workspace::take_action_key`, which honours Settings ▸ Shortcuts "Number keys 1–9 take actions". There is no `NSEvent` monitor and no `DocumentGroup` | Slint handles menu-bar shortcuts before the focused widget, and AppKit's NSMenu key equivalents come first anyway (gui_s1_shell.md §3) |
| U1-5 | Close guard (D25) | `WindowCloseGuard` puts a proxy in front of SwiftUI's window delegate and forwards every other message; after "Don't Save" it closes on the next run-loop turn and the bypass is consumed by the next `windowShouldClose`. Scope: an unsaved Stopped / Finished solve **and a Running / Stopping one** ("Stop and Save…" stops, waits for Stopped, then saves); §3.5 named only the former. Quit counts every open window, minimized ones too (`isVisible || isMiniaturized`), and deminiaturizes a window before asking about it. Build / Reset Solution over an unsaved solve ask "Save Solution… / Cancel / Discard and Rebuild" (§2.2) | performClose is ignored while the sheet is attached, and NSDocument reaches `windowShouldClose` asynchronously (both verified in the app); on S4 a running solve is many minutes of work; a miniaturized window reports `isVisible == false` |
| U1-6 | Menu audit (§2.12) | `MenuAudit.audit(_:)` is unit-tested on synthetic menus; the live audit is `ISOLVER_MENU_AUDIT=<json> iSolver` (`apps/mac/scripts/menu_audit.sh`, launched through `open` so the app activates), exit 2 on a repeated key equivalent. It audits three states: `launch`, `spotWindow` (a new untitled Spot document, key) and `browserTab` (after ⌘2). Items AppKit inserts only while a menu is open (Enter Full Screen ⌃⌘F, Show All Tabs `⇧⌘\`, Show Next / Previous Tab) are added to the window states from `MenuAudit.appKitInserted`. When focus-stealing prevention keeps the app inactive, the window states are still audited and carry a `note` (the key equivalents are the same, only enabled states differ) | the built menu bar exists only in a running app; a walk of the menu bar does not see AppKit's lazily inserted items |
| U1-8 | Settings → open windows (§2.13, §3.5) | Open windows read `PreferencesStore.shared.current`, an `@Observable` that re-reads UserDefaults on `UserDefaults.didChangeNotification` (Settings writes through `@AppStorage`) and publishes only when the presentation values differ. Palette overrides (C6 §1) are the preference `appearance.paletteOverrides`, a JSON object {key or exact size → "#RRGGBB"} decoded into `ActionPalette.overrides`; their editor is left to U4b / U8 | §3.5's "@AppStorage-backed @Observable" without per-key property wrappers; one place decodes the presentation settings |
| U1-7 | Tabs scaffold | Tab 1 is a read-only spot summary plus the calculation column (Build / Go / Stop, stats, sparkline, log); Tab 2 assembles PokerUI components in three autosaving splits with a minimal `Workspace` history. U3 / U4a / U4b replace the contents; `Workspace.can` / `perform` already route every v0.1 command | U1 provides the frame, not the editors |
| U2-1 | C6 contrast (gui_presentation.md §1) | Each swatch is ≥ 3:1 against **at least one** theme background, and its label colour (black or white, `RGB.legibleText`) reaches 4.5:1 on it | a light-to-dark ramp cannot be 3:1 against both white and #1E1E1E (the light shades fail on white, the dark ones on dark); the test checks the corrected rule |
| U2-2 | Relative shading | With one bet at a node, relative shading uses the ramp's middle shade (`ramp[2]`); with several, shades spread over the ramp in size order | "darkest = largest" would make every lone bet the darkest shade |
| U2-3 | Grid text | Cell labels are cached Core Text lines (`TextLineCache`) drawn inside `GraphicsContext.withCGContext`, not `Text` resolved per frame | `GraphicsContext.resolve(Text)` per cell missed the 5 ms GridBench gate (7.4 ms); with the cache a full redraw is 1.2–2.8 ms (release) |
| U2-4 | Range-height fill | When no initial weights are given, the fill height is the class's reach-weighted combos over its live combos (board-blocked combos excluded) | the browser does not always have the root ranges at hand; with them (`GridOptions.initialWeights`) the height is relative to the starting range as specified |
| U2-6 | C6 EV heat map (gui_presentation.md §3) | The EV scale is diverging around the **seat's range EV at the node** (`HandMath.summary(...).ev`, the value the node panel shows), symmetric, so above-average classes are green and below-average purple. Compare EV (v0.2) keeps centre 0 | under C5 every class EV is a pot share ≥ 0 (fold = 0), so a scale centred at 0 put every class in the upper third (positions 0.64–1.0 on the fixtures) and never used the purple half; Pio's 0 → pot scale stays the *Pio heat* preset's look |
| U2-7 | Cell action numbers (C6 §5) | Per-action numbers in wide cells go through `NumberFormat.fraction` ("B18 0.39 X 0.61", "0,39" in de_DE), as C6 §5 shows | the first version printed ".39" with `String(format:)`, outside the one locale-aware formatter |
| U2-5 | Snapshot tests | ImageRenderer cannot draw ScrollView or AppKit-backed controls, so `LineView` exposes an internal `strip` view for snapshots and `ComboDetail` has no internal ScrollView (the host scrolls it) | snapshot coverage of the components |
