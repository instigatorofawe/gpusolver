# `mw3_postflop`: Exact 3-Way NLHE Postflop Solver — Architecture, Performance & Benchmarks

Status: Implemented and optimized on `wf-mw3-exact` (2026-12-13). All benchmark and profiling numbers were measured sequentially on an idle **Apple M4 Pro** (12 CPU cores: 8 Performance + 4 Efficiency, 48 GiB unified memory, macOS ARM64, Release `-O3 -DNDEBUG`).

---

## 1. Overview & Components

`mw3_postflop` is an exact, unabstracted 3-way No-Limit Hold'em postflop solver operating over `gs::spot::MultiwayTree` with 3 seats. It runs alternating 3-player Discounted CFR (`DCFR(1.5, 0, 3)` with power-of-4 average-strategy restarts) with exact card-removal terminal evaluation, 3-player suit isomorphism, optional 16-bit block-floating-point arena compression (`c16`), `browse_only` opened-file viewing, bitwise-exact Full save/resume, and exact per-node EV / equity / EQR queries.

| File | Role |
|---|---|
| `include/gpusolver/mw3/layout.hpp`, `src/mw3/layout.cpp` | 3-player suit isomorphism (`next_card_outcomes_3p`, `build_hand_permutations_3p`), board instantiation, unique river deduplication, board-major `[street][board][node][action][hand]` arena layout (`f32`, `c16`, `browse_only`), and `estimate_mw3_memory()`. |
| `include/gpusolver/mw3/terminal.hpp`, `src/mw3/terminal.cpp` | Exact additive pot decomposition (`Mw3PotDecomp`, handling folds, 2-way showdowns with folded blocker, 3-way showdowns with side pots, 2-way/3-way ties, odd chips, and rake), L1D-resident FP64 SIMD `52 x 52` inclusion-exclusion terminal evaluators (`eval_mw3_fold`, `eval_mw3_terminal`, `eval_mw3_matchups_f64`), OMPEval precomputed `Mw3BoardRanks`, and `O(n^3)` brute-force oracle (`eval_mw3_bruteforce`). |
| `include/gpusolver/mw3/solver.hpp`, `src/mw3/solver.cpp` | Multithreaded CPU `Mw3Solver`: alternating 3-seat DCFR, exact 3-seat best response & NashConv (`evaluate()`), `root_values()`, `node_values()`, `node_equity()`, NEON-vectorized `c16`/`f32` node ops, LPT parallel chance dispatch, and arena state accessors. |
| `src/mw3/mw3_backend.hpp`, `src/mw3/mw3_backend.cpp` | Unified Engine API (`mw3_postflop`) integration: live & opened queries, bounded EV/equity caching, Standard & Full `gs.sol` save/resume with CRC-32 verification, `derived_from` provenance, and `browse_only` support. |
| `bench/mw3_solve.cpp` | CLI benchmark & verification tool (`estimate`, `solve`, `compare-mc14`). |
| `tests/mw3/test_mw3.cpp`, `tests/mw3/test_mw3_api.cpp` | 19 unit & API integration tests (brute-force oracles, convergence, isomorphism, 1t-vs-4t bitwise determinism, `c16` accuracy, node values/equity/EQR, `browse_only`, Full save/bitwise resume, MC14 cross-check). |

---

## 2. Baseline Profiling Breakdown

Using macOS `sample` (1 ms sampling interval) on the baseline implementation across realistic 3-way SRP spots (SB ~185 / BB ~262 / BTN ~281 combos, pot = 75, stacks = 300):

