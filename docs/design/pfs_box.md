# postflop-solver against cpu and CUDA hybrid on the Linux box (results, 2026-12-06)

Until now postflop-solver ("pfs", b-inary/postflop-solver, the engine of Desktop Postflop) was timed only on
the M4 Pro (PLAN.md §0). The CUDA numbers in PLAN §0 compare `hybrid` with our own `cpu` only. This run times
all three on the same machine, the Linux box, with the PoC method (poc_bench.md), so the CUDA path has a
same-machine speedup against pfs.

## 1. Summary

Solve time to target (best responses and setup excluded), median of 3 runs (S4: 1 run), 16 threads for every
solver. "Best pfs" is the faster of fp32 and 16-bit compressed for each cell.

| Spot | Target | best pfs | `cpu` | `hybrid` | cpu vs pfs | hybrid vs pfs | hybrid vs cpu |
|---|---|---:|---:|---:|---:|---:|---:|
| S3 QsJh2d | 1% | 11.73 s (c16) | 11.92 s | 2.54 s | 0.98× | **4.61×** | 4.68× |
| | 0.5% | 17.33 s (c16) | 17.58 s | 3.73 s | 0.99× | **4.64×** | 4.71× |
| | 0.3% | 25.96 s (c16) | 26.15 s | 5.58 s | 0.99× | **4.65×** | 4.69× |
| S3 QsJh2h | 1% | 7.95 s (c16) | 7.89 s | 1.73 s | 1.01× | **4.58×** | 4.55× |
| | 0.5% | 12.29 s (c16) | 12.35 s | 2.97 s | 0.99× | **4.14×** | 4.16× |
| | 0.3% | 18.27 s (c16) | 18.62 s | 4.06 s | 0.98× | **4.50×** | 4.59× |
| S4 QsJh2h (1 run) | 1% | 97.7 s (c16) | 115.1 s | 20.2 s | 0.85× | **4.85×** | 5.71× |
| | 0.5% | 211.2 s (fp32) | 182.5 s | 40.4 s | 1.16× | **5.23×** | 4.52× |
| | 0.3% | 245.7 s (fp32) | 212.9 s | 46.5 s | 1.15× | **5.29×** | 4.58× |

* **The CUDA hybrid is 4.1–5.3× faster than Desktop Postflop's engine on the same machine** (solve time), and
  4.6–6.7× faster in the time a user waits, with checks (§4.2).
* **On this machine our `cpu` path only ties pfs** (0.98–1.01× on S3; 0.85–1.16× on S4). On the M4 Pro it
  was 2.1–2.75× faster. pfs runs at almost the same speed on both machines (3–9% slower per iteration on the
  box with fp32). Our `cpu` path runs 2.15–2.25× slower per iteration on the box (§5). The PoC criterion
  "cpu faster than pfs" does not hold on this machine.
* Root game values agree across all solvers. The largest gap is 0.0104% pot, on S3 QsJh2h between hybrid and
  pfs fp32, whose final states are 33 iterations apart. On S3 QsJh2d and S4 the gap is at most 0.0034%. The
  driver's correctness checks passed (§4.4).
* The three S3 runs of each cell agree within 0.35%, so the min-of-runs speedups equal the medians to two
  digits.

## 2. Machine and builds

