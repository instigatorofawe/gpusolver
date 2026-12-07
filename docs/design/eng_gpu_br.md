# GPU best response (results, 2026-12-06)

Package "GPU best response" (multiplatform.md §5.2 "Next", PLAN.md "next" row). Branch `eng/gpu-br` from main
391f5a5. Box: Ryzen 7 9700X (8C/16T Zen 5), RTX 5070 (sm_120, 48 SMs, 12 GiB), Ubuntu 24.04, clang 18,
CUDA 13.0, Release, `-DCMAKE_CUDA_ARCHITECTURES=120 -DGPUSOLVER_NATIVE=ON`. Mac: M4 Pro (12 cores), Metal.

## 1. Summary

* **CUDA evaluations on the resident shards.** Best responses (exploitability), `current_values`,
  `root_values` and `average_cfv` (the value pass) hand the GPU's river boards to the GPU, as training does:
  the river kernel has two evaluation instantiations (best response: the traverser takes the max over
  actions; average: the traverser plays the normalized cumulative strategy; the opponent plays the normalized
  cumulative strategy in both; nothing is updated). The device returns the per-hand river-root rows as in
  training, the CPU sums them in f64 and finishes the turn and flop, and solves the boards that are not on the
  GPU. No shard bytes move for an evaluation (`hybrid_host_device_evaluation_syncs_nothing`,
  `cuda_hybrid_device_evaluation_refs`, `cuda_hybrid_half_syncs`).
* **S3 QsJh2d hybrid: a best response 138-164 ms → 21.4-21.6 ms per call** (6.4-7.7×; `cpu`'s is 43 ms),
  ms/iteration unchanged (32.85 on both, §6.1).
* **Fewer checks near the target.** `CheckSchedule` (`src/session/check_schedule.hpp`) predicts the iteration
  where the target is reached from power-law fits of the checks since DCFR's last average restart (the last 4,
  and those extended back to span 20% of the iterations; slope less one standard error; the earlier prediction)
  and checks again after half the predicted distance, never past the last iteration before the next restart.
  Replayed on full trajectories of 17 runs (11 spots, `cpu` and CUDA hybrid) with four kinds of target sets
  (466 crossings), it reached every target at the same iteration as checking after every iteration, with 52%
  fewer checks (§5). That is measured on these runs and targets, not guaranteed. bench/solve uses it by default
  (`--check-rule predict`; the old rule is `--check-rule fine`), and JobCore near the target
  (`JobCoreOptions::predict_checks`; a time-sized batch ends at the predicted check).
* **S3 QsJh2d hybrid, wall time with checks to 1 / 0.5 / 0.3% pot: main 5.17 / 9.82 / 17.34 s → branch
  2.89 / 4.31 / 6.40 s** (2.71× to 0.3%; PoC rule on the branch: 7.42 s), same iterations. Hybrid vs `cpu` with checks to 0.3%
  pot: 1.73× on main → 4.36× (§6.2). S4 QsJh2h: a best response 569 → 89 ms, 0.3% pot with checks 120.4 →
  51.6 s (§6.4). Peak RSS drops (S3 2.06 → 0.78 GB, S4 7.57 → 2.68 GiB): the host copy of the GPU's boards is
  no longer touched.
* **Device results equal the CPU path** within 1e-5 × pot for totals (best responses, exploitability, values)
  and 5e-5 × pot per hand (§3); measured at most 1.7e-6 (tests) and 6.5e-8 (bench, S2/S3/R2 over whole solves).
  The CPU path (`gpu_evaluation = false`, `--cpu-eval`) is bitwise what main computes.
* **Metal unchanged** (bitwise vs main on S1, S2, S3 and R2, `--bits`), and evaluations stay on the CPU there:
  Metal's arena is unified memory, so a hybrid best response already costs what `cpu`'s does (no copy), and a
  device version would change Metal's evaluation bits (§7).

## 2. Design

### 2.1 Kernel (CUDA)

`river_train_kernel<L, Raked, M>` gains a mode parameter `M` = `GsRiverParams::mode` (`kernels.h`;
`RiverParams::mode` in `river_program.hpp`, formerly `pad0`, so the 64-byte layout is unchanged):

| Mode | Opponent nodes (top-down) | Traverser nodes (bottom-up) | Writes |
|---|---|---|---|
| `GS_CUDA_RIVER_TRAIN` (0) | regret matching on the regrets | `sum sigma cfv`, DCFR update | regrets, cumulative strategy, root row |
| `GS_CUDA_RIVER_AVERAGE` (1) | normalized cumulative strategy (uniform if all zero) | `sum sigma cfv`, sigma = normalized cumulative strategy | root row only |
| `GS_CUDA_RIVER_BEST_RESPONSE` (2) | normalized cumulative strategy | `max_a cfv_a` in action order (`o > c ? o : c`, CpuSolver's `(O > C).select(O, C)`) | root row only |

Each mode is its own instantiation (`if constexpr`), so the training kernel's code is what it was (ms/iteration
unchanged, §6.1). Terminals, chance-free river structure, rake and the per-item root rows are shared.
`river_max_threads` is the least over the three instantiations; occupancy (`river_blocks_per_sm`) is the
training variant's (the largest register count), so every mode runs with the training launch shape.
`launch_river_train` rejects `mode > 2`.

