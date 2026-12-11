# gpures: a device-resident exact HU postflop engine on CUDA with CUDA Graph replay (prototype)

Package gpures (PLAN.md §9 "Later / deferred: CUDA Graph replay"; multiplatform.md §5.2 follow-up). Branch
`eng/gpu-resident` from main `4f6b00e4`. Requested by the user as a **prototype**: an engine for trees that
fit entirely in GPU memory, with the whole iteration on the device and replayed as a CUDA Graph. Status and
results: §6; what remains: §8.

## 1. Goal, scope, non-goals

Today the CUDA hybrid (`HybridSolver<CudaDevice>`, multiplatform.md §5.2) keeps only the river boards'
regrets and cumulative strategies on the GPU. Per training traversal the host runs the upper streets (flop,
turn) on the CPU pool, gathers the turn chance nodes' reach rows into pinned memory, submits the river
parts, waits for them, sums the device's per-(river board, subtree root) rows in f64 on the CPU and finishes
the upper streets bottom-up. On large trees the river kernels dominate and the hybrid is 4.5-4.7× the CPU
(S3, S4). On small trees the fixed per-traversal host work and the synchronization dominate: S2 (a 10 MB
turn tree) runs at 0.54× of `cpu` (mp_p4b_tuning.md §4.6).

**Goal.** One engine that keeps *everything* of an exact solve on the device and runs an iteration without
the host: every street's regret / strategy update, the terminals, the reach / value propagation across
streets and the f64 chance sums, in a fixed order, deterministic. The iteration's launch sequence is fixed,
so it is captured once as a CUDA Graph and replayed. Measured against the hybrid and `cpu` on turn spots
first, then flop roots.

**Scope of the prototype.**

* CUDA only. Turn roots first, flop roots in the same code (§7). River roots are refused (one board: the
  CPU is already ~0.02 ms per iteration on S1).
