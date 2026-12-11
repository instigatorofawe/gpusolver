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
* Full width, no node locks, no public chance sampling, no bucket-tied training (the hybrid handles them).
  `set_locks` throws `std::logic_error`, the `Solver` contract for a backend that cannot lock;
  `tied_access()` is null; sampling and tied training have no option in `ResidentSolverOptions`. Rake is supported (the hybrid's raked river kernel; the
  upper streets' folds already carry the rake in their payoff).
* A new `Solver` (`gs::cuda::ResidentSolver`, `src/cuda/resident_solver.{hpp,cpp}`), selectable in
  `bench/solve --backend resident`. Not wired into HuBackend, the session layer or the GUI (decision D1, §3.7).
  Every existing engine and default is bitwise unchanged.

**Non-goals.** Metal (§8.4 notes the analogue), batching several trees per graph (designed in §8.2, not
built), trees larger than VRAM (they stay on the hybrid).

## 2. Profile of today's hybrid (step 1)

Measured with `nsys` on the box (§6.1 has the method and the tables). Share of the training window in which
the GPU runs anything (kernels, copies, memsets):

| Spot | arena | hybrid: GPU busy | GPU idle (host upper streets, f64 sums, launch and sync gaps) | launching thread outside CUDA calls |
|---|---:|---:|---:|---:|
| S2 QsJh2h8d (turn) | 10 MB | 7.0% | 93.0% | 99.6% |
| T1 QsJh2h8d, 33/75/150% (turn) | 137 MB | 28.5% | 71.5% | 99.3% |
| S3 QsJh2d (flop) | 2.75 GiB | 52.2% | 47.8% | 99.5% |
| S4 QsJh2h (large flop, f = 0.865) | 11.7 GiB | 45.0% | 55.0% | 99.9% |

The hybrid's launch calls themselves are negligible (< 1% of the window: 2-4 launches per traversal); what
leaves the GPU idle is the host's own work between the device parts: the upper streets on the CPU pool,
gathering reach rows and summing the device's rows in f64, during which the GPU has nothing queued. On the
turn spots the GPU is idle 70-93% of the time. Profiled while the box carried other packages' work (load
18-22, niced); the hybrid's host part is the side that load slows, so the idle shares are upper bounds for an
idle box (on S2 idle: 0.355 ms/iteration against 2.04 under nsys and load), but the structure is the same.
The engine (§3) removes exactly that host part.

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
5. **Folds, beside the river kernel.** A fold reads only its reach row (complete after step 2; an owner's row
   is overwritten only later, by the owner's own bottom-up op) and writes only its own row, read only by its
   parent. So every fold of the traversal (all depths, both streets) is one launch on a side stream, forked
   before the river kernel and joined after it (in the graph: a parallel branch). Each fold is one block:
   it stages the reach row in shared memory with blocked hands zeroed, then f64 sums in the CPU's order: per
   card c, Σ over the opponent hands holding c in index order (52 threads), the total over every hand in index
   order (one thread); then out[i] = float(payoff × (total + same − csum[c1] − csum[c2]))
   (`detail::fold_f64`). The CPU skips blocked and zero-reach hands; adding +0.0 to a sum of non-negative terms
   leaves it unchanged, so the branch-free chains give its bits.
6. **Bottom-up levels**, deepest first (folds excluded). Traverser decision node: σ from
   max(regret, 0) (average: the cumulative strategy; best response: max over actions in order), cfv = Σ σ_a
   cfv_a in action order, then (training) cum = keep ? cum × γ + σ : σ and regret = (r × (signbit r ? β : α)
   + cfv_a) − cfv (`trav_k`). Opponent node: Σ_a cfv_a in action order. Flop chance node: as step 4 over the
   turn boards' cfv rows (`bot_item`).

A training **iteration** is `begin_iteration` (one thread: `cur = table[counter]; ++counter`) then the
traversals of players 0 and 1. Launches per iteration: 1 + Σ_p (1 copy + top levels + 1 memset + 1 folds +
1 river + 1 chance + other bottom levels): 26 on S2, 32 on T1, 47 on S3 QsJh2d.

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
* **Copy ordering**: the solver's two streams are non-blocking, so they do not wait for the legacy default
  stream, and a `cudaMemcpy` from pageable memory may return before its DMA has landed. Every arena copy (state
  loads, strategy rows, the root cfv row) therefore runs as `cudaMemcpyAsync` on the working stream followed by
  a stream synchronization, and setup's table uploads and memsets (legacy stream) end with a
  `cudaDeviceSynchronize` before any kernel can run (as CudaDevice's locked-row upload; review fix, §6.4).
* The strategy reads are `const` but write the host arena, so they are not safe to call concurrently
  (single-threaded use only, as bench and the tests; matters once the engine is wired into the GUI).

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
  parallel tree reductions: exactly the CPU's (and the hybrid's) values. The fold's one-thread total is a chain
  of ~1300 dependent f64 adds (~25-30 µs on the RTX 5070, whose f64 rate is 1/64); one fold launch per
  traversal beside the river kernel hides it (§6.2).
* **D3. Refusals instead of partial support**: river roots (`std::invalid_argument`), locks
  (`std::logic_error`, the `Solver` default), sampling and tied training (no option; `tied_access()` null).
* **D4. Fallback = the hybrid**, decided by the caller (bench prints it), not inside the solver.

## 4. Gates

| # | Gate | Threshold | Test |
|---|---|---|---|
| G1 | Bitwise equal to the CUDA hybrid at `gpu_fraction = 1` (same lanes / threads): regret and cumulative regions, exploitability, root values, current values, `average_cfv` rows, after 1, 3, 10 iterations | exact (`memcmp`, `==`) | `cuda_resident_equals_hybrid_at_fraction_1` (turn narrow / iso / raked, S2-like wide turn, flop, flop iso) |
| G2 | Iteration 1 vs CpuSolver | regrets and cumulative strategies within 1e-4 relative; exploitability within 1e-4 relative; root EVs within 1e-4 × pot; iteration 2 within 1e-4 (1e-2 on the tie-heavy flop) | `cuda_resident_first_iterations_match_cpu` (hybrid suite), `..._rake_first_iteration_matches_cpu` |
| G3 | Convergence curve vs CpuSolver at 5 ... 200 iterations (coarse: bounds set just above the measured worst), and bitwise the CUDA hybrid at fraction 1 at every checkpoint through 250 (exact) | factor ≤ 1.05 (S2-like turn), ≤ 1.3 (tie-heavy narrow flop), ≤ 1.15 (wide flop), or within 1e-3% pot; hybrid `==`; game values at 250 within 1e-3 × pot | `cuda_resident_convergence_curve_matches_cpu` |
| G4 | Converged values and references | 400 it: < 0.5% pot, game values within 0.005 × pot of cpu; S2 and R2 traces within 2× of postflop-solver's, game values within 0.005 × pot | `..._converged_values_match_cpu`, `..._matches_pfs_S2_turn`, `..._rake_*` |
| G5 | Deterministic | bitwise across runs, block counts, threads, graph vs direct, chunked calls, continuation; across the factor-table window crossing at 1024: bitwise the hybrid at fraction 1 at 1030 and a solver continued from 1000 (window base 1000) at 1500; repeated upload-then-kernel paths bitwise one reference | `..._deterministic`, `..._reproducible_wide_ranges`, `..._graph_equals_direct_launches`, `..._long_runs_chunk_the_factor_table`, `..._uploads_land_before_kernels`, `..._continuation_and_state_arena` |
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

Box: RTX 5070 (48 SMs, 12 GiB), Ryzen 7 9700X (8 cores / 16 threads), CUDA 13.0, clang 18, Release,
`-DCMAKE_CUDA_ARCHITECTURES=120`, branch `eng/gpu-resident`. Every run under `~/gpusolver/.measure.lock`, one
run per configuration. The box was shared with other packages' builds and solvers throughout (load 18-27,
their processes niced to 10, the GPU otherwise idle): the GPU-only resident engine is barely affected, while
`cpu` and the hybrid's host part are, a lot on small trees (level-synchronous pools stall on any preempted
thread). Idle-box figures for `cpu` and the hybrid are therefore quoted from mp_p4b_tuning.md §1 (S2) and
pfs_box.md §4.3 (S3, S4), same box and same hybrid defaults.

