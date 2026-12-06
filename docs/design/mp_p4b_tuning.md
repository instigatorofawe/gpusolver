# P4b tuning: the CUDA hybrid on the RTX 5070 (results, 2026-12-06)

Package "P4b tuning" (multiplatform.md §8 P4b row: "timings vs cpu on that box"). Branch `p4b/tune` from main
68664f5. Box: Ryzen 7 9700X (8C/16T Zen 5), RTX 5070 (sm_120, 48 SMs, 12 GiB), Ubuntu 24.04, clang 18,
CUDA 13.0; Release build, `-DCMAKE_CUDA_ARCHITECTURES=120`.

## 1. Summary

| Spot | cpu, 16 threads | cpu, 8 threads | hybrid, old defaults | hybrid, new defaults | new vs cpu |
|---|---:|---:|---:|---:|---:|
| S3 QsJh2d (flop) | 154.1 ms/it | 151.5 | 104.6 | **32.80** | **4.70×** (4.62× vs cpu 8) |
| S3 QsJh2h (flop, iso) | 95.5 | – | – | **21.1** | **4.52×** |
| S4 QsJh2h (large flop, VRAM-capped f = 0.865) | 647 | – | – | **144.8** | **4.47×** |
| S2 QsJh2h8d (turn) | 0.191 | 0.203 | 0.48 (one round) | 0.355 (8 threads: 0.272) | **0.54×** (slower) |
| S1 (river root) | 0.018 | 0.018 | = cpu (no GPU) | = cpu | 1.0× |

S3 QsJh2d time to 1 / 0.5 / 0.3% pot exploitability (solve time, best responses excluded as in the PoC):
cpu 11.97 / 17.65 / 26.24 s vs hybrid **2.55 / 3.73 / 5.58 s (4.70 / 4.73 / 4.70×)**, same iterations within one
(77 / 114 / 170 vs 77 / 113 / 169). Including the 85 exploitability checks of the PoC rule, wall time is
30.0 s vs 25.5 s (1.17×): the hybrid's best response pays a 2.6 GB shard sync each time (§6).

**New CUDA defaults** (Metal unchanged: 0.35 / 4 parts / 128 threadgroups):