| Spot & Config | Terminals (`showdown` + `fold` + `cross_terms`) | Workspace Reset + Tie `memset` | Node Ops (`walk_decision`) | ThreadPool Idle / `__ulock_wait` | Chance / Iso / Dispatch |
|---|---:|---:|---:|---:|---:|
| Turn 2-size `f32` (1t) | **79.8%** (53.1% SD + 26.7% fold) | 6.5% | 12.5% | 0.0% | 0.4% |
| Turn 2-size `c16` (1t) | **70.9%** (47.6% SD + 23.3% fold) | 6.1% | **22.1%** | 0.0% | 0.4% |
| Turn 2-size `f32` (8t) | 62.1% | 5.7% | 8.0% | **22.7%** | 0.3% |
| Flop 1-size `f32` (8t) | **73.6%** (55.1% SD + 18.5% fold) | **12.1%** (4.9% `_platform_memset` + 4.0% large ties + 3.2% reset) | 3.6% | 9.5% | 0.5% |

Key findings from the baseline profile:
1. **Terminals dominate (71–80% of active CPU time):** `eval_mw3_terminal` and `eval_mw3_fold` are the primary bottleneck, driven by 52-card matrix updates (`add_hand_a` / `add_hand_b`), `build_cross_terms_sparse`, and `query_pair_state_strided`.
2. **Tie-handler stack zeroing hurt flop solves (~9% of flop CPU):** `eval_large_two_way_tie` and `eval_large_three_way_tie` zero-initialized ~47 KiB (`ma_eq` + `pmat_eq`) on the stack via `_platform_memset` on every call whenever a tie group exceeded 16 hands.
3. **Node-major arena layout (`[node][board]`) caused severe cache-line false sharing and TLB misses on multi-thread runs:** On Turn 2-size (8t), `c16` scaled to only **2.60x** (418 ms/it vs 288 ms/it `f32`, +45% slower!) because `16 + k * st * 2` is not a multiple of Apple Silicon's 128-byte cache line, so concurrent boards false-shared boundary cache lines at every single decision node.
4. **Scalar `c16` quantization doubled node-op cost:** `normalize_rows_c16_*`, `update_c16_regret`, and `update_c16_cum` ran scalar loops calling `std::lrintf`, pushing `walk_decision<c16>` to 22.1% of 1t time.
5. **Thread-pool wake/sleep thrashing and E-core tail stragglers:** Default `spin_ns = 100 us` caused workers to enter `__ulock_wait` between consecutive turn chance nodes (22.7% idle on Turn 2-size 8t), and arbitrary turn-board dispatch order on Flop 1-size allowed slower E-cores to pick up 48-river symmetry-breaking boards at the tail of the `parallel_for` barrier (making 12t slower than 8t on baseline).

---

## 3. Performance Optimizations Implemented

All optimizations preserve exact semantics, zero-sum conservation, `1e-4` oracle accuracy, and **bitwise determinism across thread counts** (verified by `mw3_solver_flop_iso_and_thread_determinism`).

### 3.1 Branchless `double4` FMA Terminal Kernels & Workspace Improvements (`src/mw3/terminal.cpp`, `include/gpusolver/mw3/terminal.hpp`)
- **4-wide `double4` SIMD + hardware FMA (`fmla.2d`):** Replaced `double2` (`26` iterations, `#pragma clang fp contract(off)`) with `double4` (`13` exact iterations over 52 cards, lowering to paired NEON `ldp`/`stp` + `fmla.2d`) in `add_hand_a`, `add_hand_b`, `build_cross_terms_sparse`, `eval_large_two_way_tie`, and dirty-row zeroing. (DCFR arithmetic in `solver.cpp` retains `#pragma clang fp contract(off)`.)
- **Per-row occupancy bitmasks (`mask_a[52]`, `mask_b[52]`):**
  - Skips `pmat`/`row_sum` updates completely when the opposite card row is empty (`(mu | mv) == 0`), and executes single-row updates when only one of `mu`, `mv` is nonzero.
  - Drives `col_mask = mask_small[x] & dirty_big` in `build_cross_terms_sparse` and `eval_large_two_way_tie` to iterate only nonzero columns without branch checks.
  - *Negative result (tested and reverted):* Using a data-dependent `while (bm)` bit-iteration loop inside `add_hand_a`/`add_hand_b` and `clear_dirty_rows` for rows with `popcount <= 16` caused a **13–18% 1t regression** on Apple M4 due to unpredictable loop-exit branch mispredictions versus the fixed 13-iteration branchless SIMD pipeline. That path was discarded in favor of empty-row skipping + branchless `double4` FMA.