### 2.2 Engine and orchestration

* `RiverOffload::submit(int p, Mode mode)` (`cpu_engine.hpp`): the engine passes the traversal's mode.
  `CpuEngine::offload_eval` makes evaluation traversals (`Mode::kAverage`, `Mode::kBestResponse`) use the
  offload plan (slot 0 = the device's boards, summed from the device rows in f64; slots 1..S the CPU's
  segments) instead of the CPU plan. Statistics (`river_wall_ns`, work stats, `offload_traversals`) count
  training traversals only.
* `HybridSolver<Device>::Impl` (`hybrid_solver_impl.hpp`): a device that declares
  `static constexpr bool kEvaluationModes = true` (`CudaDevice`, `ResidentHostDevice`; documented in
  `gpu_device.hpp`) runs evaluations through `evaluate(f)`:
  * device path: push the halves the host wrote (`set_average_strategy`) to the device, fold the training
    traversals' timings, run `f` (the engine's evaluation, which submits evaluation traversals), wait for their
    records, and keep their device time, submissions and CPU waits out of the training statistics (`eval_trav`
    per completion-ring slot; `eval_exec_ns`, `eval_submissions`, `eval_wait_ns` subtracted in `stats()`);
  * CPU path (`gpu_evaluation = false`, or a device without evaluation modes, e.g. Metal): sync the
    cumulative half to the host and run on the CPU plan, as on main.
* `HybridSolverOptions::gpu_evaluation` (default true), `HybridSolver::set_gpu_evaluation(bool)`,
  `gpu_evaluation()` (`include/gpusolver/solver_hybrid.hpp`). Accessors that need host data still sync:
  `average_strategy` (cumulative half), `current_strategy` (regrets), `arena()` (both, e.g. saving `.isol`).
* `ResidentHostDevice` (`host_device.cpp`, the CPU model of a resident device): runs the three modes, and
  poisons its host shards only for training submissions, so a test sees any read of a stale host copy.
* Metal: `MetalDevice` declares no evaluation modes; its path is the CPU path, bitwise as before.

## 3. Comparison rule

Device evaluations are not bitwise equal to the CPU path on CUDA: the node arithmetic is the CPU's (same
operations, same order, IEEE f32, `-fmad=false`), but the terminal (showdown / fold) sums round differently in
the last bits, as they do in training. With `ResidentHostDevice` (CPU terminal code) they are bitwise equal
(`hybrid_host_device_evaluation_matches_cpu_path`, `..._full_offload_is_cpu_bitwise`).

The rule (`EvalDiff::within`, `tests/hybrid_suite.hpp`), in pot units:

* totals (best-response values, exploitability, `current_values`): |device − CPU path| ≤ 1e-5 × pot;
* per-hand rows (`root_values` EVs, `average_cfv` rows of both players): ≤ 5e-5 × pot;
* `ResidentHostDevice` and Metal (evaluations on the CPU there): bitwise.

Why absolute in pot units: exploitability is a small difference of two large best-response sums, so a
tolerance relative to the exploitability tightens as the solve converges while the rounding of the sums does
not. Values are bounded by the stack (S2: stack 940 on pot 120, 7.8 × pot), f32 has 24 bits: a sum of a few
hundred terms of size ≤ 8 × pot rounds at ~1e-6 × pot. Measured: at most 1.7e-6 (totals) and 4.1e-6 (per-hand)
× pot in the tests, both on the second iteration of S2 (large early values); late in solves ~1e-8 (§6.3).

## 4. Tests