Spots: S2 = `bench/data/pfs_ref/S2.pfsref` (turn QsJh2h8d, pot 120, stack 940); T1 = turn QsJh2h8d, pot 55,
stack 975, turn and river bets 33/75/150% + raise 3x, SRP ranges (a 137 MB turn tree); S3 QsJh2d =
`tests/data/pfs_ref/S3.pfsref`; S3 QsJh2h = the same sizes on QsJh2h; S4 = QsJh2h, flop 33/75% + 3x, turn /
river 50/100% + 3x. Isomorphism on.

### 6.1 Profiles (nsys)

`nsys profile -t cuda,osrt --cuda-graph-trace=node` of `bench/solve` (one check at the end, so the window
holds only training), exported to SQLite and summarized by a script over the window from the first to the
last training river kernel: the union of GPU activity, per-kernel sums, and the CUDA calls of the launching
thread. Hybrid: §2. Resident engine (final version):

| Spot | GPU busy | river kernel | level kernels | launching thread | ms/iteration under nsys |
|---|---:|---:|---:|---|---:|
| S2 | 92.9% | 69.5% | 43.2% (the folds overlap the river kernel) | 87.8% waiting in `cudaStreamSynchronize`, 11.3% in `cudaGraphLaunch` (25 µs per call, overlapped) | 0.216 |
| T1 | 99.0% | 94.2% | 7.2% | 97.5% waiting | 1.95 |
| S3 QsJh2d | 99.9% | 97.4% | 2.6% | 90.3% waiting | 39.5 |

