# MC15b: public chance sampling on the GPU, the GPU A/B and the many-flop question (2026-12-07/08, review fixes 2026-12-08)

Package MC15b, the GPU continuation of MC15a (mc15a.md; preflop_scope.md §8 MC15 row, §9.1 #13). Branch
`mc/pcs-gpu`, from `mc/pcs-es-ab` at `af2cc58`, with `mc/pcs-es-ab` merged at `4b53459` (MC15a's
measurements and conclusion) and again at `20e5a1e` (MC15a's review fixes: river segments per drawn turn,
settling after zero discount factors, `set_iterations` rewinding the stamps; merge commit `0c7ab56`) before
the final measurements: every PCS number below is from code after `0c7ab56` (box binaries built from
`ddca6c7`). MC15a's fix round and the main it merged (MC9 and others; `3df21fe`) were merged last
(`5bf4ef5`): they change no engine code (comments only in the solver headers), so the measurements stand;
the final ctest runs are on the merged code. Ran in parallel with M1a, MC0b, MC6, MC7 and U6. The review's
fix round (§8) corrected a `set_iterations` bug, made the settling parallel, added a paged many-flop mode and
measured it, and narrowed the many-flop conclusions to what this game can show; §4.2-§5 are the corrected text.

## 1. What was built

| Item | Result | Files |
|---|---|---|
| **PCS on the hybrid backends** (CUDA, Metal, the test devices) | `HybridSolverOptions::sampling` (MC15a's `ChanceSampling`): a sampled training traversal hands the device the drawn device boards' river items as an *active list* with per-board discount factors; the existing river kernels run on that list; the CPU part (upper streets, CPU river boards) is MC15a's PCS engine. Full width (sampling off, the default) is the old code path | `include/gpusolver/solver_hybrid.hpp`, `src/hybrid/{river_program.hpp,gpu_device.hpp,hybrid_solver_impl.hpp,resident_layout.hpp,host_device.*}`, `src/core/{cpu_engine.hpp,solver_cpu.cpp}`, `src/cuda/{kernels.h,river_solve.cu,launch.h,cuda_device.*}`, `src/metal/{shaders/river_solve.metal,metal_device.*}` |
| Tests | 9 on the test devices (zero-copy and resident/NaN-poisoned), 6 each on Metal and CUDA: bitwise equal to CPU PCS with every drawn board on the device; every outcome drawn equals full width bit for bit; GPU PCS equals CPU PCS on the same draws within GPU tolerance; the device's catch-up factors after missed iterations equal the CPU's to 1e-4 (fix round); `set_iterations` continues bitwise (fix round); deterministic; converges; full width unchanged and refusals | `tests/test_hybrid_pcs.cpp`, `tests/hybrid_suite.hpp`, `tests/test_solver_hybrid.mm`, `tests/cuda/test_cuda_hybrid.cpp` |
| A/B harness, GPU methods | `pcs_es_ab --method gfw / gpcs` (the build's `HybridSolver`, `--gpu-fraction`, `--gpu-budget`); CPU methods unchanged | `bench/pcs_es_ab.cpp` |
| **Multi-flop game** | `pcs_multiflop`: a root chance node over K canonical flops, a lean tree below each; full width, PCS with the flop sampled too, ES (MC4 trainer on the whole game); exact exploitability. `--paged` (fix round): flops sampled with one engine at a time, each flop's state paged from host memory per draw | `bench/pcs_multiflop.cpp` |
| Scripts | `run_gpu_ab.sh`, `run_multiflop.sh`, `plot.py` (CSV, summary, PNGs) | `tools/mc15b/` |

### 1.1 Design: what runs where

The hybrid splits each turn's river boards statically: the first `gpu_fraction` of them (by board order) live
on the device, the rest on the CPU (m6.md §5, multiplatform.md §5.2). PCS keeps that split and samples on top
of it, so nothing moves between host and device when the draw changes.

* **The draw** is MC15a's, on the CPU, once per iteration for both traversals: `turn_cards` turns (flop
  roots), `river_cards` rivers below each drawn turn, from the counter-based stream (seed, iteration). A drawn
  turn's drawn rivers split at the turn's `gpu_end` into device boards and CPU boards.
* **On the device, resident for the whole solve** (CUDA: VRAM shards; Metal: the shared arena): every device
  board's river regrets and cumulative strategy, the river programs, terminal tables and the board index;
  exactly as at full width. A board that is not drawn is simply not in the active list: its rows are not
  touched (no copy, no kernel work).
* **The active list**: one 16-byte entry per drawn (device river board, subtree root) item: the item's static
  index and its DCFR factors (alpha, beta, gamma), built by the CPU in `pcs_offload_plan` and handed over by
  `set_active_items` before the traversal's parts are submitted. The kernel reads its item through the list
  and writes its output row at the static index, so the CPU-side reduction reads the same rows as at full
  width.
* **The catch-up discount on the device**: MC15a keeps a stamp per decision instance and folds the missed
  iterations' DCFR factors into the next update. All river instances of one board are trained exactly when the
  board is drawn, so the hybrid keeps one stamp per device board (`board_stamp`), computes that board's
  factors on the CPU (the same prefix-log tables) and passes them per item: the kernel multiplies with the
  per-entry factors instead of the iteration's (one branch on `RiverParams::active`). The device needs no
  stamps and no tables.
* **Settling after a zero factor** (MC15a's review fix, merged at `0c7ab56`): DCFR's alpha is 0 in
  iterations 0 and 1, so an instance trained in iteration 0 and not drawn in iteration 1 must have its
  positive regrets cleared before its next strategy is read. The CPU settles its instances after such an
  iteration; the hybrid settles the device boards that owe it (one board stamp each) on the host:
  `RiverOffload::host_write_begin` (a resident device copies its shards back), the CPU multiplies those
  boards' river rows by the owed factors (on the CPU pool since the fix round), `host_write_end` (copied
  forward again). With DCFR's defaults this happens once per solve, after iteration 1. S3 on CUDA, fix round:
  0.63-0.68 s, almost all of it the round trip of the 2.7 GB of shards (copy back 0.48-0.50 s, multiply
  3-24 ms for 59-486 owed boards, copy forward 0.14 s); a fixed cost that is 7-10% of the GPU PCS
  draws' time to 0.5% pot. Doing the multiply on the device would remove it (§8, not done).
  `HybridSolver::set_iterations` now rewinds the stamps as `CpuSolver`'s does (a resumed solve owes no
  catch-up; fix round: each instance keeps exactly one stamp, the device boards' on `board_stamp`, the CPU
  boards' on the instance stamps), and `advance_iterations(t)` (both solvers) moves the counter forward *with*
  the catch-up owed, for the multi-flop game's global flop time (§4).
* **Parts**: the device's parts (pipelining with the CPU's work) become contiguous ranges of the *drawn*
  turns with about equal item counts, padded with empty parts to the device's part count. Offload tasks wait
  only for their own part; empty parts are drained before the next submit and before `iterate` returns.
* **Per traversal, host to device**: the reach rows of the drawn turns are gathered (one parent row per drawn
  turn and subtree root; at full width every turn's) and the part's turn span is copied (on CUDA, one copy
  from the first to the last drawn turn of the part: rows of undrawn turns in between go along stale and are
  never read; a few KB), and the part's active entries (16 bytes per drawn item).
  **Device to host**: the output rows of the drawn items only (CUDA: mapped pinned memory, written by the
  kernel while it runs; Metal: shared memory). Evaluations (best response, values) stay full width on the
  device's resident boards (CUDA's device evaluation) or on the CPU (Metal), unchanged.
* **Reduction**: the CPU sums each drawn turn's device rows (slot 0) and its CPU segments (slots 1..) in f64
  in board order and scales by n / k, as MC15a's CPU PCS does; with every drawn board on the device and one
  segment this is CPU PCS's sum bit for bit (tested on the host devices, which run the CPU's arithmetic).
