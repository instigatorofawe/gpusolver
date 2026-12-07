# S3b: the v0.1 measurements on macOS (I1)

Branch `s3/b`, from `main` at 60396b2. This package measures the I1 acceptance numbers of gui.md §3.6 and
the Performance row of §3.10 on the Mac: end to end on S3 and S4 with the real engine, the G-QoS gate per
performance profile, navigation latency while solving and while stopped, the burst of ten ⌘↓, GridBench and
the solver's throughput under the gate. The Linux / CUDA half waits for the Linux box (last section).
Solver code was not touched: everything added is GUI-side instrumentation and scenarios.

**Verdict.** End to end passes on every spot and backend: the GUI reaches each target in the same
iterations and within 5% of `bench/solve`'s time, with root EVs equal to 1e-4 chips. GridBench, paused
navigation, running navigation on S3 and the throughput gate of the harness pass. **Three criteria fail
on S4:** the frame interval while solving (p95 37–45 ms against ≤ 20), the ⌘↓ burst (2 of 6 bursts over
0.4 s in one run), and running navigation on `cpu` (p95 0.44 s in one of two runs). The solver also loses
8–25% of its throughput to the gate's continuous redraw. Causes and fixes are in "Failures".

## Machine and method

* **Machine.** Apple M4 Pro, 12 cores (8 P + 4 E), 48 GB, macOS 26 (Darwin 25.6), AC power for every run,
  Low Power Mode off. Release build, preset `macos` with `-G Ninja -DGPUSOLVER_BUILD_GUI=ON`, native CPU
  flags. Windows on the main display, an external 3440 × 1440 panel at scale 1 that refreshes at about
  100 Hz. Frames come every 10 ms, so the ≤ 20 ms limit allows one missed refresh; the S0 prototype was
  judged at 60 Hz. The console was unlocked (`IOConsoleLocked` false), so every frame number is on screen.
* **Quiet machine.** Every run went through a wrapper (`run.sh` in the scratchpad). It samples the other
  processes with `top` over 1 s and waits, 60 s at a time, while their summed CPU exceeds 150%. It then
  logs the load average, the power source and the top processes. The 1-minute load average was 2–30
  during the runs. That is mostly this package's own back-to-back 12-thread solves: a hybrid solve keeps
  about 15–20 threads runnable. Nothing heavy from anyone else ran: the others' CPU at each start was
  19–167%, mostly WindowServer, kernel_task, coreaudiod, Safari / WebKit and short bursts of duetexpertd
  and contactsd. Two runs started at 157% / 167% and are flagged below. The per-run log is
  `state.log` in the scratchpad.
* **Run counts.** The orchestrator asked mid-run for one run per configuration. The bench/solve baselines
  (2 each) and the GUI end-to-end runs (2 of S3, 2 of S4 hybrid) had run before that. Afterwards every
  configuration ran once, and a run was repeated only when it failed its number or looked disturbed: S4
  hybrid Default, S3 cpu Default and S4 cpu Default. The G-QoS harness ran 1 round instead of §3.6's ≥ 3.
* **Leftovers.** Every GUI run quit on its own; no iSolver process was left (`pgrep` after each batch).
  Every run used scratch config and library folders under the scratchpad, and `~/Documents/iSolver`
  was not created.

### What was added (commit d714273)