* Full width, no node locks, no public chance sampling, no bucket-tied training (all refused with
  `std::invalid_argument`; the hybrid handles them). Rake is supported (the hybrid's raked river kernel; the
  upper streets' folds already carry the rake in their payoff).
* A new `Solver` (`gs::cuda::ResidentSolver`, `src/cuda/resident_solver.{hpp,cpp}`), selectable in
  `bench/solve --backend resident`. Not wired into HuBackend, the session layer or the GUI (decision D1, §3.7).
  Every existing engine and default is bitwise unchanged.

**Non-goals.** Metal (§8.4 notes the analogue), batching several trees per graph (designed in §8.2, not
built), trees larger than VRAM (they stay on the hybrid).

## 2. Profile of today's hybrid (step 1)

Filled in §6.1 (measured with `nsys` on the box before the engine was timed).

## 3. Design

### 3.1 What lives on the device

* **The arena, byte for byte.** The device holds a copy of the whole `TreeLayout` arena with the host
  layout: the regret and cumulative-strategy regions of every street and the upper streets' scratch rows.
  Every offset of CpuEngine (`reg_off`, `cum_off`, `scr_off`, `strat_bs`, `scr_bs`, `owner`) is therefore a
  device offset, and the river kernel addresses it exactly as Metal does (`reach_base = strat_base = arena`,
  `slot = river board`). The device arena starts at zero, as the host arena does.
* **River programs** (unchanged from the hybrid): `build_river_program` (src/hybrid/program_builder.hpp)
  builds per traverser the subtree programs, decision ops, child rows and terminal lane groups; the terminal
  tables (`RiverTerminalIndex` per traverser over the unique river boards) and the river board index are
  uploaded as the hybrid does. **Items**: every (river board, subtree root), turn-major, `item = item_base[t]
  + (rb - c0) × n_roots + r` (the hybrid's numbering at fraction 1). **Output rows**: `[item][out_stride]`
  floats in device memory (the hybrid writes them to mapped host memory; here nothing leaves the device).
* **Upper programs** (new, `src/cuda/resident.h`): per traverser a list of `UpOp`s (128 bytes each), grouped
  into levels, plus a table of child row offsets (`child_off`, u64 arena bytes). One op = one node instance
  (node, board) of CpuEngine's depth schedule (`top[p]`, `bot[p]`), or one chance sum:

  | kind | from | fields |
  |---|---|---|
  | `kUpTop` | `top_item` | pull: `pull_src` (parent chance reach row), `scale` = 1 / (cards that can still come), `row` (own reach row); push: `reach` (owner's row), `reg` / `cum`, `k`, `st`, `u` = 1/k, `child` (children's reach rows) |
  | `kUpFold` | `bot_item` fold | `reach`, `row` (output, may alias `reach`), `payoff` (f64 `payoff_d`), `mask` (board) |
  | `kUpTrav` / `kUpOpp` | `bot_item` decision | `row`, `reg`, `cum`, `k`, `st`, `u`, `child` (children's cfv rows) |
  | `kUpChance` | `offload_task` + `reduce_item` (river sums), `bot_item` flop chance | source rows `src + (cb - c0) × src_stride` for child boards `[c0, c1)` (river output rows or arena rows), `grp` (index of board c0 in the group CSR), `perm[0..n_groups)`, `row` (chance node's cfv row) |

  Level order: top-down levels in depth order, then the river chance sums (one level: every (subtree root,
  turn board)), then bottom-up levels deepest first. Within a level no op reads a row another op of the level
  writes (CpuEngine's own invariant: its pool runs a level's items concurrently).
* **Tables for the upper ops**: the isomorphism group CSR over child boards (river boards, then turn boards:
  CpuEngine's `child_grps`), `HandPermutations::perm[p]`, the hands' cards and masks of both players,
  `same_hand[p]`, and per card the opponent's hands holding it (CSR, ascending index) for the folds; the
  opponent's initial weights (the root reach).
* **Iteration bookkeeping**: a table of DCFR factors (alpha, beta, gamma, pad) for up to 1024 iterations, an
  iteration counter, and `cur[4]`, the current iteration's factors, all in device memory.

### 3.2 One traversal and one iteration

A training traversal of player p is this fixed launch sequence on one stream:

1. **Root reach**: device-to-device copy of the opponent's initial weights into the root's reach row
   (CpuEngine::traverse).
2. **Top-down levels** (`up_level_kernel<mode>`, one launch per level): grid = (ops, ⌈max(nh) / 128⌉), one
   hand per thread. Pull: `row[j] = pull_src[j] × scale`. Push: x = max(r, 0) (training; the cumulative
   strategy in evaluation modes), D = Σ_a x_a in action order, σ_a = (D == +0 ? 1/k : x_a / D), child_a[j] =
   σ_a × reach[j]: `push_opp`'s scalar tail.
3. **River**: the hybrid's `river_train` kernel over every item, persistent blocks (one wave), training
   factors read from `cur` (a new optional `GsRiverArgs::factors` pointer; null for every other caller, so
   the hybrid's launches are unchanged).
4. **River chance sums** (one launch, op kind `kUpChance`): per (subtree root r, turn t, hand i), f64 over
   the turn's river boards in order: `acc += double(out[item(rb, r)][i])`; per isomorphic group g,
   `acc_g += double(out[..][perm_g[i]])` over the boards whose group list names g; then
   `row[i] = float(acc + Σ_g acc_g)`. This is exactly the hybrid's sum at fraction 1 (one partial slot per
   turn, `offload_task` then `reduce_item` then `finalize_chance`).
5. **Bottom-up levels**, deepest first. Fold: the block stages the reach row in shared memory, then f64 sums
   in the CPU's order: per card c, Σ over the opponent hands holding c in index order (52 threads), the total
   over every hand in index order (one thread), blocked or zero reach skipped; then out[i] =
   float(payoff × (total + same − csum[c1] − csum[c2])) (`detail::fold_f64`). Traverser decision node: σ from
   max(regret, 0) (average: the cumulative strategy; best response: max over actions in order), cfv = Σ σ_a
   cfv_a in action order, then (training) cum = keep ? cum × γ + σ : σ and regret = (r × (signbit r ? β : α)
   + cfv_a) − cfv (`trav_k`). Opponent node: Σ_a cfv_a in action order. Flop chance node: as step 4 over the
   turn boards' cfv rows (`bot_item`).

A training **iteration** is `begin_iteration` (one thread: `cur = table[counter]; ++counter`) then the
traversals of players 0 and 1. Launches per iteration: 1 + Σ_p (1 copy + top levels + 1 memset + 1 river +
1 chance + bottom levels): 26 on the S2-like test turn, 40 on the small test flop.

### 3.3 Numerics: what agrees with what, bitwise or within a tolerance

* **Bitwise with the CUDA hybrid at `gpu_fraction = 1`** for the same river kernel shape (lanes, threads per
  block; blocks and graph / direct launches never change a bit). The hybrid at fraction 1 runs the same river
  kernel on every board and CpuEngine's upper streets on the host; the upper kernels repeat CpuEngine's
  per-element operations in the same order (IEEE f32, `-fmad=false`, no fast math, the same `1.0f / k`
  constants), and the f64 sums run in CpuEngine's order (folds: hand index order; chance sums: board order,
  then groups in order). CpuEngine's SIMD loops are elementwise equal to their scalar tails (src/core/
  solver_cpu.cpp), including the zero-reach skip in `push_opp` (σ × ±0 = ±0 = the copied reach). So training
  rows, exploitability, root values, current values and `average_cfv` rows are bit for bit the hybrid's.
  This is the main correctness gate (§4 G1): it checks every upper-street kernel against CPU code exactly.
* **Against CpuSolver**: as every GPU device: node arithmetic is the CPU's, the river terminal scans sum in a
  different order, so iterates agree to f32 rounding (the hybrid suite's tolerances, tests/hybrid_suite.hpp),
  and later iterates follow the CPU's convergence curve (regret matching amplifies last-bit differences where
  hands tie).
* **Deterministic run to run**: every kernel is a fixed function of its inputs (each river item is computed by
  one block, the claim order does not matter; every f64 sum has a fixed order and one thread), one stream.

### 3.4 CUDA Graph replay

* The training iteration (§3.2) is captured once on the solver's stream (`cudaStreamBeginCapture`, thread-local
  mode) at the first `iterate()` and instantiated; `iterate(n)` then calls `cudaGraphLaunch` n times back to
  back and synchronizes once. Nothing in the graph depends on the iteration number except `cur`, which
  `begin_iteration` reads from the factor table on the device, so the same graph replays every iteration.
* The factor table is a window of 1024 iterations `[base, base + 1024)` (`discount_factors()` on the host, so
  the factors are CpuEngine's floats); the device counter is `iteration − base`. A new window is uploaded on the
  stream (after a synchronization: queued iterations read the old one) only when the next iteration leaves the
  window, or after `set_iterations`; so `iterate(1)`, as bench/solve and the session layer call it, costs one
  graph launch and one stream synchronization.
* `cuda_graph = false` issues the same launches directly each iteration (A/B measurements; identical bits,
  tested).
* The river kernel's dynamic shared memory limit is raised before capture (by the occupancy query of the
  setup), so no `cudaFuncSetAttribute` runs inside the capture.

### 3.5 Evaluation, strategy reads, state

* **Best response, current values, root values, `average_cfv`**: the same traversal in the evaluation modes
  (river kernel `GS_CUDA_RIVER_BEST_RESPONSE` / `_AVERAGE`; upper kernels the same modes), launched directly;
  only the root cfv row (`num_hands(p)` floats) comes back, and the host sums weight × cfv in f64 in hand
  order as CpuEngine does. `average_cfv` copies the scratch region back once. Locks are refused, so best
  responses need no lock handling.
* **Strategy reads** (`average_strategy`, `current_strategy`) copy only the instance's row (k action rows) from
  the device into the host arena and read it with the shared helpers. **`set_average_strategy`** writes the row
  on the host and copies it to the device.
* **State**: `arena()` copies the whole device arena back; `state_arena()` also marks the host copy as newer
  (the next device use uploads it); `set_iterations(t)` continues DCFR at t. Continuation is bitwise (tested).

### 3.6 Fits-in-VRAM check and fallback

Before allocating, the constructor sums every device allocation it will make (arena, output rows, river
workspaces = blocks × rows × ss floats, all tables, the factor table) into `gpu_bytes_needed()` and compares
it with the budget: `gpu_memory_budget` if set, at most the free device memory less the hybrid's reserve
(max(256 MiB, 5% of the total)), read under the process-wide setup gate (hybrid/device_memory.hpp; the
allocations are reported to the ledger). If it does not fit it throws `std::runtime_error`;
`bench/solve --backend resident` then prints `resident: fallback to hybrid (...)` and runs the hybrid. On the
12 GiB RTX 5070 that admits S2 (20 MB), the 57 / 87 MB turn trees and S3 (≈3 GB); S4 (11.7 GiB arena) falls
back.

### 3.7 Decisions taken by default (conservative; listed for the user)

* **D1. Not a product backend yet.** ResidentSolver is reachable from `bench/solve --backend resident` and the
  tests only; HuBackend, the `"backend"` engine option, `estimate()`, isolver and the GUI are unchanged. Making
  it the automatic choice for trees that fit is a follow-up once it wins on the spots that matter (§8.1).
* **D2. Serial f64 sums in the CPU's order** (folds over ~1300 hands, chance sums over 44-49 boards) instead of
  parallel tree reductions: exactly the CPU's (and the hybrid's) values, at a latency cost per fold level.
* **D3. Refusals instead of partial support**: river roots, locks, sampling, tied training, browse-only.
* **D4. Fallback = the hybrid**, decided by the caller (bench prints it), not inside the solver.

## 4. Gates

| # | Gate | Threshold | Test |
|---|---|---|---|
| G1 | Bitwise equal to the CUDA hybrid at `gpu_fraction = 1` (same lanes / threads): regret and cumulative regions, exploitability, root values, current values, `average_cfv` rows, after 1, 3, 10 iterations | exact (`memcmp`, `==`) | `cuda_resident_equals_hybrid_at_fraction_1` (turn narrow / iso / raked, S2-like wide turn, flop, flop iso) |
| G2 | Iteration 1 vs CpuSolver | regrets and cumulative strategies within 1e-4 relative; exploitability within 1e-4 relative; root EVs within 1e-4 × pot; iteration 2 within 1e-4 (1e-2 on the tie-heavy flop) | `cuda_resident_first_iterations_match_cpu` (hybrid suite), `..._rake_first_iteration_matches_cpu` |
| G3 | Convergence curve vs CpuSolver at 5 ... 200 iterations | factor ≤ 1.05 (S2-like turn), ≤ 1.3 (tie-heavy narrow flop), ≤ 1.15 (wide flop), or within 1e-3% pot; game values within 1e-3 × pot | `cuda_resident_convergence_curve_matches_cpu` |
| G4 | Converged values and references | 400 it: < 0.5% pot, game values within 0.005 × pot of cpu; S2 and R2 traces within 2× of postflop-solver's, game values within 0.005 × pot | `..._converged_values_match_cpu`, `..._matches_pfs_S2_turn`, `..._rake_*` |
| G5 | Deterministic | bitwise across runs, block counts, threads, graph vs direct, chunked calls, continuation | `..._deterministic`, `..._reproducible_wide_ranges`, `..._graph_equals_direct_launches`, `..._long_runs_chunk_the_factor_table`, `..._continuation_and_state_arena` |
| G6 | Fixed profiles | best response within 1e-5 × pot of cpu and bitwise the hybrid's device evaluation; per-hand root EVs within 5e-5 × pot | `..._strategies_and_fixed_profiles` |
| G7 | Fit check and refusals | a budget of `gpu_bytes_needed() − 1` throws `runtime_error`, `gpu_bytes_needed()` fits; device memory held ≤ the figure; river root throws `invalid_argument` | `..._refusals_and_fit_check` |
| G8 | Existing engines unchanged | the full CUDA test binary and ctest on the box (CUDA and CPU-only builds), macOS ctest | §6.3 |
| G9 | Performance (prototype: measured, not a pass / fail) | ms/iteration vs hybrid and `cpu`, one run per configuration under the measure lock | §6.2 |

## 5. Test plan

`tests/cuda/test_cuda_resident.cpp` (in `gpusolver_cuda_tests`, CUDA builds only): G1-G7 above, the hybrid
suite's bodies run on ResidentSolver through a factory that maps HybridSolverOptions (lanes, threads,
threadgroups → river blocks). CPU-only and Metal builds compile none of it: the sources are in
`gpusolver_cuda` / `gpusolver_cuda_hybrid` (cmake/GpusolverCuda.cmake) and bench/solve's resident branch is
under `GPUSOLVER_HAS_CUDA`.