| | |
|---|---|
| Machine | Ryzen 7 9700X (Zen 5, 8 cores / 16 threads, AVX-512), RTX 5070 (12 GiB, sm_120, driver 580.196.11), 46 GiB RAM, Ubuntu 24.04, Linux 7.0.0-44 |
| CPU frequency | amd-pstate-epp, governor `powersave`, EPP `balance_performance` (the box's default, not changed) |
| Ours | `bench/solve` from b7e1cce (eng/gpu-br: GPU best response, predicted check schedule), clang 18.1.3, CUDA 13.0 (V13.0.88), preset `linux-clang-cuda`, Release, Ninja, `-DCMAKE_CUDA_ARCHITECTURES=120`, `GPUSOLVER_NATIVE=ON` (`-march=native`); sha256 `a871dcf499abe85b` |
| pfs | postflop-solver 9d1509f, `tools/pfs_baseline/build_pfs.sh` from b7e1cce with `CUSTOM_ALLOC=1` (features `rayon custom-alloc`, `RUSTC_BOOTSTRAP=1`, `-C target-cpu=native`, our `pfs.Cargo.lock`), rustc 1.95.0; `poc_flop` sha256 `6bdee94299036811`; RESULT `alloc=custom` checked by the driver |
| Settings | pfs `RAYON_NUM_THREADS=16`; ours `--iso --threads 16`, CUDA defaults (GPU share 0.9 of the river boards, capped by VRAM to 0.865 on S4; 8 parts; device best responses) |

Everything ran from `~/gpusolver/pfsbox/` on the box: `src/` (git archive of b7e1cce), `build/`, `pfs/` (a
local clone of `~/gpusolver/pfs` at 9d1509f, built there), `poc/` (the driver, §3), `results/s3` and
`results/s4` (report.md, raw.csv, summary.csv, speedups.csv, meta.json, logs/).

## 3. Method and deviations from poc_bench.md

The method is the PoC's (poc_bench.md §2), run by `tools/poc/poc_run.py` from b7e1cce, copied to
`~/gpusolver/pfsbox/poc/` and patched for Linux. The copy is not committed. It keeps:

* the check rule: every 10 iterations, plus every iteration within 1.5× of the next target (`--check-rule
  fine` for ours; `poc_flop.rs`'s rule for pfs);
* solve time to the first check at or below each target as the headline, with best responses and setup
  excluded;
* a fresh process per run, and one 10-iteration warm-up per config;
* runs interleaved across configs, with the contender order rotated by one each round;
* the median of 3, with the min kept;
* the driver's RESULT validation and all of its cross-checks (EVs, iterations, time accounting, hybrid vs cpu
  best response, `cpu_util` outliers).

Deviations:

* **Linux patches to the driver.**
  * `/usr/bin/time -v` (GNU) instead of `-l`, parsed for real/user/sys time and peak RSS. There is no peak
    footprint on Linux.
  * The power source is "AC" (a desktop). There is no thermal-pressure guard (`pmset` and `notifyutil` do not
    exist on Linux).
  * Machine info comes from `/proc`.
  * New guard: before every timed run the driver also waits while any GPU compute process is listed by
    `nvidia-smi --query-compute-apps`. Our own processes never run between runs, so any process listed there
    is foreign.
  * The 1-minute load guard is kept at `LOAD_MAX` 2.5. The box idles at about 0.3. Every run started at a load
    of 2.18–2.49, which is our own previous run decaying.
  * No run waited on a foreign process or timed out on load. All 42 runs are `ok`, with no flags.
* **16 threads for everyone** (the PoC used 12 on the M4 Pro). pfs uses 15.9 busy cores (`cpu_util`), `cpu`
  15.3–15.9, and `hybrid` 10.8–13.4 (it waits on the GPU).
* **Two extra contenders, `cpu-pred` and `hybrid-pred`**: bench/solve with its default `--check-rule predict`.
  They are interleaved and rotated with the others and are used only for the user-visible table (§4.2). Their
  solve times and iterations equal the fine-rule runs' (same trajectory; at most 0.35% apart).
* **Times including checks.** Ours come from RESULT `w_<target>` (solve time plus best-response time up to the
  crossing). pfs's `poc_flop` prints no such key. For pfs, the time is its solve time at the crossing plus the
  number of checks up to and including the crossing (from its log) times its mean best-response ms per call.
  Its best-response cost varies little, so this estimate is close.
* **S4 QsJh2h: one run per contender**, as the brief asked. Both pfs variants were run, because c16 was the
  faster one on S3 while fp32 was the faster one on the M4 Pro at S4. fp32 wins at 0.5% and 0.3%, and c16 at
  1%. `cpu-pred` and `hybrid-pred` also ran once. The orchestrator's later request to skip them arrived after
  the S4 matrix had finished, so no further runs were made. pfs fp32 needs 11.6 GiB of peak RSS on S4; the box
  has 46 GiB.
* **Peak memory is RSS only.** The hybrid's device buffers are not in its RSS, so the table (§4.3) also lists
  each solver's own total: pfs `memory_usage()`, and our `mem_total_bytes` (arena, tables, workspaces and GPU
  buffers).

## 4. Results

### 4.1 Solve time (headline, PoC rule)

Per pfs variant (median (min); S4 single runs):