| Test | Where | Checks |
|---|---|---|
| `device_evaluation_matches_cpu_path<H>(tol)` | `tests/hybrid_suite.hpp` | spots: turn Ks7s2s5h (iso), raked deep turn QsJh2h8d (wide ranges, no iso, a written pseudo-random average strategy), flop QsJh2d (iso); f 0.5 and 1.0; iterations 1, 8, 40: BR, exploitability (raked: mean BR gain over `current_values`), `current_values`, `root_values`, `average_cfv`, device vs CPU path per §3 |
| `hybrid_host_device_evaluation_matches_cpu_path` | `test_hybrid_host.cpp` | the suite on `ResidentHostDevice`, tolerance 1e-9 (observed bitwise) |
| `hybrid_host_device_evaluation_full_offload_is_cpu_bitwise` | `test_hybrid_host.cpp` | f = 1, one river segment: bitwise vs `CpuSolver` |
| `hybrid_host_device_evaluation_syncs_nothing` | `test_hybrid_host.cpp` | 0 shard bytes to the host for BR / values / `average_cfv`; `average_strategy` still syncs; `set_average_strategy` is pushed before a device evaluation; statistics exclude evaluation traversals (`traversals`, `command_buffers`, `gpu_exec_s`, `gpu_busy_s`, `cpu_wait_s` unchanged by `exploitability()` / `root_values()`) |
| `solver_hybrid_device_evaluation_stays_on_cpu` | `test_solver_hybrid.mm` | Metal: `gpu_evaluation()` false, bitwise |
| `cuda_hybrid_device_evaluation_matches_cpu_path` | `tests/cuda/test_cuda_hybrid.cpp` | the suite on CUDA, 1e-5 |
| `cuda_hybrid_device_evaluation_refs` | `tests/cuda/test_cuda_hybrid.cpp` | S2 and R2 (`GPUSOLVER_PFS_REF_DIR`), f 0.5 / 1.0, iterations 2 / 30 / 200; within the rule; no shard bytes moved |
| `cuda_hybrid_half_syncs` | `tests/cuda/test_cuda_hybrid.cpp` | per-half syncs with `gpu_evaluation = false` (as before), and 0 bytes with it on |
| `cuda_hybrid_iterate_reuses_resources_and_stats` | `tests/cuda/test_cuda_hybrid.cpp` | `stats()` (traversals, command buffers, GPU exec / busy, `cpu_wait_s`) unchanged by `exploitability()` / `root_values()` |
| `fixed_profile_equals_cpu` | `tests/hybrid_suite.hpp` | CPU path bitwise vs `CpuSolver`; device path within 1e-5 (BR) / 5e-5 (EVs) × pot |
| `api_check_schedule_predicts_power_law` | `tests/api/test_session.cpp` | `CheckSchedule`: exact on a power law, restart window, window extended to a 20% span, R1's noisy plateau (step 1, not 4), step share and cap, flat / rising / nearly-flat fits |
| `api_check_schedule_stops_before_a_restart` | `tests/api/test_session.cpp` | the step ends at iteration 4^k before a restart; bench/solve's loop on S1's trajectory (0.7 / 0.5% pot) reaches both at the fine rule's 52 / 63 (the first version: 80), 14 checks against 18 |
| `api_job_core_predicted_check_ends_the_batch` | `tests/api/test_session.cpp` | JobCore on S1's trajectory, batches of 8: stops at 63, not 81 |

S3 is too large for the tests' 1 GiB device budget; S1 is a river root (no GPU); both are covered by
`bench/solve --compare-eval` on the box (§6.3), which evaluates every check on both paths.

## 5. Check schedule

**Problem.** The PoC rule (poc_flop.rs; bench/solve before this package) checks every 10 iterations and after
every iteration once the exploitability is ≤ 1.5 × the next target. On S3 QsJh2d that is 85 checks for
1 / 0.5 / 0.3% pot, against 169 iterations; at 21.5 ms per check (an iteration is 33 ms) that is still 1.8 s
of a 7.4 s run.

**Rule** (`CheckSchedule`, `src/session/check_schedule.hpp`). After each check near the target, fit
log(exploitability) = a + b log(iteration) by least squares over the checks whose iteration is after DCFR's last
average restart, in two windows:

* near: the last 4 checks (they see a recent change of pace);
* wide: the same extended back until the last / first iteration is ≥ 1.2 (less noise; all there are since the
  restart if they do not reach that).

In each, with 3 or more checks take one standard error off the slope (b − SE(b)) and draw the line through the
last check; predict where it reaches the next open target. The earlier of the two predictions counts (a window
without a decreasing fit is ignored if the other has one). Check again after max(1, floor(0.5 × (crossing −
done))) iterations, at most `check_every`, and never past iteration 4^k, the last before the next restart; after
every iteration when neither fit decreases (fewer than 2 points, slope ≥ 0 after the margin) or ≤ 2 iterations
are predicted to be left.

**The restart.** The default `DcfrParams` restart the average strategy at iteration indices 1, 4, 16, 64, 256,
... (`reset_at_powers_of_4`, pfs's behaviour); the exploitability jumps right after (S1: 0.4306% pot after 64
iterations, 3.6940% after 65; S3 QsJh2d: 1.2147% after 64, 2.7159% after 65). Two consequences:

* checks before the last restart do not describe the trend after it, so the fits start after it;
* a check after the jump cannot see a crossing just before it, so the step stops at iteration 4^k. Without
  that cap (the first version of this package) S1 with targets 0.7 / 0.5% pot checked at 60 (0.5845), stepped
  to 65 (3.6940) and found 0.5% pot at 80 instead of 63 (review finding; `api_check_schedule_stops_before_a_restart`
  replays it).

**Noisy and changing trends.** The trajectories are not power laws between restarts: they have plateaus, noise
of a few percent per iteration, and faster stretches after a plateau. The first version fitted the last 4
checks only. Four checks 1 iteration apart in a noisy stretch fit a nearly flat line, predict a far crossing,
and the step jumped to `check_every` while the exploitability was within 1.2× of the target (R1 at 1.5% pot:
1.859 / 1.913 / 1.865 / 1.789 at 30-33, next check at 40; the fine rule reads 1.436 at 36). The wide window
and the standard-error margin fix that (the next check is at 34), but a wide window alone reaches back into a
plateau when the trend speeds up after it: on the CUDA hybrid Kh8h3h deep it predicted 0.3% pot at ~361 from
the checks 283-340 and checked at 350, while the near window (317-340) predicts ~347, the fine rule's crossing.
Hence both windows, the earlier prediction.