One S2 iteration (210 µs): per traversal two top-down levels (2 µs each), the fold launch (24-30 µs, beside
the river kernel), the river kernel (71-80 µs), the chance sums (4 µs), 5-9 bottom-up levels of 1-3 µs, with
~1-3 µs gaps between dependent launches; 7% of the window idle. The first version ran each fold in its depth's
bottom-up level, so a traversal paid four 27-34 µs serial f64 chains in a row (0.498 ms/iteration); branch-free
staging of the blocked hands took it to 0.404, the side-stream fold launch to 0.214.

### 6.2 Measurements (ms/iteration)

Steady ms/iteration = solve time between the first and the last check / iterations between them (best
responses excluded). S2 1000 iterations, T1 400, S3 40; checks every 200 / 100 / 10. Loaded box (load 19-25).

| Spot | resident, graph | resident, direct launches | hybrid, fraction 1 | hybrid, defaults | `cpu`, 16 threads | idle box: `cpu` / hybrid |
|---|---:|---:|---:|---:|---:|---:|
| S2 (10 MB) | **0.208** | 0.233 | 3.48 | 0.994 | 1.80 | 0.191 / 0.355 |
| T1 (137 MB) | **1.93** | 1.96 | 5.52 | 2.95 | 14.2 | – |
| S3 QsJh2d (2.75 GiB) | **38.9** | 39.0 | 45.8 | 81.1 | 382 | 153.8 / 33.0 |
| S3 QsJh2h (1.68 GiB) | **23.2** | – | – | 54.0 | 199 | 95.5 / 21.4 |
| S4 QsJh2h (11.7 GiB) | does not fit: `resident: fallback to hybrid` (218 under load) | | | | | 649.1 / 144.7 |

* **Same values**: every check and both root values of the resident runs equal the hybrid's at fraction 1
  bit for bit (S2, T1, S3 QsJh2d), as G1 requires.
* **Against the hybrid at the same split** (fraction 1: all river boards on the GPU), residency is 16.7× on
  S2, 2.9× on T1 and 1.18× on S3 QsJh2d under this load. Against the hybrid's defaults (fraction ~0.9, the
  CPU solves ~10% of the boards): 4.8× / 1.5× / 2.1× under load; on an idle box S2 is **1.7×** (0.208 vs
  0.355), while on the large flops the hybrid is faster: 0.85× (S3 QsJh2d, 38.9 vs 33.0) and 0.92× (S3 QsJh2h,
  23.2 vs 21.4) — there the river kernel is 97% of the resident iteration, and the hybrid adds the CPU's
  throughput (its ~10% of boards) to the same kernel.
