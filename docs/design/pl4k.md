# PL4k: CPU terminal kernels for the exact PLO engine

Package PL4k of the PLO roadmap (plo_scope.md §8.2 PL4k row; kernels §3.2-§3.3, time model §4.2.2; the current
kernels in pl4.md §2.2-§2.4, §8 and §11.4; validation in pl4v.md). Branch `pl/pl4k` from main 7853eb31, 2026-12-11.

Engine B (`OmahaSolver`) spends 82-100% of its time in the fold and showdown terminals (plo_scope.md §4.2.2). PL4
built the straightforward kernels (`k_fold`, `k_showdown`: one terminal per call, f64 bins, u8 rank groups,
counting sort); this package makes them faster without changing any result.

## 1. Scope

| Item (roadmap row, pl4.md §9 item 6, §11.9 item 7) | This package | Where |
|---|---|---|
| Multi-terminal lanes: several terminals with different opponent reach in one pass over the hands | yes: a batched kernel `k_terminals`, 1-4 lanes of f64 bins interleaved per bin | `omaha_terminal.hpp/.cpp` |
| Terminals that share a reach row (the children of a traverser decision) share their passes | yes (part of `k_terminals`) | same |
| Sequential showdown sweep (pl4.md §8.1 "gathering the id lists into group order") | yes: a per-board **showdown order** (hands and their subset ids in rank-group order), built once per (worker, river board) and reused by every showdown of that board | same |
| u16 subset ids for PLO4 (pl4.md §10 decision 2) | yes: a u16 copy of the ids when the bin count fits (every PLO4 and hold'em solve; narrowed PLO5 / PLO6), beside the u32 ids | `SubsetIndex` |
| u8 rank groups | already PL4's (`OmahaRiverRanks`); used as is | |
| Tiling | the batched kernel's passes run over whole lists (bins are per call); node operations keep PL4b's hand tiles (§3.5) | |
| Solver integration | yes: the depth-first walk evaluates the terminal children of each decision node as one batch; the river pass (pl4.md §11.4) batches terminals by parent node | `solver_omaha.cpp` |
| Level-synchronous pass inside each river subtree of turn / flop roots (pl4.md §11.9 item 7) | no (§9): the per-node batches already give turn roots the shared-reach and lane savings; whole-subtree batches need about 80 MB more rows per worker at full range | |
| Bench gate on full-range PLO4 river and turn roots | yes (§4, §8) | `bench/plo_solve` |
| GPU kernel | no: PL4g (§2.6 for the seam) | |

Not changed: hold'em sources (no file of the hold'em engines, `terminal_eval`, `tree_layout`, `solver_ref`,
`solver_cpu` is touched), the API, the GUI, Metal.

## 2. Contracts and data formats

### 2.1 Exactness contract

Every output of the new code is **bitwise** the output of the PL4 kernels for the same terminal: every f64 sum
keeps its terms and its order (bins and totals accumulate opponent hands in index order; the sweep adds groups
ascending, index order within a group; queries add the 2^K − 2 bin terms in `SubsetIndex` order), each output
rounds once to f32 by the same expression. What changes is only which operations run together (lanes are
independent f64 sums side by side) and in which order **independent** queries run (a query reads finished bins
and writes one value, so its order is free). Adding a zero reach to a bin is exact (bins hold sums of
non-negative reach, never −0), so lanes add zeros where a lane's reach is 0 instead of skipping.

Consequences: `OmahaSolver` results are bitwise those of main for every spot, thread count and option; every
existing test (G1-G10, P1, PV1-PV4 fixtures, V1-V11) passes with the same numbers; the hold'em engines are not
involved. Gate K1 checks the kernels bitwise, K2 the solver.

### 2.2 `SubsetIndex` additions

```cpp
// u16 copy of ids(): non-null when num_bins() <= 65,536 (every PLO4 and hold'em solve, narrowed PLO5 / PLO6).
const uint16_t* ids16(int p, int i) const;
bool has_ids16() const;
```

`ids()` (u32) stays as it is (PL4g's seam, §2.6). Memory: M × 2 B more per hand when present (PLO4 28 B per
hand: 5.0 MB per side at full river range); `memory_bytes()` and `OmahaSolver::estimate_memory` count it.

### 2.3 `OmahaRiverRanks` addition

`uint64_t serial() const`: a process-unique number per object (an atomic counter), so a scratch's cached
showdown order is never reused for another object at the same address.

### 2.4 The batched kernel