* **Memory**: + 16 bytes per device item for the active list (device and pinned host), 4 bytes per river
  board for the stamps, the per-draw plan on the CPU. Nothing else.

### 1.2 Sample size

A GPU PCS iteration costs the drawn share of the device's board work plus a fixed cost per traversal (kernel
launches per part, the CPU's upper streets and its reduction, the host-device synchronization). Measured on
S3 (box, RTX 5070, 16 threads; full width 33.0 ms per iteration on the hybrid, 151 ms on the CPU):

| Draw (turn × river) | Share of the river boards | GPU ms / iteration | Share of a GPU full-width iteration | CPU ms / iteration (MC15a fix round) | GPU speed-up |
|---|---:|---:|---:|---:|---:|
| 8 × 8 | 2.7% | 1.49 | 4.5% | 4.8 | 3.2× |
| 16 × 16 | 10.9% | 4.30 | 13.0% | 18.9 | 4.4× |
| 32 × 32 | 43.5% | 15.3 | 46.5% | – | – |
| 16 × 48 | 32.7% | 11.4 | 34.4% | 50.8 | 4.5× |
| all (full width) | 100% | 33.0 | 100% | 151 | 4.6× |

So the GPU keeps the CPU's proportionality (cost tracks the drawn share) down to 8 × 8, where the fixed cost
(about 1 ms per iteration: two traversals with their launches and synchronizations) starts to show. As on the
CPU, larger draws converge better per unit of work (mc15a.md §3.3), so the draw is chosen as large as the
time per iteration allows; the GPU makes large draws cheaper in absolute terms but not relatively. MC15a's
best single-flop draw, 16 × 48 (turns sampled, every river), and 8 × 8 to 32 × 32 were measured on S3; 4 and
12 rivers on S2.

## 2. Verification