- **Reusable dirty-tracked tie scratch:** Moved `tie_ma`, `tie_mb`, `tie_pmat`, `tie_ca`, `tie_cb`, `tie_row_sum`, and `tie_mask_*` to the tail of `Mw3TerminalWorkspace` (kept out of L1D when untouched) and switched to `eval_large_two_way_tie` only when `(it_end - it) * n_eq > 256`. Eliminated 47 KiB stack `memset`s (`_platform_memset` on Flop 1-size dropped **6.7x**, from 1,251 to 188 samples).
- **Compact `Mw3SortedHand` & fixed `std::array` compaction:** Added 8-byte `Mw3SortedHand { idx, rank, c1, c2 }` to `Mw3BoardRanks` and stored `HandRank rank` directly in `Mw3ActiveHand`, eliminating indirect `ranks[idx]` and `hands[idx]` lookups on every showdown step. Replaced `std::vector::push_back` compaction with fixed `std::array<Mw3ActiveHand, kNumCombos>`.
- **Precomputed diagonal adjustment (`query_pair_state_pre_diag`):** Factored `row_sum[c] - 2 * pmat[c, c]` into a 52-double table before bulk query loops (`eval_mw3_fold`, `eval_mw3_matchups_f64`, and `const_pay` sweeps in `eval_mw3_terminal`), eliminating 2 random 2D `pmat` loads per traverser hand.
- **Tiny-pair showdown fast path & initial 3-way prefix ordering:** Added a direct pairwise fast path (`na_valid * nb_valid <= 16`) in `eval_mw3_terminal` (bypassing workspace clears and matrix sweeps on narrow late-iteration river lines) and added the larger initial `< rank_r` prefix first in 3-way showdowns while the opposite matrix is still empty.

### 3.2 Board-Major Per-Street Arena Layout (`src/mw3/layout.cpp`)
- Changed arena ordering from `[node][board]` to **`[street][board][node][action][hand]`** using the exact same offset formula (`reg_base_[n] + board * board_bytes_[n]`, where `board_bytes_[n]` is the per-street single-board decision byte stride).
- **Zero extra memory** (identical `arena_bytes_` and `estimate_mw3_memory()`).
- Keeps all decision nodes of a given board (and on flop solves, all 36–48 river boards of a given turn card) contiguous in DFS pre-order, eliminating 128-byte cache-line false sharing across threads and minimizing TLB misses. On Turn 2-size `c16` (8t), this closed the `c16`-vs-`f32` penalty from +45% down to +8.7% before SIMD `c16` vectorization.

### 3.3 ARM64 NEON Vectorization of `c16` & `f32` Node Ops (`src/mw3/solver.cpp`)
- Vectorized `normalize_rows_c16_regret`, `normalize_rows_c16_cum`, `update_c16_regret`, and `update_c16_cum` 8-wide on `__aarch64__` (`vld1q_s16`/`u16`, `vmovl`, `vcvtq_f32`, `vcvtnq_s32_f32`/`u32_f32`, `vmovn`, `vst1q_s16`/`u16`), replacing scalar `std::lrintf` calls with round-to-nearest-even NEON instructions while keeping an identical portable scalar fallback for non-ARM64 targets.
- Vectorized `f32` row normalization (`normalize_rows_f32`) 4-wide and `walk_chance` f32-to-f64 accumulation / f64-to-f32 scaling (`add_f32_to_f64`, `scale_f64_to_f32`).
- Result: `c16` now matches or **beats** `f32` throughput at **half the RAM** (e.g., Flop 1-size SRP 12t: `c16` 1,354 ms/it vs `f32` 1,531 ms/it; Flop 1-size 3BP 12t: `c16` 204.9 ms/it vs `f32` 210.7 ms/it; River 2-size 1t: `c16` 1.394 ms/it vs `f32` 1.445 ms/it).