| Spot | Target | pfs fp32 | pfs c16 | `cpu` | `hybrid` | iterations pfs fp32 / cpu / hybrid |
|---|---|---:|---:|---:|---:|---|
| S3 QsJh2d | 1% | 13.63 (13.62) | 11.73 (11.72) | 11.92 (11.91) | 2.54 (2.54) | 77 / 77 / 77 |
| | 0.5% | 19.73 (19.70) | 17.33 (17.30) | 17.58 (17.55) | 3.73 (3.73) | 112 / 114 / 113 |
| | 0.3% | 29.50 (29.43) | 25.96 (25.94) | 26.15 (26.11) | 5.58 (5.58) | 168 / 170 / 169 |
| S3 QsJh2h | 1% | 9.07 (9.07) | 7.95 (7.94) | 7.89 (7.87) | 1.73 (1.73) | 82 / 82 / 81 |
| | 0.5% | 13.75 (13.75) | 12.29 (12.29) | 12.35 (12.34) | 2.97 (2.97) | 125 / 129 / 139 |
| | 0.3% | 24.43 (24.42) | 18.27 (18.25) | 18.62 (18.60) | 4.06 (4.06) | 223 / 195 / 190 |
| S4 QsJh2h | 1% | 116.86 | 97.66 | 115.08 | 20.16 | 154 / 177 / 139 |
| | 0.5% | 211.21 | 218.16 | 182.50 | 40.39 | 279 / 281 / 279 |
| | 0.3% | 245.65 | 255.76 | 212.90 | 46.45 | 325 / 328 / 321 |

pfs c16 needs a few more iterations than fp32 (S3 QsJh2d 171 against 168 to 0.3%; S4 385 against 325), but it
is 13–16% faster per iteration on the box.

Including setup (`t + build_s`; pfs 0.08–0.14 s, `cpu` 0.06–0.09 s, `hybrid` 0.36–0.81 s for CUDA context and
device buffers), the speedups are slightly lower for the hybrid:
* hybrid vs pfs: 3.98 / 4.19 / 4.34× (S3 QsJh2d), 3.84 / 3.72 / 4.16× (S3 QsJh2h), 4.67 / 5.13 / 5.20× (S4);
* cpu vs pfs: unchanged, 0.85–1.16×.

The driver's PoC criteria lines:
* S3 and S4: "cpu faster than best pfs in every cell: NO"; "hybrid at least 1.10× faster than cpu: YES".
* S3 cross-checks are all clean.
* S4 has one iteration WARN (cpu vs hybrid at 1%: 177 against 139). `cpu`'s exploitability rose from 1.17% at
  iteration 130 to 1.72% at 150 before it fell below 1% at 177. hybrid and pfs fell steadily, crossing at 139
  and 154. At 0.5% and 0.3% all three agree within 2%.
* The M4 PoC run shows the same late `cpu` crossing: 52.5 s / 302 ms ≈ 174 iterations, against pfs's ~153.

### 4.2 User-visible: time to target including checks

Solve time plus best-response time up to the crossing, median. Setup is not included (at most 0.8 s, see
§4.1). pfs has only the fine rule. Ours is shown under bench/solve's default predicted schedule and under the
PoC rule. The number of checks is in parentheses.

| Spot | Target | best pfs (fine) | `cpu` predict | `hybrid` predict | `cpu` fine | `hybrid` fine | cpu vs pfs | hybrid vs pfs | hybrid vs cpu |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| S3 QsJh2d | 1% | 14.19 c16 (19) | 12.61 (16) | 2.89 (16) | 12.73 (19) | 2.95 (19) | 1.13× | 4.91× | 4.37× |
| | 0.5% | 23.14 c16 (45) | 18.76 (27) | 4.31 (27) | 19.51 (45) | 4.68 (44) | 1.23× | 5.37× | 4.35× |
| | 0.3% | 37.34 c16 (88) | 27.85 (39) | 6.40 (38) | 29.88 (87) | 7.41 (85) | 1.34× | **5.84×** | 4.35× |
| S3 QsJh2h | 1% | 8.79 c16 (10) | 8.15 (10) | 1.89 (11) | 8.17 (10) | 1.93 (14) | 1.08× | 4.65× | 4.31× |
| | 0.5% | 15.59 c16 (39) | 12.90 (20) | 3.35 (27) | 13.49 (41) | 3.75 (55) | 1.21× | 4.65× | 3.85× |
| | 0.3% | 25.89 c16 (90) | 19.50 (31) | 4.61 (39) | 21.33 (98) | 5.43 (97) | 1.33× | **5.62×** | 4.23× |
| S4 QsJh2h | 1% | 115.39 c16 (30) | 119.71 (25) | 21.86 (19) | 124.43 (51) | 22.93 (31) | 0.96× | 5.28× | 5.48× |
| | 0.5% | 291.65 fp32 (134) | 191.22 (47) | 44.25 (43) | 203.57 (115) | 49.05 (97) | 1.53× | 6.59× | 4.32× |
| | 0.3% | 342.90 fp32 (162) | 223.85 (59) | 51.57 (57) | 237.80 (136) | 58.07 (130) | 1.53× | **6.65×** | 4.34× |