* **Full width unchanged, bitwise, S1-S3.** `solve --bits` (default options: isomorphism on, the engine's
  default thread count, 40 iterations, exploitability in hex every 10) from this branch against the build of
  `mc/pcs-es-ab` at `4b53459` (MC15a as measured; its full width is main's bit for bit, mc15a.md §6), CPU and
  hybrid backends: identical on all six (spot, backend) pairs on the box (CUDA, 2026-12-08 03:43, after the
  final merge) and on the Mac (Metal, 2026-12-07 22:29, after `0c7ab56`). Sampling off is the old code path:
  one test of `HybridSolverOptions::sampling` per traversal; the kernels' full-width branch reads the
  iteration's factors exactly as before.
* **GPU PCS against CPU PCS** (`tests/hybrid_suite.hpp`, run on the host test devices, Metal and CUDA):
  * with every drawn board on the device and one river segment per turn, the host devices (which run the
    CPU's arithmetic through the device interface, zero-copy and resident with NaN-poisoned unused rows)
    reproduce `CpuSolver`'s PCS iterates **bit for bit** (regrets, cumulative strategies, exploitability,
    root EVs) over 36 iterations on two turn spots (one raked) and two flop spots, with boards that miss many
    iterations (3 of 48 rivers; 4 × 3 boards of a flop), and with `advance_iterations` (global flop time);
  * with every outcome drawn, PCS on the hybrid equals full width on the hybrid bit for bit (Metal, CUDA,
    host devices);
  * on Metal and CUDA, GPU PCS and CPU PCS on the same draws (same seed; a turn spot, a flop spot and a
    wide-range turn spot; half and full offload) agree as the full-width hybrid agrees with the CPU
    (`first_iterations_match_cpu`'s tolerance): regrets and cumulative strategies within 1e-4 relative after
    iteration 1 and 1e-3 after iteration 3 (past the settling of iteration 1's zero alpha), exploitability
    within 2% of the pot over iterations 11-41 (regret-matching ties amplify last-bit differences early, at
    full width too: Metal against the CPU is 1.6% of the pot apart at iteration 11 on the same turn spot).
    Not bitwise: the device's terminal sums round differently in the last bits, as at full width;
  * fix round, on the host devices, Metal and CUDA: the device's catch-up factors against CPU PCS on a turn
    spot with 24 of 48 rivers per draw, where 8 (half offload) and 17 (full offload) redraws of device boards
    follow two or more missed iterations by iteration 7. The hybrid gets the CPU's arrays before every
    iteration, so each iteration starts equal and regret-matching ties cannot amplify last-bit differences;
    right after each such redraw the board's rows agree with the CPU's to 1e-4 relative to the row's largest
    value (measured: 0 on the host devices, 4.8e-6 / 6.5e-6 on Metal, 5.6e-6 / 6.7e-6 on CUDA). With the
    catch-up replaced by the iteration's factors the same check is off by 15× the row's scale;
  * fix round: `set_iterations(1)` after one iteration, then 40 iterations, equals 41 iterations bit for bit,
    half and full offload (host devices, Metal, CUDA). Before the fix the zero-copy host device and the
    resident one at half offload differed (the reviewer's probe: exploitability 17.111807 against 17.102937);
  * deterministic: threads, parts and the device's launch shape change no bit; another seed draws other
    boards. Converges like CPU PCS on the same draws (8 × 8 on a flop spot, 400 iterations: more than 5×
    down, within 5% of the CPU's). Full width unchanged with sampling off, and the refusals (isomorphism,
    bad options).
* **ctest.** macOS (M4 Pro, `macos` preset, Metal tests in `gpusolver_tests`): on `ddca6c7` 57/57 pass (the
  2 schema validators skipped as on main); on the final merge with main (`5bf4ef5`, plus the later script
  and document commits) 77/77 pass, 9 skipped (the schema validator and main's opt-in full-data tests:
  equity, push/fold three-way, abstraction golden). Box (`linux-clang-cuda`, after checking `nvidia-smi`: no
  other GPU process): on `ddca6c7` 58/58 pass, 2 skipped, `gpusolver_cuda_tests` included; on the final
  code (`4eb8482`, 2026-12-08 05:45, rebuilt from the synced sources) 78/78 pass, 10 skipped (the same
  opt-in tests plus the cached abstraction golden), `gpusolver_cuda_tests` included, and the full-width bits of
  S1-S3 (CPU and hybrid) again identical to the baseline. After the fix round (§8): macOS 77/77, box 78/78
  (same skips), bits again identical.

## 3. The GPU A/B on S1-S3

**Method.** mc15a.md §2 unchanged: the same spots, exact exploitability (the engine's best response; on the
CUDA hybrid its device best response, within 1e-5 × pot of the CPU's), checks 1.25× apart in iterations,
training time with best responses excluded, one run per configuration, seed 1 (the PCS draw stream key 1).
Construction is excluded too, for every method alike: building the engine, uploading the tables and allocating
the shards (`build_s` in the logs: S3 0.31-0.43 s for the hybrid, 0.09 s for the CPU); it would matter only
on S2, where a solve to 0.1% takes 0.04-0.9 s and the GPU loses anyway. The one-time settling after
iteration 1 (§1.1) is inside the training time.
Budgets: full width 30 s (S2) and 240 s (S3), PCS 120 s and 600 s. The GPU methods are the build's
`HybridSolver` with the engine's defaults (gpu fraction, parts, device evaluations). S1 is a river root: the
hybrid has no device work there (it is the CPU engine), and PCS is full width by construction, so S1 has no
GPU leg; mc15a.md §3.1 stands. CPU rows on the box are MC15a's (its fix round for PCS; full width and ES did
not change); the harness's CPU methods did not change in MC15b, so they were not re-run there.

**Machines and protocol.** Box: Ryzen 7 9700X (8 cores / 16 threads) + RTX 5070 (12 GB), `linux-clang-cuda`,
16 threads. Before every run the script waited until no compiler, test runner, other gpusolver binary or
other GPU process ran, and recorded `uptime`, the busiest processes and `nvidia-smi` (no other compute
process at any start; the GPU line shows 0-67% utilization and 108 MiB used, i.e. the previous run of this
matrix winding down). GPU PCS rows were re-run on the merged code (`ddca6c7`, 2026-12-08 03:59-04:37; load at
the starts 1.2-14.7, the preceding run's own threads; MC15a's last repeat had ended at 03:53); the GPU full
width rows are from 2026-12-07 21:10-21:20 (full width is bitwise the same code, §2). Mac: M4 Pro (12 CPU
cores; Metal), `macos` preset, 12 threads, each run after three consecutive one-minute load averages below 3
(2026-12-07 21:13-22:44 and 2026-12-08 00:47-01:36). Two Mac runs had another package's build start during
them and were set aside and repeated (S3 `gfw`, `gpcs_16x16`); in the repeat of `gpcs_32x32` another
process started in the last 200 s (iterations 15,407-19,259 took 207 s instead of about 115), which affects
only its last check, not its times to the targets (12.9 and 61.8 s).

### 3.1 Box: CUDA hybrid against the CPU

S2 (turn root, 48 river boards):

| Method | Draw | 0.5% pot | 0.1% pot | At the end | ms / iteration |
|---|---|---|---|---|---:|
| CPU full width | all | **0.016 s** (73 it) | **0.036 s** (178 it) | 2.5e-4% (35 s) | 0.20 |
| GPU full width | all | 0.036 s (91 it) | 0.072 s (178 it) | 1.7e-5% (31 s) | 0.42 |
| CPU PCS | 12 rivers | 0.040 s (434 it) | 0.185 s (2,068 it) | 0.0042% (129 s) | 0.084 |
| GPU PCS | 12 rivers | 0.182 s (434 it) | 0.877 s (2,068 it) | 0.0091% (147 s) | 0.42 |
| GPU PCS | 4 rivers | 0.669 s (1,654 it) | 6.23 s (15,407 it) | 0.020% (141 s) | 0.40 |
| CPU ES (E = 2^23) | – | 12.2 s | 222 s | 0.051% (676 s) | – |

S2 is too small for the device: a turn root has 48 river boards of about 400 hands, and a hybrid iteration
costs about 0.4 ms whatever the draw (launches and synchronizations of two traversals), twice a CPU
full-width iteration. GPU PCS is therefore 4.5-4.7× slower than CPU PCS on S2 and GPU full width 2.0-2.3×
slower than CPU full width; every GPU method is still 18× (PCS 4 rivers, to 0.5%) to 3,000× (full width,
to 0.1%) sooner than ES.

S3 (flop root, 49 × 48 river boards):

| Method | Draw (turn × river) | 0.5% pot | 0.1% pot | At the end | ms / iteration |
|---|---|---|---|---|---:|
| CPU full width | all | 17 s (114 it) | 128 s (847 it) | 0.036% (250 s) | 151 |
| **GPU full width** | all | **3.76 s** (114 it) | **27.9 s** (847 it) | 0.0015% (261 s) | 33.0 |
| CPU PCS (best) | 16 × 48 | 28 s (542 it) | 164 s (3,231 it) | 0.020% (626 s) | 50.8 |
| CPU PCS | 16 × 16 | 39 s (2,068 it) | 292 s (15,407 it) | 0.061% (711 s) | 18.9 |
| GPU PCS | 16 × 48 | **6.78 s** (542 it) | 37.2 s (3,231 it) | **0.0093%** (667 s) | 11.4 |
| GPU PCS | 32 × 32 | 7.30 s (434 it) | **32.3 s** (2,068 it) | 0.016% (722 s) | 15.3 |
| GPU PCS | 16 × 16 | 9.49 s (2,068 it) | 66.7 s (15,407 it) | 0.032% (617 s) | 4.30 |
| GPU PCS | 8 × 8 | 15.3 s (9,861 it) | 172 s (114,794 it) | 0.049% (653 s) | 1.49 |
| CPU ES (E = 2^24) | – | – | – | 2.7% (921 s) | – |

GPU PCS times to the targets are the fix round's re-runs on the final code (2026-12-08 06:14-06:18, the same
printed exploitability at every check as the first runs; 8 × 8 was re-run to 0.5% only); "At the end"
is from the first runs' full budgets. The re-runs are 0.01-0.08 s faster for 32 × 32, 16 × 16 and 8 × 8 (the
parallel settling); 16 × 48 is 0.59 s faster to 0.5% (7.37 to 6.78 s), of which 0.18 s is the settling (its
iteration 2 took 0.85 s in the first run, 0.67 s now) and the rest run-to-run variation (6%). So 16 × 48 and
32 × 32 tie at 0.5% (they did in the first runs too).

On S3 the device pays: GPU full width is 4.6× CPU full width (the hybrid's known speed-up, multiplatform.md
§5), GPU PCS 3.2-4.5× CPU PCS at the same draw. The GPU therefore moves every vector method by about the same
factor and leaves the CPU's ranking as it was: GPU full width reaches 0.5% pot 1.8-1.9× sooner than the best
GPU PCS (16 × 48 and 32 × 32, 6.78-7.30 s) and 0.1% 1.2-1.7× sooner than the best there (32 × 32; 16 × 48
ends lowest), and the
best GPU PCS is 4.1× / 5.1× sooner than CPU PCS's best (16 × 48: 28 / 164 s). The 0.1% range: on the check
grid 27.9 against 32.3 s (1.16×); interpolated in log exploitability between checks 22.4 against 31.0 s
(1.4×); and full width was already at 0.1005% pot at 17.9 s (542 iterations) and 0.1003% at 22.4 s, while
PCS 32 × 32 was at 0.124% at 26.0 s, so counting "within 0.5% of the target" full width leads 1.7×.
Iterations to a target are the same on both backends for the same draw (the same draws, the arithmetic within
the GPU tolerance): 16 × 16 needs 2,068 iterations to 0.5% and 15,407 to 0.1% on the GPU as on the CPU.

### 3.2 Mac: Metal hybrid against the CPU

| Spot | Method | Draw | 0.5% pot | 0.1% pot | ms / iteration |
|---|---|---|---|---|---:|
| S2 | CPU full width | all | **0.024 s** | **0.054 s** | 0.31 |
| S2 | Metal full width | all | 0.106 s | 0.306 s | 1.39 |
| S2 | CPU PCS | 12 rivers | 0.078 s | 0.379 s | 0.19 |
| S2 | Metal PCS | 12 rivers | 0.388 s | 1.82 s | 1.16 |
| S2 | Metal PCS | 4 rivers | 1.27 s | 11.7 s | 0.81 |
| S3 | CPU full width | all | **8.25 s** | 62.1 s | 73.4 |
| S3 | Metal full width | all | 9.0 s | **43.3 s** | 63.9 |
| S3 | CPU PCS | 16 × 16 | 20.1 s | 151 s | 9.85 |
| S3 | Metal PCS | 16 × 16 | 16.7 s | 133 s | 8.79 |
| S3 | Metal PCS | 32 × 32 | 12.9 s | 61.8 s | 29.5 |
| S3 | Metal PCS | 8 × 8 | 36.8 s | 486 s | 4.49 |
| S3 | CPU / Metal PCS | 16 × 48 | pending (the Mac was busy with other packages) | | |

The Mac's CPU runs this engine about twice as fast as the box's (S3 full width 73 against 151 ms per
iteration: memory bandwidth), and the Metal hybrid takes only 35% of the river boards (the engine's default
split on Apple silicon, where the CPU and GPU share the memory), so on S3 Metal gains 1.15× per iteration over
the CPU at full width (0.9× to 0.5% pot, 1.4× to 0.1%) and 1.1-1.2× for PCS, and loses 4-6× on S2. The ranking is the box's:
full width first, PCS with the largest draw next.

### 3.3 The decision criterion (mc15a.md §2) with the GPU

1. *PCS vs ES:* unchanged, PCS. Every GPU PCS configuration on S2 reaches both targets 18-250× sooner than ES;
   on S3 ES does not reach 0.5% pot in 15 minutes and GPU PCS 16 × 16 reaches it in 9.5 s.
2. *PCS vs full width for exact HU solving:* on S3, GPU PCS's best reaches 0.1% pot in 32.3 s (32 × 32) against
   27.9 s for GPU full width (1.2-1.7×, §3.1) (and CPU PCS's best in 164 s against 128 s for CPU full width): **not met on
   either backend; full width stays the exact solver's default**, and on the GPU too.
3. *S1:* no GPU leg (river root).

## 4. The many-flop game

### 4.1 Why, and the game

One flop of S3's tree holds 2.79 GiB of training state (S3's ranges, one size per street), so a tree over all
1,755 canonical flops at full width would hold terabytes (§4.4). PCS touches only the drawn boards per
iteration, so the single-flop A/B (full width wins) does not decide whether sampling pays once full width no
longer fits. `bench/pcs_multiflop` measures that: a root chance node deals one of K canonical flops, each
followed by the same lean heads-up game.

* **Flops.** The 1,755 suit-isomorphism classes in a fixed shuffled order (Fisher-Yates with splitmix64 key
  1,755 over the classes sorted by their smallest member), the first K. A class's weight is its multiplicity
  (4, 12 or 24) times the number of non-conflicting hand pairs of the two ranges on it, renormalized over the
  K classes (the probability of the flop given the ranges). The first 64 classes have multiplicities 4-24 and
  weights 0.0045-0.031 at K = 64.
* **Below each flop.** R2's narrow ranges (`tests/data/pfs_ref/R2.pfsref`, 169 / 213 hands) at S3's pot and
  stack (55 / 975), flop bet 50%, turn and river bet 75%, no raises, no isomorphism: 377 MiB of training state
  per flop (CPU engine); the hybrid puts 0.37 GB of it on the device at its default split. Isomorphism is off
  for every method, full width included (PCS requires it off; the harness uses one setting for all). Full
  width could use it: of the first 64 classes 7 are monotone and 42 two-tone, where suit isomorphism merges
  turn and river boards (a monotone flop's 49 turns become 23 classes, a two-tone flop's 36), an estimated
  1.3× or more less full-width work on average at K = 64 (not measured). This handicaps full width only; it
  leads anyway.
* **Exploitability.** Nothing is decided above the flops, so the game's exploitability is the weighted sum of
  the flops' exact ones (each the engine's best response, NashConv / 2), in % of the starting pot.
* **Methods.** `fw`: every iteration trains every flop once (the engine as it ships, DCFR). PCS: every
  iteration draws one flop in proportion to the weights and trains it once, with 16 × 16 turn × river boards
  below it (`pcs16`), 16 turns × every river (`pcs16x48`, MC15a's best single-flop draw) or every turn and
  river ("flops sampled, full width below", `pcsf`: the configuration mc15a.md §4 names as the hypothesis for
  many-flop trees). Each flop's DCFR counts its own iterations (local time; `pcs16g` at K = 16: every flop on
  the game's counter with the missed discounts caught up when it is next drawn). ES: MC4's trainer on the
  whole game (flop drawn by weight, then `HuPostflopGame`'s deal), a table sweep every 2^23 iterations
  (mc15a.md §3.4). The prefix `g` marks the CUDA hybrid (device memory split evenly over the K flops,
  8,000 MiB / K each).
* **Protocol.** Box, 16 threads, seed 1, training time 4K + 10 s per run, checks 1.25× apart in game
  iterations. Full width and ES (CPU and GPU) ran 2026-12-07 21:55-22:15 (K = 1-16; CPU at K = 64), the PCS
  rows on the merged code 2026-12-08 04:37-05:09 and the K = 64 hybrid rows 05:22-05:42 (`ddca6c7`; full width
  is unchanged code, §2). Each run waited for a quiet
  machine and recorded load and `nvidia-smi` (load at the starts 10-18: the previous run of this matrix).
  K = 64 is the largest K at which full width fits the box's 46 GB (25.3 GB of training state); ES stops at
  K = 16 (its tables are 1.44× the engine's state and K = 16 already reached only 43% pot).

### 4.2 Results

Time to 1%, 0.5% and 0.1% pot (training time; iterations in game iterations, i.e. flop trainings for full
width are K times as many):

| K | Method | 1% pot | 0.5% pot | 0.1% pot | At the end |
|---:|---|---|---|---|---|
| 1 | full width | 0.91 s (47 it) | 1.75 s | 2.71 s | 0.0039% |
| 1 | PCS flops sampled, full width below | 0.91 s | 1.75 s | 2.72 s | 0.0039% (= full width) |
| 1 | PCS 16 × 48 | 0.87 s | 2.59 s | 12.3 s | 0.069% |
| 1 | PCS 16 × 16 | 1.19 s | 1.84 s | – | 0.11% |
| 1 | ES | – | – | – | 14% |
| 1 | GPU full width | **0.21 s** | **0.41 s** | **0.63 s** | 0.00042% |
| 1 | GPU PCS flops sampled, full width below | 0.21 s | 0.41 s | 0.63 s | 0.00042% (= GPU full width) |
| 1 | GPU PCS 16 × 48 | 0.34 s | 0.84 s | 3.65 s | 0.034% |
| 1 | GPU PCS 16 × 16 | 0.53 s | 0.78 s | 8.09 s | 0.093% |
| 4 | full width | 3.77 s | 7.24 s | 14.0 s | 0.027% |
| 4 | PCS flops sampled, full width below | 4.47 s | 6.91 s | 13.3 s | 0.021% |
| 4 | PCS 16 × 48 | 5.78 s | 7.2 s | – | 0.14% |
| 4 | PCS 16 × 16 | 5.64 s | 10.9 s | – | 0.24% |
| 4 | ES | – | – | – | 36% |
| 4 | GPU full width | **0.88 s** | **1.70 s** | 3.30 s | 0.0017% |
| 4 | GPU PCS flops sampled, full width below | 1.06 s | 2.02 s | **3.11 s** | 0.0028% |
| 4 | GPU PCS 16 × 48 | 1.96 s | 2.35 s | 15.1 s | 0.055% |
| 4 | GPU PCS 16 × 16 | 2.42 s | 4.37 s | – | 0.14% |
| 16 | full width | 15.0 s | 28.8 s | 55.9 s | 0.090% (0.048% at 70 s) |
| 16 | PCS flops sampled, full width below | 21.4 s | 33.1 s | 64.0 s | 0.096% |
| 16 | PCS 16 × 48 | 22.6 s | 43.7 s | – | 0.19% |
| 16 | PCS 16 × 16 (local / global time) | 28.3 / 28.4 s | 68.1 / 44.0 s | – | 0.43% / 0.31% |
| 16 | ES | – | – | – | 43% |
| 16 | GPU full width | **3.55 s** | **6.82 s** | **13.3 s** | 0.013% |
| 16 | GPU PCS flops sampled, full width below | 5.01 s | 7.77 s | 23.5 s | 0.0071% |
| 16 | GPU PCS 16 × 48 | 7.69 s | 13.7 s | 74.5 s | 0.077% |
| 16 | GPU PCS 16 × 16 | 12.0 s | 27.1 s | – | 0.28% |
| 64 | full width | 61.3 s | 118 s | 228 s | 0.074% |
| 64 | PCS flops sampled, full width below | 82.1 s | 127 s | 246 s | 0.094% |
| 64 | PCS 16 × 48 | 87.1 s | 168 s | – | 0.20% |
| 64 | PCS 16 × 16 | 137 s | 331 s | – | 0.35% |
| 64 | GPU full width | **50.7 s** | **97.4 s** | 235 s | 0.11% (0.073% at 235 s) |
| 64 | GPU PCS flops sampled, full width below | 68.4 s | 106 s | **205 s** | 0.097% |
| 64 | GPU PCS 16 × 48 | 74.4 s | 142 s | – | 0.20% |
| 64 | GPU PCS 16 × 16 | 122 s | 293 s | – | 0.35% |

Cost per flop training and memory (box):

| Method | ms per flop training (K = 1 / 4 / 16 / 64) | Host training state | Device |
|---|---|---|---|
| full width (CPU) | 18.6 / 19.5 / 19.5 / 20.0 | 377 MiB × K (25.3 GB at K = 64) | – |
| PCS flops sampled, full width below | 18.7 / 19.3 / 19.8 / 19.9 | the same | – |
| PCS 16 × 48 | 5.9 / 6.7 / 6.9 / 7.0 | the same + draw buffers | – |
| PCS 16 × 16 | 2.1 / 2.7 / 2.8 / 2.9 | the same + draw buffers | – |
| GPU full width | 4.42 / 4.61 / 4.64 / 16.5 | 0.47 GB × K (30.2 GB at K = 64) | 0.37 GB × K at K ≤ 16 (89.6% of the river boards); 7.8 GB at K = 64 (22.3%) |
| GPU PCS flops sampled, full width below | 4.44 / 4.53 / 4.65 / 16.6 | the same | the same |
| GPU PCS 16 × 48 | 1.73 / 1.89 / 1.98 / 5.84 | the same | the same |
| GPU PCS 16 × 16 | 0.82 / 0.99 / 1.08 / 2.56 | the same | the same |

**What the sweep shows.**

* **What this game can and cannot show.** Nothing is decided above the flops, so the game is K independent
  subgames: its exploitability is the weighted sum of the flops', and every method's time to a target is a
  sum of independent per-flop solves. A method that trains one flop per iteration simply needs about K times
  the iterations for the same per-flop progress, so **"no crossover in compute" holds by construction**: the
  ratio between methods can depend on K only through per-flop effects (the order and weighting of the draws,
  cache and memory), never through an interaction between flops. A crossover that comes from coupling (a
  preflop above that needs fresh flop strategies, MC11b / MC10) cannot appear here. The sweep measures those
  per-flop effects, and the memory and paging costs (§4.3).
* **Linear in K, same ranking.** Full width's iterations to a target do not depend on K (47 / 91 / 142-178
  to 1% / 0.5% / 0.1% at every K), and its cost per iteration is K flop trainings, so its time grows
  linearly: 0.96 K s to 1% pot on the box's CPU, 0.22 K s on the GPU while every flop's device share fits
  (0.79 K s at K = 64). PCS's cost per iteration does not depend on K, but its iterations to a target grow
  linearly too (one flop per iteration: 16 × 16 needs 542 / 2,068 / 9,861 / 47,020 iterations to 1% at
  K = 1 / 4 / 16 / 64, i.e. 520-735 per flop). The ranking at K = 64 is the ranking at K = 1: full width,
  then flops sampled with full width below (0.87-1.77× full width's time to each target; CPU 0.95-1.43×, GPU
  0.87-1.77×), then 16 × 48 (0.96-1.53× to 1% and 0.5% on the CPU; to 0.1%, where reached, 4.5-5.6×), then
  16 × 16 (1.05-2.8× to 1% and 0.5% on the CPU, growing with K; 0.1% not reached on the CPU), ES out of reach
  (14-43% pot where every vector method is below 0.5%).
* **Flops sampled, full width below** is, with local time, each flop's own full-width DCFR solve, the flops
  trained in a weighted random order instead of in lockstep (with one flop the run is full width bit for bit:
  the K = 1 rows agree to the last digit). The sweep therefore measures only the cost of that order: no
  consistent difference (0.87-1.77× full width at each target, either side of 1). That it beats every
  turn × river draw below the flop at every K restates MC15a's single-flop result (larger draws converge
  better per unit of work) flop by flop; it says nothing about which scheme is best when the flops are
  coupled.
* **Global time** (one DCFR counter for the game, catch-up for the missed iterations) is somewhat better than
  local time at 16 × 16 (0.5% pot in 44 against 68 s at K = 16) but does not change the ranking.
* **The GPU moves every vector method by 3-4× while the flops fit on the device** (K ≤ 16: full width
  4.2×, flops sampled 4.2-4.3×, 16 × 48 3.4-3.5×, 16 × 16 2.6-2.7× per flop training; small draws keep the
  device's fixed cost), so it does not change the ranking either. At K = 64 the device holds only 22% of the
  river boards and every hybrid method is 1.1-1.2× the CPU (16.5 against 20.0 ms per flop training at full
  width); the ranking is still the same (GPU full width first to 1% and 0.5%, flops sampled first to 0.1%,
  205 against 235 s, within the 25% check spacing).
* **Memory is where K bites.** Every method in this harness keeps all K flops' state (the host holds 377 MiB
  per flop, the device 0.37 GB per flop at the default split): full width over K flops needs all of it
  resident because every iteration touches every flop; a method that trains one flop per iteration needs
  only that flop's state resident and could keep the rest in host memory or on disk. On this box the CPU's
  limit is about K = 110 (46 GB), the GPU's for keeping the default device share of every flop about K = 20-30
  (12 GB card, 0.37 GB per flop). At K = 64 the hybrid ran with 125 MiB of device memory per flop (22% of
  the river boards on the device instead of 90%), which made each flop training 3.6× slower than at K ≤ 16
  (16.5 against 4.6 ms) for every hybrid method alike. A first attempt with 11,000 / K MiB per flop failed
  at K = 64 (each hybrid needs some device memory outside its budget, and the last flops found none); the
  script now gives 8,000 / K, which changes nothing at K ≤ 16 (every flop's device share fits either way).
  This is where sampling could pay on the GPU: a method that trains one flop per iteration could keep the
  drawn flop's whole share on the device (4.6 ms per flop training) instead of a sliver of every flop's;
  measured with one flop resident at a time, moving its state in and out per draw costs far more than the
  training (§4.3).

### 4.3 One flop resident at a time: paged runs at K = 64 (fix round)

Every run in §4.2 keeps all K flops' engines (state, tables, device shares) alive, so the sweep stops where
full width still fits. `pcs_multiflop --paged` runs "flops sampled, full width below" with **one engine at a
time**: per draw the drawn flop's engine is built, loaded with the flop's saved arena (`state_arena`,
`set_iterations`), trained once, its arena saved back to host memory (`arena()`: the CUDA hybrid copies its
shards back) and destroyed. This is the honest form of "only the drawn flop resident": the device holds one
flop's whole default share (89.6% of its river boards, 0.38 GiB) whatever K is, and every other flop exists
only as its 362 MiB arena copy in host memory. On the Mac (K = 3, 40 iterations, CPU and Metal) the paged run
equals the resident run bit for bit; on the box the CPU paged run at K = 64 printed the same exploitability as
the resident one at every check. Box, 16 threads, seed 1, the same draws as §4.2's `pcsf` / `gpcsf`, training
time 25 K + 10 = 1,610 s, 2026-12-08 06:21-07:21 (no other GPU process; load 1-4 at the starts):

| K = 64 | 1% pot | 0.5% pot | 0.1% pot | ms per draw | of which build / load / train / save / free | Peak RSS |
|---|---|---|---|---:|---|---:|
| CPU, all flops resident (`pcsf`, §4.2) | 82.1 s | 127 s | 246 s | 19.9 | – | 25.9 GB |
| **CPU, paged** | 537 s (6.5×) | 832 s (6.5×) | 1,620 s (6.6×) | 131 | 25 / 59 / 20 / 21 / 6 | 24.8 GB |
| GPU, all flops resident (`gpcsf`, 22% of each flop's boards on the device) | 68.4 s | 106 s | 205 s | 16.6 | – | 26.6 GB |
| GPU full width (`gfw`, the same 22%) | 50.7 s | 97.4 s | 235 s | 16.5 per flop | – | – |
| **GPU, paged** (89.6% of the drawn flop's boards on the device) | 897 s (13×) | 1,401 s (13×) | – (0.20% at 1,753 s) | 222 | 58 / 80 / 27 / 46 / 12 | 25.0 GB |

(Multiples against the resident run of the same backend; 1% and 0.5% are reached at the same draws, 4,039 and
6,311, as resident. The GPU paged run's exploitability differs from `gpcsf`'s in the last digits: the device
split differs.)

* **The training itself is as fast as resident** (CPU 19.7 ms per draw paged against 19.9 resident). On the
  GPU, "train" includes sending the 0.38 GiB of shards to the device (the engine's `sync_shards_to_device`,
  before the traversal): 26.8 ms against 4.6 ms of compute with the whole share resident (§4.2, K ≤ 16), so
  the copy forward takes about 22 ms (about 18 GB/s); "save" includes the copy back
  (`sync_shards_to_host`) and a 362 MiB host copy (21 ms on the CPU run), so the copy back takes about 25 ms
  (about 16 GB/s). That is about 47 ms of transfers per draw, **10× the compute**, before any host-side cost.
  The review's estimate (50 ms or more, 10-12×, from the engine's measured 14 GB/s sync) holds; the
  25-50 GB/s this section assumed before the fix round was too optimistic.
* **Building and loading cost more still** (the engine's tables, the device allocation, and the first touch of
  a fresh 362 MiB arena: 58 + 80 ms on the GPU, 25 + 59 ms on the CPU). A purpose-built pager (engines kept,
  pinned buffers, only the state moved) would remove most of that, but not the transfers: even at the
  PCIe 5.0 link's nominal 64 GB/s each way (not measured; about 12 ms for 0.38 GiB in and out) a paged draw
  would cost about 17 ms, no better than the 16.6 ms of training every flop with 22% of its boards on the
  device (`gpcsf` and `gfw` at K = 64).
* **Host memory does not shrink.** The paged runs hold every flop's arena on the host (22.7 GiB at K = 64;
  peak RSS 24.8-25.0 GB against 25.9-26.6 GB resident). Past the host memory (about K = 110 on this 46 GB box,
  for full width and paged alike) the arenas would have to live on disk: 0.36 GiB written per draw, several
  TB per run, which this package did not do to the box's SSD. A K where *only* sampling fits therefore does
  not exist on this machine for host memory; on the device it starts at about K = 20-30 (the default share of
  every flop), and there the measured cost of paging per draw is 13× the resident runs.

So with one flop per draw, paging the flop's state costs 6.5× (CPU, host RAM) to 13× (GPU, PCIe) the
training it buys. It could pay only if a drawn flop were trained many times per visit, which in this game,
where the flops are independent, is simply solving the flops one after another.

### 4.3.1 Extrapolation to K = 1,755 (this lean tree, R2's ranges)

From the measured per-flop costs and the iterations per flop, both nearly constant from K = 4 to 64:

| Method | Cost per iteration | Iterations to 1% / 0.1% pot | Time to 1% / 0.1% | Resident state |
|---|---|---|---|---|
| full width, CPU | 1,755 × 20 ms = 35 s | 47 / 178 | 27 min / 1.7 h | 647 GiB = 0.63 TiB (all flops) |
| full width, GPU | 1,755 × 4.6 ms = 8.1 s if every flop's share were resident (0.65 TiB of device memory); with 12 GB about 1,755 × 19 ms = 33 s (≈ 2% of the boards on the device) | 47 / 178 | 26 min / 1.6 h | 0.75 TiB host (0.44 GiB per flop) |
| flops sampled, full width below, CPU | 20 ms resident; 131 ms paged from host memory (measured, §4.3) | 1.1e5 / 3.4e5 (63 / 193 per flop) | 37 min / 1.9 h resident; 4 h / 12 h paged | all flops in host memory, one engine |
| flops sampled, full width below, GPU | 4.6 ms with the drawn flop resident; 222 ms paged (measured), at least about 17 ms with an ideal pager | 1.1e5 / 3.4e5 | 8.5 min / 26 min if no paging were needed; 6.8 h / 21 h paged as measured | one flop on the device, all in host memory |
| PCS 16 × 16, GPU | 1.1 ms | 1.3e6 (735 per flop) / – | 24 min / – | one flop |

The compute is the same order for every vector method (full width and flops-sampled are the same work in a
different order). The only thing the sampled methods could add is running with one flop resident, and §4.3
measured that this costs more than the training per draw. 647 GiB of state still has to live somewhere (host
RAM of a large server, or disk).

The honest reading: **in a game where nothing is decided above the flops, the flops are independent
subgames**, and the best method is full width on one flop at a time (the GPU hybrid where it fits); sampling
the flops buys nothing over that, and this game cannot show anything else. The many-flop question becomes
real only when a tree above the flops couples them (the preflop of the blueprint, MC10), and there the
storage problem is solved by the abstraction, not by sampling (§4.4); which training order is best there is
MC11b's to measure.

### 4.4 Storage for all flops without card abstraction, and with buckets

Without card abstraction the training state is regrets and cumulative strategy (f32) for every decision node
on every flop, turn and river board and every hand of the acting player:

| Tree and ranges | Per flop (measured) | 1,755 flops |
|---|---:|---:|
| this lean tree (one bet per street, no raises), R2's 169 / 213 hands | 377 MiB | 647 GiB |
| S3's tree (one size per street, raises), S3's 372 / 483 hands | 2.79 GiB | 4.8 TiB |
| S3's tree, full ranges (about 1,176 hands per player on a flop: × 2.75 by hand count) | about 7.7 GiB | about 13 TiB |
| a production tree (2-3 sizes per street, raises: 5-20× S3's nodes), full ranges | 40-150 GiB | 70-270 TiB |

(Per flop: 49 turn and 2,352 river boards, each with its own copy of the street's decision nodes, times the
hands. Suit isomorphism within a flop would save at most 2-4× on the few flops with suit symmetry.) No single
machine holds that, and no GPU holds even one production flop at full ranges in 12 GB.

The real blueprint does not store per board: MC10 trains the HU postflop on MC9's buckets (imperfect-recall,
default 1,000 per street), so its state is **node × bucket**, independent of the number of boards: the whole
6-max blueprint at 1,000 buckets per street is about 1.0 GB (preflop_scope.md §2.4), the HU part a fraction of
that. That fits a GPU entirely. What does not shrink with buckets is the *work* of a vector iteration: a
vector trainer over buckets (MC11b's bucket-tied mode) still evaluates each traversed board for every hand,
gathering the hand's bucket row and scattering its regret back, so a full-width iteration still costs per
board as measured here, i.e. K = 1,755 flop trainings per iteration.

**PCS on the GPU at that scale (estimate from the measured per-board costs).** With the bucket tables resident
on the device, a "flops sampled, full width below" iteration costs one flop's board work plus the gather and
scatter: on S3's tree 33 ms per flop (the hybrid's full-width iteration on S3), times about 2.75 for full
ranges, plus an assumed 20-50% for the bucket gather/scatter, i.e. about 110-140 ms per drawn flop on an
RTX 5070; one sweep-equivalent (each flop drawn about as often as full width would train it, 114 / 847
iterations per flop to 0.5% / 0.1% on S3) is then 1,755 × 114 × 0.11-0.14 s ≈ 6-8 hours to 0.5%, about 2-2.5
days to 0.1%, if the bucketed game converged as the lossless one does (unmeasured: MC11b). Full width over the
buckets would need the same compute (1,755 flop trainings per iteration, about 3.2-4 minutes per iteration);
sampling the flops would spread it over many small iterations, which may be what an ES-trained preflop above
needs (fresh flop strategies every few seconds instead of every few minutes). That is the hypothesis, not a
result of this package: the lossless game here has nothing above the flops, so it cannot tell (§4.2).

## 5. Conclusion and recommendation

**PCS runs on the GPU** (CUDA and Metal hybrids): the drawn device boards' river items run as an active list on
the existing kernels, all device state stays resident, and only the drawn turns' reach and values cross the
bus. Full width is unchanged bit for bit (S1-S3, CPU and hybrid, both platforms). On S3 the CUDA hybrid makes a
PCS iteration 3.2-4.5× cheaper than the CPU's, as estimated in mc15a.md §5.

**The GPU does not change MC15a's ranking.** It speeds every vector method up by a similar factor (S3: full
width 4.6×, PCS 3.2-4.5×; on S2 and on Metal the hybrid barely helps or loses), so GPU full width stays ahead
of GPU PCS (S3: 0.5% / 0.1% pot in 3.76 / 27.9 s against 6.78 / 32.3 s for the best GPU PCS),
exactly as CPU full width stays ahead of CPU PCS; mc15a.md's criterion 2 is not met on either backend. PCS on
any backend stays 18-3,000× ahead of ES (criterion 1).

**The many-flop game cannot change it, by construction, and paging does not rescue sampling.** In the K-flop
game nothing is decided above the flops, so it is K independent subgames and every method's time is a sum of
per-flop solves: "no crossover in compute" holds by construction there, and "flops sampled, full width below"
is each flop's own full-width solve in a weighted random order. The sweep confirms the per-flop picture from
K = 1 to K = 64 (time linear in K, the same ranking: full width first, flops sampled 0.87-1.77× of it,
turn × river draws below the flop 1.0-2.8× behind on the CPU, ES out of reach at 14-43% pot), and it cannot
show a crossover that would come from coupling. Memory is where K bites: full width over K flops needs all K
flops resident (about K = 110 on the box's 46 GB host, about 20-30 for the default device share of every flop
on the 12 GB GPU; at K = 64 the GPU's gain fell from 4.2× to 1.2×). Keeping only the drawn flop resident and
paging it per draw, measured at K = 64 (§4.3), costs 6.5× (CPU, from host memory) to 13× (GPU, over PCIe) the
resident runs: the GPU's transfers alone are 10× the training per draw, so even an ideal pager would only tie
with training every flop on 22% of the device. Host memory does not shrink by paging (every flop's state still
lives somewhere), and at K = 1,755 without abstraction that is 0.63-270 TiB depending on tree and ranges
(§4.4): nothing holds it, sampled or not.

**Recommendation for the HU postflop trainer.**

1. **Single-flop exact solving (the product's "Solve this spot", T0-T3 references): GPU full width (the
   engine's default hybrid) where a GPU is present, CPU full width otherwise.** PCS stays an engine option
   for benchmarks and tests (`ChanceSampling` on both solvers), not exposed in the product.
2. **Many independent flops** (solving a flop library, e.g. a precomputed solution database): solve them
   one after another at full width on the GPU; sampling across flops buys nothing when nothing above the
   flops couples them.
3. **The HU postflop of the blueprint (MC10)**, where the preflop couples all flops: the state must be
   bucketed (node × bucket, MC9), which removes the storage problem (the whole state fits the GPU, so no
   paging); train it with a vector trainer over the buckets (MC11b's bucket-tied mode) on the GPU. **Not ES**
   for the HU postflop (two to three orders of magnitude behind on every lossless measurement), ES for
   preflop and multiway as planned. Whether that trainer should **sample the flops and run full width below
   them** (one flop per iteration) or sweep all flops per iteration is **a hypothesis for MC11b to measure on
   the coupled game**, as MC15a stated it: it equals full width's compute (estimate §4.4: about 0.11-0.14 s per
   drawn flop on an RTX 5070 with full ranges and S3's tree, 6-8 hours per sweep-equivalent to 0.5% pot if
   the bucketed game converges like the lossless one) and would give an ES-trained preflop above fresh flop
   strategies one flop at a time rather than one sweep at a time, but this package measured it only where the
   flops are independent, where it is the same work in another order. Larger draws beat smaller ones below the
   flop at every K here (turn × river draws were 1.0-2.8× slower than full width below), which carries over to
   a coupled game only as MC15a's single-flop trend does.
4. **MC15 (the GPU PCS kernel) is done as far as the lossless engine goes**; what remains for the blueprint
   is the bucketed gather/scatter on the device and the flop-level draw in the MC10/MC11b trainer, which this
   package proposes to move into MC11b (§6 question 1; CUDA first, Metal after: Metal gains little on Apple
   silicon, §3.2).

What remains unmeasured: any coupled many-flop game (a decision above the flops), so which training order
suits the blueprint (MC11b); the bucketed game's convergence (MC11b); the coupling to an ES preflop (mc15a.md
§7 question 1); paging past host memory (to disk; not run, §4.3); and PCS with several flops per iteration
(`--flop-cards` > 1, available in the harness, not swept: with independent flops it is the same work as one
flop per iteration).

## 6. Open questions for the user

Answered by the user on 2026-12-08 (with mc15a.md §7), as far as noted below. Not pursued for now:
chance-sampled CFR and other sampler comparisons for multiway; three-handed preflop stays ES with an
abstracted postflop until the real use case can be measured.

1. **Accept the recommendation (§5)?** GPU full width for single-flop solving; for the blueprint's HU
   postflop a vector trainer over MC9's buckets on the GPU, below the ES preflop, with "flops sampled, full
   width below" against a sweep over all flops as a measurement for MC11b (not decided here). It folds MC15's
   remaining work (device gather/scatter for buckets, the flop-level draw) into MC11b / MC10 instead of
   keeping MC15 as a separate option.
   **Resolved as a leaning (user, 2026-12-08): heads-up postflop trained full width over MC9's buckets
   (MC11b's T0), with flop sampling only if memory forces it;** MC11b measures both before it is final. The
   GPU PCS kernel (MC15) stays an option, folded into MC11b.
2. **Large-memory alternative.** Lossless all-flop training is out of reach on any machine considered
   (0.63 TiB for the leanest tree measured, 13 TiB for S3's tree with full ranges), and paging a flop per draw
   costs 6.5-13× the training (§4.3). Is a lossless many-flop trainer (flop library on disk, flops paged per
   block of iterations) of interest at all, or is the bucketed
   blueprint plus exact per-flop re-solving (MC11) the intended split? This package assumes the latter.
3. **Metal.** The Metal hybrid takes 35% of the boards by default, gains at most 1.4× on S3 (0.9× to 0.5% pot)
   and loses 4-6× on S2;
   GPU PCS on Metal is in, tested and measured but has no use case beyond parity. Keep it at parity
   (default), or stop extending the Metal hybrid for training features?
4. **Sampling granularity in the blueprint:** one flop per iteration (measured here) or a block of
   iterations per drawn flop (cheaper to page, closer to sequential solving, staler for the preflop)? A
   choice for MC11b's measurement plan.
   **Follows from question 1 (2026-12-08):** it matters only if memory forces flop sampling; MC11b's
   measurement plan settles it then.

## 7. Merge notes

* Base: `mc/pcs-es-ab` (MC15a), merged in up to `3df21fe` (MC15a's fix round and its merge of main at
  `7d8d915`; merge commit `5bf4ef5`); MC15b must merge after MC15a, which main now holds (`287d23f`, merge of
  `mc/pcs-es-ab`; no later MC15a commits). `git merge-tree` of this branch with main at `287d23f` is clean
  after the fix round too.
* Files changed against MC15a: `include/gpusolver/solver_hybrid.hpp` (`HybridSolverOptions::sampling`,
  `advance_iterations`), `include/gpusolver/solver_cpu.hpp` (`advance_iterations`), `src/core/{cpu_engine.hpp,
  solver_cpu.cpp}` (the PCS plan shared with the hybrid: draw, per-board factors, the device boards'
  settling), `src/hybrid/{river_program.hpp,gpu_device.hpp,hybrid_solver_impl.hpp,resident_layout.hpp,
  host_device.*}`, `src/cuda/{kernels.h,launch.h,river_solve.cu,cuda_device.*}`,
  `src/metal/{shaders/river_solve.metal,metal_device.*}`; new `bench/pcs_multiflop.cpp`, `tests/
  test_hybrid_pcs.cpp`, `tools/mc15b/`; tests added to `tests/hybrid_suite.hpp`, `tests/test_solver_hybrid.mm`,
  `tests/cuda/test_cuda_hybrid.cpp`; `bench/CMakeLists.txt` (the multi-flop target and smoke tests),
  `tests/CMakeLists.txt` (one line). The fix round touched `src/core/solver_cpu.cpp` (the rewind, the
  settling on the pool), `src/cuda/cuda_device.hpp` (a comment), `bench/pcs_multiflop.cpp` (`--paged`),
  `tools/mc15b/run_multiflop.sh` (`--paged`), the three PCS test files and the documents.
* Overlaps with unmerged branches: `mc/mc6-backend` touches `tests/CMakeLists.txt` and
  `docs/design/preflop_scope.md`, `mc/mc7-preflop-browser` `docs/design/preflop_scope.md` (different
  sections: expect at most adjacent-line conflicts in §8). Checked after the fix round: `git merge-tree` with
  `mc/mc6-backend` (`a997261`) conflicts in `docs/design/preflop_scope.md` only (`tests/CMakeLists.txt`
  auto-merges); with `mc/mc7-preflop-browser` (`2373621`) and `mc/mc5-exact-refs` (`d577616`) it is clean. M1a (`mc/mc5-exact-refs`) and MC0b: no shared
  files. Any branch that changes the hybrid's river kernels or `RiverParams` (none open now) would conflict
  with the `active` list.
* The device kernels gain one branch on `RiverParams::active` (null at full width); the CUDA and Metal
  parameter structs grew by the list pointer / buffer slot.

## 8. Review fix round (2026-12-08)

The adversarial review of `a81b017` found no blocker, two major findings about the many-flop claims, two
minor ones (one a real bug) and seven nits. Each was checked against the code first.

| # | Finding | Done |
|---|---|---|
| 1 (major) | The many-flop conclusions overreach: with nothing decided above the flops, "no crossover in compute" holds by construction and "flops sampled, full width below" is each flop's own full-width solve in a weighted random order; recommending it for the coupled blueprint rests on no coupled measurement | Accepted. §4.2 now says what the game can and cannot show; §4.3, §5 item 3, §6 and preflop_scope.md §3.9, §7, §8, §9.1 #13 (and mc15a.md's pointer) keep "flops sampled, full width below" as the hypothesis for MC11b to measure on the coupled game, as MC15a had it |
| 2 (major) | No K where only sampling fits; paging argued at an assumed 25-50 GB/s, too optimistic | Measured. `pcs_multiflop --paged` trains "flops sampled, full width below" with one engine at a time (built per draw, loaded from a host copy of the flop's arena, trained, saved back, destroyed; bit for bit the resident run, checked on the Mac on CPU and Metal); K = 64 on the box's CPU and CUDA hybrid (§4.3). Paging per draw costs 131 ms on the CPU and 222 ms on the GPU against 20 / 4.6 ms of training: 6.5× / 13× the resident runs to 1% and 0.5% pot; on the GPU the shard transfers alone (about 47 ms, 16-18 GB/s) are 10× the training, as the review estimated. §4.3, §5 and §6 corrected. A run past the host memory (K ≥ 128: 45 GiB of arena copies on a 46 GB machine) would need disk paging, 0.36 GiB written per draw (several TB per run on the box's SSD): not done; the per-draw costs measured at K = 64 do not depend on K |
| 3 (minor, bug) | `set_iterations` on a sampled hybrid set both stamps of every board: the settling discounted CPU boards in its device-board pass and device boards twice on zero-copy devices | Fixed (`pcs_rewind`: device boards on `board_stamp`, their instance stamps 0; CPU boards the reverse). Test `pcs_set_iterations_one` (host devices, Metal, CUDA): iterate 1, `set_iterations(1)`, iterate 40 equals iterate 41 bit for bit; it fails without the fix |
| 4 (minor) | The settling is slow: whole-shard round trip, one thread | The multiply runs on the CPU pool. Measured on S3 (CUDA): the settling is 0.63-0.68 s, of which the copy back is 0.48-0.50 s, the multiply 3-24 ms and the copy forward 0.14 s, so the pool saved only 0.02-0.18 s. The rest needs the multiply on the device (a CUDA kernel over the owed rows, and the resident test device's equivalent) or row syncs in both directions (only the host direction exists): not done in this round, as it is a new device entry point for 7-10% of a GPU PCS solve's time to 0.5% pot and changes no conclusion; a follow-up if GPU PCS is ever used beyond benchmarks |
| 5 (nit) | "Only the drawn turns' reach rows cross the bus" overstates: CUDA copies the part's turn span | Reworded (§1.1, `cuda_device.hpp`) |
| 6 (nit) | Inconsistent ratio ranges for flops sampled vs full width | One range from the table: 0.87-1.77× (CPU 0.95-1.43×, GPU 0.87-1.77×) |
| 7 (nit) | Full width's lead at 0.1% on S3 understated | §3.1: 1.16× on the check grid, 1.4× interpolated, 1.7× counting full width's 0.1005% at 17.9 s |
| 8 (nit) | Mixed units for the all-flop state | TiB throughout (647 GiB = 0.63 TiB) |
| 9 (nit) | §3 did not say construction is excluded | Stated, with `build_s` |
| 10 (nit) | The real-GPU equivalence test is loose (2% pot) and checks catch-up only through iteration 3 | Added `pcs_catch_up_matches_cpu` (host devices, Metal, CUDA): device boards redrawn after two or more missed iterations, rows within 1e-4 of the CPU's right after the redraw, from equal arrays (§2). The 2% bound of the existing test stays: it measures accumulated regret-matching divergence, which this new test sidesteps |
| 11 (nit) | Isomorphism off for every method in the multi-flop harness | Stated in §4.1 (7 monotone and 42 two-tone flops of the first 64; an estimated 1.3× or more full-width work saved; not re-run, full width leads anyway) |

**Re-measured.** The code changes alter no iterate (the settling's multiply is elementwise; the stamp fix only
affects a resumed solve): S3 GPU PCS re-run on the final code (2026-12-08 06:14-06:18, seed 1) gives the same
printed exploitability at every check as the first runs, 0.01-0.6 s sooner to the targets (§3.1). Full width
is unchanged bit for bit (S1-S3, CPU and hybrid, box, `solve --bits` against the `4b53459` baseline after the fix round's last code commit `4d13d9d`, 2026-12-08 07:26). Tests: macOS 77/77 pass, 9 skipped (as before; `354b1d3`, the same code for the Mac), `gpusolver_tests pcs` 24/24 on Metal; box 78/78 pass, 10 skipped, `gpusolver_cuda_tests` included (`4d13d9d`, after checking `nvidia-smi`: no other GPU process).

**Combined conclusion after the fix round.**

1. GPU PCS is correct and the same algorithm as CPU PCS: bitwise on the host devices, within 1e-4 per row of
   the CPU after catch-ups on Metal and CUDA, and a resumed sampled hybrid now continues bitwise.
2. Single-flop exact solving: full width wins on both backends (S3 GPU: 0.5% pot 1.8-1.9×, 0.1% 1.2-1.7×
   sooner than the best GPU PCS); mc15a.md criterion 2 is not met. PCS stays an engine option for benchmarks.
   PCS beats ES by orders of magnitude wherever both were measured.
3. Many independent flops: the measured game cannot show a compute crossover (independent subgames, by
   construction), and keeping one flop resident costs 6.5-13× the resident runs per draw (measured), so
   for a flop library the answer is full width one flop at a time.
4. The blueprint's HU postflop: bucketed state (fits the GPU, no paging) and a vector trainer on the GPU; not
   ES. Whether it samples the flops with full width below is MC11b's measurement on the coupled game, a
   hypothesis here as in MC15a.