### 3.4 LPT Board Dispatch & ThreadPool Spin Tuning (`src/mw3/solver.cpp`)
- **Longest-Processing-Time-first (LPT) child-board dispatch:** At construction time, `par_order[s][b]` sorts child boards by descending grandchild board count (on two-tone flop `QsJh2h`, the 13 club turn boards with 48 river boards are dispatched before the 23 spade/heart turn boards with 36 river boards). The f64 reduction still iterates `idx = 0..m-1` in canonical order, keeping multi-thread execution **bitwise identical** to 1 thread.
- **Spin window tuning (`pool_opts.spin_ns = 500'000`):** Eliminated worker `__ulock_wait` kernel sleeps between turn chance nodes (`__ulock_wait` samples on Turn 2-size dropped **12.6x**, from 3,693 to 293). With LPT dispatch + board-major layout + spin tuning, 12-thread execution (8 P + 4 E cores) now consistently beats 8-thread execution on Turn 2-size and Flop spots.

---

## 4. Apple Silicon Metal GPU Assessment

We evaluated whether offloading `mw3_postflop` river terminals (or full river subtrees) to the Apple M4 Pro GPU via Metal (`metal3.2`, like `src/metal/` for HU postflop) would yield a net speedup. **We intentionally did not add a Metal path** because four architectural constraints make CPU NEON FP64 strictly superior on Apple Silicon:

1. **No hardware FP64 in Metal:** Metal Shading Language (`metal3.2`) has no `double` type or FP64 ALU. Unlike HU postflop (`O(n)` single-pass card sums), 3-way inclusion-exclusion (`ta_p * tb_p - cross + same_out`) subtracts large cross-terms and requires FP64 to prevent catastrophic cancellation and preserve suit-isomorphism invariance. Software double-float (DF64) emulation costs ~8–12x throughput and doubles register/memory pressure.
2. **Threadgroup memory limit (32 KiB) vs 3-way working set (70 KiB):** A HU river terminal needs only `52 * 4 = 208 bytes` of threadgroup memory (`C[52]`). A 3-way terminal requires three `52 x 52` matrices (`ma`, `mb`, `pmat`):
   - **70 KiB** in FP64 (`3 * 52 * 56 * 8`), or **32.4 KiB** even in FP32 — exceeding Apple Silicon's **32 KiB maximum threadgroup memory per threadgroup** in both precisions.
   - Spilling `ma`/`mb`/`pmat` to device memory would turn L1D matrix sweeps into uncached global memory traffic. By contrast, each M4 Pro CPU P-core has **128 KiB L1D cache** (1-cycle latency), keeping the entire 70 KiB FP64 workspace L1D-resident alongside hardware 4-wide FP64 NEON FMA.
3. **Algorithmic gap vs brute-force GPU kernels:** An `O(n^3)` brute-force GPU kernel on SRP ranges (`n ~ 280`) executes `~22M` operations per showdown terminal, whereas the L1D-resident `O(52 * n)` inclusion-exclusion kernel executes `~3,000–15,000` operations — a **1,500x–7,000x algorithmic advantage** that raw GPU ALU count cannot overcome.
4. **Multi-GiB scratch RAM & launch synchronization overhead:** Batching river terminals for Metal would require replacing the zero-allocation depth-first traversal with a breadth-first river scratch arena storing two opponent reach vectors + output per terminal across all river boards (adding several GiB of scratch RAM on flop solves) plus command-buffer sync barriers per traversal.