Speedup columns compare the best pfs with ours under predict.

Checks widen the gap, for two reasons:
* A pfs best response is expensive: 130 ms on S3 QsJh2d and 600 ms on S4. That is 3× our `cpu`'s and 6–7× the
  hybrid's device best response (§4.3).
* pfs checks more often: to 0.3% pot, the predicted schedule needs 55–68% fewer checks than the fine rule,
  with the same iterations.

The S4 hybrid predict number (51.6 s to 0.3%) equals eng_gpu_br.md §6.4's on the same commit.

### 4.3 Per iteration, best response, memory

| Spot | Contender | ms/iteration | best response ms/call | peak RSS GiB | solver's own total GiB | busy cores |
|---|---|---:|---:|---:|---:|---:|
| S3 QsJh2d | pfs fp32 | 175.6 | 130.9 | 2.74 | 2.81 | 15.9 |
| | pfs c16 | 151.8 | 129.3 | 1.41 | 1.44 | 15.9 |
| | `cpu` | 153.8 | 42.8 | 2.82 | 2.79 | 15.3 |
| | `hybrid` | 33.0 | 21.6 | 0.72 | 2.98 (GPU share 0.896) | 10.8 |
| S3 QsJh2h | pfs fp32 | 109.5 | 85.9 | 1.67 | 1.71 | 15.9 |
| | pfs c16 | 96.6 | 84.7 | 0.86 | 0.88 | 15.9 |
| | `cpu` | 95.5 | 27.6 | 1.75 | 1.72 | 15.5 |
| | `hybrid` | 21.4 | 14.2 | 0.55 | 1.88 | 11.1 |
| S4 QsJh2h | pfs fp32 | 755.9 | 600.3 | 11.60 | 11.87 | 16.0 |
| | pfs c16 | 664.3 | 590.9 | 5.93 | 6.05 | 16.0 |
| | `cpu` | 649.1 | 183.1 | 11.79 | 11.76 | 15.9 |
| | `hybrid` | 144.7 | 89.4 | 2.69 | 12.34 (GPU share 0.865) | 13.0 |

ms/iteration is the mean over all iterations of the run, including the first-touch page faults of fresh
storage (pfs fp32 pays them in iteration 1). The hybrid's host RSS is small because most of its arena lives
in device memory. Its total is about the same as `cpu`'s and pfs fp32's. pfs c16 halves pfs's memory.

The "unaccounted" time is wall time outside setup, solve and best responses. It is 0.12–0.25 s on S3 for
everyone, and 0.37–0.95 s on S4. The driver's accounting check is clean.

### 4.4 Correctness

Root game value `ev_oop` (chips, pot 55) under each run's final average strategy (every run stopped at or
below 0.3% pot), and `ev_oop + ev_ip = 55` within 3.4e-4:

| Spot | pfs fp32 | pfs c16 | `cpu` | `hybrid` | largest pairwise gap |
|---|---:|---:|---:|---:|---:|
| S3 QsJh2d | 21.37694 | 21.37666 | 21.37549 | 21.37602 | 0.0026% pot |
| S3 QsJh2h | 22.42155 | 22.42088 | 22.41905 | 22.41583 | 0.0104% pot (hybrid vs pfs fp32) |
| S4 QsJh2h | 22.22269 | 22.22292 | 22.22104 | 22.22125 | 0.0034% pot |