| Item | What it does |
|---|---|
| `iSolver --e2e DIR --e2e-spot FILE [--e2e-targets 1,0.5,0.3]` | The S2 end-to-end scenario on a given spot (gs.spotdoc/1 or gs.spot/1) instead of the small flop. It shows Tab 1's estimate, then Build, then Go to the first target. When the solve finishes it types the next target into Tab 1's accuracy field and presses Go again, which continues the same solve. Then it browses: root strategy and values, number keys to X/X, the card picker. It picks an isomorphic turn card and compares it with its representative; a rainbow flop has none, so it picks a plain 7. It checks the EV and Equity views, the combo detail and the NODE values, saves Standard through the sheet, reopens in browse mode and compares the root EV. `e2e_result.json` gains per target the iterations, exploitability, engine time and wall time (Go clicks to Finished), plus the build, save and reopen times. There is no solve time limit; auto-quit defaults to 3600 s |
| `iSolver --perf DIR [--perf-spot FILE] [--perf-window S]` (`apps/isolver/gate_perf.cpp`) | The responsiveness scenario: Build, then Go with no accuracy stop, then the Browser tab. Over the window: the S0 frame probe (the animated strip, so every frame is drawn); one navigation per second cycling through number key 1, Backspace, a turn node through the history path, ⌘↓ and ⌥⌘↑; and a pointer move over the grid every 16 ms. Each navigation is timed from the key press to the answer applied on the window, and to the first frame drawn after it ("end to end"). It also records throughput (iterations per wall second and the engine's ms/iteration). Then 6 bursts of 10 × ⌘↓ / ⌘↑, 30 ms apart, from a turn node; settle = last press to the first frame showing the final node. Then Stop, and 36 paused navigations and 6 paused bursts. Results go to `perf_result.json`, with every sample. No value refresh is ever requested |
| `iSolver --profile balanced\|max\|background` | Overrides the document's performance profile (EngineOptions.perf) for every Build. Balanced is gui.md's Default |
| `isolver-components --gridbench S [--scale F] [--max-ms MS]` | GridBench: a window holding only the strategy grid (560 × 560 logical px, 1120 × 1120 physical at the default scale 2 via `SLINT_SCALE_FACTOR`). It alternates four worst-case nodes (8 actions, all 169 classes in range, 834 bands) every 16 ms, in place, as a navigation does. Measured: the update (`StrategyGridFeed::apply`), render CPU (FemtoVG Before → AfterRendering) and every 4th tick an offscreen full redraw through `take_snapshot()`, which waits for the GPU and reads the image back. Exit 1 when update p95 + render CPU p95 exceeds `--max-ms`, the basis of the verdict in §2 (the offscreen p95 is information) |
| Hooks | `FrameProbe::on_after_render` (every frame) and `Document::on_snapshot_applied` (every applied browser snapshot), for the latency probe. `frame_probe.hpp` includes `<slint.h>` instead of the generated `app.h`, so isolver-components can use it. No behaviour change |

Tests: nothing new in ctest. The scenarios and GridBench need a display and real timing, so they are
self-checks, like `--e2e` and `--gate`. They exit 1 when a step fails or a navigation never arrives.
`ctest -R "gpusolver_app|isolver"` passes 15/15 on the branch, the build has no new warnings, and the
default `--e2e` still passes (0 failures, 439 iterations, root EV 30.6865 as in S2).

## 1. End to end: S3 and S4 in the GUI against bench/solve

GUI: `iSolver --e2e DIR --e2e-spot schemas/examples/<spot>.ispot --backend B`, profile Default (the
documents' `balanced`). bench: `bench/solve` with the same tree (flags as tools/poc), `--targets 1,0.5,0.3`,
QoS user-interactive (its default). The bench column is the median of 2 runs. "engine" is the GUI's
`elapsed_s` when the job reports Finished: batches plus exploitability checks, the same quantity as
bench's `w_<target>`. "wall" is cumulative from each Go click to Finished, as seen by the scenario's 150 ms
tick.

| Spot | Backend | Run | GUI iterations 1 / 0.5 / 0.3% | GUI engine s | GUI wall s | bench iterations | bench w s | GUI / bench at 0.3%, engine / wall | ms/it GUI / bench | root EV OOP: GUI / reopened / bench | save / reopen s |
|---|---|---|---|---|---|---|---|---|---|---|---|
| S3 QsJh2h | hybrid | 1 | 82 / 149 / 195 | 3.24 / 5.99 / 8.00 | 3.46 / 6.32 / 8.42 | 81 / 148 / 195 | 3.20 / 6.06 / 8.06 | 0.993 / 1.046 | 38.0 / 35.5 | 22.4159 / 22.4159 / 22.4159 | 2.0 / 1.1 |
| S3 QsJh2h | hybrid | 2 | 82 / 149 / 195 | 3.30 / 6.07 / 8.12 | 3.46 / 6.32 / 8.58 | | | 1.007 / 1.065 | 38.6 / 35.5 | 22.4159 / 22.4159 / 22.4159 | 2.0 / 1.1 |
| S3 QsJh2h | cpu | 1 | 83 / 129 / 195 | 3.90 / 6.26 / 9.49 | 4.06 / 6.62 / 9.92 | 82 / 129 / 195 | 3.91 / 6.24 / 9.44 | 1.005 / 1.051 | 45.5 / 43.9 | 22.4191 / 22.4191 / 22.4191 | 2.0 / 1.1 |
| S3 QsJh2h | cpu | 2 | 82 / 129 / 195 | 3.86 / 6.21 / 9.53 | 4.06 / 6.63 / 10.23 | | | 1.009 / 1.084 | 47.0 / 43.9 | 22.4191 / 22.4191 / 22.4191 | 2.0 / 1.1 |
| S3 QsJh2d | hybrid | 1 | 78 / 118 / 174 | 5.04 / 7.80 / 11.40 | 5.27 / 8.28 / 12.04 | 80 / 115 / 174 | 5.13 / 7.69 / 11.59 | 0.984 / 1.039 | 60.0 / 57.8 | 21.3749 / 21.3749 / 21.3749 | 3.0 / 1.5 |
| S3 QsJh2d | hybrid | 2 | 78 / 116 / 176 | 5.06 / 7.62 / 11.59 | 5.26 / 8.13 / 12.35 | | | 1.000 / 1.066 | 60.0 / 57.8 | 21.3749 / 21.3749 / 21.3749 | 2.9 / 1.5 |
| S3 QsJh2d | cpu | 1 | 77 / 114 / 170 | 5.94 / 8.97 / 13.49 | 6.17 / 9.33 / 14.14 | 77 / 114 / 170 | 6.08 / 9.15 / 13.60 | 0.992 / 1.040 | 73.3 / 69.5 | 21.3755 / 21.3755 / 21.3755 | 2.8 / 1.5 |
| S3 QsJh2d | cpu | 2 | 77 / 114 / 176 | 5.96 / 9.14 / 14.26 | 6.17 / 9.63 / 14.90 | | | 1.049 / 1.095 | 73.8 / 69.5 | 21.3755 / 21.3755 / 21.3755 | 2.9 / 1.5 |
| S4 QsJh2h | hybrid | 1 | 165 / 294 / 316 | 45.27 / 83.02 / 89.26 | 45.79 / 84.09 / 90.88 | 165 / 294 / 315 | 44.42 / 82.61 / 89.99 | 0.992 / 1.010 | 253.3 / 246.5 | 22.2206 / 22.2206 / 22.2206 | 12.5 / 5.4 |
| S4 QsJh2h | hybrid | 2 | 165 / 294 / 318 | 45.60 / 83.89 / 90.87 | 46.10 / 85.01 / 92.54 | | | 1.010 / 1.028 | 270.2 / 246.5 | 22.2206 / 22.2206 / 22.2206 | 12.5 / 5.1 |
| S4 QsJh2h | cpu | 1 | 177 / 281 / 328 | 60.33 / 97.18 / 114.75 | 60.81 / 98.15 / 116.21 | 177 / 281 / 328 | 60.84 / 98.63 / 115.96 | 0.990 / 1.002 | 325.6 / 314.6 | 22.2210 / 22.2210 / 22.2210 | 12.2 / 4.8 |

* **Every check of the scenario passes** in all 11 runs (0 failures). The checks: estimate, Build, the
  three Gos, root strategy and values, number keys, the card picker, the isomorphic turn (QsJh2h: 7d
  solved as 7c, frequencies and EVs equal), the EV and Equity views, the combo detail, the NODE values,
  Save Standard and reopen.
* **The same solve.** The GUI stops at the same iteration as bench/solve, or 1–6 iterations later at a
  target. Its check schedule is bench's predict rule with a time budget. Root EVs agree with bench/solve
  to ≤ 1e-4 chips (S4 hybrid: 22.2206 / 22.220551; S3 QsJh2d cpu: 21.3755 / 21.375491), and the reopened
  `.isol` gives the same EV as the live solve (diff ≤ 1e-6).
* **The GUI's overhead.** Engine time to each target: 0.98–1.05× bench, median 1.00. Wall time from the
  Go clicks: 1.00–1.10×, median 1.04. The wall time adds the scenario's 150 ms tick per Go, three Gos per
  run, and the GUI's 10 Hz grid refresh. Per iteration the GUI is 2–10% slower: 38.0 against 35.5 ms on
  S3 hybrid, 253–270 against 246.5 on S4 hybrid, 325.6 against 314.6 on S4 cpu. Causes: the Default
  profile (user-initiated workers) against bench's user-interactive, and the live grid. Build takes
  0.24 s (the arena is allocated at Build; bench's `build_s` is 0.05–0.09 s).
* **Files.** Standard `.isol`: S3 QsJh2h 112–119 MB (2.0 s), S3 QsJh2d 184 MB (2.9 s), S4 831–849 MB
  (12.2–12.5 s to save, 4.8–5.4 s to reopen to the root).
* Estimates: S3 QsJh2h 1.80 GB, S3 QsJh2d 2.95 GB, S4 12.60 GB, against bench `mem_bytes` 1.80 / 2.95 /
  12.60 GB (1715.0 / 2817.9 / 12014.0 MiB): the same.

## 2. GridBench (Canvas full redraw ≤ 5 ms at 2×)

`isolver-components --gridbench 10`: 10 s per run, about 760 frames each.

| Run | Scale | Physical px | Update p50 / p95 | Render CPU p50 / p95 / max | Update + render, p95 | Offscreen full redraw p50 / p95 (render + GPU + readback) |
|---|---|---|---|---|---|---|
| 1 | 2 | 1120² | 0.93 / 1.04 | 3.02 / 3.30 / 3.88 | **4.34** | 6.20 / 6.58 |
| 2 | 2 | 1120² | 0.94 / 1.05 | 3.05 / 3.36 / 3.77 | **4.41** | 6.19 / 6.62 |
| 3 | 2 | 1120² | 0.95 / 1.04 | 3.05 / 3.35 / 3.61 | **4.39** | 6.28 / 6.68 |
| 4 | 1 | 560² | 0.98 / 1.10 | 3.28 / 3.61 / 4.03 | 4.71 | 4.42 / 4.81 |

**PASS on the CPU basis.** A full redraw on the UI thread, the in-place update of 169 cells and 834 bands
plus FemtoVG's scene traversal and GL submission, is 4.3–4.4 ms at p95 at 2×. This is the cost the
Swift-era "Canvas full redraw" criterion measured. The margin is small (0.6 ms), and the worst-case node
(8 actions, every class) is heavier than any spot here (S4's root: 3 actions). The offscreen number also
waits for the GPU and reads back 5 MB. It is 6.6 ms at 2× and 4.8 at 1×; the difference is mostly the
readback, and it is reported for information. The CPU cost does not grow with the scale, but the GPU fill
does.

## 3. G-QoS: frames, navigation, bursts and throughput while solving (GUI)

`iSolver --perf DIR --perf-spot <spot> --backend B --profile P --perf-window W`: W = 60 s on S4, 30 s on
S3. Each row is one run. "Frames" is the frame interval over the window (the window redraws every frame),
with the renderer's CPU time. "Nav" is end to end, key to the first frame after the answer: one
navigation per second, 60 samples on S4 and 30 on S3. "Paused" is 36 navigations after Stop. "Burst" is
6 bursts of 10 presses while solving. "Others" is the other processes' CPU at the start.

| Spot | Backend | Profile | Others | Frames/s | Frame interval p50 / p95 / max ms | Render CPU p95 | Nav running p50 / p95 / max ms | Paused p50 / p95 ms | Burst settle (running) ms, 6 bursts | it/s (wall) | engine ms/it |
|---|---|---|---|---|---|---|---|---|---|---|---|
| S3 QsJh2h | hybrid | Default | 44% | 84 | 10.4 / **20.0** / 39.8 | 9.0 | 98 / **183** / 190 | 20.3 / **22.9** | 83 12 31 84 138 116 | 19.33 | 47.4 |
| S3 QsJh2h | hybrid | Max | 45% | 56 | 17.4 / 30.1 / 75.1 | 15.0 | 111 / 165 / 190 | 20.9 / 25.4 | 74 34 179 161 140 147 | 22.78 | 40.8 |
| S3 QsJh2h | hybrid | Background | 83% | 93 | 10.1 / 16.7 / 24.3 | 6.9 | 91 / 171 / 196 | 18.6 / 21.9 | 95 134 33 100 27 87 | 11.82 | 74.5 |
| S3 QsJh2h | cpu | Default (1, disturbed?) | 167% | 86 | 10.1 / 20.7 / 45.9 | 7.9 | 70 / 159 / 173 | 15.3 / 21.1 | 16 26 95 96 16 29 | 18.83 | 49.6 |
| S3 QsJh2h | cpu | Default (repeat) | 36% | 91 | 10.0 / **19.7** / 29.9 | 6.7 | 96 / **151** / 169 | 19.2 / **30.5** | 76 117 147 136 131 91 | 20.29 | 47.0 |
| S4 QsJh2h | hybrid | Default (1) | 157% | 58 | 13.7 / **41.2** / 125.2 | 7.2 | 148 / **279** / 449 | 20.5 / **25.3** | 451 212 213 220 255 **514** | 3.43 | 267.8 |
| S4 QsJh2h | hybrid | Default (repeat) | 111% | 58 | 13.8 / **37.5** / 116.8 | 8.4 | 166 / **300** / 467 | 24.4 / **33.3** | 209 205 196 179 148 144 | 3.35 | 273.4 |
| S4 QsJh2h | hybrid | Default, `sample` attached (40 s) | 140% | 57 | 14.2 / 39.7 / 107.2 | 8.3 | 149 / 275 / 398 | 21.3 / 24.4 | 177 223 227 176 170 173 | 3.47 | 265.1 |
| S4 QsJh2h | hybrid | Default, **11 threads** (diagnostic) | 104% | 68 | 13.4 / 25.4 / 50.3 | 7.1 | 204 / 341 / 493 | 27.2 / 32.5 | 218 181 419 209 207 182 | 3.53 | 261.2 |
| S4 QsJh2h | hybrid | Max | 47% | 35 | 18.7 / 82.5 / 240.0 | 16.1 | 216 / 425 / 522 | 21.2 / 26.7 | 264 142 230 235 174 171 | 3.15 | 289.0 |
| S4 QsJh2h | hybrid | Background | 84% | 92 | 10.1 / 17.2 / 67.0 | 6.5 | 948 / 1909 / 2168 | 17.1 / 20.0 | 518 597 559 547 544 1695 | 0.93 | 945.2 |
| S4 QsJh2h | cpu | Default (1) | 55% | 65 | 10.1 / **45.2** / 155.4 | 7.1 | 231 / **442** / 569 | 18.8 / **21.4** | 66 73 261 26 26 26 | 2.77 | 341.2 |
| S4 QsJh2h | cpu | Default (repeat) | 60% | 78 | 10.1 / **27.2** / 145.9 | 6.4 | 200 / **349** / 584 | 17.2 / **21.2** | 36 36 35 56 36 36 | 2.83 | 331.1 |

Paused bursts settle in 5–16 ms in every run. Answered navigations take 7–9 ms at p95 while stopped; the
rest of the ≤ 33 ms end to end is the wait for the next display refresh and the render.

### G-QoS harness (`tools/gqos`, throughput by configuration)

`gqos --spot <spot> --backend B --rounds 1 --window W --warmup 2 --background`: one JobCore without a
window, with no exploitability checks in the window, a simulated 60 Hz user-interactive UI thread and one
query per second. W = 60 s for S4 hybrid, 30 s for S4 cpu, 20 s for S3. One round each, so the
"median [min, max]" is a single value.

| Spot | Backend | Default it/s | Max it/s | Default / Max (gate ≥ 0.97) | (N−1) UI / UX (QoS cost) | (N−1) / N, UX (thread cost, info) | Background it/s | Simulated UI lateness p95 idle / Default / Max ms | Query p95 Default ms |
|---|---|---|---|---|---|---|---|---|---|
| S4 QsJh2h | hybrid | 3.964 | 3.831 | **1.035** | 0.982 | 0.937 | 1.128 | 3.7 / 7.6 / 7.4 | 241 |
| S3 QsJh2h | hybrid | 27.217 | 26.688 | **1.020** | 0.999 | 0.947 | 7.339 | 3.7 / 8.8 / 8.7 | 95 |
| S4 QsJh2h | cpu | 3.272 | 3.143 | **1.041** | 1.008 | 0.969 | 0.770 | 3.7 / 8.2 / 8.1 | 289 |
| S3 QsJh2h | cpu | 22.260 | 22.131 | **1.006** | 0.960 | 0.947 | 5.456 | 3.8 / 9.4 / 9.7 | 114 |

### Throughput under the gate against bench/solve alone (Default)

The GUI's wall rate includes an exploitability check every 10 iterations. With no target in sight, the
check schedule falls back to every 10 iterations. So the comparison is bench's pure ms/iteration plus a
tenth of its best-response time per iteration.

| Spot | Backend | bench ms/it + BR/10 → it/s | GUI under the gate, it/s | Ratio | GUI engine ms/it against bench ms/it | Ratio | e2e (no gate) ms/it ratio |
|---|---|---|---|---|---|---|---|
| S3 QsJh2h | hybrid | 35.5 + 2.9 → 26.0 | 19.33 | **0.74** | 47.4 / 35.5 | 0.75 | 0.93 |
| S3 QsJh2h | cpu | 43.9 + 2.8 → 21.4 | 18.83 / 20.29 | 0.88 / 0.95 | 49.6 / 47.0 against 43.9 | 0.89 / 0.93 | 0.96 |
| S4 QsJh2h | hybrid | 246.5 + 22.4 → 3.72 | 3.43 / 3.35 | 0.92 / 0.90 | 267.8 / 273.4 against 246.5 | 0.92 / 0.90 | 0.97 |
| S4 QsJh2h | cpu | 314.6 + 21.6 → 2.97 | 2.77 / 2.83 | 0.93 / 0.95 | 341.2 / 331.1 against 314.6 | 0.92 / 0.95 | 0.97 |

The harness has no window and puts Default at 1.006–1.041 × Max. In the GUI the solver loses 5–26%,
almost all of it to the gate's own load: the window redraws at 85–100 Hz, with 5–9 ms of render CPU per
frame on the UI thread plus the GPU. In the e2e runs, which redraw only when something changes (the 10 Hz
grid refresh), the loss is 3–7%. Hybrid S3 loses the most (25%). Its cpu twin loses 7–12% with the same
redraws, so most of the difference is GPU contention between FemtoVG's frames and the Metal river kernels.

## Pass / fail

| Criterion (gui.md §3.6, §3.10, §6.2 I1) | Limit | Measured (Default profile unless noted) | Verdict |
|---|---|---|---|
| I1 smoke: build S3, solve to 1% (and 0.5, 0.3), browse a turn node through an isomorphic card, save Standard, reopen, root EV equal to bench/solve | functional; EV equal | 11 / 11 runs pass every check; root EVs equal to bench/solve within 1e-4 chips; reopened equal to the live solve within 1e-6 | **PASS** |
| GUI overhead to target (information) | – | engine time 0.98–1.05 × bench, wall 1.00–1.10 × | – |
| GridBench full redraw at 2× | ≤ 5 ms | update + render CPU p95 4.34–4.41 ms (offscreen with GPU and readback 6.6 ms) | **PASS** (CPU basis) |
| Paused navigation end to end | ≤ 50 ms | p95 21–33 ms in every run (answer applied p95 7–9 ms) | **PASS** |
| Running navigation S3 | ≤ 0.2 s p95 | hybrid 183 ms, cpu 159 / 151 ms | **PASS** |
| Running navigation S4 | ≤ 0.4 s p95 | hybrid 279 / 300 ms; cpu 442 / 349 ms | hybrid **PASS**; cpu **FAIL** in 1 of 2 runs (engine fix in E7c; re-measure after E7c merges) |
| 10 × ⌘↓ burst on S4 settles after the last press | ≤ 0.4 s | hybrid: run 1 two of 6 bursts at 451 and 514 ms, repeat max 209; cpu max 261 / 56; paused ≤ 16 ms | **FAIL** (intermittent, hybrid; engine fix in E7c, re-measure after E7c merges) |
| G-QoS frames: UI frame interval p95 while solving | ≤ 20 ms (S3-sized arenas) | S3 hybrid 20.0 (S3c: 17.6); S3 cpu 20.7 (disturbed start) / 19.7; **S4 hybrid 41.2 / 37.5; S4 cpu 45.2 / 27.2** | S3 **PASS**; S4 **ACCEPTED EXCEPTION** (user decision 2026-12-07: Default keeps all cores; ~40 ms p95 accepted on large arenas such as S4) |
| G-QoS throughput: Default ≥ 97% of all cores at user-interactive (Max) | ≥ 0.97 | harness 1.006–1.041 on S3 / S4, hybrid and cpu | **PASS** (1 round, not ≥ 3) |
| Solver throughput under the gate against bench/solve alone | ≥ 0.97 with no input (§3.6: "the cost to the solve is the UI's own few milliseconds") | S3b: 0.74–0.95 with continuous redraw; 0.93–0.97 in e2e. S3c (idle solving, 250 ms flush, 3.3–5.6 fps): **0.982–1.016** wall it/s, **0.991–1.025** engine ms/it on S3 QsJh2h & QsJh2d (hybrid and cpu). S3c fix round (10 Hz, 9.2 fps): **1.019** wall, **1.016** engine on S3 QsJh2h hybrid | S3b: **FAIL** (hybrid S3: 0.74); **S3c: PASS** (see "S3c fixes") |
| Other profiles (information; the limits are for Default) | – | Max: frames p95 30 / 82 ms, S4 nav 425 ms. Background: frames p95 16.7 / 17.2 ms (passes), S4 nav 1.9 s, solver at 24–43% of Default | – |

## Failures, causes and recommended fixes

**1. S4 frames while solving: p95 37–45 ms, max 107–155 ms; S3 ≤ 20.7.**

* **The UI thread is idle.** `sample` over 20 s of the S4 hybrid Default window: the main thread sits in
  its run loop (`__CFRunLoopServiceMachPort`, mach_msg) in 6308 of 7704 samples (82%). The present path
  (`-[NSOpenGLContext flushBuffer]` / `NSCGLSurface synchronize`) takes about 3%. Slint, layout and text
  take the rest. Render CPU is 7–8 ms at p95, and the grid update 1.2–1.5 ms at 10 Hz. So the missed
  frames are not UI work.
* **They are late wake-ups or late composition while the whole machine solves a 12.6 GB arena.**
  * The harness's simulated UI (a user-interactive thread on mach_wait_until) sees only p95 7.6 ms of
    lateness on the same S4 solve.
  * Background (utility workers) keeps the window at 17.2 ms.
  * Giving up one core (11 threads, Default) moves S4 hybrid from p95 37–41 / max 117–125 ms to 25.4 /
    50 ms, and its throughput did not drop (3.53 it/s against 3.35–3.43; one run each).
  * S3, whose arena is 1.8 GB, holds 20 ms with the same threads.
  * Likely contributors: memory bandwidth (every S4 iteration sweeps its 12.6 GB arena), WindowServer composition under
    that load, and FemtoVG's OpenGL-on-Metal present.
* **Recommended:**
  * (a) Instruments System Trace on one S4 window: main-thread runnable-to-running latency, WindowServer,
    and the vsync callback. Metal System Trace for the river batches, which §3.6 asks for and which was not
    run here.
  * (b) A user decision. Decision 2 (all cores) does not hold on S4. Options: Default = N−1 pool threads
    when the arena exceeds a threshold (measure 10 and 11 threads with ≥ 3 runs; thread cost here was
    0.94–0.97), or accept about 40 ms p95 while solving S4.
  * (c) Lower the app's own redraw rate while solving. The probe's strip forces every frame; the app
    should draw only on change, and the 10 Hz grid refresh is the only regular change.
  * (d) Longer term, a Metal / `CAMetalLayer` renderer (Slint's Skia-Metal) instead of NSOpenGLContext.

**2. S4 burst (451 / 514 ms) and S4 cpu running navigation (p95 442 ms).**

* **Cause.** The JobCore worker answers queries between batches. Within a batch, `run_batch()` iterates
  and then, every 10 iterations, runs the exploitability check (a best response, about 220 ms on S4)
  before it returns.
* **Worst case.** A query that arrives early in such a batch waits for the rest of the iteration (S4:
  250–340 ms, k = 1) plus the best response. That is up to about 0.5–0.56 s, which matches the maxima:
  hybrid 449–514 ms, cpu 569–584 ms. §3.6's bound counts only the batch.
* **Fix (engine, src/session/job_core.cpp).** Drain pending queries between `iterate()` and `measure()`,
  or make the check its own step of the worker loop with a query drain before it. This does not change
  results: queries are read-only and the iteration sequence is unchanged. The bound then becomes one
  iteration plus the query: S4 hybrid about 0.3 s, S4 cpu about 0.35 s, both under 0.4 s.
* **Alternatively,** skip a scheduled check while a navigation is pending.
* **Follow-up check.** Measure the per-batch timing on S4 cpu afterwards. One iteration is 315–340 ms, so
  the 0.4 s limit has little margin without the check.

**3. Throughput under the gate (0.74–0.95).**

* **Mostly the gate's continuous redraw (2.).** The e2e runs lose 3–7%, close to §3.6's "few
  milliseconds" (the Default QoS also accounts for part of it).
* **Recommended:** fix 1(c); re-measure the hybrid S3 case once the app stops redrawing at the display rate.
* **Shared GPU.** On hybrid, FemtoVG's frames and the river kernels share the GPU. If the loss remains
  after 1(c), cap the window's redraw rate while a hybrid solve runs (e.g. 30 Hz for animations), or
  pause the Metal submitter around frames.

**Not measured here:**

* Metal System Trace during river batches (§3.6 "GPU").
* §3.6's ≥ 3 runs per configuration: cut to one by the orchestrator.
* On-screen frames on a 60 Hz or ProMotion panel. Only the 100 Hz external display was used.
* A loaded `.isol` navigated in browse mode for latency. The paused numbers are a stopped live solve; the
  e2e reopen shows the root after 1.1–5.4 s of loading.

## S3c fixes (redraw on change and decisions, 2026-12-07)

Branch `s3/c` (on top of `s3/b`, merged with `main`). A review of S3b + S3c found two regressions and some
minor issues; the fix round's changes are folded into "What changed" below and listed in "Fix round".

### Root causes of idle redraws (before S3c)

Measuring the unmodified S3b build while solving S3 QsJh2h (`hybrid`, Default profile) with **zero user input**
and **no** `frame-probe` strip (`--perf-idle`, 10 s window) revealed **41.0 frames/s** on the Browser tab and
**38.1 frames/s** on the Tree tab, both with **p50 frame interval 10.10–10.12 ms** (100 Hz bursts) and
**82 grid updates in 10 s** even on the hidden Browser tab:

1. **Fluent `ScrollView` thumb animation in `LogPane`.** Slint's Fluent `ScrollBar` thumb declares
   `animate width, height { duration: 150ms; easing: ease-out; }`. Every exploitability-check log line
   (~2.5 lines/s on S3 hybrid) increased `LogPane`'s `content-height`, triggering 15 frames at 100 Hz per
   log line (~37.5 fps) across both `LogPane` instances (`DocumentWindow` and `BrowserViews`'s `Dock`), plus
   `LogPane`'s 30 ms scroll timer added another redraw 30 ms later.
2. **Hidden Browser tab live queries and model churn.** `Workspace::tick()` called `browser_->refresh()` on
   every completed iteration (~8.2 Hz) even while `Tab::kTree` was active, sending unnecessary `navigate()`
   queries to the engine worker, running `build_grid()`, and dirtying hidden Slint models.
3. **Uncoalesced 10 Hz updates and redundant replacements.** `Document::tick()` updated `readout_text` and
   replaced `stats_rows` with a brand-new `VectorModel` (`set_stats_rows(info_rows(...))`), recomputed both
   sparklines every tick even when `job.trace()` was unchanged, and ran `refresh_menus()` on progress-only
   ticks; meanwhile async `QueryWorker` snapshots triggered a second redraw between ticks. `LineFeed::apply()`
   and `ComboDetailFeed::apply()` also replaced models unconditionally (even when unchanged / empty), and
   `TreeTabController::push_job()` wrote unchanged properties every 100 ms (harmless: Slint skips equal
   values; the cache added for it caused M1 and is gone, see "Fix round").
4. **Animated progress bar on passive refreshes.** `BrowserNav.busy` (`animation-tick()` at 100 Hz) activated
   whenever a passive live-refresh query waited > 150 ms (and even when `BrowserTab` was hidden).

### What changed

* **`apps/isolver/ui/log_pane.slint`:** replaced Fluent `ScrollView` with a `Flickable` and a static
  non-animated vertical scrollbar (retaining wheel scrolling, thumb drag, `ContextMenuArea` and all
  properties), and removed the 30 ms scroll `Timer` (scrolls synchronously on `scroll-tick`, as `Dock`
  already did).
* **`apps/isolver/browser_nav.cpp`:** `BrowserNav.busy` (the animated bar) only on the Browser tab, and never
  for a passive live refresh: it follows gui.md's rule (bar after 150 ms) for every query the user issued
  (navigation, initial load, a view change that needs a query, explicit `nav.refresh`, switching to Browser).
* **`apps/isolver/document.{hpp,cpp}`:** persistent `stats_rows_` / `spot_rows_` updated in place via
  `pk::sync`; skip `stats_rows_` and `calc_spark` while on the Browser tab (flush on switching back to Tree);
  cache sparkline inputs; skip `refresh_menus()` on progress-only ticks. Progress text, stats, sparkline,
  log lines and the live grid land together in the 100 ms poll tick (≤ 10 Hz, gui.md D5). A query counts as
  a passive live refresh only when `Workspace::tick()` sent it (`BrowserModel::queries_sent()` changes inside
  `Document::tick()`); only those answers wait for the tick. Answers to user-issued commands, errors, the
  chance picker, the first grid and a stopped solve apply as they land.
* **`apps/isolver/tree_tab.cpp`, `document.cpp`:** both writers of the window's `can-build`
  (`TreeTabController::push_job()` and `Document::refresh_job_view()`) write the same value, the Workspace's
  `tree.build` and the Tab 1 fields' validity; `push_job()` writes every tick again (Slint skips equal
  values).
* **`apps/isolver/component_adapters.{hpp,cpp}`, `browser_views.cpp`:** skip `ComboDetailFeed` `set_vector` /
  `class_row` rebuild when unchanged empty; cache `LineFeed` boxes to skip redundant `boxes->set_vector()`.
* **`src/app/workspace.{hpp,cpp}`** (small outside-ownership edit): skip passive live `browser_->refresh()`
  queries while `tab() == Tab::kTree` once the initial snapshot exists; refresh immediately on
  `set_tab(Tab::kBrowser)`, Stop, or Finish. Otherwise one live query per tick when the iteration moved and
  the previous one was answered, as before S3c.
* **`apps/isolver/ui/document_window.slint`, `ui/browser_tab.slint`:** the frame-probe strip (`--measure`,
  `--perf`) sits over the bottom edge of the window's tab area instead of inside BrowserTab, so it forces
  continuous frames on either tab (spots open on Tab 1, where `--measure` runs).
* **`apps/isolver/gate_perf.{hpp,cpp}`, `main.cpp`:** added `--perf-idle` and `--perf-tab browser|tree` to
  measure idle solving (no `frame-probe` strip, no hover timer, no navigation). Default `--perf` keeps
  requesting continuous frames explicitly via `set_frame_probe(true)` for frame-interval measurement, and
  adds `perf-view-switch`: 10 alternating Equity / Strategy+EV switches while solving, command → applied.

### Before / after on macOS (M4 Pro, Default profile)

Every S3c timing run waited until the Mac's 1-minute load average was `< 4.0` with no heavy competing builds
or tests, logging `uptime` and top processes before each run (`state.log`; where the raw data is: end of this
section). The first round's 250 ms flush is in these rows; the fix round's 10 Hz numbers follow in "Fix round".
Each `bench/solve` baseline used the same `build/s3c` binary (`--targets 1,0.5,0.3`);
GUI idle runs used `--perf --perf-idle --perf-window 20 --profile balanced`. One run per configuration,
repeating `QsJh2h` `hybrid` (whose first `bench` / `idle` pair saw a VirtualMachine spike at 150–261% CPU)
and `QsJh2h` `cpu` (first run wall ratio 0.960, close to 0.97).

| Spot | Backend | Mode / stage | Load 1m at start | Redraws (fps) | Frame interval p50 / p95 ms | bench ms/it + BR/10 → it/s | GUI wall it/s (ratio vs bench) | GUI engine ms/it (ratio vs bench) |
|---|---|---|---|---|---|---|---|---|
| S3 QsJh2h | hybrid | S3b `--perf` (continuous) | – | 84.0 | 10.4 / 20.0 | 35.5 + 2.9 → 26.0 | 19.33 (**0.74**) | 47.4 (**0.75**) |
| S3 QsJh2h | hybrid | S3b baseline idle (Browser, 10 s) | – | 41.0 | 10.1 / 89.6 | 35.5 + 2.9 → 26.0 | 24.57 (0.945) | 37.9 (0.937) |
| S3 QsJh2h | hybrid | S3b baseline idle (Tree, 10 s) | – | 38.1 | 10.1 / 109.8 | 35.5 + 2.9 → 26.0 | 24.26 (0.933) | 38.0 (0.934) |
| S3 QsJh2h | hybrid | **S3c idle (Browser, run 1 / repeat)** | 3.97 / 3.90 | **3.85 / 5.00** | 300.4 / 310.3 · 299.8 / 308.6 | 37.39 + 2.94 → 24.79 | 25.33 / **25.19** (**1.016**) | 36.84 / **36.47** (**1.025**) |
| S3 QsJh2h | hybrid | **S3c idle (Tree, run 1)** | 3.85 | **3.30** | 300.3 / 300.6 | 37.39 + 2.94 → 24.79 | 24.89 (**1.004**) | 37.60 (0.994) |
| S3 QsJh2h | cpu | S3b `--perf` (continuous) | – | 91.0 | 10.0 / 19.7 | 43.9 + 2.8 → 21.4 | 20.29 (0.95) | 47.0 (0.93) |
| S3 QsJh2h | cpu | **S3c idle (Browser, run 1 / repeat)** | 3.89 / 3.99 | **3.75 / 5.60** | 300.3 / 310.3 · 299.9 / 308.3 | 44.36 + 2.85 → 21.19 · 45.67 + 2.93 → 20.57 | 20.34 (0.960) / **20.24** (**0.984**) | 45.56 (0.973) / **45.80** (**0.997**) |
| S3 QsJh2d | hybrid | **S3c idle (Browser)** | 3.94 | **4.60** | 300.2 / 310.5 | 60.01 + 4.69 → 15.46 | **15.19** (**0.982**) | **60.55** (**0.991**) |
| S3 QsJh2d | cpu | **S3c idle (Browser)** | 3.94 | **3.55** | 300.0 / 308.4 | 71.92 + 4.85 → 13.03 | **13.09** (**1.005**) | **72.11** (**0.997**) |

Notes on the S3c measurements:

* **Redraw rate:** idle solving drops from **38–41 fps** (and **84–93 fps** under continuous redraw) to
  **3.30–3.85 fps** on a quiet desktop (p50 frame interval **300.0–300.4 ms**, 66 grid updates in 20 s on
  Browser, 0 on Tree), well below the ≤ 10 Hz progress update rate. Occasional 4.6–5.6 fps totals occurred
  when macOS WindowServer / desktop focus events delivered extra compositing frames while p50 stayed at
  300 ms.
* **Throughput:** all four S3 configurations (`QsJh2h` and `QsJh2d`, `hybrid` and `cpu`, Default profile)
  meet **≥ 0.97** against a `bench/solve` run of the same build (**0.982–1.016** wall it/s, **0.991–1.025**
  engine ms/it). The baseline itself moved with the `main` merge (S3 `QsJh2h` hybrid: 35.5 ms/it in S3b,
  36.7–39.2 ms/it on this build), so S3b and S3c rows are comparable only as ratios, not in it/s.
* **End to end (`--e2e-spot S3_QsJh2h.ispot --backend hybrid`, load 3.89):** 0 failures, 195 iterations to
  0.3% pot in 8.30 s engine / 8.88 s wall, 37.07 ms/it (S3b: 38.0–38.6 ms/it, on the older baseline).
* **Continuous-frame `--perf` still works (`--perf-window 15` on S3 `QsJh2h` hybrid, load 3.94):** 88.0 fps,
  frame interval p95 17.62 ms (S3b 20.0), running navigation p95 132.3 ms (S3b 183), wall throughput
  23.37 it/s (S3b 19.33).
* **What the redraws cost (reworded after the review).** The first round credited S3c with +21% wall
  throughput under continuous frames. That is confounded with the `main` merge, which moved the bench
  baseline. On `d526d95` the review's continuous-frame `--perf` run kept **0.98** of bench (92.6 fps,
  23.57 it/s against 24.0 from `bench/solve`), so S3b's "26% lost to redrawing at display rate" is not
  reproduced on this build: drawing frames costs little on its own. (The fix round's `--perf` runs, which add
  ten Equity / Strategy+EV view switches, kept 0.92 on the fix and 0.95 on `d526d95`, both against the
  quiet bench run below and both with some background load.) S3b's loss more likely came from what S3c removed
  alongside the redraws (each tick replaced models such as `stats_rows` and rebuilt the sparklines and
  menus) or from changes merged from `main`. It was not isolated further.

### Fix round (review of S3b + S3c)

The review found two regressions in S3c, both fixed; each has a regression check that passes on the fix
and fails on the reviewed commit `d526d95` (the new checks built against `d526d95`'s Document, Workspace and
Tab 1 controller).

* **M1, Build Tree enabled under an invalid field.** `TreeTabController::push_job()` cached what it wrote and
  `Document::refresh_job_view()` wrote `can-build` from the Workspace alone; after any Tab 1 command the
  button was enabled under a red field (clicking was still refused). Both now write the same value and the
  cache is gone. Gate `u3-range-invalid` also requires `can-build` false for 5 gate ticks after the refused
  Build: PASS; on `d526d95` FAIL ("now true").
* **M2, a view change while solving waited for the live flush.** Equity or Strategy+EV keeps the node, so
  its answer was taken for a passive live refresh: deferred to the next 250 ms flush, without the busy bar.
  The review's probe measured command → applied p50 549 / p95 676 ms (S3 `QsJh2h` hybrid, load 5.9). Now
  only queries sent by `Workspace::tick()` are passive (above). Gate `u3-running-view-switch` (stub engine,
  the query held past 150 ms): the busy bar shows undimmed and the answer is shown in the notification that
  delivers it: PASS; on `d526d95` FAIL (no bar, answer deferred to a later tick). `--perf`'s
  `perf-view-switch` on S3 `QsJh2h` hybrid (10 switches during continuous frames, navigation and hover):
  command → applied p50 **110.7** / p95 **151.9** ms, end to end p95 160.1 ms; on `d526d95` p50 225.9 /
  p95 235.8 ms (the wait for the flush; under 300 ms in this scenario, the gate check is the one that
  fails). A view switch now costs about what a running navigation does (answer applied p95 118 ms).
* **10 Hz again.** The tick flushes on every 100 ms poll (gui.md D5); the review found that the 250 ms
  flush bought no measurable throughput. `Workspace::tick()`'s 250 ms pacing is gone too: the poll already
  bounds the live feed to one query per tick.
* **Tests.** `gpusolver_app_tests` `app_workspace_live_refresh_pacing_and_tabs`: no live query on Tab 1,
  one on switching to Browser, none while one is in flight, one per tick on Browser, the refresh after Stop.
* **GridBench.** `--max-ms` checks update p95 + render CPU p95, the basis of the verdict in §2.
* **CLI and nits.** `--gate`, `--e2e` and `--perf` are mutually exclusive; warnings for `--e2e-targets`
  without `--e2e-spot` and `--perf-tab` without `--perf-idle`. The frame-probe strip moved to the window's
  tab area: `--measure` on Tab 1 draws continuously again (119.7 fps, frame p95 8.4 ms with the stub engine;
  29.7 fps with p95 100 ms while the strip sat in the hidden BrowserTab). The `&& root.visible` guards on
  the busy bars were no-ops (an element's `visible` is its own) and are gone.

Fix-round checks. macOS (Release, `build/s3c_fix`): no warnings in the changed files; `ctest -R
"gpusolver_app|isolver"` 15/15; `--engine hu_postflop_stub --gate` 0 failures (97 PASS); `--e2e` 0 failures
(439 iterations to 0.100% pot, hybrid). Linux arm64 (Docker `gpusolver-gui:24.04`, container-local build of
the read-only worktree, Xvfb): build without warnings in the app / GUI files, ctest 15/15, `--smoke` PASS, the
stub gate 0 failures (95 PASS); every `xvfb-run` exited on its own under `timeout 600`.

Fix-round measurement, S3 `QsJh2h` hybrid, Default profile (`--perf --perf-idle --perf-tab browser
--perf-window 20 --profile balanced` against `bench/solve --targets 1,0.5,0.3` of the same build):

| Run | Load 1m at start | Redraws (fps) | Frame interval p50 / p95 ms | bench ms/it + BR/10 → it/s | GUI wall it/s (ratio vs bench) | GUI engine ms/it (ratio vs bench) |
|---|---|---|---|---|---|---|
| **Idle (Browser), 10 Hz** | 3.62 (bench) / 3.27 | **9.2** | 100.1 / 200.3 | 36.67 + 2.85 → 25.31 | **25.80** (**1.019**) | **36.1** (**1.016**) |
| First pair, discarded (another session's Docker container started during the bench) | 3.82 / 3.76 | 8.7 | 100.2 / 200.3 | 40.99 + 3.16 → 22.65 | 24.28 (1.072) | 37.4 (1.096) |
| `--perf` (continuous frames, navigations, bursts, view switches), 15 s | 3.79 | 82.0 | 11.1 / 20.8 | 36.67 + 2.85 → 25.31 | 23.17 (0.92) | 40.3 (0.91) |

Idle solving now redraws at about the 10 Hz update rate (9.2 fps, against 3.3–5.6 fps with the 250 ms
flush and 38–41 fps before S3c) and keeps **1.02** of `bench/solve`: **PASS** (≥ 0.97). The `--perf` run
is information (it navigates, hovers and switches views throughout).

### Status of the other S3b S4 findings

* **S4 frame interval (~40 ms p95 while solving):** **user decision (2026-12-07)** — the Default profile
  keeps all cores; S4's frame p95 of ~40 ms while solving is accepted. The ≤ 20 ms frame-interval criterion
  holds for S3-sized arenas; large arenas such as S4 are an accepted exception.
* **S4 ⌘↓ burst and S4 `cpu` running navigation:** being fixed in the engine by package **E7c** (answering
  pending queries before the exploitability check in `src/session/job_core.cpp`; not touched in S3c).
  Re-measure S4 running navigation and bursts after E7c merges.

## What still needs the Linux box (CUDA)

The same runs on the RTX 5070 + Zen 5 box, which was busy with another benchmark and was not used:

* **End to end:** `isolver-gui --e2e DIR --e2e-spot schemas/examples/{S3_QsJh2h,S3_QsJh2d,S4_QsJh2h}.ispot
  --backend {hybrid,cpu}` (CUDA build). Plus `bench/solve` on the same spots with `--targets 1,0.5,0.3`,
  for the GUI / bench ratio and the root EVs. S4's 12.6 GB arena caps the CUDA GPU share at about 0.865
  (PLAN.md).
* **G-QoS:**
  * `--perf` per profile on S3 / S4, hybrid and cpu. It needs a real desktop session with GPU GL for frame
    numbers that mean anything; Xvfb with llvmpipe measures software rasterisation (S0: about 52 fps). Over
    ssh, the XDG portal delay applies (gui_s2_integration.md "Box GUI run").
  * The harness `tools/gqos` is macOS-only (mach timers, QoS classes; `GpusolverAPI.cmake` builds it on
    Apple only). A Linux port is needed: nice-based classes (eng_followups.md §5) and `clock_nanosleep`
    for the simulated UI. Until then, the Default / Max ratio on Linux comes from `--perf --profile
    balanced` against `--profile max`.
* **GridBench** at scale 2 (`SLINT_SCALE_FACTOR=2`) on the box's desktop.
* **Fix 2's re-check:** the S4 navigation and burst bounds with the CUDA iteration time (144.8 ms on
  S4) and CUDA's device-side best responses.

## Edits needed elsewhere (not made here)

* **gui.md:**
  * §3.6 / §3.10 / §6.2 I1: record S3b's numbers and S3c's redraw-on-change / throughput numbers above (I1
    asks for them in gui.md).
  * §3.6 / decision 2: record the **user decision (2026-12-07)** — the Default profile keeps all cores; the
    ≤ 20 ms frame-interval criterion holds for S3-sized arenas, and large arenas such as S4 (~40 ms p95 while
    solving) are an accepted exception.
  * §3.6: note that the S4 burst and `cpu` running-navigation latency fix lands in engine package E7c
    (`src/session/job_core.cpp`, answering queries before the exploitability check) and is re-measured after
    E7c merges.
  * R3.4's S3 row: S3b measured on macOS, S3c redraw-on-change fixed on macOS; Linux / CUDA open.
  * §3.10: GridBench is `isolver-components --gridbench`, run by hand (it needs a display), not in CI.
* **README.md**, GUI section: `--e2e-spot` / `--e2e-targets`, `--perf`, `--perf-idle`, `--perf-tab`,
  `--profile`, and `isolver-components --gridbench`.
* **PLAN.md:** S3b/S3c status (macOS measured; S3c idle redraws at the 10 Hz update rate and S3 throughput ≥ 0.98× bench;
  S4 frame p95 ~40 ms accepted by user decision 2026-12-07; S4 burst/nav re-measured after E7c merges; Linux
  CUDA half pending).
* **multiplatform.md:** the G-QoS harness has no Linux port (above).
* **gui_s2_integration.md** (optional): its e2e section can point to `--e2e-spot` for S3 / S4.

Raw data, outside the repository, in the session scratchpad. S3c's first round wrote its runs to the
other model's own scratch folder (`~/.gemini/antigravity-cli/brain/<session>/scratch/s3c_bench/`) and to
`/tmp/s3c_*`; they are copied, without solution files and screenshots of the large runs' libraries, to
`/private/tmp/claude-501/s/590796259784/scratchpad/gem/s3c_fix/round1/` (`s3c_bench/state.log`,
`summary.json`, `repeat_summary.json`, one `.txt` and `perf_result.json` per run). The fix round's runs are
in `/private/tmp/claude-501/s/590796259784/scratchpad/gem/s3c_fix/runs/` (`state.log`, `wait.log`,
`fixed*_*.txt`, `prefix_perf.txt` for `d526d95`), its gate and build logs one folder up. S3b's are in
`/private/tmp/claude-501/s/590796259784/scratchpad/s3b/`:

* `state.log`: machine state per run.
* `bench_e2e.txt`.
* `gui_e2e.txt` and `e2e/*.json`.
* `gui_perf.txt` and `perf/*.json`, with every latency sample.
* `gqos_*.txt`, `gridbench.txt`.
* `sample_hybrid.txt`: the `sample` call graph.