## 6. Results

### 6.1 Profile of the hybrid (nsys)

(pending)

### 6.2 Measurements

(pending)

### 6.3 Test runs

(pending)

## 7. Flop roots

(pending)

## 8. Follow-ups

### 8.1 Toward a product backend

(pending: after the measurements)

### 8.2 Batching several trees per graph (designed, not built)

Small trees leave the GPU mostly idle: one turn tree's river kernel has a few hundred to a few thousand
items for one wave of ~200 blocks, and each upper level is a handful of blocks. Several trees of one job
(the GUI's runouts and multi-flop studies, MC11's flop roots, a batch of turn spots) can share one iteration:

* **Step 1, streams (no kernel change).** K ResidentSolvers, each with its own stream and graph, launched
  round-robin by one host thread (`cudaGraphLaunch` is ~2-3 µs of host time). The GPU overlaps their kernels;
  the launch count per tree is unchanged. Cheap to build; gains while the trees' kernels are latency-bound.
* **Step 2, one graph over a batch.** One device arena that concatenates the K arenas (each tree's offsets
  rebased by its arena base: every op, DecOp and SubtreeProg offset is an arena byte offset already, so
  rebasing is an addition at build time). Level ℓ of the batch is the union of every tree's level ℓ (trees
  shorter than the deepest contribute nothing), so a batch iteration has as many launches as its deepest tree,
  not K times as many. River items concatenated; per-item tables: `GsRiverItem::slot` stays the storage slot,
  the program index `root` indexes the concatenated programs, and the terminal tables are concatenated with a
  common `concat_stride` and `n_trav` padded to the batch's maximum (hands beyond a tree's own count have zero
  weight and blocked lookups, so they contribute exact zeros). Per-level `n_trav` / `n_opp` become per-op fields
  (the level kernels already loop per op). The f64 sums stay per tree (each chance op belongs to one tree), so
  each tree's values are bitwise those of its solo run with the same kernel shape: the batch is testable
  against K solo runs exactly.