The three runs of a config give the same value to the printed digits. The predict runs give the fine runs'
values. Every pair is far inside the driver's rigorous bound `2 (e_a + e_b)` (about 0.66 chips = 1.2% pot at
0.3%) and its empirical 0.1% pot tolerance.

The one gap above 0.01% pot, S3 QsJh2h hybrid vs pfs fp32 (0.00572 chips), is between final states 33
iterations apart: pfs fp32 stopped at 223 and hybrid at 190. The other S3 QsJh2h pairs are below that:
* cpu vs pfs fp32: 0.0045%;
* hybrid vs pfs c16: 0.0092%;
* hybrid vs cpu: 0.0059%.

## 5. Box against the M4 Pro (PLAN §0)

| ms/iteration | M4 Pro (12 threads) | box (16 threads) | box / M4 |
|---|---:|---:|---:|
| pfs fp32, S3 QsJh2d / S3 QsJh2h / S4 QsJh2h | 161 / 104.5 / 734 | 175.6 / 109.5 / 755.9 | 1.09 / 1.05 / 1.03 |
| pfs c16 (box only; fp32 was the M4's faster mode) | – | 151.8 / 96.6 / 664.3 | – |
| `cpu` | 68.5 / 43.5 / 302 | 153.8 / 95.5 / 649.1 | 2.25 / 2.20 / 2.15 |
| `hybrid` | 56.9 / 35.0 / 237 | 33.0 / 21.4 / 144.7 | 0.58 / 0.61 / 0.61 |

**pfs barely slows down on the box; our `cpu` path does.** On the M4 Pro, `cpu` beat pfs by 2.1–2.75× and
`hybrid` by 2.45–3.4×. On the box, `cpu` ties pfs (0.85–1.16×) and `hybrid` beats it by 4.1–5.3×.

The box's `cpu` and `hybrid` numbers match the earlier box measurements:
* S3 QsJh2d `cpu` 11.92 / 17.58 / 26.15 s and hybrid 2.54 / 3.73 / 5.58 s here, against 11.97 / 17.65 /
  26.24 s and 2.55 / 3.73 / 5.58 s in PLAN §0;
* S4 hybrid 144.7 ms/iteration, against 144.8.

So the change is in the comparison, not in our binary.

Why pfs keeps its speed was not profiled here. The likely reason is how memory-bound each solver is
(*measured since, for our side:* the `cpu` path is DRAM-bandwidth bound on the box, 47.9 of about 48 GB/s;
see eng_cpu_x86.md):
* Our `cpu` path streams its arena with wide SIMD kernels. Its 2.2× slowdown follows the memory system, as
  PLAN §0 already noted (M4 Pro unified memory against desktop DDR5).
* pfs does more work per byte (per-node scratch, less vectorized loops) and so depends less on memory
  bandwidth.
* pfs c16 beating fp32 by 13–16% per iteration on the box, but not on the M4 Pro, fits this: halving pfs's bytes helps only
  where bandwidth is short.

The consequence: on x86 desktops, the `cpu` path's lead over Desktop Postflop disappears. Making the cpu path
less bandwidth-bound (e.g. 16-bit storage as pfs does) is an open lever there.

## 6. Caveats

* One machine, and one day. S4 is a single run per contender. S3 runs were very repeatable (each cell within
  0.35% across its 3 runs).
* The box was not otherwise idle-guaranteed. The guards saw no foreign GPU process and no foreign load. The
  user's own jobs did not run during the measurement, as far as `nvidia-smi`, the load average and `cpu_util`
  show (all runs within 1% of their config's median busy cores).
* No CPU or GPU thermal monitoring (a desktop with no pressure API in the driver). Run-to-run spread gives no
  sign of throttling.
* 16 threads on 8 SMT cores, for everyone. Thread-count tuning (e.g. 8 threads for a bandwidth-bound solver)
  was not explored for either side. *Measured since for `cpu`:* 8 threads run at the same speed as 16 on the
  box (eng_cpu_x86.md §3.4); pfs is still untested.
* pfs's "including checks" times are estimated from its check count × its mean best-response cost (§3).
* Peak memory is RSS only. The hybrid's device memory is in the solver total, not measured from outside.
* The driver is a patched copy outside the repo (`~/gpusolver/pfsbox/poc/`). Its measurement logic is
  unchanged: the patches touch only machine guards, `time` parsing and the extra contenders.