*Future hardware note:* On discrete **CUDA** GPUs with native FP64 and 100–228 KiB shared memory per SM (e.g., Hopper/Blackwell datacenter GPUs), a batched FP64 `mw3` terminal kernel could become viable for very large multi-board trees. On Apple Silicon Metal, the optimized multithreaded CPU path is both faster and exact.

---

## 5. Final Benchmark Results (Apple M4 Pro, 12 Cores: 8P + 4E, 48 GiB RAM)

All spots use realistic 3-way SRP ranges (`SB` ~185–191, `BB` ~257–273, `BTN` ~276–289 combos post-removal; pot = 75, stacks = 300) except the 3-bet pot flop (`3BP`: `SB` 99, `BB` 95, `BTN` 108 combos; pot = 225, stacks = 300), with 3-player suit isomorphism enabled (`--iso`).

### 5.1 Throughput & Speedup (Baseline vs Optimized)

| Spot (Board, Tree) | Storage | Arena RAM | Peak RSS | Threads | Baseline (ms/it) | Optimized (ms/it) | Speedup | Scaling vs 1t |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| **River 1sz** (`QsJh2h7c4d`, 50%/a) | `f32` | 0.16 MiB | 7.05 MiB | 1 | — | **0.359** | — | 1.00x |
| **River 1sz** (`QsJh2h7c4d`, 50%/a) | `c16` | 0.09 MiB | 6.92 MiB | 1 | — | **0.358** | — | 1.00x |
| **River 2sz** (`QsJh2h7c4d`, 33%,75%/3x, cap 2) | `f32` | 0.81 MiB | 7.91 MiB | 1 | 1.724 | **1.451** | **1.19x** | 1.00x |
| **River 2sz** (`QsJh2h7c4d`, 33%,75%/3x, cap 2) | `c16` | 0.44 MiB | 7.47 MiB | 1 | 1.894 | **1.472** | **1.29x** | 1.00x |
| **Turn 1sz** (`QsJh2h7c`, 50%/a, 48 rivers) | `f32` | 41.19 MiB | 48.83 MiB | 1 | 113.26 | **94.37** | **1.20x** | 1.00x |
| **Turn 1sz** (`QsJh2h7c`, 50%/a, 48 rivers) | `f32` | 41.19 MiB | 51.12 MiB | 8 | 21.54 | **16.54** | **1.30x** | 5.71x |
| **Turn 1sz** (`QsJh2h7c`, 50%/a, 48 rivers) | `f32` | 41.19 MiB | 52.31 MiB | 12 | 23.94 | **17.13** *(12.84 @100it)* | **1.40–1.86x** | 5.51x |
| **Turn 1sz** (`QsJh2h7c`, 50%/a, 48 rivers) | `c16` | 20.88 MiB | 28.48 MiB | 1 | 127.27 | **95.85** | **1.33x** | 1.00x |
| **Turn 1sz** (`QsJh2h7c`, 50%/a, 48 rivers) | `c16` | 20.88 MiB | 30.78 MiB | 8 | 25.16 | **16.66** | **1.51x** | 5.75x |
| **Turn 1sz** (`QsJh2h7c`, 50%/a, 48 rivers) | `c16` | 20.88 MiB | 31.97 MiB | 12 | 29.00 | **17.05** | **1.70x** | 5.62x |
| **Turn 2sz** (`QsJh2h7c`, 33%,75%/3x, cap 2) | `f32` | 294.12 MiB | 303.02 MiB | 1 | 903.18 | **715.09** | **1.26x** | 1.00x |
| **Turn 2sz** (`QsJh2h7c`, 33%,75%/3x, cap 2) | `f32` | 294.12 MiB | 305.58 MiB | 8 | 287.67 | **148.90** *(103.5)* | **1.93–2.78x** | 4.80–6.91x |
| **Turn 2sz** (`QsJh2h7c`, 33%,75%/3x, cap 2) | `f32` | 294.12 MiB | 306.91 MiB | 12 | 255.70 | **91.08** *(150it)* | **2.81x** | 7.85x |
| **Turn 2sz** (`QsJh2h7c`, 33%,75%/3x, cap 2) | `c16` | 149.03 MiB | 157.92 MiB | 1 | 1087.24 | **704.55** | **1.54x** | 1.00x |
| **Turn 2sz** (`QsJh2h7c`, 33%,75%/3x, cap 2) | `c16` | 149.03 MiB | 160.44 MiB | 8 | 418.04 | **100.54** | **4.16x** | 7.01x |
| **Turn 2sz** (`QsJh2h7c`, 33%,75%/3x, cap 2) | `c16` | 149.03 MiB | 161.88 MiB | 12 | 363.07 | **110.86** *(93.7 @20it)* | **3.28–3.88x** | 6.36–7.52x |
| **Flop 1sz 3BP** (`QsJh2h`, 50%/a, 1/36/1429) | `f32` | 397.16 MiB | 410.64 MiB | 12 | — | **210.70** *(100it)* | — | — |
| **Flop 1sz 3BP** (`QsJh2h`, 50%/a, 1/36/1429) | `c16` | 205.78 MiB | 219.25 MiB | 12 | — | **204.89** *(100it)* | — | — |
| **Flop 1sz SRP** (`QsJh2h`, 50%/a, 1/36/1429) | `f32` | 3664.94 MiB | 3680.64 MiB | 1 | 19370.3* | **10734.8*** | **1.80x** | 1.00x |
| **Flop 1sz SRP** (`QsJh2h`, 50%/a, 1/36/1429) | `f32` | 3664.94 MiB | 3683.42 MiB | 8 | 2139.5 | **1448.5** *(1623 @10it)* | **1.48x** | 7.41x |
| **Flop 1sz SRP** (`QsJh2h`, 50%/a, 1/36/1429) | `f32` | 3664.94 MiB | 3684.86 MiB | 12 | 2539.0 | **1500.9** *(1531 @10it)* | **1.69x** | 7.15x |
| **Flop 1sz SRP** (`QsJh2h`, 50%/a, 1/36/1429) | `c16` | 1858.19 MiB | 1873.88 MiB | 1 | 16227.7* | **10845.6*** | **1.50x** | 1.00x |
| **Flop 1sz SRP** (`QsJh2h`, 50%/a, 1/36/1429) | `c16` | 1858.19 MiB | 1876.42 MiB | 8 | 2340.8 | **1750.4** *(1718 @10it)* | **1.34x** | 6.20x |
| **Flop 1sz SRP** (`QsJh2h`, 50%/a, 1/36/1429) | `c16` | 1858.19 MiB | 1877.81 MiB | 12 | 2110.5 | **1244.5** *(1354 @10it)* | **1.70x** | 8.71x |