| Knob | Old (Metal's) | CUDA now | Where |
|---|---|---|---|
| `gpu_fraction` | 0.35 | **0.9** (`kDefaultCudaGpuFraction`) | `CudaDevice::kDefaultGpuFraction` |
| `gpu_parts` | 4 | **8** | `CudaDevice::kDefaultGpuParts` |
| `gpu_threadgroups` (per part) | 128 | **one wave**: SMs × blocks/SM for the kernel and its shared memory (144 on S3) | `CudaDevice::default_threadgroups`, `river_blocks_per_sm` |
| `gpu_threads`, `gpu_lanes` | 256, auto (4) | unchanged | – |
| output rows | device buffer + D2H copy per part | **kernel writes them to mapped pinned host memory** | `CudaDevice::upload_tables` / `submit` |
| shard syncs | one 64 MiB chunk at a time | **4 parallel lanes** (same 64 MiB) | `CudaDevice::Impl::transfer_shards` |
| CPU threads | all (16) | unchanged (8 is 1% faster on S3 at f = 0.875, equal at 0.9) | – |

None of these changes a value for a given fraction: parts, threadgroups and lanes leave every bit unchanged
(checked: identical exploitability traces across all shapes; `cuda_hybrid_defaults`), the mapped output is the
same bytes. The fraction changes which boards the GPU solves, so a different default fraction gives a
different (equally valid, deterministic) trajectory.

## 2. Method

* `bench/solve --ref tests/data/pfs_ref/S3.pfsref` (S3 QsJh2d), `--ref S2.pfsref` (S2, the git-ignored copy from
  `bench/data/pfs_ref/`), `--ref tests/data/pfs_ref/S1.pfsref`; S3 QsJh2h and S4 QsJh2h with PLAN §0's flags
  (pot 55, stack 975; S4 flop 33/75% + 3x, turn / river 50/100% + 3x). Iso on.
* **ms/iteration = steady state**: (solve time at the last check − at the first) / iterations between, with
  `--max-iters 50 --check-every 10` on S3 (40 iterations, the first 10 with page faults excluded),
  `--max-iters 410 --check-every 100 --targets 0.0001` on S2 (300), `--max-iters 1010 --check-every 250` on S1.
  Best responses are outside solve time (bench rule). Every run's exploitability checks were compared:
  identical across repeats, CPU thread counts and kernel shapes of one configuration.
* **Interleaving**: configurations of one question alternate within a round (A B C / A B C / ...), 3 rounds for
  every conclusion below (S4: 2 rounds; first baseline round: 1, repeated later with 3). Spread is the
  min-max range of the rounds; it was ≤ 0.5% almost everywhere (GPU-bound runs: ≤ 0.1 ms).
* **Load checks** (`check.sh`, before every batch and between rounds of the long ones): `nvidia-smi
  --query-compute-apps` (always empty: no other GPU process during the session), `uptime`, and a `top`
  snapshot for any non-gpusolver process above 30% CPU (none). The 1-minute load went up to 5-7 only from
  our own 16-thread runs (it decays slowly between batches); no foreign load was seen. Timed runs not under
  `nice`; builds under `nice -n 10`, `-j4`, never during a timed batch.
* **Budget**: 206 timed runs, 13.6 min of solve + best-response time in total; the 173 runs that used the GPU:
  4.7 min of solve and 5.7 min of best responses (mostly shard syncs). Plus two short `nsys` traces, one
  instrumented sync run and four `gpusolver_cuda_tests` runs. Timed batches 08:56-09:33.
* Raw logs: `~/gpusolver/p4b-tune/logs/runs.log` on the box.

## 3. Where the time goes (old defaults, S3 QsJh2d)

HybridStats at f = 0.35 (100 traversals): river level 52.0 ms per traversal, GPU busy **6.25 ms** (12% of
it), CPU pool idle 0.4%, start latency < 10 µs, submit 0.29 ms per traversal. The GPU was idle almost all the
time; the CPU did 1519 of 2352 boards.

* **CPU**: ~30 k river boards/s (77 ms per traversal for 2352 boards), and 8 threads are as fast as 16
  (151.5 vs 154.1 ms/it): the CPU solver is memory-bound on this box (P2b found the same; on the M4 Pro it is
  68.5 ms/it). Upper streets and reductions: ~0.5 ms per traversal.
* **GPU alone** (f = 1): 17.3-18.0 ms per traversal, **~130 k boards/s, 4.4× the CPU**. So the best split is
  f ≈ 0.8-0.9 (multiplatform.md §5.3 predicted "f > 0.5").
* **Kernel occupancy** (nsys, no ncu: profiling counters are admin-only on the box): 64 registers per thread,
  ~23 KB of dynamic shared memory per block on S3 (L = 4, 483 opponent hands) → 3 blocks of 256 threads per
  SM, 144 resident blocks.
* **Output rows** (nsys): each part copied its root cfv rows back, items × 1984 bytes: ~27 subtree roots per
  river board, so **~110 MB per traversal at f = 0.875** (13.5 MB per part of 8), at ~25 GB/s. §5.2's "S3: 833
  items ≈ 4.4 MB" counted boards, not (board, root) items. The copies overlap other parts' kernels, but each
  part's completion waits for its own copy, so the last part's copy was a tail on every traversal (§4.3).
* Shard sync for evaluation: §6.

## 4. Tuning

### 4.1 Fraction (old shape: 4 parts × 128 threadgroups, output copy)

One round over f (S3, 16 threads), ms/it: 0.35: 104.7, 0.6: 69.4, 0.7: 54.7, 0.8: 43.0, 0.85: 35.5, 0.9: 35.3,
1.0: 38.4. Below ~0.85 the CPU is the critical path (GPU busy < river level, no CPU wait), above it the GPU
(CPU pool waits: idle 7% at 0.85, 29% at 0.9, 90% at 1.0).

### 4.2 Kernel shape at f = 1 (GPU-only, so ms/it and GPU busy measure the GPU)

One round each: threadgroups per part 48 / 96 / 128 / 192 / 256 at 256 threads: 46.8 / 39.3 / 38.4 / 37.4 /
37.3 ms/it; 128 threads (96 / 192 / 384 blocks): 51.3 / 47.2 / 46.7; 512 threads (48 / 96): 41.2 / 39.5.
**256 threads stays.** Lanes 2 vs 4 at 192 blocks: 36.6 vs 37.4 (one round; values identical, the lane count
does not change the terminal sums); not pursued, 4 stays (the automatic choice). Threads per block do change
the values (the scans' summation order).

Parts × threadgroups, 3 rounds (ms/it, GPU busy per traversal):

| parts × tg | ms/it (3 rounds) | GPU busy | river level − GPU busy |
|---|---|---|---|
| 4 × 128 (old) | 38.40 / 38.40 / 38.40 | 18.04 ms | 0.42 ms |
| 4 × 192 | 37.30 / 37.35 / 37.40 | 17.52 | 0.41 |
| 8 × 128 | 36.95 / 36.90 / 36.95 | 17.51 | 0.12 |
| **8 × 192** | 36.40 / 36.45 / 36.45 | 17.25 | 0.12 |
| 8 × 256 | 36.50 / 36.45 / 36.45 | 17.24 | 0.12 |

(1 × 192 or 768: 45.2; 2 × 384: 39.9; 16 × 48: 38.1, one round.) More parts shorten the tail of the last
part's output copy (and the CPU's sums after it); more blocks than resident let the block scheduler run the
parts partly in order.

### 4.3 Output rows into mapped host memory

The kernel already writes each item's row once (step 5, `nt` floats). With `a.out` pointing at the pinned
output buffer's device alias (`cudaHostGetDevicePointer`), the rows stream over PCIe while the part runs and
the part ends with its kernel. ~110 MB per 15 ms traversal is ~7 GB/s of PCIe writes, well under the link.
A/B at f = 0.875, 8 CPU threads, 3 rounds (ms/it):

| parts × tg | copy | mapped | |
|---|---|---|---|
| 4 × 128 | 34.77 / 34.60 / 34.62 | 33.55 / 33.38 / 33.40 | −3.5% |
| 8 × 192 | 33.10 / 33.17 / 33.13 | 32.90 / 32.80 / 32.88 | −0.8% |
| 2 × 384 | 35.82 / 35.83 / 35.88 | 33.60 / 33.55 / 33.60 | −6.3% |

Mapped output is faster in every shape and makes the part count matter much less. Adopted unconditionally (one
code path; the device buffer and its copy are gone). `resident_bytes()` still counts the output rows as
device memory (an upper bound now, ~4% of a board's bytes on S3), so budgets stay conservative.

### 4.4 Threadgroups and parts with mapped output (f = 0.875, 16 threads, 3 rounds)

Default "one wave" (144 = 48 SMs × 3) 33.27 / 33.25 / 33.27; 192: 33.27 / 33.25 / 33.25; 288: 33.35 / 33.33 /
33.25; 16 parts × 144: 33.23 / 33.25 / 33.23. All equal within 0.1 ms. The rule "one wave per part" is kept
because it scales with the GPU (SM count, and the shared memory per block of the spot's range size) instead of a
constant tuned on one card; 8 parts stay (best with the copy, equal now, more overlap of the CPU's sums).

### 4.5 Fraction again, and CPU threads

With 8 × 192 and the output copy, 3 rounds, ms/it (16 threads / 8 threads):

| f | 0.8 | 0.85 | 0.875 | 0.9 |
|---|---|---|---|---|
| 16 threads | 43.08 / 43.00 / 43.00 | 34.67 / 34.75 / 34.75 | 33.58 / 33.60 / 33.58 | 33.35 / 33.38 / 33.38 |
| 8 threads | 42.23 / 42.20 / 42.23 | 34.27 / 34.38 / 34.30 | 33.15 / 33.20 / 33.20 | 33.40 / 33.38 / 33.40 |

With the final shape (mapped, 8 parts, one wave), 16 threads, 3 rounds:

| f | 0.85 | 0.875 | **0.9** | 0.92 |
|---|---|---|---|---|
| S3 QsJh2d | 34.48 / 34.40 / 34.45 | 33.23 / 33.27 / 33.27 | **32.83 / 32.85 / 32.83** | 33.52 / 33.50 / 33.50 |
| S3 QsJh2h | 22.93 / 22.82 / 22.82 | 21.75 / 21.73 / 21.75 | **21.13 / 21.12 / 21.18** | – |
| big turn (below) | 1.31 / 1.31 / 1.33 | 1.33 / 1.33 / 1.32 | 1.36 / 1.36 / 1.36 | – |

f = 0.9 is best on both flops (−1.3% and −2.8% vs 0.875) and 3% worse on a millisecond-scale turn spot;
**default 0.9**. (Per turn the GPU gets `lround(f × rivers)` boards: 43 of 48 = 0.896 on S3.) At 0.9 the GPU is
the critical path (CPU pool idle ~21%), so a faster GPU kernel would move the optimum up. CPU threads: 8 is
~1% faster at f ≤ 0.875 and equal at 0.9 (32.83 vs 32.80 in the final rounds); the default stays "all cores".

### 4.6 Other spots

* **Turn spots** (one turn board, so one part; GPU items = 48 boards × roots). S2 (10 MB arena) is slower on
  the hybrid at every fraction (0.35: 0.48, 0.8: 0.39, 1.0: 0.42 ms/it vs cpu 0.19): its arena fits the 32 MB
  L3, so the CPU traversal is ~0.1 ms, and the GPU path adds ~0.1-0.2 ms per traversal (submit, one item's
  latency through the subtree, the sums). Bigger turn trees win: S2's board with 33/75% sizes (57 MB arena):
  cpu 2.51 / 2.49 vs hybrid (f = 0.85) 1.14 / 1.14 ms/it (2.2×); with 33/75/150% (87 MB): cpu 4.56 vs hybrid
  1.31-1.36 (3.4×).
* **S4 QsJh2h** (11.7 GiB arena): the automatic memory budget (free memory less the reserve) caps the fraction
  at 0.865, 10.2 GiB of device memory; 647.3 / 647.5 vs 144.8 / 144.9 ms/it (4.47×). Submit is 1.4 ms per
  traversal there (reach rows of 36 turns × many roots), 2% of the traversal.
* **S1** (river root): the hybrid runs CPU-only by design (1 thread, no device): 0.016-0.021 ms/it either way.

## 5. Final numbers (new defaults, 3 rounds, interleaved cpu16 / hybrid / cpu8 / hybrid-8-threads)

| Spot | cpu 16 | cpu 8 | hybrid (16) | hybrid 8 threads | speedup vs best cpu |
|---|---|---|---|---|---|
| S3 QsJh2d | 154.28 / 153.78 / 154.22 | 151.80 / 151.25 / 151.43 | 32.80 / 32.80 / 32.80 | 32.85 / 32.83 / 32.83 | **4.62×** (4.70× vs default cpu) |
| S2 QsJh2h8d | 0.194 / 0.190 / 0.190 | 0.203 ×3 | 0.361 / 0.345 / 0.358 | 0.271-0.274 | 0.54× (8 threads: 0.70×) |

Same solve: per configuration the exploitability trace is identical across rounds and thread counts. cpu vs
hybrid differ in the last bits of the GPU's terminal sums (as on Metal): S3 at iteration 50 2.0% pot both
(1.99601 vs 2.08771, the trace oscillates there), at 170 / 169 iterations 0.29789 vs 0.29933% pot, root values
21.375491 vs 21.376017 (cpu vs hybrid, 0.001% of the pot); S2 after 410: 0.02409 vs 0.02415% pot.

**Time to target, S3 QsJh2d** (`bench/solve` defaults: check every 10, then every iteration below 1.5× the
next target; 3 rounds each, spread ≤ 0.03 s):

| | 1% | 0.5% | 0.3% | best response per check | wall incl. 85-87 checks |
|---|---|---|---|---|---|
| cpu (16) | 11.97 s (77 it) | 17.65 s (114) | 26.24 s (170) | 43 ms | 30.0 s |
| hybrid | 2.55 s (77) | 3.73 s (113) | 5.58 s (169) | 235 ms | 25.5 s |
| speedup | 4.70× | 4.73× | 4.70× | | 1.17× |

**Compared with the Mac (PLAN §0, M4 Pro, 12 threads; descriptive only, different machines):** S3 QsJh2d
ms/it cpu 68.5 / hybrid 56.9 there (hybrid 1.20×), cpu 154 / hybrid 32.8 here (4.7×); time to 0.3% 11.7 s
(cpu) / 9.9 s (hybrid) there, 26.2 s / 5.6 s here. The box's CPU path is ~2.2× slower than the M4 Pro's
(memory bandwidth); its GPU path is ~1.7× faster than the M4 Pro hybrid, and the discrete GPU has no shared-SoC
interference (m6.md §6), so the split can go to 0.9. postflop-solver on the Mac needed 27.1 s to 0.3%.

## 6. Shard syncs (best response cost)

Every evaluation (best response, root values, strategies, saving) first copies the resident shards back
(mp_p4b.md §2). On S3 at f = 0.9 that is 2.6 GB, 14308 segments. Measured with a temporary timer: ~220 ms per
sync with one 64 MiB chunk at a time; the PCIe part is small (nsys: ~1.3 ms per 64 MiB, ~50 GB/s); the host memcpy
between pinned staging and the pageable arena is the cost and is DRAM-bound (read + write-allocate + write).
Splitting the staging buffer into 4 lanes on their own threads and streams: **187 ms** (14% of it waiting for
PCIe); best response including the sync 292 → 259 ms early in the solve (3 rounds, spread < 1 ms) and 252 →
235 ms over a whole time-to-target run (85 calls). The first sync of a solve is ~460 ms (likely page faults:
the first host writes to the offloaded boards' arena pages). CpuSolver's best response is 43 ms, so with frequent
checks the sync dominates wall time (§5). Next steps in §8.

## 7. Code changes (commits on `p4b/tune`)

* `082bc0b` CUDA hybrid tuning: mapped output rows, device defaults.
  * `src/hybrid/gpu_device.hpp`: optional device defaults `D::kDefaultGpuFraction`, `D::kDefaultGpuParts`,
    `d.default_threadgroups(threads, concat_stride)` (documented after the concept; none changes a value).
  * `src/hybrid/hybrid_solver_impl.hpp`: uses them when present (`impl::default_fraction`, `default_parts`,
    `max_parts()`, threadgroups after `load_kernel`); otherwise the old 0.35 / 4 / 128, so Metal and the host
    test devices are unchanged.
  * `include/gpusolver/solver_hybrid.hpp`: `kDefaultCudaGpuFraction = 0.9`; option comments.
  * `src/cuda/cuda_device.{hpp,cpp}`: the defaults; output rows in mapped pinned memory (no device output
    buffer, no D2H copy per part).
  * `src/cuda/launch.h`, `river_solve.cu`: `river_blocks_per_sm(lanes, raked, threads, concat_stride)`
    (occupancy, raising the dynamic shared memory limit through the launch path's cache first).
  * `bench/solve.cpp`: help text. `tests/cuda/test_cuda_hybrid.cpp`: `cuda_hybrid_defaults` (default fraction
    ≈ 0.9, one submission per default part and traversal, default shape bitwise equal to 1 part × 7 blocks).
* `1790367` CudaDevice: shard syncs in 4 parallel lanes (§6).

## 8. Tests

| Where | Build | Result |
|---|---|---|
| Box, CUDA (sm_120), `GPUSOLVER_PFS_REF_DIR` set | Release, clang 18 | ctest 19/19 (schema validate skipped as before); `gpusolver_cuda_tests` 31/31 incl. 18 `cuda_hybrid_*` (new: `cuda_hybrid_defaults`); `gpusolver_tests` 216/216 (API hybrid tests on CUDA at the new defaults) |
| Box, CUDA build, `CUDA_VISIBLE_DEVICES=""` | same | `gpusolver_cuda_tests` exits 77 (skipped) |
| Box, no CUDA | Release | ctest 18/18 (schema skipped) |
| macOS (M4 Pro) | `macos` preset, Ninja | ctest 18/18 (schema skipped) |
| macOS, Metal unchanged | `bench/solve --backend hybrid` built from main 68664f5 vs this branch | S2 (100 it, checks every 20) and S3 (20 it, every 5): every exploitability check, final %, root values, fraction 0.3542, lanes and memory figures identical; only timings differ |

The Metal hybrid's code path is unchanged by construction (no device default hooks in `MetalDevice`: 0.35 /
4 / 128 as before; the CUDA files are not compiled on macOS).

## 9. Open issues and next steps

1. **Best-response cost** (§6): the sync, not the best response, is ~80% of an evaluation on the hybrid.
   (a) Evaluations that read only average strategies (best response, root values, average_cfv) need only the
   cumulative-strategy half of the shards: a `sync_shards_to_host(what)` in the `GpuDevice` concept with two
   stale flags in the orchestration would halve it. (b) A GPU-side best response (multiplatform.md "later")
   removes it. (c) Non-temporal stores in the scatter would cut the write-allocate traffic (~1/3).
   JobCore / the GUI's check frequency matters as much: at 10 iterations per check on S3 the sync costs about
   as much as the 10 iterations.
2. **Small trees lose** (S2: 0.54×; fits in L3). Not fixed: an automatic "CPU-only below N MB of river
   storage" would be cache-size dependent and would silently turn the existing API hybrid tests (small turn
   spots with default options, `api_hu_hybrid_warmup`) CPU-only. Absolute cost is tiny (S2 is below 0.3% pot
   within 100 iterations: < 20 ms on cpu, < 40 ms on the hybrid). If wanted, put the rule in HuBackend / `spot::estimate`, not in HybridSolver.
3. **The GPU is now the critical path** at f = 0.9 (CPU pool idle ~21%). Kernel work would pay directly:
   occupancy is 3 blocks / SM, limited by the prefix array in shared memory (23 KB at L = 4); with counters
   (ncu needs admin on the box: `RmProfilingAdminOnly=1`) the next questions are memory throughput of the
   strategy storage vs the workspace rows.
4. **Submit is a serial level** (`team.single`): 0.3 ms per traversal on S3 (~2%), 1.4 ms on S4; mostly the
   reach-row gather and 8 × 5 CUDA calls. Overlapping it with the first CPU tasks would change the traversal
   structure shared with Metal (m6.md §4's `settle()` design); not done.
5. **The fraction default is one machine's**: GPU ≈ 4.4× CPU per board here. A much faster CPU or slower GPU
   moves the optimum down; the plateau is flat (0.875-0.9 within 1-3%). A deterministic auto rule would need a
   static throughput model (SMs, clocks, cores, memory bandwidth); not attempted with one box.
6. `bench/solve`'s `peak_rss_bytes` uses `ru_maxrss`, which is KiB on Linux (bytes on macOS): the RESULT field
   is 1024× too small on Linux (e.g. "peak RSS 0.003 GiB"). Outside this package.
7. The start-latency statistic read 0-8 µs in most batches but 50-60 µs in one (09:01-09:05) with nothing else
   on the GPU; not investigated (statistics only).

**Doc changes needed elsewhere** (not edited here):

* multiplatform.md §5.2: per traversal D→H is items = boards × subtree roots (S3: ~27 roots per board, ~110 MB
  per traversal at f = 0.9, ~45 MB at 0.35), not "833 items ≈ 4.4 MB"; written by the kernel into mapped host
  memory now. "Evaluation ... S4 at f = 0.35 ~4 GiB, ~0.2 s": the host side, not PCIe, bounds the sync (§6:
  2.6 GB in 187 ms). §5.3: measured, GPU 4.4× the CPU per board, best f ≈ 0.9. §5.5 "tune that shape again per
  GPU": done (CUDA default one wave per part). §8 P4b row: timings vs cpu in this file.
* mp_p4b.md §2 "Outputs" (D2H copy per part → mapped output rows), §2 "Syncs" (4 lanes), §3 "the model is
  exact" (output rows now an upper bound), §6 "Kernel shape ... Not tuned" (→ this file).
* PLAN.md §0: the CUDA box result (S3 4.7× hybrid vs cpu on the box; time to 0.3% 5.6 s) next to the Mac PoC.
* README.md line 70 (`GPUSOLVER_ENABLE_CUDA`): "the hybrid solver does not use them yet (P4b)" is stale since
  P4b's merge.
* include/gpusolver/solver_hybrid.hpp is updated; gui.md / jobcore.md mention no fraction value.
