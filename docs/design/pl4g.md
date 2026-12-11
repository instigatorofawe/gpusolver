# PL4g: the CUDA Omaha terminal kernel and its hybrid integration into the exact PLO engine

Package PL4g of the PLO roadmap (plo_scope.md §8.2 row PL4g; the GPU analysis of §4.2.5 and §4.1.4; the CPU
engine of pl4.md). Branch `pl/pl4g` from main 7853eb31, 2026-12-11. PL4k (branch `pl/pl4k`) optimizes the CPU
kernels in parallel; the two packages meet only at the kernel seam of `omaha_terminal.hpp` (§2.1), which this
package reads and does not change.

## 1. Scope

| Item | This package | Where |
|---|---|---|
| CUDA kernel for Omaha fold and showdown terminals: subset table in shared memory (the hot small subsets; the rest per block in global memory, §3.1), i64 fixed-point accumulation, K = 2..6, raked and unraked | yes | `src/cuda/omaha_terminal.cu`, `src/cuda/omaha_kernels.h`, `src/cuda/omaha_launch.h` |
| A kernel interface independent of the solver's tree (hand lists, subset ids, rank groups, a flat list of (reach row, output row, board, payoff) tasks), so PL14's full-width abstracted PLO can call it on its sampled boards | yes | same |
| A host fixed-point model of the kernel (bitwise reference) and the K2 bound (§3.3) | yes | `tests/cuda/omaha_fixed_model.hpp`, `src/cuda/omaha_k2_bound.hpp` (the bound and the scale, shared with the bench) |
| A terminal-offload seam in the exact engine: `OmahaTerminalBackend` (core, no CUDA), a CPU implementation (the existing kernels), the batched river pass that feeds it | yes | `include/gpusolver/omaha_offload.hpp`, `src/core/solver_omaha_offload.cpp`, hooks in `solver_omaha.cpp` |
| The CUDA backend (`gs::cuda::OmahaTerminals`): device tables, pinned row blocks, one launch per batch | yes | `src/cuda/omaha_backend.{hpp,cpp}` |
| Offload of river roots and turn roots | yes | |
| Offload of flop roots | **no** (§8): the factory is ignored on flop roots, which keep the CPU path |
| Bench: `plo_solve --gpu`, `--gpu-check`, `--kernels --gpu` | yes | `bench/plo_solve.cpp` |
| API option (`hu_postflop_omaha` engine option `backend`) | only if time allows (§8); conservative default CPU | |
| Device-resident node operations (the resident prototype's design for PLO) | **no**: follow-up (§8) | |
| Metal | **no**: Metal's 32 KB threadgroup memory cannot hold the table (plo_scope.md §4.2.5) | |

Everything existing stays bit for bit: hold'em sources (CUDA, hybrid, CPU) are not touched; the exact PLO
engine without a backend runs exactly the code it ran before (the hooks are behind a null check); CPU-only and
macOS builds compile no new code except the core seam (§2.3), which only runs when a factory is set.

## 2. Contracts and data formats

### 2.1 The CPU kernel seam (read only)

`k_fold(ix, trav_hands, opp_hands, trav, board, reach, payoff, out, scratch)` and `k_showdown(ix, ranks, trav,
b, reach, payoff, rake_pay, out, scratch)` (omaha_terminal.hpp, pl4.md §2.4) define the values. The GPU kernel
computes the same function: out[i] = payoff × (compatible opponent reach of hand i) for a fold; out[i] =
payoff × (win − lose) + rake_pay × all for a showdown; 0 for traverser hands touching the board. PL4k may
change how the CPU computes it (lanes, tiling, f32 bins); the GPU gate compares with whatever `k_fold` /
`k_showdown` compute, within the bound of §3.3.

### 2.2 Kernel interface (`src/cuda/omaha_kernels.h`, plain C, POD)

```c
typedef struct GsOmahaSide {      /* one player's hand list (device pointers), 56 bytes */
  const uint32_t* ids;            /* [n][M] subset bin ids, M = 2^K - 2 (SubsetIndex::ids entry order; the
                                     backend renumbers the bins by subset size, bin 0 = zero bin) */
  const uint64_t* masks;          /* [n] card masks */
  const int32_t* same;            /* [n] the other list's index of the same hand, or -1 */
  const uint8_t* groups;          /* [boards][n] rank group on each river board, 0xFF = touches the board */
  const uint32_t* order;          /* [boards][n] live hands by group ascending, index order within a group */
  const uint32_t* group_begin;    /* [boards][257] start of group g in order; entry G = live hands */
  uint32_t n, pad;
} GsOmahaSide;
typedef struct GsOmahaTask {      /* one terminal evaluation, 48 bytes */
  uint64_t reach_off, out_off;    /* floats from GsOmahaArgs::reach / ::out: opponent reach row, traverser row */
  uint64_t board_mask;            /* the terminal's board (folds: hands touching it are dead) */
  double payoff, rake_pay;        /* rake_pay: raked showdowns' tie term, else 0 */
  uint32_t kind, board;           /* GS_OMAHA_FOLD / GS_OMAHA_SHOWDOWN; showdown: river board of the rank tables */
} GsOmahaTask;
typedef struct GsOmahaParams { uint32_t k, num_bins, shared_bins, n_tasks, split, trav, pad[2]; } GsOmahaParams;
typedef struct GsOmahaArgs {
  GsOmahaSide side[2]; const uint16_t* num_groups; const GsOmahaTask* tasks; const float* reach; float* out;
  int64_t* scratch;               /* [blocks][max(n0, n1) + num_bins - shared_bins] */
  uint32_t* counter;              /* item counter of the persistent grid (reset by the launch) */
} GsOmahaArgs;
```

Launch API (`src/cuda/omaha_launch.h`, namespace `gs::cuda`): `omaha_smem_bytes(shared_bins)`,
`omaha_scratch_per_block(n0, n1, num_bins, shared_bins)`, `omaha_static_smem_bytes(k, &bytes)`,
`omaha_blocks_per_sm(k, threads, shared_bins, &blocks)`, `launch_omaha_terminals(threads, blocks, params, args,
stream)`. Nothing in it names a tree, a node or a street:
the caller (the exact engine here, PL14's full-width trainer later) owns the meaning of the rows. The
hold'em `kernels.h` / `launch.h` are not edited.

### 2.3 The offload seam in the engine (`include/gpusolver/omaha_offload.hpp`, core)

```cpp
struct OmahaTerminalTask {        // = GsOmahaTask, field for field
  uint64_t reach_off, out_off; CardMask board; double payoff, rake_pay; uint32_t kind, river;
};
struct OmahaTerminalSetup {       // what a backend needs, alive as long as the solver
  const HandSet* hands[2]; const SubsetIndex* subsets; const OmahaRiverRanks* ranks; ThreadPool* pool;
};
class OmahaTerminalBackend {
 public:
  virtual ~OmahaTerminalBackend();
  virtual const char* name() const = 0;
  virtual float* host_rows(int which, size_t floats) = 0;   // row blocks 0 (reach) and 1 (out); may be pinned
  virtual void evaluate(int trav, const float* reach, size_t reach_floats, float* out, size_t out_floats,
                        std::span<const OmahaTerminalTask> tasks) = 0;   // synchronous
  virtual size_t host_bytes() const = 0;
  virtual size_t device_bytes() const = 0;
};
using OmahaTerminalFactory = std::function<std::unique_ptr<OmahaTerminalBackend>(const OmahaTerminalSetup&)>;
std::unique_ptr<OmahaTerminalBackend> make_cpu_omaha_terminals(const OmahaTerminalSetup&);  // k_fold / k_showdown
```

`OmahaSolverOptions` gains `terminals` (an `OmahaTerminalFactory`, empty by default = today's engine) and
`offload_boards` (river boards per batch, default 16). `OmahaSolver::offload()` returns the backend (null
without one, on flop roots, and for browse-only solvers). The CUDA factory is
`gs::cuda::omaha_terminal_factory(OmahaCudaOptions, std::string* why)` (src/cuda/omaha_backend.hpp, CUDA builds
only); it returns an empty factory when there is no device.

## 3. Algorithms

### 3.1 The kernel

One **item** = (task, part): a block evaluates one terminal for the traverser hands of its part (`split` parts per
task partition the traverser hands, so a river root with few terminals still fills the GPU). Persistent grid:
`blocks` blocks claim items from an atomic counter. Per-block scratch in global memory (`omaha_scratch_per_block`):
one i64 per hand of the larger list (a showdown's D_i) and the block's global bins, num_bins − shared_bins i64, so
`blocks × 8 B × (max(n0, n1) + num_bins − shared_bins)` in all.

1. **Scale.** m = max reach over the live opponent hands (folds: hands not touching the board; showdowns: group
   ≠ 0xFF), a block max over the f32 bit patterns. With m = f × 2^e (frexp, f ∈ [0.5, 1)) and L =
   ⌈log2 n_opp⌉, the scale is S = 62 − L − e and each live hand's reach becomes q_j = llrint(r_j × 2^S) (exact
   double product, one rounding), so q_j ≤ 2^(62−L) and every sum of them is below 2^62.
2. **Subset table split between shared and global memory.** A full PLO4 river has 17,344 bins = 139 KB as i64,
   above the RTX 5070's 99 KB per block. The backend renumbers the bins by subset size, and the first
   `shared_bins` (default: the zero bin and every subset of one or two cards, 1,129 bins = 9 KB on a PLO4 river)
   live in shared memory; the 3-card bins live in a per-block table in global memory (L2-resident). The small
   subsets hold many hands per bin (a 1-card bin gets about 8% of all opponent hands), so they take almost all
   the atomic contention; a 3-card bin gets a few dozen hands. Shared bins take two native 32-bit atomic adds
   (low word, then high word plus the carry of the low add, read back as u64 after a barrier: a 64-bit shared
   atomic add compiles to a compare-and-swap loop); global bins take one native 64-bit atomic add at L2. The
   first design walked a fully shared table in chunks (two passes on a PLO4 river, each repeating the opponent
   scatter); measured on the full river board, the split table is 3.5x (fold) and 2.8x (showdown) faster than
   the chunked one with 64-bit shared atomics (§8.2).
3. **Fold.** Scatter, barrier, gather: v_i = total + Σ_m sign_m bins[id_m] + (−1)^K q_same(i).
4. **Showdown.** The CPU kernel's rank-group sweep: groups ascending; a read phase answers "rank < g" for
   group g's traverser hands and "rank ≤ g − 1" for group g − 1's (the two queries see the same table state), a
   barrier, an add phase inserts group g's opponent hands, a barrier; after the last group the "≤ G − 1" query.
   Per hand, D_i = lt + le accumulates in scratch; the output step's "all" query gives v_i = D_i − all. The
   identical hand cancels as in the CPU kernel; a raked showdown's whole compatible reach is all + (−1)^K q_same(i).
5. **Output.** out[i] = float(payoff × ldexp(double(v_i), −S)) (raked: + rake_pay × ldexp(double(whole_i), −S), no
   FMA: nvcc -fmad=false); blocked traverser hands 0. The quantization q = llrint(r × 2^S) is computed in integer
   arithmetic from the f32 bits (the consumer GPU's f64 rate is 1/64).

All accumulation is integer (unsigned 64-bit, wrapping; the final values fit in 63 bits), so **the result does not
depend on the order of the atomic adds, the block size, the shared/global split of the table, the split or the
grid**: the kernel is
deterministic and a host model with the same integer arithmetic reproduces it bit for bit (gate K1).

### 3.2 Batched river pass (engine side)

The engine's river pass of pl4.md §11.4 (reach top-down, terminals, values bottom-up), generalized to a batch of
river boards and any river subtree root:

* **River root**: one subtree (the whole tree), one board, root reach = the opponent's weights, root values into
  the solver's root row. Used whenever a backend is set (also at one thread).
* **Turn root**: at each river-deal chance node of the top-level walk, its child subtree on all 48 river boards in
  batches of `offload_boards`: (1) reach rows for every (board, node) top-down on the CPU pool (tiles of 2,048
  hands × boards), (2) one `evaluate` call for every (board, terminal) of the batch, (3) values and DCFR updates
  bottom-up on the CPU pool; each board's root row is added into the chance node's f64 accumulator in child
  order. Folds on the turn street are evaluated through the backend one at a time: one launch with one task
  (`split` = 4, so 4 blocks of the grid), a full reach row up and an output row down, and a stream
  synchronization per fold and traversal. On the full PV4 turn this is a small, serial part of each iteration
  (§8.3); batching them per decision node is a follow-up (§8.5).
* Per-node arithmetic is the depth-first walk's (as the existing river pass), so **with the CPU backend the batched
  pass is bitwise the engine without a backend** (gate E1), and the only difference the GPU makes is the terminal
  values.

Row blocks per batch: reach rows (from the backend, pinned for CUDA) [boards][reach rows][padded hands], terminal
output rows (backend) [boards][terminals][padded hands], decision output rows, strategy rows and denominators
(solver). A full-range turn root (194,580 hands, 0.78 MB per row) with 16 boards per batch and a 45-node river
subtree holds about 16 × 70 rows = 0.9 GB of host rows; `OmahaSolver::estimate_offload_memory` counts them (§3.4).

### 3.3 The fixed-point bound (gate K2)

Each opponent hand contributes to an output through a coefficient c_ij ∈ {−1, 0, +1} (fold: 1 if compatible;
showdown: +1 lower rank, 0 tie, −1 higher), so the fixed-point value differs from the exact value of the f32
inputs by at most

  E_fix = |payoff| × n_opp × 2^−(S+1),   2^−S ≤ 2^(L+e−62) ≤ 4 n_opp × m × 2^−62,

i.e. ≤ |payoff| × n_opp² × m × 2^−60 (178,365 hands: 2.8e-8 × m × |payoff|, against values of order n × m ×
|payoff|), plus two f64 roundings (2^−52 relative). The CPU kernel's f64 sums have their own a-priori bound E_cpu
= |payoff| × 3 × 2^K × (n_opp + 2^K) × 2^−53 × Σ_j r_j (recursive summation into the bins, 2^K bins per query,
three queries). Both round once to f32, so the gate is

  |gpu_i − cpu_i| ≤ ulp32(max(|gpu_i|, |cpu_i|)) + E_fix + E_cpu   for every output i,

and the report gives the observed maximum of |gpu_i − cpu_i| / that bound and the share of bitwise-equal outputs.

### 3.4 Memory

Device: subset ids (M × 4 B per hand per side: PLO4 56 B), masks 8 B, same-hand 4 B, rank groups 1 B and orders
4 B per hand per river board per side, 257 × 4 B per board per side, reach and output blocks of one batch, tasks,
scratch (blocks × 8 B × (hands + global bins)). Measured device memory: full-range river root 163 MB, full-range
turn root 283 MB (reach and output rows are those of one batch, not of the whole turn: §3.2 keeps decision rows
on the host). Host: the same row blocks
(pinned) plus the solver's decision rows. `OmahaSolver::memory()` gains an `offload` part (host bytes of the
batch rows and the backend's host blocks); the backend reports `device_bytes()`.

All of the batched pass's host rows are allocated when the solver is built, at the largest batch of the largest
subtree (the pass never grows them), and a solver with a backend allocates neither the river pass's rows nor
the parallel chance node's per-board slots (the batched pass replaces both). `OmahaSolver::estimate_offload_memory(tree,
hands, k, threads, num_bins, offload_boards)` is `estimate_memory` with those two parts removed and the batched
pass's rows added: exactly `memory()` for a backend whose host blocks are its two row blocks
(`plo_offload_memory_estimate`); a backend's own extras (the CPU backend's per-thread terminal scratch, the CUDA
backend's pinned copy of the task list, at most 48 B per task) are not counted. `memory_at_threads` uses it on a
solver with a backend. Worker rows of participants other than the first are still allocated on turn roots with a
backend although the batched pass does not use them; PL4k's turn-root layout removes the river depths' rows, so
this is left to the merge (§8.5).

## 4. Gates (numeric)

| Id | Check | Threshold |
|---|---|---|
| K1 | GPU kernel vs the host fixed-point model on random and adversarial inputs: K = 2 (hold'em rule), 4, 5, 6; folds on flop, turn and river boards, showdowns raked and unraked; zero reach rows, single-hand rows, reach spanning 1e-30..1, subnormal-only rows, rows spanning 1e-30..1e37 with -0.0 entries; several (threads, shared_bins, split, blocks) shapes | bitwise equal, every output |
| K2 | GPU kernel vs the CPU kernels (`k_fold`, `k_showdown`) on the same inputs, and on **full-range PLO4 river and turn roots**: every terminal of a traversal on real reach rows (after 10 iterations, both traversers; the turn root's 48 river boards) | every output within the bound of §3.3; observed max ratio and bitwise share reported |
| E1 | Batched pass with the CPU backend vs the engine without a backend: PLO4 river (unraked, raked), PLO5 river, K = 2 river, PLO4 turn roots (with all-in runouts) at 1, 3 and 16 threads, batches of 1, 5 and 48 boards: regrets, cumulative strategies, best-response and current values after 10 iterations | equal bits |
| E2 | Exploitability curves, CUDA backend vs CPU engine (CI-size river and turn in the CUDA tests; full-range PLO4 river and turn on the box) | relative difference ≤ 1e-3 at every checkpoint (or ≤ 1e-4 % pot absolute when the exploitability is below 0.1% pot) |
| E3 | Determinism of the CUDA backend: 16 CPU threads, batches of 16 boards and the automatic shape vs 1 thread, batches of 48 boards and another shape | equal bits |
| E4 | Speedup report: full-range PLO4 river (Th8h4s3c2h, 178,365 hands each) and turn (Jc8d5d2s, 194,580 hands; pl4v's PV4 menu), ms per iteration of the hybrid vs the CPU engine at 16 threads, one run each under the measure lock, load recorded | reported, no target |
| N1 | Hold'em untouched: no hold'em source changed (git diff), the hold'em CUDA tests pass; the PLO engine without a backend unchanged (E1's reference is main's code path) | as stated |
| N2 | Builds: CPU-only (box linux-clang), CUDA (box linux-clang-cuda, all five architectures as CI), macOS (Mac) compile; full ctest on the box (CPU build and CUDA build); `gpusolver_cuda_tests` pass on the RTX 5070 | all pass |

## 5. Test plan

* `tests/test_plo_offload.cpp` (globbed into `gpusolver_tests`, prefix `plo_offload_`): E1 with the CPU backend,
  the seam's contracts (flop roots ignore the factory, browse-only solvers never call it, memory parts).
* `tests/cuda/test_cuda_omaha.cpp` (in `gpusolver_cuda_tests`, prefix `cuda_omaha_`): K1, K2 at CI size, E2 / E3 at
  CI size; exit 77 without a device as the rest of the binary.
* `bench/plo_solve`: `--kernels --gpu` (kernel times and K2 on one full board), `--gpu` (hybrid solve),
  `--gpu-check` (K2 on every terminal of every traversal of a real solve: river and turn roots, full range).
* Full ctest on the box: CPU build and CUDA build; the Mac builds and runs `gpusolver_tests plo_`.

## 6. Risks

1. **Shared memory and barriers.** The table does not fit in shared memory (§3.1 splits it); the sweep has two
   barriers per rank group (up to 136 groups). On river roots there are only about 10-20
   terminals per traversal, so `split` spreads each over several blocks; on turn roots the batch has hundreds.
2. **Transfers.** The node operations stay on the CPU, so every traversal ships the batch's reach rows to the GPU
   and the terminal rows back (full-range turn root: about 1.1 GB up and 0.75 GB down per traversal over PCIe 5).
   The hybrid may lose to the CPU where the kernels are fast relative to the copies; the report says where.
3. **Host memory of the batch rows** (0.9 GB per 16 boards on a full turn root): `offload_boards` bounds it.
4. **PL4k merging**: PL4k changes the CPU kernels and the river pass; this package keeps its engine code in a new
   file and adds a handful of hook lines to `solver_omaha.cpp`. `git merge-tree` with `pl/pl4k` (fb3687d5) shows
   textual conflicts in `solver_omaha.hpp`, `plo_solve.cpp` and, since the review fixes, `make_workers`. At the
   merge: (a) `make_workers` must keep `!offload_` on the river-pass rows (PL4k allocates them whenever its pass
   runs, `threads > 1 || batch_terminals`) and on the slots, and with a backend should skip PL4k's per-worker
   subtree rows (`rbuf`) too, since the batched pass replaces PL4k's one-worker subtree passes;
   `estimate_offload_memory` then also zeroes PL4k's turn-root `river_pass` term; (b) the walk's `normalize` is
   now one copy (`src/core/omaha_normalize.hpp`) for the walk, the river pass and the batched pass; (c) E1
   (`plo_offload_`) compares with the engine without a backend, which after the merge is PL4k's batched-terminal
   engine (`batch_terminals` on by default), and `plo_offload_memory_estimate` checks the memory parts, so both and
   the CUDA tests must be re-run on the merged tree.

## 7. Decisions taken by default (listed for the user)

1. **CPU stays the default.** The GPU terminals run only when asked for (`OmahaSolverOptions::terminals`, the
   bench flag); no automatic backend choice for PLO yet.
2. **Fixed-point i64 with a per-row power-of-two scale** from the row's maximum reach (not a global scale, not f64
   atomics): deterministic and order-free; not bitwise equal to the CPU's f64 sums (within §3.3's bound).
3. **Flop roots stay on the CPU** in this package (their river deals sit inside parallel turn tasks).
4. **Node operations stay on the CPU** (hybrid, not resident); a resident PLO engine is a follow-up.
5. **Batches of 16 river boards** by default (host memory against transfer granularity).
6. **Shared memory holds only the small subsets** (§3.1): the zero bin and the 1- and 2-card subsets; the 3-card
   bins live per block in global memory. `OmahaCudaOptions::shared_bins` overrides it.

## 8. Results (2026-12-11, box: Ryzen 9700X at 16 threads, RTX 5070, CUDA 13; build with `CMAKE_CUDA_ARCHITECTURES=120` for the measurements)

### 8.1 Correctness gates

| Gate | Result |
|---|---|
| K1 | GPU equals the host fixed-point model bit for bit on every output: K = 2 (hold'em rule), 3, 4, 5, 6, folds on flop / turn / river boards, raked and unraked showdowns, zero rows, single-hand rows, reach spanning 1e-30..1, subnormal-only rows, rows spanning 1e-30..1e37 with -0.0 entries (added after the review; with the sign bit not masked in `quant`, 92 of 1,040 outputs of one case differ, so the shape guards that fix), a paired board, three launch shapes (automatic; 64 threads × 5 blocks, split 3, a few shared bins; 1,024 threads × 1 block, only the zero bin shared, so nearly every bin is global) (`cuda_omaha_kernel_vs_model_and_cpu`) |
| K2, CI size | 68,185 outputs, 99.89% bitwise equal to the CPU kernels, worst ratio to the bound 0.0017 (100% and 0 before the review's subnormal and 1e37 reach shapes were added) |
| K2, full-range PLO4 river | `plo_solve --gpu-check`, Th8h4s3c2h, 178,365 hands each, 20 iterations at 16 threads: 1,276 terminal evaluations, 227.6 M outputs, **99.986% bitwise equal** to `k_fold` / `k_showdown`, worst \|gpu − cpu\| / bound 0.000995, worst relative difference 1.2e-12 |
| K2, full-range PLO4 turn | Jc8d5d2s, 194,580 hands each, pot 75, stack 965, bet 75%, raise pot (pl4v's PV4 menu), 4 iterations at 16 threads, every river board: 35,120 evaluations, 6.83 G outputs, **100.0000% bitwise** (rounded), worst ratio 0.212, worst relative 3.5e-10 |
| E1 | CPU backend bitwise equal to the engine without a backend: PLO4 river unraked and raked, PLO5 river, K = 2 river and turn, PLO4 turn roots with batches of 1, 5 and 48 boards, a shallow raked all-in turn, 1, 3 and 16 threads, and a switch from 1 to 4 threads mid-solve (`plo_offload_cpu_backend_river_bitwise`, `plo_offload_cpu_backend_turn_bitwise`) |
| E2 | Exploitability of the CUDA hybrid equal to the CPU engine's at every checkpoint to all printed digits (relative difference 0): CI-size rivers (PLO4, raked PLO4, PLO5) and turns in `cuda_omaha_solver_river` / `_turn`; full-range river 5.55097% pot at 20 iterations both ways, full-range turn 200.78488% pot at 3 iterations both ways (the gate allows 1e-3 relative) |
| E3 | A CUDA run at 16 threads, batches of 16 boards and the automatic kernel shape, and one at 1 thread, batches of 48 boards and 128 threads × 3 blocks, split 2, 211 shared bins, give equal bits on the three CI rivers and two CI turns (`cuda_omaha_solver_river`, `cuda_omaha_solver_turn`; before the review the first run used 4 threads and batches of 5) |
| Memory | `memory()` equals `estimate_offload_memory` part for part on river and turn roots at 1, 2, 3 and 16 threads, before and after iterating; no river-pass rows, no chance slots (`plo_offload_memory_estimate`); full-range turn: 9,644.2 MB both (560.4 MB of offload rows), full-range river 253.9 MB both (51.4 MB) |
| N1 | No hold'em source changed (`git diff 7853eb31` touches only new files, `solver_omaha.{hpp,cpp}`, the bench and four build lists, each by additive lines); hold'em CUDA tests pass |

### 8.2 Kernel times (`plo_solve --kernels --gpu`, full PLO4 river Th8h4s3c2h, 178,365 hands each, transfers included)

| Kernel version | fold, 1 task | showdown, 1 task | fold, 16 tasks | showdown, 16 tasks |
|---|---|---|---|---|
| CPU `k_fold` / `k_showdown`, 1 thread (for scale) | 1.47 ms | 8.74 ms | (16 × 1 task: 23.5 ms) | (140 ms) |
| GPU, chunked shared table, 64-bit shared atomics (first version) | 4.43 ms | 8.36 ms | 5.61 ms | 13.23 ms |
| GPU, chunked, 32-bit limb shared atomics | 1.46 ms | 4.18 ms | 2.69 ms | 9.50 ms |
| GPU, split shared / global table (final) | **1.27 ms** | **2.96 ms** | **2.78 ms** | **5.40 ms** |

Final: 0.98 ns (fold) and 1.89 ns (showdown) per (traverser hand, terminal) in a 16-task batch, against 8.2 and 49 ns
on one CPU core; every output bitwise equal to the CPU kernels on this board. Profiling (nsys) of the river solve
before the split table: kernel time 8.7 ms per launch, transfers about 1.5 ms per launch. Nsight Compute counters
need administrator rights on the box (not changed).

### 8.3 Solve speed (gate E4; one run each under the measure lock; box load average 11-14 from the other packages)

| Spot | CPU engine, 16 threads | CUDA hybrid, 16 threads | Speedup |
|---|---|---|---|
| Full PLO4 river Th8h4s3c2h, 178,365 hands each, 20 iterations | 59.0 ms/it (43.8 at load 4.7) | 16.9 ms/it | **3.5×** (2.6× against the load-4.7 CPU run) |
| Full PLO4 turn Jc8d5d2s, 194,580 hands each, PV4 menu, 3 iterations | 6,463 ms/it | 1,568 ms/it | **4.1×** |
| PLO4 river, 20,000 random hands each, 50 iterations | 3.88 ms/it | 2.47 ms/it | 1.6× |
| PLO4 river, 2,000 random hands each, 50 iterations | 0.36 ms/it | 0.99 ms/it | **0.36× (the GPU loses)** |
| PLO4 turn, 5,000 random hands each, 5 iterations | 108.7 ms/it | 56.5 ms/it | 1.9× |

Rerun after the review fixes (2026-12-11 09:33, one run each under the lock, box load average 4-6, the other
packages idle or between builds): full river CPU 33.05 ms/it, hybrid 15.32 ms/it (**2.2×**); full turn CPU
4,750 ms/it, hybrid 1,495 ms/it (**3.2×**); exploitability unchanged (5.55097% and 200.78488% pot). On the full
turn, `plo_solve --gpu` times the backend calls over the 3 iterations and the exploitability check: 216 batches,
2,267 ms; 64 single-task calls (the turn-street folds, §3.2, about 8 per traversal), 82 ms at 1.28 ms each, so
3.5% of the backend time and about 1.5% of the wall time. The 37 MB of chance slots the hybrid no longer allocates
take its full-turn memory from 9.68 GB to 9.64 GB (CPU engine 9.12 GB).

Where the GPU loses: small rows. A launch, its synchronization and two copies cost tens of microseconds, and a
river root's traversal is one batch, so below a few thousand hands per side the CPU kernels (which take
microseconds) win; the crossover on a river root is between 2,000 and 20,000 hands. The load on the box during
the runs (other packages building) slows the CPU engine more than the hybrid, so the full-range river speedup at a
quiet box is likely nearer 2.6× than 3.5×; a quiet-box rerun is a follow-up. Memory: the hybrid adds the batch
row blocks on the host (full turn root 9.68 GB against 9.12 GB) and 163 MB (river) / 283 MB (turn) on the device.

### 8.4 Builds and suites (gate N2)

| Build | Result |
|---|---|
| Box CPU-only (`linux-clang`) | builds; full ctest 140 / 140 passed (data-dependent tests skipped as on main); again after the review fixes, 140 / 140 |
| Box CUDA (`linux-clang-cuda`, `-G Ninja -DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto` as the CI cuda-compile job: architectures 80, 86, 89, 90, 120) | builds with no warnings; full ctest 142 / 142 passed, `gpusolver_cuda_tests` (hold'em and the `cuda_omaha_` tests) on the RTX 5070; again after the review fixes, 142 / 142 with five `cuda_omaha_` tests |
| Mac (`macos` preset) | `gpusolver_tests` and `plo_solve` build; `gpusolver_tests plo_` 88 / 88 passed (including the `plo_offload_` tests); after the review fixes 89 / 89 |

### 8.5 Not done (follow-ups)

1. **Flop roots** keep the CPU path (the factory is ignored): their river deals sit inside the parallel turn tasks;
   offloading them needs a two-level batch (turn × river boards) and its host-row budget.
2. **API option**: `hu_postflop_omaha` has no engine option to pick the CUDA backend yet; it is reachable through
   `OmahaSolverOptions::terminals` (C++) and `plo_solve --gpu`. An option `backend` (default `cpu`) is the next
   step, with an automatic choice by hands per side once the crossover (§8.3) is measured on a quiet box.
3. **Overlap**: a batch's copies, kernel and the CPU's node work run one after another; double-buffering batches on
   two streams (phase 1 of batch b+1 while batch b is on the GPU) would hide most of the copy and launch time on
   turn roots.
4. **Device-resident node operations** (decision rows and DCFR updates on the GPU, as the hold'em resident
   prototype) would remove the reach / value transfers altogether; a separate package.
5. **PL14 reuse**: the kernel interface (§2.2) takes hand lists and flat tasks; PL14 needs its own row layout and a
   factory for bucketed reach, nothing in the kernel.
6. **Quiet-box E4 rerun** (one run per configuration, load below 1) before merge, and E4 on PLO5.
7. **Turn-street folds in batches**: a turn root's turn-street folds are single-task calls (§3.2; 1.5% of the full
   turn's wall time at the PV4 menu, more on wider turn menus). After the PL4k merge, PL4k's per-decision-node
   terminal batch is the natural place to send all terminal children of a turn node to the backend in one call.
8. **Worker rows on offloaded turn roots**: participants other than the first keep their river-depth rows although
   the batched pass does not use them (counted by the estimate); PL4k's turn-root layout drops those rows, so the
   merge settles it (§6.4).
9. **The PL4k merge** itself: conflicts and checks listed in §6.4.

### 8.6 Review fixes (2026-12-11)

The independent review found no blocking defect; its findings were checked and handled as follows.

| Finding | Verdict | Change |
|---|---|---|
| E3 did not test 16 threads (4 vs 1 threads, batches of 5 vs 48) | confirmed | the CUDA E3 run is now 16 threads with batches of 16; E1 runs 1, 3 and 16 threads |
| Merge with PL4k: `rp_buf_` freed after `make_workers`, duplicated `normalize` | confirmed | the backend is built before the workers and `make_workers` never allocates the river-pass rows or the chance slots with one; `normalize` is one header (`omaha_normalize.hpp`); merge notes in §6.4 |
| Hybrid memory not in the estimates; unused `slots_` on turn roots | confirmed | `estimate_offload_memory`, used by `memory_at_threads`; rows allocated at construction at their largest; no slots (§3.4) |
| Turn-street folds: one task per launch | confirmed, measured | 1.5% of the full turn's wall time (§8.3); documented (§3.2), follow-up 7 |
| `quant` reads -0.0 as 2^23 × 2^(106+S) | confirmed (garbage when S < -65, i.e. a largest reach above about 2^(127-L), not S < -42 as the review said: for 41 ≤ 106+S < 64 the shift wraps 2^23 to 0) | the sign bit is masked; a K1 reach shape with -0.0 next to 1e36..1e37 reach fails without the mask |
| K1/K2 lacked subnormal and very large reach | confirmed | two reach shapes added (subnormal only; 1e-30..1e30 with three hands at 1e36..1e37) |
| Tautological `offload == 0 \|\| offload > 0` check | confirmed | replaced: rows exist at construction and never grow |
| §3.1 scratch formula out of date | confirmed | corrected |
| Backend constructor leaks the stream on a later throw; `invalid_argument` vs the header | confirmed | stream created last; the header documents both exception types; `cuda_omaha_backend_errors` checks them |
| Bench includes a test header | confirmed | the scale and the K2 bound moved to `src/cuda/omaha_k2_bound.hpp`; `plo_solve` no longer adds `tests/cuda` to its include path |

`plo_solve --gpu` now also prints the offload rows next to `memory()` and its estimate, and the backend time of
batch and single-task calls (`RESULT gpu_time`).