```cpp
struct TerminalTask {
  const float* reach;    // opponent reach (n_opp); tasks may share it
  float* out;            // traverser output (n_trav); must not alias any reach of the batch
  double payoff;         // terminal payoff / N (as k_fold / k_showdown)
  double rake_pay = 0;   // showdowns of raked trees
  bool showdown = false;
};
// All tasks on one board for traverser `trav`: folds use `board` (street board mask); showdowns river board `b`
// of `ranks` (whose mask must equal `board`). Each out is bitwise what k_fold / k_showdown write for that task.
void k_terminals(const SubsetIndex&, const HandSet& trav_hands, const HandSet& opp_hands,
                 const OmahaRiverRanks* ranks, int trav, int b, CardMask board,
                 std::span<const TerminalTask> tasks, TerminalScratch&);
```

Inside: tasks are grouped by reach pointer (distinct rows = lanes; showdown-carrying lanes first), and lanes run
in chunks of up to `kTerminalLanes` = 4:

1. **Pass 1** (every lane): one sweep over the opponent hands in index order adds each live hand's L reach values
   into L interleaved f64 bins per subset id (`bins[id × L + l]`) and L totals; then one sweep over the traverser
   hands (in showdown order when the chunk has a showdown lane, else in index order) gathers L compatible sums.
   Folds write `payoff × (sum + (−1)^K reach[same])` at once; showdown lanes keep the sum (`all`).
2. **Pass 2** (showdown lanes only): the PL4 sweep, groups ascending, over the **showdown order**: the
   traverser's and the opponent's hands of each group with their subset ids copied contiguously, so every read
   of ids, `all` and `lt` is sequential; the only gathers are the opponent reach values and the scattered output
   writes.

`k_fold` and `k_showdown` keep their code (the reference for K1 and the single-terminal entry points).

### 2.5 `TerminalScratch` additions: lane bins and the showdown order

The scratch grows `bins` to L × num_bins, `all` / `lt` to L × n_trav (group order), and holds one cached
**showdown order** per player: for (ranks serial, board b, player p) the hands of p in group order (u32 positions),
their subset ids in that order (u16 or u32, M per hand) and the group bounds (G + 1 u32). It is rebuilt when a call
names another board; on a river root it is built once per player for the whole solve, on turn / flop roots once
per (worker, river board, traversal), and every showdown of that river subtree reuses it (5-20 showdowns per
river subtree on the trees of §4). `reserve(num_bins, n_trav, n_opp, k, ids16)` sizes everything up front, so
`OmahaSolver` stays allocation-free in `iterate()`, and `bytes()` reports it; `OmahaSolver::estimate_memory`
adds the same sizes (its estimate-equals-build test, pl4.md §11.5, stays exact). Full PLO4 river: about
(28 + 4) B × 178k × 2 players + 4 × 139 KB bins ≈ 12 MB per worker.

### 2.6 Seam with PL4g (the CUDA terminal kernel, built in parallel on `pl/pl4g`)