* **What it needs.** All trees in a batch share the iteration count and DCFR parameters (one factor table);
  evaluation and strategy reads address a tree by its arena base; the fits check sums the batch. Trees with
  different hand counts pay the padding in the river kernel (at most the larger range's cost).
* **Expected gain.** Launch overhead per tree drops by K; occupancy rises until the river kernel saturates the
  GPU (S3-sized trees already do, so batching targets trees below ~100 MB of arena).

### 8.3 Kernel-level work left

(pending: after the measurements)

### 8.4 Metal analogue (out of scope)

Metal has no graph capture, but it has the pieces: **indirect command buffers** (`MTLIndirectCommandBuffer`)
encode a fixed sequence of compute dispatches once and replay it with one `executeCommandsInBuffer` per
iteration, and on unified memory the "resident" arena is simply the shared arena (no copies at all). The same
level programs (`UpOp`) and the existing `river_solve.metal` would run unchanged in structure; the f64 sums are
the obstacle: Apple GPUs have no f64, so the chance sums and folds would need an exact alternative (e.g. two-
float or integer fixed-point accumulation in a fixed order) or would stay on the CPU, which on unified memory
reads the device's rows without a copy (today's hybrid already does that). Metal's per-traversal cost today is
dominated by the CPU's upper streets and the SoC sharing (m6.md §6), not by submission, so the gain would be
smaller than on CUDA.

## 9. Risks

* **Serial f64 chains** (D2) put a latency floor on each fold level and on the chance sums (§6.2 measures it).
* **VRAM**: the engine needs the whole arena on the device; trees above ~10.5 GiB on a 12 GiB card fall back.
  16-bit storage (multiplatform.md §5.7) would double that, at a numerics cost.
* **Graph and the CUDA driver**: graphs are captured once per solver; a driver that rejects a captured call
  (none today) would throw at the first `iterate()`; `cuda_graph = false` is the escape hatch.
* **Kernel change shared with the hybrid**: the river kernel gained one optional pointer and one branch; its
  values are unchanged (G1, G8), its register use could move by a few (checked in the hybrid's timings, §6.2).
