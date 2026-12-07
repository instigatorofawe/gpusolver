# x86 CPU path: why `cpu` is slow on the Linux box (results, 2026-12-06)

Package `eng/cpu-x86` (PLAN.md "next" item 2, multiplatform.md §8). Branch `eng/cpu-x86` from main 41186a3.
The question (pfs_box.md §5): our `cpu` backend runs S3 QsJh2d at 153.8 ms/iteration on the Linux box but at
68.5 ms on the M4 Pro, while postflop-solver ("pfs") runs at almost the same speed on both. Where does the
2.2× go on x86, and what can be done without changing results?

## 1. Summary

* **The `cpu` path is bound by DRAM bandwidth on the box, at the box's measured limit.** One S3 iteration
  moves 7.36 GB of regrets and cumulative strategies (2.5 × the 2.74 GiB of strategy state: every regret is
  read twice and written once, every cumulative strategy read and written once). At 153.8 ms that is
  **47.9 GB/s**. A STREAM-like probe on the box reaches 46–47 GB/s for read-modify-write streams, 51 GB/s for
  pure reads and 53.6 GB/s for 2 reads + 1 write (§3.3). The M4 Pro reaches 237 GB/s on the same probe, so
  there the same 7.36 GB take 31 ms and the 68.5 ms iteration is compute-bound.
* **Ruled out:** build flags (the box build uses `-march=native`; the hot loops are AVX-512 / AVX2 code,
  §3.1), a weak x86 kernel path (the kernels are width-generic clang vectors, no NEON intrinsics, §3.2),
  threading (8, 12 and 16 threads give the same 156 ms; busy time equals wall time, no sync loss, §3.4), river
  batch size, huge pages and non-temporal stores (§3.5).
* **Compute is not the limit on the box:** with the strategy state folded onto a few boards so that it stays
  in cache (wrong results, timing only), the same iteration takes **41 ms** at 16 threads (§3.6). So 74% of the
  box's `cpu` iteration is waiting for memory, and the box would out-compute the M4 Pro if the bytes fitted.