Unchanged for PL4g: `SubsetIndex` (u32 `ids()`, `same_hand`, `bin_mask`, `num_bins`), `OmahaRiverRanks`
(groups, ranks, board masks), `k_fold` / `k_showdown` (signatures, semantics, code), the payoff units. New and
additive: `ids16`, `serial`, `TerminalTask`, `k_terminals`. In `OmahaSolver` every terminal evaluation goes through
one private function, `terminal_batch(tasks, river board, street board, worker)`, called by the depth-first
walk (per decision node) and by the river pass (per batch); a GPU backend replaces that one call (or keeps
`terminal()` for single terminals, which stays). `OmahaSolverOptions::batch_terminals` (default true; false =
PL4's one-terminal-per-call path, kept as the A/B and bitwise reference) is the only new option.

## 3. Algorithms

### 3.1 Lanes

L = 1..4 is a template parameter; each bin entry is L contiguous f64 (one 32 B AVX2 vector at L = 4; Zen 5's
AVX-512 and the M4's NEON pairs also apply). A scatter step is "load L reach values, add L values at
`bins + id × L`" per subset id; a gather step adds L values per id with the subset's sign. Bin footprint L × 8 B ×
num_bins: 139 KB per lane at full PLO4 river range (17,344 bins), 555 KB at L = 4, inside Zen 5's 1 MB L2. PLO5
(195,709 bins, 1.6 MB per lane) and PLO6 run with L ≤ 2 by default (the lane cap halves when L × bins × 8 B > 1 MB,
§10 decision 3); the cap does not change results.

### 3.2 Shared reach

Terminal children of a traverser decision (fold, call / check behind) have the parent's opponent reach: one lane
serves all of them (a fold and a showdown on one row cost one pass 1 plus the showdown's pass 2). Children of an
opponent decision have different rows (σ_a × reach) and run as separate lanes of one chunk.

### 3.3 Showdown order

For player p on river board b: counting sort of p's live hands by group (stable, index order within a group;
PL4's order), then the M subset ids of each hand copied in that order (the only random reads of the id lists).
The sweep then reads ids sequentially. Pass 1's query runs in group order too, writing `all` in group order, so
pass 2 reads it sequentially. Cost about one id gather per hand, once per (board, player, traversal) instead of
three random id reads per hand per showdown (pl4.md §8.1: the random walk over 10 MB of ids per side was the
showdown's main cost).

### 3.4 Prefetch

The remaining gathers (opponent reach in group order, `same_hand` in raked showdowns) are small (4 B from arrays of
0.7 MB); no software prefetch unless the profile shows a need (§8).

### 3.5 Solver integration

- **Depth-first walk** (one-thread river roots, every turn and flop root): at a decision node with terminal
  children, the walk first evaluates all of them in one `k_terminals` call, then walks the other children. At an
  opponent node the children's reach rows σ_a × reach are computed in place in the node's sigma rows (the walk's
  arithmetic, s × r, unchanged; the sigma rows are not read again at an opponent node), the terminal outputs go
  to the node's cfv row of their action (child 0 to `out`), and the node's value is summed in action order as
  before. No new workspace rows.
- **River pass** (river roots with more than one thread, pl4.md §11.4): phase 2's tasks become batches, one per
  decision node with terminal children (showdown-carrying batches first). Each task runs on its worker's scratch.
- Results are bitwise those of `batch_terminals = false` (gate K2).

## 4. Gates (numeric)

Speed figures are **ns per (hand, terminal)**, the roadmap's unit (plo_scope.md §3.3): one call's wall time on one
thread ÷ (traverser hands × terminals in the call), both lists the same size, random reach with 20% zeros, best of
R calls. Reference spots: kernels on the full PLO4 river Th8h4s3c2h (178,365 hands each); solves on that river
(pot 100, stack 1000, "50%,pot" / "pot", 45 nodes) and on the PV4 turn root Jc8d5d2s (full range 194,580,
pot 75, stack 965, bet 75%, raise pot, 146 nodes; pl4v.md §3.6).

| Id | Check | Threshold |
|---|---|---|
| K1 | `k_terminals` vs `k_fold` / `k_showdown`, each task alone: random batches of 1-7 tasks (folds on flop / turn / river, showdowns raked and unraked, shared and distinct reach rows, all-zero rows, rows with 20% zeros), K = 2 (hold'em rule), 3, 4, 5, 6; u16 and u32 ids; several boards through one scratch (order cache) and two rank objects at one address | every output bitwise equal |
| K2 | `OmahaSolver` with `batch_terminals` true vs false: state hash (regrets, cumulative strategies, best-response values; pl4v.md's `state_hash`) after 10 iterations, and exploitability, root values: PLO4 river (1 thread, 3 threads river pass), raked river, PLO4 turn root (1 and 3 threads), flop root, PLO5 river, K = 2 river and turn | equal bits |
| K3 | Every existing PLO test (`plo_engine_*`, `plo_valid_*`, `api_pl4*`, `api_pl5*`, `plo_*`) unchanged; box: `plo_validate turn --hands 3000 --determinism 3 --det-iters 3` state hash on main and on the branch | all pass; hashes equal |
| K4 | Kernel speed, box, one thread, full PLO4 river: fold and showdown at L = 1 and L = 4 (showdown with its order cached, the steady state; the order's build reported separately) | showdown L = 1 ≥ 2× faster than main's `k_showdown`; reported against the roadmap target (fold 2 ns, showdown 5 ns at L = 4) |
| K5 | Solve speed, box, under the measure lock: full PLO4 river, 1 thread and 16 threads, 20 iterations; PV4 turn root, 16 threads, 6 iterations | river 1 thread ≥ 1.5× faster than main (160.5 ms/it, §8.1); turn ≥ 1.3× faster than main (4,702 ms/it); exploitability printouts equal to main's |
| N1 | Hold'em: no hold'em source changed; `solver_cpu`, `solver_ref`, `terminal_eval`, `tree_layout`, `action_tree`, `solver_common` objects md5-identical to main's; `solve --ref S3 --backend cpu --bits` | BITS lines equal; ms/it within ±5% (quiet-box rerun before merge) |
| M1 | Memory: `estimate_memory` = build for every part (the existing test, with the new scratch and ids16 sizes) | equal |

K4 / K5 thresholds are planned values; if the first measurement shows a different picture the gate is
recalibrated with the reason recorded (§8), as pl4v.md did. Loaded-box numbers are reported, not failed; the
quiet-box rerun (§8.3 commands) decides.

## 5. Test plan

- `tests/test_plo_kernels.cpp` (new, globbed into `gpusolver_tests`, prefix `plo_kernels_`): K1 and K2.
- Existing: `gpusolver_tests plo_ api_pl4 api_pl5` (K3, M1), `plo_solve_smoke`, `plo_validate_smoke`.
- `bench/plo_solve`: `--kernels` gains `--lanes L` (fold and showdown batches of L distinct rows, the order build
  timed separately) and `--no-batch` for solves (the A/B in one binary under the same load); `--hash` prints the
  state hash after the run.
- Box: full `ctest` (linux-clang), measurements of §8 under the measure lock, one run per configuration, load
  recorded. Mac: `gpusolver_tests plo_ api_pl4` and the kernels bench (no GUI or Metal source changes).

## 6. Risks

1. **Bitwise identity** is the contract (§2.1); any reordering of a sum would show in K1 / K2 at once. f32 bins or
   a different showdown formula (lt − gt, one sweep less) would be faster but are not exact: out of scope (§9).
2. **Memory**: the showdown order is 32 B per hand per player per worker for PLO4 (u16 ids), 124 / 252 B for
   PLO5 / PLO6 (u32 ids): a full PLO5 river's 2.6M hands would take 0.6 GB per worker. The estimate counts it, and
   the memory check (pl4.md §11.5) refuses spots that do not fit; PLO5 / PLO6 full ranges did not fit before.
3. **Parallel river roots**: batching by parent node gives fewer, larger tasks in phase 2 (45-node tree: from
   about 22 terminals to about 12 batches), so 16 threads may gain less than one thread; reported (K5).
4. **Shared box**: other packages build and run on the box (PL4g on the GPU, PL6w); timings carry the load average
   and the gate numbers come from the quiet-box rerun.

## 7. Results

(filled in after the measurements)

## 8. Measurements

### 8.1 Baseline: main 7853eb31, box near quiet (load 0.4 at the start), one run each, under the measure lock

| Configuration | Result |
|---|---|
| `plo_solve --kernels --reps 5` (PLO4 full river) | fold 1.314 ms = **7.37 ns**, showdown 6.355 ms = **35.63 ns** per (hand, terminal) |
| `plo_solve --kernels --reps 3 --k 5 --hands 300000` | fold 18.36 ns, showdown 131.84 ns |
| `plo_solve --iters 20 --check-every 20 --threads 1` (full river) | **160.52 ms/it**, 5.55097% pot |
| same, `--threads 16` | 32.65 ms/it |
| `plo_solve --board Jc8d5d2s --hands 20000 --bet pot --raise pot --iters 20 --threads 16` | 161.99 ms/it, 6.36793% pot |
| PV4 turn root full range, 16 threads, 6 iterations (load 1.6 → 7.3, our own run) | **4,702 ms/it**, 44.62715% pot, 9,121.1 MB |
| `solve --ref S3 --backend cpu --bits` | 152.12 ms/it, BITS `arena=ea3caada38a71f66 current+ev=6ae8e8637eee95fd` |

Mac (M4 Pro, main's code built in this worktree): fold 6.01 ns, showdown 25.84 ns (full river).

## 9. Not in this package (follow-ups)

1. Level-synchronous passes inside each river subtree of turn and flop roots (lanes across all showdowns of a
   river subtree, not only one decision node's terminals).
2. Inexact speedups (f32 bins, the lt − gt showdown form, merging per-tile bins): each changes results at the
   1e-7-1e-5 relative level and would need PL4v's tolerances instead of bits.
3. PL4g's GPU kernel behind the same batch seam (§2.6).

## 10. Decisions taken by default

1. **Exact, not approximate**: every speedup keeps results bit for bit (§2.1), so no exploitability-curve
   re-validation is needed and the hold'em-style bitwise tests stay meaningful.
2. **The PL4 kernels stay** as the single-terminal reference and API (`batch_terminals = false` selects them);
   a small amount of duplicated kernel code is the price.
3. **Lane cap 4** (by bin footprint: halved for PLO5 / PLO6, §3.1).
4. **u16 ids beside u32 ids** (not instead), so PL4g's u32 seam is unchanged; 28 B per hand more for PLO4.