* **Against `cpu`**: under load 8.7× (S2), 7.3× (T1), 9.8× (S3 QsJh2d), 8.6× (S3 QsJh2h); idle-box `cpu`
  figures give 0.92× on S2 (0.208 vs 0.191: the tiny tree does not fill the GPU), 4.0× on S3 QsJh2d and 4.1× on
  S3 QsJh2h.
* **CUDA Graph vs direct launches**: 11% on S2 (0.208 vs 0.233; 26 launches of ~1 µs host cost each per
  iteration), 1% on T1, nil on S3. The bulk of the gain is residency (no host work between device parts), not
  the graph.
* **Kernel shape** (S2, one run each): threads per block 128 / 256 / 512 / 1024 = 0.264 / **0.208** / 0.214 /
  0.266 ms; lanes 1 / 2 / 4 = 0.235 / 0.216 / **0.208**; T1 at 512 threads 2.01, 2 lanes 2.09. The defaults
  (256 threads, the most lanes that fit, one wave of blocks) stay.
* **Memory**: device total = `gpu_buffers`: S2 20 MB, T1 171 MB, S3 QsJh2d 2.90 GiB, S3 QsJh2h 2.83 GiB (arena
  + river outputs + workspaces + tables); host: the engine's arena copy (as `cpu`), touched only by state reads.

### 6.3 Test runs

* `gpusolver_cuda_tests` on the box (CUDA build): **67/67** with the shared river-kernel change (the 51
  pre-existing CUDA tests unchanged, bitwise as before); the 16 `cuda_resident_*` tests pass on the final
  version (G1-G7). Measured inside them: iteration-1 regrets within 3.1e-6 relative of CpuSolver, cumulative
  strategies exact; fixed-profile best response within 2e-7 × pot, root EVs within 3.8e-6 × pot; S2 at 1000
  iterations 0.00644% pot against postflop-solver's 0.00656%; convergence factor vs `cpu` worst 1.019 (S2-like
  turn), 1.219 (narrow flop), 1.104 (wide flop) over iterations 5-200.
* Full `ctest` of the CUDA build on the box at the final code (includes `gpusolver_cuda_tests`): **124/124**.
* CPU-only build on the box (linux-clang, no CUDA): builds, `ctest` **122/122**.
* macOS (Metal build): builds, `ctest` **123/123** (none of the new code compiles there).

### 6.4 Review fixes

An independent review found one real defect and several weak checks; all fixed on the branch:

* **Copy ordering (defect)**: `to_device()`/`to_host()` and setup used `cudaMemcpy`/`cudaMemset` on the legacy
  stream while the kernels run on non-blocking streams, so a pageable upload's last DMA chunk could still be
  in flight when the first kernel read it (a Full-state load followed by `iterate`, `set_average_strategy`
  followed by an evaluation, the first root-reach copy after setup). The tests passed only because the race
  is narrow. Now the arena copies are async on the working stream plus a synchronization and setup ends with
  `cudaDeviceSynchronize` (§3.5). `cuda_resident_uploads_land_before_kernels` repeats those paths against one
  reference; it exercises the race but cannot prove its absence.
* **Factor-table window crossing**: the chunked-call test compared two solvers with the same window bases.
  It now also compares, across the crossing at 1024, with the CUDA hybrid at fraction 1 at 1030 iterations
  and with a solver continued from iteration 1000 (window base 1000) at 1500. Mutation check on the box: a
  window rebuilt one iteration early (`table_base = iteration − 1`) passed the old test (exploitability
  0.00098% < 0.5%) and fails both new comparisons; a missing counter reset fails them too.