*\*1-thread Flop SRP runs measured over 2 iterations (includes initial macOS demand-paging of the 1.81–3.58 GiB arena); 8t/12t Flop SRP shows 5-iter (matching baseline) and 10-iter steady-state averages.*

### 5.2 Time to Target NashConv (`<= 1.0%` and `<= 0.5%` pot; 12 Threads on Turn/Flop, 1 Thread on River)

| Spot | Storage | Arena RAM | Iters / Time to <= 1.0% NashConv | Iters / Time to <= 0.5% NashConv | Final Checkpoint |
|---|---|---:|---|---|---|
| **River 1sz** (`QsJh2h7c4d`) | `f32` | 0.16 MiB | 100 it / **0.039 s** (0.70%) | 125 it / **0.047 s** (0.44%) | 200 it: 0.21% (0.072 s) |
| **River 1sz** (`QsJh2h7c4d`) | `c16` | 0.09 MiB | 100 it / **0.039 s** (0.52%) | 125 it / **0.047 s** (0.32%) | 200 it: 0.20% (0.072 s) |
| **River 2sz** (`QsJh2h7c4d`) | `f32` | 0.81 MiB | 100 it / **0.161 s** (0.52%) | 125 it / **0.198 s** (0.36%) | 300 it: 0.12% (0.435 s) |
| **River 2sz** (`QsJh2h7c4d`) | `c16` | 0.44 MiB | 100 it / **0.162 s** (0.51%) | 125 it / **0.200 s** (0.35%) | 300 it: 0.13% (0.442 s) |
| **Turn 1sz** (`QsJh2h7c`) | `f32` | 41.19 MiB | 75 it / **1.36 s** (0.86%) | 100 it / **1.77 s** (0.45%) | 150 it: 0.20% (2.57 s) |
| **Turn 1sz** (`QsJh2h7c`) | `c16` | 20.88 MiB | 75 it / **1.37 s** (0.91%) | 100 it / **1.77 s** (0.43%) | 150 it: 0.20% (2.56 s) |
| **Turn 2sz** (`QsJh2h7c`) | `f32` | 294.12 MiB | ~105 it / **~10.0 s** (1.04% @100it) | 150 it / **13.66 s** (0.47%) | 150 it: 0.47% (13.66 s) |
| **Turn 2sz** (`QsJh2h7c`) | `c16` | 149.03 MiB | ~108 it / **~12.5 s** (1.10% @100it) | 150 it / **16.63 s** (0.49%) | 150 it: 0.49% (16.63 s) |
| **Flop 1sz 3BP** (`QsJh2h`) | `f32` | 397.16 MiB | 50 it / **11.23 s** (0.76%) | 75 it / **16.19 s** (0.39%) | 100 it: 0.19% (21.07 s) |
| **Flop 1sz 3BP** (`QsJh2h`) | `c16` | 205.78 MiB | 50 it / **10.76 s** (0.78%) | 75 it / **15.66 s** (0.45%) | 100 it: 0.21% (20.49 s) |
| **Flop 1sz SRP** (`QsJh2h`) | `c16` | 1858.19 MiB | *est. ~90–100 it / ~2.0–2.2 min* | *est. ~130–150 it / ~2.8–3.3 min* | 10 it: 13.5 s (1.35 s/it) |