* **One bitwise-identical change:** the opponent push no longer reads the strategy rows of hands whose reach is
  zero (about a fifth of the opponent's reach lines mid-solve). Box `cpu`: S3 QsJh2d 153.8 → 151.9 ms/it
  (−1.2%), S3 QsJh2h 96.3 → 95.0 (−1.3%), S4 QsJh2h 650.4 → 638.6 (−1.8%); best responses 2–3% faster;
  hybrid unchanged. Every check, iteration count, game value and `--bits` arena hash is identical to main
  (§5–§7). The `cpu` path still ties pfs on the box (to 0.3% pot: 1.01×, 0.99×, 1.17×).
* **No other result-preserving lever is left on this machine.** The traffic is the minimum for f32 state with
  alternating updates (§4). The large lever is fewer bytes per iteration, i.e. 16-bit storage as pfs c16
  does: halving the state's bytes would put the bandwidth floor at ~77 ms/it (2×), above the 41 ms compute
  floor. That changes results; **the user decided (2026-12-07) to add it as an opt-in option in a follow-up
  package after v0.2, f32 staying the default** (§8 item 1).

## 2. Machines and method

| | |
|---|---|
| Box | Ryzen 7 9700X (Zen 5, one CCD, 8 cores / 16 threads, AVX-512, 1 MiB L2 per core, 32 MiB L3), 46 GiB DDR5 (speed not readable without root), Ubuntu 24.04, governor `powersave` / EPP default, THP `madvise`, RTX 5070 |
| Box builds | clang 18.1.3, CUDA 13.0, preset `linux-clang-cuda`, Release, Ninja, `-DCMAKE_CUDA_ARCHITECTURES=120`, `GPUSOLVER_NATIVE=ON` (`-march=native`), tests on. `~/gpusolver/cpux86/build-main` (main 41186a3) and `build-br` (this branch); diagnostic builds `build-pt` (phase timers) and `build-fold` (§3.6) |
| Mac | M4 Pro (8 P + 4 E cores), 48 GiB, Apple clang, preset `macos`; main built from a `git archive` in a scratch dir, the branch in the worktree |
| Runs | bench/solve with pfs_box.md's commands (S3 / S4 SRP ranges and sizes, `--iso`, PoC fine check rule `--check-rule fine --check-every 10 --fine-ratio 1.5`, targets 1 / 0.5 / 0.3% pot) plus `--bits`; 16 threads on the box (12 on the Mac, as the PoC). One run per configuration. Before each timed run on the box the script waited for a 1-minute load below 1.5 and no process in `nvidia-smi --query-compute-apps`; on the Mac for a load below 4 |
| Profiling | `perf` is blocked (`perf_event_paranoid` = 4) and valgrind is not installed, so the diagnosis uses phase timers, a bandwidth probe, thread scaling, objdump and two timing-only experiments. perf was not needed: the bandwidth arithmetic closes (§3.3) |

## 3. Diagnosis

### 3.1 (a) Build flags

`compile_commands.json` of the pfsbox build (the one pfs_box.md measured) and of `build-main`:
`clang++ ... -O3 -DNDEBUG -std=c++20 -Wno-psabi ... -march=native`, `GPUSOLVER_SIMD_WIDTH=0` (automatic: 8 floats
on AVX-512, simd.hpp). No `-ffast-math` (and none is wanted: results must match RefSolver's rounding, with
`#pragma clang fp contract(off)` in the kernels). The presets pass nothing about the CPU; `GPUSOLVER_NATIVE`
defaults to ON. `GPUSOLVER_PORTABLE_ARCH=auto` (CI's GUI packages) gives `-march=x86-64-v3` (AVX2, also W = 8).
So the box build is not an SSE2 or scalar build.

### 3.2 (b) The x86 kernels

objdump of `build-main`'s `solver_cpu.cpp.o` and `terminal_eval.cpp.o`: the node kernels (`trav_update`,
`push_opp`) and the showdown / fold lane kernels use ymm (W = 8) and zmm (W = 16) registers, `vdivps`,
`vmulps`, `vaddps`, `vpmovd2m` (AVX-512 mask moves); no FMA, as intended. The kernels are clang
`ext_vector_type` templates (simd.hpp), not NEON intrinsics with a scalar fallback, so x86 gets the same
vector code as NEON at twice the width. Nothing to fix here.

### 3.3 (c) Memory bandwidth: the cause

**Traffic per iteration.** `tree_info` for S3 QsJh2d: regrets 1.371 GiB, cumulative strategies 1.371 GiB (the
cpu path keeps river rows in per-thread workspaces, so the arena's river scratch is not allocated). Per
iteration (two traversals):
* traversal p reads the opponent's regrets in the push (σ = regret matching) and reads and writes its own
  regrets and cumulative strategies in the update;
* so each regret is read twice and written once, each cumulative strategy read once and written once:
  reads 4.11 GiB + writes 2.74 GiB = **6.86 GiB = 7.36 GB per iteration**.
* Rows are 64-byte aligned and padded to whole lines (372 → 384, 483 → 496 floats), so the kernels touch
  exactly these lines.

**Bandwidth probe** (`bw.cpp`, not committed: per-thread contiguous chunks of two 1.5 GiB arrays, best of 3):

| GB/s (reads + writes) | read | 2 reads | write | copy | RMW 1 array | RMW 2 arrays | RMW 2, NT stores | 2 reads + 1 write |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| box, 16 threads | 50.8 | 50.9 | 23.6 (+ RFO) | 35.3 | 46.8 | 46.4 | 46.9 | 53.6 |
| box, 8 threads | 50.9 | 51.0 | 24.1 | 36.2 | 47.9 | 47.4 | | |
| box, 16 threads, `MADV_HUGEPAGE` | 50.9 | 51.0 | 23.7 | 35.4 | 47.0 | 46.4 | | |
| M4 Pro, 12 threads | 182.9 | 190.7 | 229.0 | 227.5 | 236.6 | 238.2 | | |

The box saturates with 8 threads. Writes are the weak side (a single-CCD Zen 5 has a 16 B/clk write path to
the I/O die against 32 B/clk for reads). Our mix is 60% reads / 40% writes, between "RMW" (47) and
"2 reads + 1 write" (53.6).

**Achieved:** 7.36 GB / 153.8 ms = **47.9 GB/s** (main), 48.4 GB/s on the branch. That is the probe's roof for
this mix. On the M4 Pro, 68.5 ms is 107 GB/s, under half of its 237 GB/s: there the iteration is compute-bound,
which is why `cpu` is 2.25× faster there while pfs (compute-bound on both) is not.

**Phase timers** (`-DGPUSOLVER_CPU_PHASE_TIMERS=1`, committed off by default; busy thread-ms summed over the
16 participants per iteration, S3 QsJh2d, main's kernels, iterations 1–30):

| phase | thread-ms / iteration | share |
|---|---:|---:|
| river node update (regret + cumulative RMW, cfv) | 1371 | 56% |
| river push (opponent regrets → child reach) | 648 | 26% |
| river showdowns | 285 | 12% |
| river folds | 109 | 4% |
| f64 board sums, finalize, reduce, flop / turn items | 50 | 2% |
| total busy (wall 156.7 ms × 16 = 2507) | 2464 | |

The two phases that stream the strategy state take 82% of the busy time; the terminal phases (in cache) 16%.
Busy time ≈ wall × threads, so the participants never wait at a barrier: the time is inside the kernels.

### 3.4 (d) Threading

Same build, S3 QsJh2d, 30 iterations (6 for 1–6 threads):

| threads | 1 | 2 | 4 | 6 | 8 | 12 | 16 |
|---|---:|---:|---:|---:|---:|---:|---:|
| ms / iteration | 525.0 | 322.5 | 215.6 | 185.9 | 156.5 | 155.6 | 156.8 |
| busy push + node update, thread-ms | 364 | 471 | 666 | 892 | 1016 | 1505 | 2019 |

The push and update phases get slower per thread as threads are added (364 → 2019 thread-ms for the same work)
while the in-cache showdowns grow only mildly (100 → 148 thread-ms from 1 to 8 threads, then about double
with SMT, two threads per core): the memory system saturates at 6–8 threads, and SMT gains nothing. Pool granularity and barriers are not a factor (busy = wall × threads at every count).

### 3.5 Levers tried that do not help

All S3 QsJh2d, 16 threads, single runs:
* **Smaller river batches** (`--batch-rows 128` / `64` with `--segments 2` held, so the results stay
  identical): 155.9 / 155.9 ms against 156.8. The 1.2 MiB workspace exceeds L2 at 256 rows, but its traffic
  stays in L3; it is not what limits.
* **Transparent huge pages** for the arena (`madvise(MADV_HUGEPAGE)`; THP is `madvise` on the box): 158.9 ms
  against 157.2, and no change in the probe. Not kept.
* **Non-temporal stores**: no gain in the probe (46.9 against 46.4 GB/s), so not tried in the kernels.
* **8 threads instead of 16**: same speed (§3.4). Not a speedup, but a free halving of the CPU time used; see
  §8.

### 3.6 Compute floor (timing-only experiment)

A diagnostic build (`-DGPUSOLVER_EXPERIMENT_FOLD_BOARDS=1`, not committed) maps every board's regret and
cumulative-strategy block to one block per pool participant, so the strategy state each thread touches stays
in cache (the results are meaningless; only the time counts). S3 QsJh2d: **41.4 ms/iteration at 16 threads,
43.1 at 8** (busy: push 76, node update 191, showdowns 232, folds 112 thread-ms). The kernels themselves are
fast on Zen 5: 3.7× faster than the bandwidth-bound iteration, and faster than the M4 Pro's 68.5 ms.

## 4. Why no other result-preserving change can help

The DRAM traffic is the minimum for this algorithm and storage format:
* The update of player p must read and write its regrets and cumulative strategies once per iteration.
* The opponent's regrets must be read in traversal p to form σ, and read again (read-modify-write) when the
  opponent is the traverser. The second traversal needs the first one's updated flop and turn regrets before
  it can start any river subtree, so the two reads cannot share a cache pass (alternating updates, as pfs).
* The only reads that can be dropped without changing a bit are those whose result is multiplied by a zero
  reach. That is the change in §5 (the regret and cumulative-strategy updates of the traverser cannot be
  skipped: `cum = cum · γ + σ` and the discounts change every entry every iteration).
* Lines of blocked hands (hands holding the turn or river card) are scattered across the rows; skipping them
  would change the cumulative strategies of unreachable hands and save at most a few lines per row.

## 5. Change: zero-reach skip in the opponent push

`push_opp_v` (solver_cpu.cpp): when every lane of a reach vector is ±0, the children get the reach vector itself
and the opponent's strategy rows for those hands are not loaded. This is bitwise identical: σ_a ≥ 0 is finite
(x / D with 0 ≤ x ≤ D, or 1/k), so σ_a · r = r for r = ±0. (It would differ only if a regret or cumulative
strategy were NaN or infinite, which the solver never produces.) The scalar tail is unchanged (it computes the
same value).

Diagnostic count on S3 QsJh2d (main's state): the fraction of 16-hand opponent reach lines that are all zero
in the river push is 34% at iteration 0, falls to 10% at iteration 9, and settles at 18–20% from iteration 50
on. Training reads regrets, best responses and value passes read cumulative strategies, so all three modes
benefit. On the box the saving is smaller than the line count suggests (the push is 20% of the traffic, and
the hardware prefetcher still fetches some skipped lines); on the Mac it also skips divisions.

Effect: see §6 (box) and §6.3 (Mac).

The phase timers (`GPUSOLVER_CPU_PHASE_TIMERS`) are the second commit; with the macro off, the object code of
solver_cpu.cpp is identical to main's (disassembly compared on the Mac).

## 6. Before / after

### 6.1 Box, `cpu` (16 threads), main 41186a3 → branch

One run each, `build-main` then `build-br`, 2026-12-06 19:01–19:24 PST. 1-minute load at start 1.28–1.48
(our own previous run decaying; the box idles at ~0.3), no GPU process. Solve time to target (best responses
excluded) and, in the w column, with the PoC fine rule's checks:

| Spot | | ms / it | 1% | 0.5% | 0.3% | w 0.3% | BR ms / call | iterations |
|---|---|---:|---:|---:|---:|---:|---:|---|
| S3 QsJh2d | main | 153.80 | 11.92 | 17.58 | 26.15 | 29.90 | 43.15 | 77 / 114 / 170 |
| | branch | **151.93** (−1.2%) | 11.78 | 17.37 | **25.83** | 29.47 | 41.88 | same |
| | best pfs (pfs_box.md) | 151.8 (c16) | 11.73 | 17.33 | 25.96 | | 129.3 | |
| S3 QsJh2h | main | 96.26 | 7.90 | 12.39 | 18.77 | 21.51 | 28.00 | 82 / 129 / 195 |
| | branch | **95.02** (−1.3%) | 7.85 | 12.30 | **18.53** | 21.19 | 27.16 | same |
| | best pfs | 96.6 (c16) | 7.95 | 12.29 | 18.27 | | 84.7 | |
| S4 QsJh2h | main | 650.42 | 115.30 | 182.85 | 213.34 | 238.20 | 182.85 | 177 / 281 / 328 |
| | branch | **638.60** (−1.8%) | 113.80 | 180.10 | **209.46** | 233.76 | 178.70 | same |
| | best pfs | 664.3 (c16) / 755.9 (fp32) | 97.7 (c16) | 211.2 (fp32) | 245.7 (fp32) | | 590.9 | |

Main's numbers reproduce pfs_box.md's (S3 QsJh2d 153.8 vs 154.0 ms/it there, S4 650.4 vs 649.1). Against
the best pfs, solve time to 0.3% pot: S3 QsJh2d 1.01× (0.99× on main), S3 QsJh2h 0.99× (0.97×), S4 1.17×
(1.15×). The gain is real but small, as §4 predicts: the box's `cpu` path still ties pfs.

### 6.2 Box, `hybrid` S3 QsJh2d (CUDA defaults)

| | ms / it | 1% | 0.5% | 0.3% | w 0.3% | BR ms / call | GPU share |
|---|---:|---:|---:|---:|---:|---:|---:|
| main | 33.011 | 2.544 | 3.731 | 5.579 | 7.413 | 21.58 | 0.8958 |
| branch | 33.024 | 2.546 | 3.733 | 5.581 | 7.416 | 21.59 | 0.8958 |

Unchanged: the CPU does the upper streets and ~10% of the river boards and waits for the GPU 14% of the time
(`gpu_wait`), so the push's saving does not reach the hybrid's critical path.

### 6.3 Mac (NEON), S3 QsJh2d `cpu`, 12 threads

The push change is shared code, so the Mac was checked. The Mac was busy with other packages (a VM at ~400%
CPU); the first pair (main 82.8, branch 112.6 ms/it) started below load 4 but ran at load 7.7–8.0 and is
discarded as disturbed. The repeat waited for a 1-minute load below 3 and a 5-minute load below 4, branch first:

| | load at start (1 / 5 min) | ms / it | 1% | 0.5% | 0.3% | w 0.3% | BR ms / call |
|---|---|---:|---:|---:|---:|---:|---:|
| branch | 1.50 / 3.86 | **69.92** | 5.41 | 7.98 | 11.89 | 15.69 | 43.68 |
| main | 2.85 / 3.99 | 70.94 | 5.48 | 8.10 | 12.06 | 15.92 | 44.41 |

**The NEON path is not slower** (−1.4%, within what a shared machine resolves; the same iterations and the same
`BITS` line on both, `arena=0e32f05283a6df66`). PLAN §0's quiet-machine figure is 68.5 ms/it.

## 7. Correctness

* **Bitwise:** every main / branch pair above prints the same `BITS` line (root values as hex floats, the
  regret and cumulative-strategy arena hash, a current strategy and EV hash), the same exploitability at every
  check, the same iterations and the same `ev_oop` / `ev_ip`: S3 QsJh2d `arena=ea3caada38a71f66`, S3 QsJh2h
  `76a55b4bf3aa157c`, S4 `e6f65036a0cc8770`, hybrid S3 QsJh2d `db50afa5107f6b7a`. No tolerance was needed.
* **Tests:** box `build-br` ctest 24/24 without the `cuda` label and `gpusolver_cuda_tests` (RTX 5070) passed
  (`gpusolver_schema_validate` skipped, as on main: no `jsonschema`); the suite includes
  `solver_cpu_bitwise_independent_of_simd_width` and the RefSolver / pfs reference comparisons at every width.
  Mac ctest 24/24 (same skip). Linux arm64 (Docker `gpusolver-dev:24.04`, read-only mount, container-local
  Makefiles build, preset `linux-clang`): ctest 24/24 (same skip).
* **Phase timers:** with the macro off, solver_cpu.cpp's object code is identical to main's (Mac disassembly).

## 8. Open issues and levers

1. **16-bit storage is the lever on bandwidth-bound machines (changes results; a separate package and a user
   decision).** From §3.3 and §3.6, S3 QsJh2d on the box:
   * regrets and cumulative strategies both in 16 bits: 3.68 GB per iteration, a bandwidth floor of ~77 ms
     at 48 GB/s, above the 41 ms compute floor plus conversion: **~80 ms/it, ~1.9×**;
   * cumulative strategies only: 5.9 GB, ~123 ms/it, ~1.25×.
   pfs c16 stores both as i16 with per-node scales and needed a few more iterations (S3 QsJh2d 171 vs 168 to
   0.3%; S4 385 vs 325, pfs_box.md §4.1). On the M4 Pro (compute-bound, 107 of 237 GB/s) the gain would be
   small or negative, so it would be a per-machine choice. It needs accuracy work against RefSolver and the pfs
   references, and an arena format decision (saves, `.gsol`).

   **Decision (user, 2026-12-07): "Add 16 bit as an option, yes."** A follow-up package, scheduled after v0.2,
   adds 16-bit strategy-state storage to the `cpu` path as an **opt-in option; full precision (f32) stays the
   default**. Scope sketch:
   * **Arrays.** Cumulative strategies first (written once per iteration, never feeds back into the current
     strategy, so its rounding only affects the average strategy); regrets as the second step (they drive
     regret matching and the discounts, so their rounding feeds back into the trajectory). Measure both
     "cum only" (~1.25× on the box) and "both" (~1.9×). Workspaces, f64 chance sums and the upper-street
     scratch stay as they are.
   * **Encoding.** Candidates: pfs c16 (i16 / u16 with one f32 scale per node and board, rescaled when the
     maximum grows: regrets signed, cumulative strategies unsigned); IEEE fp16 (simple, hardware conversion on
     NEON and F16C / AVX-512 FP16, but 5 exponent bits and denormals); bf16 (wide range, 8-bit mantissa, likely
     too coarse for regrets). Per-row scales and stochastic rounding are alternatives to evaluate only if the
     simple ones fall short. The kernels widen to f32 on load and round on store, so the arithmetic (and the
     no-FMA rule) is unchanged.
   * **Accuracy checks.** Exploitability trajectories (every 10 iterations) and iterations to 1 / 0.5 / 0.3%
     pot against f32 on S1–S4 (several flops, raked and unraked); final root values, per-node strategies and
     best responses against f32 and against the pfs references (`GPUSOLVER_PFS_REF_DIR`); an explicit tolerance
     for the option in the tests (the f32 path keeps its bitwise tests unchanged).
   * **Memory and speed.** Arena bytes, peak RSS, ms/iteration and time to target on the box (bandwidth-bound,
     where the gain is) and on the M4 Pro (compute-bound, where it may cost), one run per configuration; the
     result decides whether the GUI offers it per machine or recommends it on x86 desktops.
   * **Hybrid.** Either the hybrid keeps f32 (the option is `cpu`-only at first) or the CUDA / Metal river
     kernels read the same 16-bit shards (halves device memory too, raising the GPU share under VRAM caps, e.g.
     S4's 0.865); the decision and the device kernels' accuracy belong to the package.
   * **Full saves and continuation.** The storage format must be recorded in saves (`.gsol` / Full saves) so a
     continued solve resumes in the same format, or converts explicitly (f32 → 16-bit lossy, 16-bit → f32
     exact); browse-only opening and the average-strategy views must read both formats.
2. **Thread count on SMT x86.** On the box, 8 threads give the `cpu` path's 16-thread speed (§3.4) at half the
   CPU time; a GUI solving on 8 would leave the other 8 hardware threads free at no cost. Not changed: smaller
   spots whose state fits in L3 (S2) may still gain from SMT, and pfs_box.md's comparisons used 16 for everyone.
   A default of physical cores for the `cpu` backend on x86 is a proposal for the user.
3. **The roof is this machine's.** The 9700X has one CCD, whose link to the I/O die carries half as many bytes
   per clock for writes as for reads; the DIMM speed (EXPO or JEDEC) is not readable without root. A two-CCD
   part or faster memory raises the roof and the `cpu` path with it; pfs c16 (compute-bound) would not move.
4. **S4 exploitability bump (explained, not a defect of the cpu path).** `cpu`'s exploitability on S4 rises
   1.17% (it 130) → 1.69% (140) → 1.72% (150) before falling below 1% at 177. Transient rises are a property
   of DCFR on this spot, not of our cpu path: in the same pfsbox runs the hybrid rises at 70 (4.49 → 6.60%) and
   at 200 (0.61 → 0.81%), pfs fp32 at 130 (1.34 → 1.44%), 210 and 260, pfs c16 at 70 and 230–260, and `cpu` at
   70 too. Their placement shifts with any change of rounding (the hybrid's GPU river kernels already differ at
   iteration 10: 107.38 vs 109.19%); the `cpu` bump just happens to sit near 1%. A `cpu` run with
   `--segments 2` (other f64 grouping) gives the identical trajectory to 4 digits, since the f64 regrouping
   does not change the f32 results. So the 1% crossing at 177 against hybrid 139 / pfs 154 is luck of
   placement, not slower convergence (at 0.5% and 0.3% all agree within 2%).
5. **Other zero-reach skips (not done).** The terminal kernels and the traverser's node update cannot skip
   DRAM bytes, but on the compute-bound Mac the showdown / fold lanes of all-zero reach vectors could skip
   work. Out of scope here (the package is x86, and NEON-only code was not touched).
6. **Portable x86-64-v3 builds** (the GUI's Linux packages) were not timed: on this box they hit the same
   bandwidth roof; their compute floor matters only on machines with more bandwidth per core.
7. **perf was not needed.** The bandwidth arithmetic, thread scaling and the in-cache experiment close the
   diagnosis without hardware counters.
8. **`--bits` arena hashes differ between the Mac and the box on the same commit** (S3 QsJh2d `0e32f05283a6df66`
   on the Mac, `ea3caada38a71f66` on the box) while root values and the strategy hash agree: bench/solve hashes
   whole regions, whose size is rounded to the OS page (16 KiB vs 4 KiB), so the trailing padding differs.
   Harmless; compare hashes within one platform (as here) or hash only the rows.

## 9. Doc changes needed elsewhere (not made on this branch)

* **PLAN.md §0 "x86 CPU finding" and "next" item 2, multiplatform.md §5.8 and the §8 phase row:** replace the
  unprofiled hypothesis by the result: the `cpu` path is DRAM-bandwidth-bound on the box (47.9 GB/s of a
  measured ~48 GB/s roof for its read/write mix; M4 Pro 237 GB/s), not a flags, kernel or threading issue;
  compute floor 41 ms/it; `eng/cpu-x86` done with a bitwise-identical −1.2 to −1.8%; 16-bit storage
  (~1.9× estimated on the box) is the open lever and a user decision.
* **PLAN.md (next items / v0.2+ schedule) and multiplatform.md §8 phases:** add the decided follow-up package
  "16-bit strategy-state storage for the `cpu` path, opt-in, f32 default, after v0.2" (user decision
  2026-12-07, scope in §8 item 1 here).
* **pfs_box.md §5:** its "likely reason" (memory bound) is now measured; point to this document. Its §6
  caveat "thread-count tuning was not explored": 8 = 16 threads for `cpu` on the box.
* **README / PLAN performance tables:** the box `cpu` numbers change by 1–2% (S3 QsJh2d 151.9 ms/it, 25.83 s
  to 0.3%; S3 QsJh2h 95.0, 18.53 s; S4 638.6, 209.5 s) if they are refreshed.
* **threading.md:** note that on bandwidth-bound x86 desktops SMT threads add nothing for the `cpu` backend
  (§3.4), relevant to the default thread count discussion (§8 item 2).
* **multiplatform.md §11.2:** the kernels on the box are AVX-512 / AVX2 vector code at W = 8 as designed (§3.2).