* **G3**: its factor bounds were fitted just above the measured worst (1.019 / 1.219 / 1.104), so they are a
  coarse guard. The test now also requires the hybrid at fraction 1 to give the same exploitability bit for
  bit at every checkpoint through 250, and prints the 250 values: the narrow flop's factor against `cpu` is
  1.932 there (S2-like turn 1.010, wide flop 1.101), identical on the hybrid. Iteration 250 is late in DCFR's
  [64, 256) averaging window; the original note placed the drift after the restart at 256, which was wrong.
* `ensure_graph` destroys the captured graph if instantiation fails (no leak on a retry); the ledger is told
  about freed device memory after the buffers are freed; refusal wording corrected (`set_locks` throws
  `std::logic_error`, the `Solver` default; D3); §9's claim that the hybrid's timing was checked after the
  river-kernel change was wrong and is replaced by the measured register changes and a follow-up (§8.5); the
  T1 lead over the hybrid is marked as a loaded-box result (§8.1 item 2).
* Re-run on the box after the fixes: `cuda_resident_*` **17/17** (44 s, peak RSS 1.0 GB), the whole
  `gpusolver_cuda_tests` **68/68**, full `ctest` of the CUDA build **124/124**, CPU-only linux-clang `ctest`
  **122/122** (both with the reference-data-dependent cases skipped as before). Builds without warnings. No
  timing was re-measured (the fixes add one synchronization per state load / strategy write, none per
  iteration). macOS not re-run: no Metal, GUI or CPU-only source changed.

## 7. Flop roots

Flop roots run in the same code (the upper programs cover both streets: turn chance pulls in the top-down
levels, turn folds in the fold launch, flop chance sums over the turn boards' rows with their isomorphism
groups in the bottom-up levels). Tested (G1-G6 on two small flops, one with suit isomorphism) and measured
(§6.2): S3 QsJh2d and QsJh2h fit (2.9 GiB of device memory) and run at 38.9 / 23.2 ms/iteration, 99.9% of
the GPU busy, 97% of it in the river kernel; S4 (11.7 GiB arena) does not fit the 12 GiB card and falls back
to the hybrid. On an idle box the hybrid stays ahead on these flops (§6.2), because it adds the CPU's share.

## 8. Follow-ups

### 8.1 Toward a product backend

1. **Idle-box timings** of `cpu` and the hybrid on T1 and a sweep of turn trees (10 MB - 1 GB), one run each,
   to place the crossovers; this prototype's `cpu` / hybrid columns were measured under load.
2. **Where it might win (not established)**: on the loaded box it led on the 137 MB turn T1 (1.93 ms against
   the hybrid's 2.95), on every spot while the host was busy, and on evaluations (best response 0.27 ms on S2
   against 1.1-1.5 for hybrid / cpu; 23 ms on S3 QsJh2d against 48 / 150). Both sides of those comparisons ran
   under load 19-25, which slows mainly the hybrid's host part, so they favour the resident engine; whether
   the T1 lead survives on an idle box is item 1's question. Idle-box comparisons so far all go the other way
   or are level: S2 is 0.92× of idle `cpu` (0.208 vs 0.191; 1.7× the idle hybrid), large flops 0.85-0.92× of
   the idle hybrid.
3. **Wiring** (after 1): a `"backend": "resident"` engine option in HuBackend (CUDA builds), `estimate()`
   reporting `gpu_bytes_needed()`, an automatic choice "resident if it fits and the tree is a turn or a
   flop below N GB, hybrid otherwise" with N from the sweep, and the session layer's pause / continue /
   state paths (already supported by the solver: `state_arena`, `set_iterations`).