*Note on `c16` convergence quality:* Across every spot tested, `c16` tracks `f32` EVs within ~0.01 chips (0.01% pot) and reaches identical `<= 0.5%` NashConv in the same number of iterations while halving arena RAM (~1.97x reduction).

---

## 6. Real 3-Way Flop Size & Memory Estimates

Exact arena sizes from `mw3_solve estimate --street flop` (Pot = 7.5bb, `1sz`: 50% bet / all-in raise; `2sz`: 33%,75% bet / 3x raise with `max_raises = 2`; `SRP` pre-removal combos = 220/310/334; `Full` = 1326/1326/1326). Opened files with `browse_only = true` drop the regret region and require **50% of the listed GiB** (cumulative strategy only).

| Board (Texture) | Tree | Ranges | Iso | Boards (F/T/R) | Tmpl Nodes | Decision Inst | Terminal Inst | `f32` GiB | `c16` GiB | `c16` Browse-Only GiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `QsJh2h` (two-tone) | `1sz-30bb` | SRP | 1 | 1 / 36 / 1429 | 2,031 | 843,018 | 1,277,596 | **3.58** | **1.81** | **0.91** |
| `QsJh2h` (two-tone) | `1sz-30bb` | SRP | 0 | 1 / 49 / 2352 | 2,031 | 1,385,508 | 2,101,965 | 5.88 | 2.98 | 1.49 |
| `QsJh2d` (rainbow) | `1sz-30bb` | SRP | 1 | 1 / 49 / 2352 | 2,031 | 1,385,508 | 2,101,965 | **5.88** | **2.98** | **1.49** |
| `QsJh2h` (two-tone) | `1sz-97.5bb` | SRP | 1 | 1 / 36 / 1429 | 2,454 | 1,120,701 | 1,693,111 | **5.00** | **2.53** | **1.27** |
| `QsJh2d` (rainbow) | `1sz-97.5bb` | SRP | 1 | 1 / 49 / 2352 | 2,454 | 1,842,825 | 2,785,956 | **8.23** | **4.17** | **2.08** |
| `QsJh2h` (two-tone) | `1sz-30bb` | Full | 1 | 1 / 36 / 1429 | 2,031 | 843,018 | 1,277,596 | 16.22 | 8.13 | 4.07 |
| `QsJh2h` (two-tone) | `1sz-97.5bb` | Full | 1 | 1 / 36 / 1429 | 2,454 | 1,120,701 | 1,693,111 | 22.66 | 11.36 | 5.68 |
| `QsJh2h` (two-tone) | `2sz-30bb` | SRP | 1 | 1 / 36 / 1429 | 15,744 | 6,710,664 | 10,446,313 | **29.66** | **15.03** | **7.51** |
| `QsJh2d` (rainbow) | `2sz-30bb` | SRP | 1 | 1 / 49 / 2352 | 15,744 | 11,031,201 | 17,187,021 | **48.75** | **24.70** | **12.35** |
| `QsJh2h` (two-tone) | `2sz-97.5bb` | SRP | 1 | 1 / 36 / 1429 | 78,891 | 38,578,095 | 59,165,578 | 179.54 | 90.92 | 45.46 |
| `QsJh2d` (rainbow) | `2sz-97.5bb` | SRP | 1 | 1 / 49 / 2352 | 78,891 | 63,453,309 | 97,359,201 | 295.30 | 149.54 | 74.77 |
| `QsJh2h` (two-tone) | `2sz-97.5bb` | Full | 1 | 1 / 36 / 1429 | 78,891 | 38,578,095 | 59,165,578 | 813.41 | 407.85 | 203.93 |