**Choice and measurement.** A simulator (bench/solve's check loop with `CheckSchedule`) replayed the rule on
full trajectories recorded on the box with a check after every iteration (`--check-every 1 --check-rule
fine`), 17 runs: on `cpu` S1, R1 (river), S2, R2 (turn), S3 QsJh2d / QsJh2h, Td9d6h, Ah7c2d, Kh8h3h deep (the
review's flops); on the CUDA hybrid S2, R2, S3 QsJh2d, Td9d6h, Ah7c2d, Kh8h3h deep and two flops recorded only
after the rule was chosen, Ks7d2c and 9h8h7c (pot 55, stack 975, the review's sizes). Hybrid trajectories
differ from `cpu`'s in the last bits, enough to move crossings by an iteration. Target sets: 2 / 1.5 / 1 / 0.7
/ 0.5 / 0.4 / 0.3 / 0.2 / 0.15 / 0.1, 1 / 0.5 / 0.3, 1 / 0.5 / 0.3 / 0.1 / 0.05 and each of 3 … 0.03 alone,
keeping the targets a trajectory reaches at least 10 iterations before it ends: 466 crossings. "Late" =
reached at a later iteration than the fine rule (a check after every iteration once ≤ 1.5 × the next target).

| Variant (near window 4, safety 0.5) | Checks (fine rule: 12976) | Saved | Late crossings | Iterations late (sum / max) |
|---|---:|---:|---:|---|
| first version (no restart cap, near window only) | 5757 | 55.6% | 26 | 63 / 17 (S1 0.5% pot, 63 → 80) |
| + restart cap | 5798 | 55.3% | 26 | 47 / 7 |
| + restart cap + 1 SE margin | 5870 | 54.8% | 13 | 33 / 7 |
| + restart cap + step ≤ 2 within 1.25× of the target (review's suggestion) | 7139 | 45.0% | 3 | 9 / 7 |
| + restart cap, wide window only (span ≥ 1.2) | 6318 | 51.3% | 21 | 50 / 4 |
| + restart cap, wide window only + 1 SE margin | 6151 | 52.6% | 4 | 9 / 3 (e.g. Kh8h3h deep hybrid 0.3%, 347 → 350) |
| **+ restart cap, near and wide + 1 SE margin (chosen)** | **6257** | **51.8%** | **0** | 0 |
| chosen, margin 0.5 SE | 6183 | 52.4% | 1 | 1 / 1 |
| chosen, span ≥ 1.3 | 6345 | 51.1% | 0 | 0 |
| chosen, -1 (no decreasing fit) in either window wins (step 1) | 6299 | 51.5% | 0 | 0 |

On the two flops recorded after the choice (Ks7d2c, 9h8h7c; 56 crossings) no variant is late; the chosen rule
saves 56.8% of the checks there. So "no late crossing" is what these 17 runs and target sets show, not a
guarantee: a spot whose trend changes faster than 4 checks can follow can still be late, by at most the step
taken (≤ `check_every`, never across a restart).

Per run, checks fine / first version / chosen (late crossings of the first version in brackets; the chosen rule
has none). Flops on `cpu` were recorded to 0.1% pot, so their 10-target sets stop at 0.15:

| Run | 2 … 0.1 (10 targets) | 1 / 0.5 / 0.3 |
|---|---|---|
| S1 `cpu` | 92 / 37 (4: 1% 43 → 50, 0.5% 63 → 80) / 59 | 25 / 16 / 17 |
| R1 `cpu` | 83 / 47 (2: 1.5% 36 → 40, 0.15% 112 → 115) / 65 | 27 / 18 / 23 |
| S2 `cpu` / hybrid | 118 / 61 / 67; 127 / 64 / 73 | 23 / 21 / 21; 23 / 19 (1: 0.3% 86 → 87) / 21 |
| R2 `cpu` / hybrid | 84 / 54 / 61; 84 / 51 (1: 0.15% 92 → 93) / 60 | 15 / 12 / 12; 14 / 11 / 11 |
| S3 QsJh2d `cpu` (to 0.2) / hybrid | 121 / 53 / 59; 196 / 68 / 73 | 87 / 38 / 39; 85 / 38 / 38 |
| S3 QsJh2h `cpu` (to 0.3) | 137 / 49 (1: 0.4% 104 → 105) / 60 | 98 / 28 / 31 |
| Td9d6h `cpu` / hybrid | 172 / 65 / 69; 242 / 83 / 105 | 56 / 29 / 30; 59 / 28 / 28 |
| Ah7c2d `cpu` / hybrid | 257 / 90 (1: 0.5% 121 → 123) / 101; 419 / 116 (1: 0.5% 121 → 122) / 125 | 83 / 42 / 40; 81 / 37 (1) / 40 |
| Kh8h3h deep `cpu` / hybrid | 364 / 98 (1: 0.4% 317 → 320) / 138; 463 / 118 (2: 1% 162 → 163, 0.4% 317 → 318) / 153 | 192 / 56 / 65; 179 / 49 (1) / 57 |
| Ks7d2c hybrid | 310 / 91 / 98 | 59 / 31 / 32 |
| 9h8h7c hybrid | 258 / 89 / 93 | 57 / 33 / 33 |

The chosen rule costs about 9% more checks than the first version (6257 against 5757) and saves about half of
the fine rule's. bench/solve reproduces the simulation: on the Mac S1 / R1 (`cpu`) and R2 (hybrid, Metal) with
the 10 targets reach every target at the fine rule's iteration or earlier (S1: 2% and 1.5% at 35 / 36 against
40 / 40: above 1.5 × the target the fine rule checks only every 10 iterations), with 59 / 65 / 55 checks
against 92 / 83 / 76; the box runs are in §6.5.

**Where.** bench/solve `--check-rule predict` (default) / `fine` (the PoC rule; `tools/poc/poc_run.py` pins
it, so PoC comparisons keep their rule) and `--predict-safety S` (default 0.5). bench/solve also prints
`wall_s` and `w_<target>` (solve time plus checks to the target). JobCore: near the target it measures only
when the prediction says so (`JobCoreOptions::predict_checks`, default true; a new Go target measures at
once), on top of the existing 10% measurement budget, so a GUI solve spends less of its budget on best
responses and stops closer to the crossing. Near the target a time-sized batch (`batch_ms`) ends at the
predicted check (review fix): a check that waited for the batch's end would be late by the rest of the batch
and could fall after a restart. `api_job_core_predicted_check_ends_the_batch` runs JobCore on S1's trajectory
with batches of 8 iterations: it stops at 63 (0.4516 ≤ 0.5% pot); without the batch end, or with
`predict_checks = false` (a check after every batch, the rule before this package), the batches end at 57 and
65 and it stops at 81. `fixed_batch` (fixtures, tests) keeps exact batches; the C7 fixture dumps are unchanged
(`fixed_batch = 10 = check_every`: every batch is measured anyway).

## 6. Measurements (box)

Before every run the script checked `nvidia-smi --query-compute-apps`: no other process on the GPU. Runs
interleaved main 391f5a5 / branch, three rounds; S3 QsJh2d = `tests/data/pfs_ref/S3.pfsref`, 16 threads,
defaults (f = 0.9 on CUDA). main's wall time to a target = its solve time to the target plus its checks up to
the target × its mean ms per check (main prints no wall time; the branch's `--cpu-eval --check-rule fine` run,
which is main's arithmetic, prints it and agrees within 0.1 s).

### 6.1 Per iteration and per check (S3 QsJh2d, `--max-iters 50 --check-every 10`)

ms/iteration over iterations 10-50 (first 10 with page faults excluded), best response ms per call (5 calls),
three rounds:

| | ms/iteration | best response, ms per call |
|---|---|---|
| main hybrid | 32.85 / 32.83 / 32.83 | 164.1 / 163.5 / 164.8 |
| branch hybrid | 32.85 / 32.85 / 32.85 | **21.4 / 21.4 / 21.4** |
| main `cpu` | 153.98 / 154.05 / 154.12 | 43.1 / 43.2 / 44.1 |
| branch `cpu` | 154.27 / 153.95 / 153.98 | 43.5 / 42.7 / 43.1 |

ms/iteration does not regress (hybrid +0.01 ms, within the rounds' spread; `cpu` equal). A hybrid best response
is 7.7× faster than main's (which syncs the 1.3 GB cumulative half back first) and 2× faster than `cpu`'s.
Peak RSS of the hybrid falls from 2.06 GB to 0.78 GB (S3, whole solve): the host copy of the GPU's boards is
never touched.

**Training statistics without the evaluations (review fix).** The first version kept evaluation traversals out
of `traversals`, `command_buffers`, `gpu_exec_s` and `gpu_busy_s`, but `cpu_wait_s` (and bench/solve's
`gpu_wait` / `cpu_idle`, derived from it) still counted the CPU's waits for the device's evaluation traversals:
with 5 best responses gpu_wait 0.161-0.163 against main's 0.130, training unchanged. `evaluate()` now subtracts
the waits during an evaluation (`eval_wait_ns`). Same command, after the fix (16 threads, `--max-iters 50
--check-every 10`, 5 best responses), three interleaved rounds:

| | waiting (s) | pool idle | gpu_wait | cpu_idle | ms/iteration |
|---|---|---|---|---|---|
| main hybrid | 3.180 / 3.201 / 3.193 | 21.1 / 21.5 / 21.3% | 0.1286 / 0.1291 / 0.1292 | 0.2111 / 0.2145 / 0.2125 | 33.05 / 33.10 / 33.09 |
| branch hybrid (device evaluations) | 3.202 / 3.201 / 3.190 | 21.4 / 21.5 / 21.4% | 0.1292 / 0.1290 / 0.1286 | 0.2140 / 0.2150 / 0.2142 | 33.10 / 33.11 / 33.19 |
| branch hybrid `--cpu-eval` | 3.224 / 3.210 / 3.227 | 21.5 / 21.4 / 21.5% | 0.1302 / 0.1299 / 0.1302 | 0.2146 / 0.2137 / 0.2153 | 33.08 / 33.03 / 33.07 |

The device-evaluation run's statistics now equal main's and the `--cpu-eval` run's within the rounds' spread
(before the fix: 3.996 s waiting, gpu_wait 0.161). `hybrid_host_device_evaluation_syncs_nothing` (fails
without the fix) and `cuda_hybrid_iterate_reuses_resources_and_stats` check that `cpu_wait_s` does not change
across `exploitability()` / `root_values()`. (ms/iteration in this session's rounds is 33.0-33.2 on main and
the branch alike, against 32.85 in the rounds above: the box's load differed.)

### 6.2 Wall time to target with checks (S3 QsJh2d)

Solve to 0.3% pot with the default targets (1 / 0.5 / 0.3), three rounds; seconds to 1 / 0.5 / 0.3% pot
including the checks up to it. The rounds agree within 0.03 s, so one row each. Re-run after the review fixes
(final check schedule; main / branch predict / branch fine interleaved, three rounds): main 17.34-17.36 s
(5.57-5.58 s solve, 85 checks at 138.6-138.8 ms), branch predict 6.400 / 6.401 / 6.403 s with 38 checks,
branch fine 7.416 / 7.419 / 7.420 s, the same iterations; the table's rows stand. The `cpu` predict row is the
final rule's single run (39 checks; the first version: 38, 27.83 s).

| Run | Checks | ms per check | Iterations | Solve only (s) | **Wall with checks (s)** |
|---|---:|---:|---|---|---|
| main hybrid (PoC rule) | 85 | 138.3-138.5 | 77 / 113 / 169 | 2.54 / 3.73 / 5.58 | 5.17 / 9.82 / 17.34 |
| branch hybrid, `--cpu-eval --check-rule fine` (main's work) | 85 | 138.6 | 77 / 113 / 169 | 2.54 / 3.73 / 5.58 | 5.28 / 9.89 / 17.35 |
| branch hybrid, `--check-rule fine` | 85 | 21.6 | 77 / 113 / 169 | 2.55 / 3.73 / 5.58 | 2.95 / 4.68 / 7.42 |
| **branch hybrid (default: predict)** | **38** | 21.6 | 77 / 113 / 169 | 2.54 / 3.73 / 5.58 | **2.89 / 4.31 / 6.40** |
| main `cpu` (PoC rule) | 87 | 43.1 | 77 / 114 / 170 | 11.93 / 17.60 / 26.19 | 12.75 / 19.54 / 29.94 |
| branch `cpu` (predict) | 39 | 43.2 | 77 / 114 / 170 | 11.95 / 17.63 / 26.22 | 12.64 / 18.79 / 27.91 |

* Hybrid, main → branch: **17.34 → 6.40 s to 0.3% pot (2.71×)**; 2.34× from the device best response alone
  (PoC rule, 7.42 s), 1.16× more from the schedule. Every target is reached at the same iteration.
* Hybrid vs `cpu` with checks to 0.3% pot: 1.73× on main (29.94 / 17.34) → **4.36×** on the branch (27.91 /
  6.40); best responses excluded it is 4.69× on both.
* Checks are now 13% of the hybrid's wall time (0.82 of 6.40 s), against 68% on main.

### 6.3 Device vs CPU path over whole solves (`bench/solve --compare-eval`)

Every check evaluated on both paths (`set_gpu_evaluation`); maxima over the solve of |device − CPU| / pot:

| Spot | f | Checks | Best response | Exploitability | Root EVs (per hand) | Iterations to targets |
|---|---:|---:|---:|---:|---:|---|
| S2 (turn) | 0.5 | 46 | 4.9e-8 | 3.4e-8 | 2.5e-7 | 40 / 59 / 85 / 158 / 245 |
| S2 | 0.9 | 45 | 6.5e-8 | 6.2e-8 | 3.2e-7 | 40 / 59 / 87 / 158 / 245 |
| S2 | 1.0 | 45 | 6.2e-8 | 5.6e-8 | 2.9e-7 | 40 / 59 / 85 / 158 / 243 |
| S3 QsJh2d | 0.5 | 38 | 1.4e-8 | 8.4e-9 | 2.8e-7 | 76 / 109 / 164 |
| S3 QsJh2d | 0.9 | 38 | 2.3e-8 | 1.3e-8 | 2.8e-7 | 77 / 113 / 169 |
| S3 QsJh2d | 1.0 | 36 | 1.7e-8 | 1.3e-8 | 2.8e-7 | 76 / 111 / 164 |
| S3 QsJh2h | 0.5 | 42 | 8.0e-9 | 5.8e-9 | 1.4e-7 | 82 / 150 / 198 |
| S3 QsJh2h | 0.9 | 32 | 1.2e-8 | 9.0e-9 | 1.4e-7 | 81 / 140 / 190 |
| S3 QsJh2h | 1.0 | 29 | 1.1e-8 | 9.3e-9 | 1.4e-7 | 81 / 130 / 195 |
| R2 (raked turn) | 0.5 | 34 | 2.4e-8 | 6.7e-9 | 1.9e-7 | 40 / 50 / 60 / 116 / 170 |
| R2 | 0.9 | 35 | 3.7e-8 | 1.6e-8 | 1.9e-7 | 40 / 50 / 59 / 115 / 170 |
| R2 | 1.0 | 30 | 3.0e-8 | 8.3e-9 | 2.5e-7 | 40 / 50 / 60 / 116 / 170 |
| S1 (river root) | – | – | no GPU boards: CPU path (`gpu_eval=0`) | | | 43 / 63 / 90 / 148 |

Early (iteration 10), mid and late checks are all far inside §3's rule (e.g. S2 f = 0.5: 6.3e-9 at 10, 1.6e-8 at
30; S3 QsJh2d f = 0.9: 2.3e-9 at 10, 1.1e-8 at 169). The fraction changes which boards the GPU trains (training
differs in the last bits between GPU and CPU), hence the slightly different iteration counts per f, as on main.

### 6.4 S4 QsJh2h (large flop, VRAM-capped)

`--board QsJh2h --pot 55 --stack 975 --flop-bet 33%,75% --flop-raise 3x --turn-bet 50%,100% --turn-raise 3x
--river-bet 50%,100% --river-raise 3x`, default targets, once each (f = 0.865, the memory budget's cap; arena
12.6 GB):

| Run | Checks | ms per check | ms/iteration | Iterations to 1 / 0.5 / 0.3 | Wall with checks (s) | Peak RSS |
|---|---:|---:|---:|---|---|---:|
| main hybrid | 130 | 568.6 | 144.89 | 139 / 279 / 321 | 37.8 / 95.6 / 120.4 | 7.57 GiB |
| branch hybrid, `--check-rule fine` | 130 | **89.4** | 144.77 | 139 / 279 / 321 | 22.9 / 49.1 / 58.1 | 2.68 GiB |
| branch hybrid (predict, first version) | 51 | 89.5 | 144.80 | 139 / 279 / 321 | 21.8 / 43.9 / 51.0 | 2.68 GiB |
| **branch hybrid (predict, final)** | **57** | 89.5 | 144.83 | 139 / 279 / 321 | **21.9 / 44.3 / 51.6** | 2.68 GiB |

S4 to 0.3% pot with checks: **120.4 → 51.6 s (2.33×)**; a best response 6.4× faster; ms/iteration unchanged. The
final schedule takes 6 more checks than the first version here (0.5 s), the same iterations.

### 6.5 Check schedule on the box (bench/solve, final rule)

The review's runs (targets 2 / 1.5 / 1 / 0.7 / 0.5 / 0.4 / 0.3 / 0.2 / 0.15 / 0.1, `--max-iters 1500`) and the
two later flops, `--check-rule fine` against the default predict; iterations to the targets equal on every
run (the predict run's `it_` = the fine run's), checks:

| Run | Fine | Predict, first version (review) | Predict, final | First version late |
|---|---:|---:|---:|---|
| S2 hybrid | 127 | 64 | 73 | – |
| R2 hybrid | 84 | 51 | 60 | 0.15% 92 → 93 |
| S1 `cpu` | 92 | 37 | 59 | 1% 43 → 50, 0.5% 63 → 80 |
| R1 `cpu` | 83 | 47 | 65 | 1.5% 36 → 40, 0.15% 112 → 115 |
| Td9d6h hybrid | 242 | 83 | 105 | – |
| Ah7c2d hybrid | 419 | 116 | 125 | 0.5% 121 → 122 |
| Kh8h3h deep hybrid | 463 | 118 | 153 | 1% 162 → 163, 0.4% 317 → 318 |
| Ks7d2c hybrid | 310 | – | 98 | – |
| 9h8h7c hybrid | 258 | – | 93 | – |
| S1 `cpu`, targets 0.7 / 0.5 | 18 | 12 (replayed in the test) | 14 | 0.7% 52 → 54, 0.5% 63 → 80 |

Every count equals the simulator's (§5). An intermediate rule (wide window only, the first fix) was late on
the box on Kh8h3h deep hybrid (0.3%: 347 → 350) and Ah7c2d hybrid (0.1%: 548 → 550), which led to the near
window.

## 7. Metal and the Mac

**Unchanged.** bench/solve `--bits` (every check's exploitability and the root values as hex floats, arena
hash) main 391f5a5 vs the branch (`--check-rule fine`, so the same checks), 8 threads: identical on S1 (hybrid
and `cpu`, 40 iterations, 4 checks), S2 (hybrid, 60 iterations, 14 checks), S3 QsJh2d (hybrid and `cpu`, 30
iterations) and R2 (hybrid, 60 iterations, 15 checks). Only the printed solve times differ.

**Decision: no Metal port.** Measured on the Mac (S3 QsJh2d, 12 threads, 30 iterations, 6 checks, three
interleaved rounds; the Mac was shared, load 5-8):

| | main hybrid | branch hybrid | branch `cpu` |
|---|---|---|---|
| ms/iteration | 63.7 / 63.5 / 61.8 | 61.8 / 62.2 / 69.2 | 79.3 / 78.0 / 80.2 |
| best response, ms per call | 50.4 / 54.8 / 52.1 | 47.5 / 52.0 / 62.5 | 49.2 / 50.9 / 52.9 |

On Metal the shards are the arena (unified memory, zero-copy): there is nothing to sync, and a hybrid best
response already costs what `cpu`'s does (~50 ms against ~63 ms per iteration). A device best response could
only move Metal's share of the river boards (f = 0.35) to the GPU in parallel with the CPU's, at most ~a third
of a check (~15 ms; with the predicted schedule ~0.6 s of a ~11 s solve to 0.3% pot), while it needs the
evaluation modes in `river_solve.metal` and changes Metal's evaluation results in the last bits, which this
package must not do. The predicted check schedule applies to Metal as is (bench/solve, JobCore): on S3 QsJh2d
it skips about 48 of 87 best responses (§5), ~2.4 s at ~50 ms each.

### Box test runs (branch head)

After the review fixes (f3d383b): `gpusolver_cuda_tests` 35/35 and `gpusolver_tests` 237/237 with the GPU (ctest 23/23, `GPUSOLVER_PFS_REF_DIR`
set, so `cuda_hybrid_device_evaluation_refs` ran S2 and R2); with `CUDA_VISIBLE_DEVICES=""` ctest 23/23 (the
CUDA tests report no device and skip); a `-DGPUSOLVER_ENABLE_CUDA=OFF` build ctest 22/22. No compiler
warnings on the box; on the Mac ctest 22/22 (`gpusolver_schema_validate` skipped as on main) and the only
warning is the linker's "ignoring duplicate libraries", which main has too.

## 8. Not done

* Metal evaluation modes (§7).
* Saving (`arena()`), `average_strategy` and `current_strategy` still sync shards to the host (they need host
  data); the value pass's `average_cfv` runs on the device, its `average_strategy` reads sync the cumulative half
  once.
* The device evaluation is not bitwise equal to the CPU path on CUDA (§3); making it so would need the CPU's
  terminal summation order on the GPU, which training does not have either.
* CUDA Graph replay (multiplatform.md §5.2 follow-up) was not attempted.
* JobCore's schedule was not timed in the GUI; its tests (fixtures, facade) pass unchanged.
* JobCore with `predict_checks = false` (the rule before this package) still measures after a whole
  time-sized batch near the target, so its check can be late by the rest of the batch and fall after a restart
  (S1's trajectory with batches of 8: 81 instead of 63). Pre-existing; the default (predict) ends the batch at
  the check.
* The check schedule's "no late crossing" is measured on 17 runs (§5), not proven; neighbouring parameters
  are late by 1 iteration on a few crossings.

## 9. Doc changes needed elsewhere (not edited here)

* **README.md** (Status, Linux and CUDA): "A best response copies back only the cumulative strategies now (S3:
  158 ms per call instead of 271)" → best responses run on the GPU's resident boards (S3: ~21.5 ms per call,
  138-164 ms on main), and S3 hybrid reaches 0.3% pot in 6.4 s wall time with checks (main 17.3 s, `cpu`
  27.9 s): 4.36× `cpu` with checks, against 1.73× on main ("1.17×" in mp_p4b_tuning.md predates the per-half
  syncs).
* **docs/PLAN.md**: the "next" row "GPU best response (§5.2)" → done (eng_gpu_br.md): device evaluations on
  CUDA, predicted check schedule, numbers of §1; CUDA Graph replay stays a possible follow-up.
* **docs/design/multiplatform.md** §5.2 Evaluation: the "Evaluation ... runs on the CPU over the whole arena.
  Before each evaluation, the shards are copied back" paragraph and the "Next ... GPU best-response package"
  bullet: on CUDA evaluations run on the resident shards (no copy), Metal's on the CPU (zero-copy); per-half
  syncs remain for strategy reads and `arena()`. §5.4 / the P4b and engine follow-up rows, wherever a best
  response is quoted at 158 ms or 271 ms. m6.md if it quotes check costs.
* **docs/design/jobcore.md** §3 (worker loop: "after every batch once the metric is <= fine_ratio x target")
  and **gui.md** E1-2 (exploitability schedule): add "and once the predicted check is due
  (`predict_checks`, check_schedule.hpp); a time-sized batch near the target ends at that check".
* **docs/design/poc_bench.md** (bench/solve flags): `--check-rule predict|fine` (default predict),
  `--predict-safety`, `--cpu-eval`, `--compare-eval`, RESULT keys `check_rule`, `wall_s`, `w_<target>`,
  `gpu_eval`, `eval_cmp_*`.
* `include/gpusolver/solver_hybrid.hpp` documents `gpu_evaluation` (done here).

## 10. Review findings (fixed on the branch)

| Finding | Fix | Verification |
|---|---|---|
| The predicted step could cross an average restart (index 4^k) and miss a crossing just before it (S1 0.5% pot: 63 → 80); JobCore the same | `CheckSchedule::step` stops at iteration 4^k (`next_restart`); JobCore ends a time-sized batch at the predicted check | `api_check_schedule_stops_before_a_restart` (S1's trajectory: 52 / 63, the first version 54 / 80), `api_job_core_predicted_check_ends_the_batch` (63; without the batch end 81); box §6.5 |
| `cpu_wait_s` (gpu_wait, cpu_idle) counted the device evaluations' waits | `evaluate()` subtracts the waits during an evaluation (`eval_wait_ns`) | the two stats tests check `cpu_wait_s` (the host test fails without the fix); box gpu_wait 0.129 on main and the branch (§6.1) |
| A nearly flat 4-check fit in a noisy stretch stepped to `check_every` near the target (R1 1.5%: 36 → 40; S1 1%: 43 → 50; several 1-3 iteration misses) | two windows (last 4; extended to a 20% span), slope less one standard error, the earlier prediction; claims re-worded as measured | simulator over 17 runs / 466 crossings: 0 late, 52% fewer checks than the fine rule (§5); box: every target at the fine rule's iteration on the 10 runs of §6.5; tests for R1's plateau and Kh8h3h's faster stretch |