4. **Resident + CPU share** for large flops: run the hybrid's CPU slice of river boards on the host while the
   device runs the rest from the resident iteration (the host part then only sums those boards' rows), so the
   large-flop case gets both throughputs without the per-traversal host barrier. Needs a graph with a host
   node or an event-gated device wait; larger change.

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

* **S2-sized trees**: 28% of the iteration is outside the river kernel: ~10 small level launches per
  traversal of 1-4 µs each plus their dependency gaps. Merging consecutive levels into one persistent kernel
  with grid-wide barriers (cooperative launch) or fusing the top-down push into the pull of the next level
  would cut the gaps; the fold chain (24-30 µs) is already hidden behind the river kernel but bounds the
  river kernel's shortest useful time.
* **River kernel on small trees**: S2 has a few hundred (subtree root, river board) items for 192 persistent
  blocks, so the kernel takes a couple of item latencies; splitting items finer (by hand ranges of the terminal scans) would
  balance it. On large trees the kernel is bandwidth-bound and shared with the hybrid (mp_p4b_tuning.md).
* **Evaluations in a graph**: best response and average-strategy traversals are launched directly (5 per
  check); capturing them too saves ~25 µs per check, negligible next to training.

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

### 8.5 Measurements left from the review

1. **Hybrid speed with the changed river kernel**: one idle-box hybrid run of main against this branch on S3
   QsJh2d (defaults, under the measure lock). The kernel's register counts moved by 1-2 in some variants
   (§9); values are bitwise unchanged, speed was not compared.
2. **T1 on an idle box** (part of §8.1 item 1): the resident engine's lead over the hybrid there (1.93 vs 2.95)
   was measured with both under load 19-25 and is not established.

### 8.6 Idle-box results (2026-12-11, after the review)

Box idle (1-minute load 0.5-1.0 from these runs only, no other GPU process), one run per configuration under the
measure lock; ms/iteration as the steady rate between the first and last check. Commands as in §6.2.

| Spot | resident | hybrid (defaults) | cpu, 16 threads | §6.2 under load: resident / hybrid / cpu |
| --- | ---: | ---: | ---: | --- |
| S2 | **0.206** | 0.341 - 0.408 (host-bound, noisy) | 0.191 | 0.208 / 0.994 / 1.80 |
| T1 (137 MB turn) | 1.900 (repeat 1.903) | **1.880** (repeat 1.883) | 7.37 | 1.93 / 2.95 / 14.2 |
| S3 QsJh2d | 38.97 | **32.90** | 152.8 | 38.9 / 81.1 / 382 |
| S3 QsJh2h (`--flop-raise ""`, 471 nodes) | 23.17 | **21.20** | 95.23 | 23.2 / 54.0 / 199 |

* The resident engine beats the hybrid only on small trees (S2: 1.7 - 2.0x); `cpu` is still marginally faster
  there. At 137 MB it is level with the hybrid, and on flops the hybrid leads by 8 - 16% (it also uses the CPU
  for ~10% of the river boards). The loaded-box T1 lead (§6.2) was the load slowing the hybrid.
* Load barely moves the resident engine (idle and loaded within 1 - 2%), while the hybrid and `cpu` slowed
  2 - 2.5x at load 19 - 25: its practical advantage is running beside CPU work (GUI, ES training, several solves).
* §8.5 item 1 (hybrid regression from the shared river-kernel edit): S3 QsJh2d hybrid, main 297fb822 32.825 ms vs
  this branch 32.925 (+0.30%), checks and BITS identical: no regression.

## 9. Risks

* **Serial f64 chains** (D2) put a latency floor on each fold level and on the chance sums (§6.2 measures it).
* **VRAM**: the engine needs the whole arena on the device; trees above ~10.5 GiB on a 12 GiB card fall back.
  16-bit storage (multiplatform.md §5.7) would double that, at a numerics cost.
* **Graph and the CUDA driver**: graphs are captured once per solver; a driver that rejects a captured call
  (none today) would throw at the first `iterate()`; `cuda_graph = false` is the escape hatch.
* **Kernel change shared with the hybrid**: the river kernel gained one optional pointer and one branch; its
  values are unchanged (G1, G8), but its code generation moved (ptxas -v, sm_120, main vs branch: <2 lanes,
  unraked, train> 62 → 60 registers, <4, unraked, train> 61 → 62, <2, raked, mode 2> 64 → 63, stack frame of
  <1, raked, train> 32 → 24 bytes). The hybrid's speed with the changed kernel was **not measured** (§6.2's
  hybrid columns are the branch's kernel under load, with no main-branch run beside them); follow-up §8.5
  item 1.