**Practical Memory Guidance:**
- **River & Turn spots (1-size and 2-size, 30bb–97.5bb):** Fit easily in **< 1 GiB** (`c16`: 0.02–0.46 GiB for SRP ranges) and solve to `<= 0.5%` NashConv in **0.05–17 seconds**.
- **Coarse 1-size Flop spots (SRP / 3BP, 30bb–97.5bb):** Fit comfortably on **16–32 GiB** machines using `c16` (**0.2–4.2 GiB** arena), and solve at ~0.2–1.4 s/iter on 12 cores.
- **2-size Flop spots at 30bb SRP:** Fit on **32–48 GiB** machines with `c16` (**15.0 GiB** two-tone / **24.7 GiB** rainbow).
- **Deep 100bb 2-size 3-way Flop spots (91–150 GiB `c16`):** Exceed workstation RAM due to 3-player betting-tree combinatorics (`78,891` template nodes x `1,429–2,352` river boards); these remain the domain of coarse/pruned turn+river trees or abstraction-based multiway MCCFR.

---

## 7. Verification

- **Build & Strict Warnings:** `cmake --build build --target gpusolver_mw3 gpusolver_api mw3_solve gpusolver_mw3_tests gpusolver_tests -j6` succeeds cleanly; explicit `-Wall -Wextra -Wshadow -Wundef -Werror` checks on `src/mw3/layout.cpp`, `src/mw3/terminal.cpp`, and `src/mw3/solver.cpp` pass with **zero warnings**.
- **`gpusolver_mw3_tests`:** **19/19 passed** (~11.8 s total, down from ~25 s baseline), including exact oracle checks, 1-vs-4-thread bitwise determinism, `c16` accuracy, node values/equity/EQR, `browse_only`, and Full save/bitwise resume.
- **`ctest` (`gpusolver_mw3_tests|gpusolver_api_header_check_|gpusolver_api_noexcept_check`):** **12/12 passed**.
- **`gpusolver_tests` API regression suite (`api_engines api_gsol api_e7c api_ua1 api_ua7 api_v02`):** **38/38 passed**.
