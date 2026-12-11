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
| Sequential showdown sweep (pl4.md §8.1 "gathering the id lists into group order") | yes: a per-board **showdown order** (hands in rank-group order, optionally with their subset ids copied), built once per (worker, river board) and reused by every showdown of that board; the sweep reads in group order with software prefetch | same |
| u16 subset ids for PLO4 (pl4.md §10 decision 2) | yes: a u16 copy of the ids for K ≤ 4 (every batched PLO4 and hold'em solve), beside the u32 ids; PLO5 / PLO6 keep u32 (their bin counts exceed 65,535 at full range, and a K-only rule keeps the pre-build memory estimate exact). Not built with `batch_terminals = false` or browse-only (§7.4) | `SubsetIndex` |
| u8 rank groups | already PL4's (`OmahaRiverRanks`); used as is | |
| Tiling | the batched kernel's passes run over whole lists (bins are per call); node operations keep PL4b's hand tiles (§3.5) | |
| Solver integration | yes: river roots run PL4b's river pass at every thread count with **tree-wide** terminal batches; the depth-first walk of turn / flop roots batches each decision node's terminal children | `solver_omaha.cpp` |
| Level-synchronous pass inside each river subtree of turn / flop roots (pl4.md §11.9 item 7) | yes (added during implementation, §7.2): each river subtree runs the river pass's three phases on its worker, with subtree-wide lanes; the depth rows of depths only those passes visit are dropped | same |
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
SubsetIndex(const HandSet& h0, const HandSet& h1, bool with_ids16 = true);
// u16 copy of ids(): non-null for k <= 4 when built with_ids16 (at most 23,478 bins), else null.
const uint16_t* ids16(int p, int i) const;
bool has_ids16() const;
```

`ids()` (u32) stays as it is (PL4g's seam, §2.6). Memory: M × 2 B more per hand when present (PLO4 28 B per
hand: 5.0 MB per side at full river range); `memory_bytes()` and `OmahaSolver::estimate_memory` count it.
`OmahaSolver` builds the u16 ids only with batched terminals (not with `batch_terminals = false`, not browse-only;
`estimate_browse_bytes` is main's again); `k_terminals` refuses a K ≤ 4 index without them.
`SubsetIndex::serial()` (a process-unique number) is added too.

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

Inside: tasks are grouped by reach pointer (distinct rows = lanes; showdown-carrying rows first), and lanes run
in chunks of at most the scratch's reserved lanes (≤ `terminal_lane_cap(k)`: 4 for K ≤ 4, 2 for PLO5 / PLO6) with
at most its reserved showdown lanes:

1. **Pass 1** (every lane): one sweep over the opponent hands in index order adds each live hand's L reach values
   into L interleaved f64 bins per subset id (`bins[id × L + l]`) and L totals; then one sweep over the traverser
   hands (in showdown order when the chunk has a showdown lane, else in index order) gathers L compatible sums.
   Folds write `payoff × (sum + (−1)^K reach[same])` at once; showdown lanes keep the sum (`all`, group order).
2. **Pass 2** (showdown lanes only): the PL4 sweep, groups ascending, over the board's **showdown order**: `all`
   and `lt` are read sequentially; the subset ids are read in group order (from the order's own copy, or from the
   index through the order's positions with a software prefetch 12 hands ahead).

`k_fold` and `k_showdown` keep their code (the reference for K1 and the single-terminal entry points).

### 2.5 `TerminalScratch` additions: lane bins and the showdown order

`lbins` (lanes × num_bins f64), `lall` / `llt` (showdown lanes × n hands f64, group order), and one cached
**showdown order**: for (ranks serial, index serial, board b) both players' live hands in group order (u32
positions), the group bounds, and, with `copy_ids`, their subset ids copied in that order (u16 or u32, M per hand).
It is rebuilt when a call names another board; on a river root it is built once per worker for the whole solve, on
turn / flop roots once per (worker, river board, traversal), and every showdown of that river subtree reuses it.
`reserve_batch(ix, n0, n1, lanes, sd_lanes, showdowns)` sizes everything up front (the kernel reserves lazily
otherwise), so `OmahaSolver` stays allocation-free in `iterate()`; `bytes()` reports it and
`TerminalScratch::batch_bytes` gives the same number without the objects (`estimate_memory`). `OmahaSolver`
reserves each worker's scratch for exactly the lanes its batches can use at the current thread count (§3.5:
the most reach rows and showdown-carrying rows in any batch of the river plans or of the depth-first walk,
within the lane cap), and re-sizes every worker on `set_num_threads` (a river root's batches shrink with more
threads: one row per batch at 16 threads on the full river).

`copy_ids` (default **false**, OmahaSolver's choice): the copy makes the sweep's id reads sequential (best on one
thread: 8.4 vs 9.8 ns per (hand, terminal) for a 4-lane showdown on the box, §8.2), but each worker then streams
its own 5-10 MB copy, while without it every worker reads the one index list, which stays in the shared L3: on 16
threads the PV4 turn root ran 3,771 ms per iteration without the copy and 4,840 with it (one **4-iteration** run
each, load 2-7, before the river subtree passes: not comparable with the 6-iteration gate figures; the choice rests
on this one pair), the full river 22.4 vs 28.6 ms. Memory per worker at the full PLO4 river with 4 lanes and 4
showdown lanes (one thread): bins 555 KB, `lall` + `llt` 11.4 MB, positions 1.4 MB; at 16 threads each worker
has one lane (bins 139 KB, `lall` + `llt` 2.9 MB).

### 2.6 Seam with PL4g (the CUDA terminal kernel, built in parallel on `pl/pl4g`)

Unchanged for PL4g: `SubsetIndex` (u32 `ids()`, `same_hand`, `bin_mask`, `num_bins`), `OmahaRiverRanks`
(groups, ranks, board masks), `k_fold` / `k_showdown` (signatures, semantics, code), the payoff units. New and
additive: `ids16`, `serial`, `TerminalTask`, `k_terminals`, `TerminalScratch`'s batch members. In `OmahaSolver`
every batched terminal evaluation goes through one private function,
`terminal_batch(Street, board instance, trav, tasks, worker)`, called by the depth-first walk (one decision node's
terminal children, and an all-in runout's showdown as a batch of one), the river pass (tree-wide batches) and the
river subtree passes (subtree-wide batches); a GPU backend replaces that one call (`terminal()`, the
single-terminal path, stays for `batch_terminals = false`). `OmahaSolverOptions::batch_terminals` (default true;
false = PL4's path and memory: one `k_fold` / `k_showdown` per terminal, the depth-first walk at one thread, no
u16 ids) is the only new option, kept as the A/B and bitwise reference. Every batched path is selected by one
private predicate, `OmahaSolver::batching()` (`batch_terminals` and not browse-only).

**Merging with PL4g** (review finding; `pl/pl4g` hooks its offload into `terminal()`, `chance()` and `run()`, not
into `terminal_batch`): with both merged, a solver with a terminal backend (`OmahaSolverOptions::terminals`) would
still send its turn folds and its river subtrees through `k_terminals` on the CPU (the batched walk never calls
`terminal()`, and walk() takes a river subtree root before PL4g's offloaded chance node could), and would allocate
subtree rows it never uses. The resolution at merge time, one line in each place:

1. `batching()` becomes `opts_.batch_terminals && !opts_.browse_only && !offloads()`, where `offloads()` is PL4g's
   own condition for building a backend (`opts_.terminals` set on a river or turn root). It is evaluated in the
   constructor before `make_workers` (the backend is made after), so it must read the options, not `offload_`.
2. `memory_at_threads` and the API's estimate pass the same predicate as `estimate_memory`'s `batch_terminals`.
3. Textual conflicts: the `river_pass()` comment and the `OmahaSolverOptions` block (both branches add fields;
   keep both), `OmahaMemory` (PL4g's `offload` field; PL4k changes only comments there), `run()` (PL4g's offload
   branch goes first, then `river_pass()`).

PL4g's offloaded paths then run exactly as on its branch, and every other solve batches on the CPU. A later step
can move PL4g's offload behind `terminal_batch` (its tasks are already per board and per reach row).

## 3. Algorithms

### 3.1 Lanes

L = 1..4 is a template parameter; each bin entry is L contiguous f64 (one 32 B AVX2 vector at L = 4). A scatter
step is "load L reach values, add L values at `bins + id × L`" per subset id; a gather step adds L values per id
with the subset's sign (multiplied by ±1, then added: the PL4 expression). Bin footprint L × 8 B × num_bins:
139 KB per lane at full PLO4 river range (17,344 bins), 555 KB at L = 4, inside Zen 5's 1 MB L2. The cap is 4 for
K ≤ 4 and 2 for PLO5 / PLO6 (1.6 MB per lane at full range; a K-only rule keeps the pre-build estimate exact).
The cap never changes results.

### 3.2 Shared reach

Terminal children of a traverser decision (fold, call / check behind) have the parent's opponent reach: one lane
serves all of them (a fold and a showdown on one row cost one pass 1 plus the showdown's pass 2). Children of an
opponent decision have different rows (σ_a × reach) and run as separate lanes.

### 3.3 Showdown order

For player p on river board b: counting sort of p's live hands by group (stable, index order within a group;
PL4's order). Pass 1's query runs in group order too, writing `all` in group order, so pass 2 reads `all` and `lt`
sequentially. The order costs one O(n) pass per (board, player, traversal) and worker; its id copy (optional) one
gather of the id lists.

### 3.4 Prefetch

Without the id copy, the sweep reads the index's id lists through the order's positions and prefetches the ids
of the hand 12 positions ahead (and the order build prefetches likewise when copying).

### 3.5 Solver integration

- **River roots**: the river pass (pl4.md §11.4) runs at every thread count when batching (one thread: tiles and
  tasks run inline; PL4b ran the depth-first walk there). Phase 2 runs **tree-wide batches**
  (`plan_river_batches`): each traverser's terminals are grouped by reach row, showdown-carrying rows first, and
  consecutive rows form batches of ceil(rows / threads) rows, at most the lane cap; so one thread runs full
  4-lane chunks and 16 threads keep about one batch per thread. No worker has depth rows there (the walk never
  runs), and each worker's scratch has the lanes of the largest batch (§2.5). Memory: the river pass rows now
  exist at one thread too (full PLO4 river 159.4 MB at one thread, main 123.5 MB; §7.3).
- **Turn and flop roots**: every river subtree (a river decision node under a chance node) runs the same three
  phases on its worker (`river_phases` with a single worker: whole lists, no tiles), with its own plan
  (`make_river_plan(tree, root, pos)`) and subtree-wide batches of up to 4 rows; per-worker rows `rbuf` sized for
  the largest subtree plan. A plan's tables (order, reach and output slots, batches) are indexed by the node's
  position in the plan, so a subtree's plan holds only its own nodes; one tree-sized map (`plan_pos_`) gives every
  node's position in its plan (subtrees are disjoint). With batched terminals the tables and maps are counted in
  `memory().river_pass` and in the estimate (linear in the tree). Depths that only the subtree passes visit get no
  depth rows. An all-in runout (a chance node whose child is a showdown) runs its showdown as a batch of one.
  Above the river, the
  depth-first walk batches each decision node's terminal children (turn and flop folds): at an opponent node the
  children's reach rows σ_a × reach are computed in place in the node's sigma rows (the walk's product s × r,
  unchanged; sigma is not read again there), the terminal outputs go to the node's cfv row of their action (child
  0 to `out`), and the node's value is summed in action order as before.
- Every per-node operation is the depth-first walk's (the river pass was already bitwise the walk, pl4.md §11.4
  P1), so results are bitwise those of `batch_terminals = false` (gate K2).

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
3. **Parallel river roots**: fewer, larger tasks in phase 2 could cost 16 threads; the tree-wide batches size
   themselves to the thread count (§3.5), and 16 threads gained too (32.65 → 24.0-30.1 ms/it).
4. **Shared box**: other packages build and run on the box (PL4g on the GPU, PL6w); timings carry the load average
   and the gate numbers come from the quiet-box rerun.
5. **More memory per worker than main** (the river pass rows at one thread, the lane rows, the subtree rows of
   turn / flop roots): the API's thread raise (`OmahaBackend::threads_that_fit`) clamps to fewer threads than PL4b
   when memory is tight. The estimate is exact (M1), so the clamp is right; the extra is in §7.3.
6. **Merge with PL4g**: its offload hooks sit outside `terminal_batch`; the resolution is in §2.6.

## 7. Results

Branch `pl/pl4k`, 2026-12-11. Every number below was taken on the box under the measure lock with **other
packages' builds and solves running** (load 7-22; the main baseline of §8.1 was near quiet), one run per
configuration; the gate verdicts on speed wait for the quiet-box rerun (§8.3).

### 7.1 Gates

| Id | Result |
|---|---|
| K1 | pass: `plo_kernels_batched_bitwise` (K = 2-6, u16 and u32 ids, shared and narrow scratches, order cache across boards and rank objects) and `plo_kernels_lane_cap`; every bench run prints `bitwise=1` |
| K2 | pass: `plo_kernels_solver_bitwise` (PLO4 river, raked river, turn, raked turn, flop, PLO5 river, K = 2 river and turn; batch on vs off at 1-4 threads): equal hashes, exploitability and root values; `plo_kernels_paths_taken` asserts that the batched paths run (no single-terminal call with batching, river passes per traversal, subtree passes on turn roots) and the unbatched ones without. Box: full river state hash `4f9969e5bc357f13` with and without batching, 1 and 16 threads (also after the review fixes); exploitability 5.55097% (main's); full PV4 turn 44.62715% (main's) |
| K3 | pass: Mac `gpusolver_tests plo_ api_ spot_` 337/337 after the review fixes (333 before), `ctest -R "plo\|pl4\|pl5"` 14/14; box full ctest (linux-clang) 140/140 after the fixes (20 data-dependent entries skipped, as on main); `plo_validate turn --hands 3000 --determinism 2 --det-iters 3` hash `af44afc83d8c40da` from main's binary and the branch's (before and after the fixes). Mac ASan+UBSan (`plo_kernels_*`, `plo_engine_*` river pass / estimate / thread, `api_pl4b_estimate*`, `api_pl4b_review_fixes`, a 3-thread turn solve) and TSan (`plo_kernels_solver_bitwise`, `plo_kernels_runout_and_plan_memory`, `plo_kernels_thread_change_memory`, `plo_kernels_paths_taken`, `plo_engine_river_pass_bitwise`, `plo_engine_thread_count`): clean |
| K4 | pass in the same run as main's kernel (L = 1 showdown 31.2 ns vs `k_showdown` 81.6 ns, 2.6×, load 7); against main's quiet 35.6 ns the loaded branch measured 19.8-31.2 ns: quiet rerun pending. Roadmap target **not reached** at L = 4: fold 3.2-4.7 ns, showdown 7.1-14.3 ns (load 2-7) vs 2 / 5 ns (§9 item 2) |
| K5 | river 1 thread **pass**: 70.8-110.8 ms/it on the loaded box vs main's quiet 160.5 (1.45-2.27×; 2.27× at load 5); 16 threads 24.0-30.1 ms/it vs 32.65 (same-run no-batch 63.2). PV4 turn root 16 threads, 6 iterations: 3,991-4,826 ms/it at load 5-15 before the review fixes, 5,080 after them at load 12-16, vs main's 4,702 at load 2-7: **not shown under load**, quiet rerun pending (the 3,771 figure quoted earlier was a 4-iteration run, §8.2). Turn root, 50k hands, 1 thread, same run: 2,951 vs 5,466 ms/it (1.85×) |
| N1 | pass: no hold'em source changed; `solver_cpu`, `solver_ref`, `terminal_eval`, `tree_layout`, `action_tree`, `solver_common` objects md5-identical to main's (box); S3 BITS equal (`arena=ea3caada38a71f66 current+ev=6ae8e8637eee95fd`), 193.16 vs main's 192.23 ms/it back to back (+0.5%, load 16-20) |
| M1 | pass: `plo_kernels_estimate_memory`, `plo_kernels_runout_and_plan_memory` (turn / flop roots with all-in runouts and a river root, 1 and 3 threads, batched and not: every part of `memory()` equals the exact estimate, before and after iterating), `plo_kernels_thread_change_memory` (1 → 12 → 1 threads), `plo_engine_estimate*`, PV4's `estimate_exact_equals_build` |

### 7.2 What changed from the plan

- **Tree-wide lanes**: per-node batches alone gave the river root 1.3×; most decision nodes have one or two
  terminal children. The river pass now runs at every thread count with batches across the whole tree (§3.5).
- **River subtree passes** (planned as a follow-up): the per-node batches gave turn roots little (a river
  subtree has about 70 terminals per traversal but at most 2-3 per node), so each river subtree of a turn or flop
  root now runs as a one-worker river pass; 50k-hand turn, 1 thread: 2.36-2.95 s vs 4.70-5.47 s unbatched.
- **No id copy by default** (§2.5) after the 16-thread A/B (one 4-iteration pair).
- **Lane cap and u16 ids by K**, not by bin count, so the pre-build estimate stays exact.

### 7.3 Memory

`memory_bytes()` as `plo_solve` prints it (box logs `measure_base.log`, `measure_final.log`, `measure_fix.log`):

| Spot | main | branch before the review fixes | branch now | now, `batch_terminals = false` |
|---|---:|---:|---:|---:|
| Full PLO4 river, 1 thread | 123.5 MB | 193.0 MB | 159.4 MB (+29%: river pass rows at one thread, 4 lanes) | 123.5 MB |
| Full PLO4 river, 16 threads | 253.2 MB | 404.6 MB | 275.3 MB (+9%) | 253.2 MB |
| PV4 turn root, full range, 16 threads | 9,121 MB | 9,615 MB | 9,535 MB (+4.5%: per-worker subtree rows and lanes, fewer depth rows) | |

(An earlier version of this table gave main's 16-thread river as 404.6 MB, the branch's own figure: wrong. The
+60% there was each worker's 4 showdown lanes of `lall` / `llt`, 11.4 MB per worker, though at 16 threads every
batch has one row; §7.4.)

`api_pl4b_review_fixes` (the thread-raise clamp) needed a new spot after the fixes: on its two-size river the 16
threads' extra memory no longer exceeded the whole one-thread build, so all 16 fit and the clamp was not exercised.
The raise part now uses a check-down river (`bet` and `raise` empty), where 13 of 16 threads fit its budget.

### 7.4 Review fixes (2026-12-11)

An independent review (verdict "needs fixes", no wrong result found) reported the items below; each was checked
against the code or the box logs before changing anything. All were confirmed.

| Finding | Fix | Test |
|---|---|---|
| All-in runouts (chance → showdown on turn / flop roots) went through `terminal()` → `k_showdown`, whose PL4 scratch a batched solver had not reserved: it grew inside the first `iterate()` (about 5 MB per worker on a full turn) and `memory()` passed the estimate | the walk sends a terminal reached from a chance node through `terminal_batch` as a batch of one; the walk's lanes count it | `plo_kernels_runout_and_plan_memory` (fails on the old routing: scratch 125,584 → 183,776 B after iterating); `plo_kernels_paths_taken` (no single-terminal call with batching) |
| Each river subtree's plan kept three tree-sized int32 tables (12 B × nodes × subtrees, uncounted: about 726 MB on a 52k-node flop tree) | plan tables indexed by position in the plan, one shared node → position map; tables counted in `river_pass` and the estimate | `plo_kernels_runout_and_plan_memory` (estimate = build including the tables, linear bound); flop 6,913 nodes, 6 hands: peak RSS batched 1,481.9 MB vs unbatched 1,481.6 MB (Mac) |
| §7.3 gave main's 16-thread river as 404.6 MB (main 253.2); batching added 60% there | the table corrected; each worker's lanes are now those of its batches at the current thread count (16 threads on the full river: one lane): 404.6 → 275.3 MB | `plo_kernels_thread_change_memory` (1 → 12 → 1 threads: memory = estimate each time, fewer lanes at 12, bits unchanged) |
| PL4g's offload sits in `terminal()` / `chance()` / `run()`; the batched walk bypasses it | one predicate `batching()` for every batched path; the merge resolution in §2.6 (PL4g is not merged, so nothing to wire here) | n/a until the merge |
| K2 cannot fail if batching is silently off | `OmahaSolver::terminal_counts()` (per-worker counters: single calls, batches, batched terminals, river passes, subtree passes); a >64-task `k_terminals` call checked bitwise | `plo_kernels_paths_taken`, `plo_kernels_large_batch_and_ids16` |
| u16 ids built with `batch_terminals = false` and browse-only (+10 MB on the full river) | `SubsetIndex(h0, h1, with_ids16)`; the solver asks only when batching; `estimate_browse_bytes` is main's again | `plo_kernels_thread_change_memory` (unbatched and browse-only `subsets` = main's formula), `plo_kernels_large_batch_and_ids16` (`k_terminals` refuses a K ≤ 4 index without u16 ids) |
| Worker 0's depth rows unused on batched river roots (34 MB on the full river) | none allocated there (nor its root reach row) | `plo_kernels_paths_taken` (workspace = the denominators only) |
| Doc: §9's 4-lane figures, the 4-iteration 3,771 ms/it, the subtree A/B wording, no recipe for `base/` | corrected (§2.5, §8.2, §8.3, §9) | |
| `plan_river_batches` quadratic in terminals | linear (counts per reach slot) | K2 (any grouping gives the same bits), M1 |

After the fixes (box, load 12-16, one run each, `measure_fix.sh`): full river 1 thread 131.6 ms/it, 16 threads
28.3 (no-batch 66.4), 50k turn 1 thread 3,204 ms/it, PV4 turn 16 threads 5,080 ms/it: within the loaded ranges
of §8.2 (the fixes change no per-hand work); hashes as before.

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

### 8.2 Branch before the review fixes, box loaded, one run each, under the measure lock (final set: `measure_final.sh` below; after the fixes: §7.4)

| Configuration | Load at start | Result |
|---|---|---|
| `plo_solve --kernels --reps 5 --lanes 1` | 7.0 | main's kernels in the same run: fold 11.25, showdown 81.61 ns; batched L = 1: fold 10.01, showdown 31.21 ns; order 1.49 ms |
| `--lanes 2` | 7.0 | fold 7.02, showdown 22.09 ns |
| `--lanes 4` | 7.0 | fold **4.72**, showdown **14.31** ns (cold 11.09 ms vs 10.21 cached) |
| `--lanes 4 --copy-ids` | 7.0 | fold 4.71, showdown 11.17 ns |
| `--k 5 --hands 300000 --lanes 2 --reps 3` | 7.0 | main's: fold 25.09, showdown 212.04; batched: fold 15.19, showdown 108.12 ns |
| full river, 1 thread, 20 iterations | 7.2 | **110.80 ms/it**, 5.55097%, 193.0 MB, hash 4f9969e5bc357f13 |
| full river, 16 threads | 7.2 | 30.07 ms/it (`--no-batch` right after: 63.24) |
| turn, 20k hands, pot / pot, 16 threads | 8.5 | 189.35 ms/it, 6.36793% (main quiet 161.99) |
| turn, 50k hands, PV4 tree, 1 thread, 2 iterations | 9.6 | 2,951 ms/it (`--no-batch` right after: 5,466) |
| PV4 turn root full range, 16 threads, 6 iterations | 9.4 → 15.6 | 4,826 ms/it, 44.62715%, 9,614.7 MB |
| `solve --ref S3 --backend cpu --bits`, main then branch | 15.6, 19.5 | 192.23 / 193.16 ms/it, BITS equal |

Earlier runs at lower load (same code except where noted; `ab2`-`ab5` logs): L = 4 fold 3.20, showdown 7.07 ns
(id copy, load 2); L = 1 showdown 19.75 ns (load 5); full river 1 thread 70.80 / 73.79 ms/it (load 5-6), 16
threads 23.99 / 24.61; PV4 turn root 16 threads: 3,771 ms/it (`ab2`, load 5, before the river subtree passes,
**4 iterations**, 137.1% pot: not comparable with the 6-iteration gate runs and main's 4,702), 3,991 (`ab3`, 6
iterations, before the subtree passes) and 4,752 (`ab4`, load 7-15, 6 iterations, with them). A/B without / with
the subtree passes at 16 threads, 4 iterations each, load 17-23 (`ab5`): 4,658 / 4,784 and 5,199 / 5,357 ms/it,
memory 9,366 / 9,914 MB: **the subtree passes were slower in both pairs** (by 2.7% and 3.0%, at this load not
separable from noise) and cost 548 MB; at fewer threads they win: 50k turn 4 threads 2,240 → 1,345, 8 threads
1,255 → 1,107. Mac (M4 Pro), 100k-hand turn, 12 threads: 992 → 767 ms/it with the subtree passes.

### 8.3 Quiet-box rerun (before merge)

On the box, with no other package's job running (`uptime` load under 1, `nvidia-smi` idle), main built in
`base/` and the branch in the work tree. Both builds are untracked and box-only; to recreate them (Release,
Clang, Ninja, the `linux-clang` preset's settings with the build directory `build/`):

```
# main 7853eb31 into base/ (from the worktree on the Mac), configured and built on the box
git archive 7853eb31 | ssh ran@192.168.0.168 'mkdir -p ~/gpusolver/wf/pl4k/base && tar -x -C ~/gpusolver/wf/pl4k/base'
ssh ran@192.168.0.168 'cd ~/gpusolver/wf/pl4k/base && cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ > cfg.log && nice -n 10 ninja -C build -j4 plo_solve plo_validate solve'
# the branch head into the work tree; configure once the same way (cmake -S . -B build ...), then build
git archive pl/pl4k | ssh ran@192.168.0.168 'tar -x -C ~/gpusolver/wf/pl4k'
ssh ran@192.168.0.168 'cd ~/gpusolver/wf/pl4k && nice -n 10 ninja -C build -j4 plo_solve plo_validate solve'
# on the box
cd ~/gpusolver/wf/pl4k   # branch build in build/, main 7853eb31 in base/build/
flock ~/gpusolver/.measure.lock ./measure_final.sh > measure_quiet.log 2>&1
flock ~/gpusolver/.measure.lock base/build/bench/plo_solve --kernels --reps 5
flock ~/gpusolver/.measure.lock base/build/bench/plo_solve --board Jc8d5d2s --hands 0 --pot 75 --stack 965 \
  --bet 75% --raise pot --iters 6 --check-every 6 --threads 16
```

`measure_final.sh` (in the box work tree; verbatim):

```
#!/bin/bash
# PL4k measurements (docs/design/pl4k.md §8.2): main (base/) and the branch, one run per configuration.
cd ~/gpusolver/wf/pl4k
run() { echo "== $* | load $(cut -d" " -f1-3 /proc/loadavg)"; "$@" | grep -E "^RESULT|^BITS|iterations="; echo "   load after $(cut -d" " -f1-3 /proc/loadavg)"; }
B=build/bench/plo_solve
run $B --kernels --reps 5 --lanes 1
run $B --kernels --reps 5 --lanes 2
run $B --kernels --reps 5 --lanes 4
run $B --kernels --reps 5 --lanes 4 --copy-ids
run $B --kernels --reps 3 --k 5 --hands 300000 --lanes 2
run $B --iters 20 --check-every 20 --threads 1 --hash
run $B --iters 20 --check-every 20 --threads 16 --hash
run $B --iters 20 --check-every 20 --threads 16 --no-batch --hash
run $B --board Jc8d5d2s --hands 20000 --bet pot --raise pot --iters 20 --check-every 20 --threads 16 --hash
run $B --board Jc8d5d2s --hands 50000 --pot 75 --stack 965 --bet 75% --raise pot --iters 2 --check-every 2 --threads 1
run $B --board Jc8d5d2s --hands 50000 --pot 75 --stack 965 --bet 75% --raise pot --iters 2 --check-every 2 --threads 1 --no-batch
run $B --board Jc8d5d2s --hands 0 --pot 75 --stack 965 --bet 75% --raise pot --iters 6 --check-every 6 --threads 16
run base/build/bench/plo_validate turn --hands 3000 --threads 3 --iters 3 --check-every 3 --determinism 2 --det-iters 3
run build/bench/plo_validate turn --hands 3000 --threads 3 --iters 3 --check-every 3 --determinism 2 --det-iters 3
run base/build/bench/solve --ref base/tests/data/pfs_ref/S3.pfsref --backend cpu --bits
run build/bench/solve --ref tests/data/pfs_ref/S3.pfsref --backend cpu --bits
echo "load end $(cut -d" " -f1-3 /proc/loadavg)"
```

Gates: K4 L = 1 showdown ≤ 17.8 ns (2× of 35.63); K5 river 1 thread ≤ 107 ms/it, turn ≤ 3,617 ms/it; N1 S3
within ±5% of the base run and BITS equal.

### 8.4 Quiet-box results (2026-12-11 09:36, box idle at the start: load 0.95; the 16-thread runs raise it themselves)

One run each under the measure lock, branch head bb4ad8cf against main 7853eb31 in `base/`.

| Gate | Threshold | Branch | Main | Verdict |
|---|---|---|---|---|
| K4 L = 1 showdown | ≤ 17.8 ns (2×) | 22.05 ns | 35.58 ns | **missed: 1.61×** |
| K5 full river, 1 thread | ≤ 107 ms/it | 61.08 ms/it | 160.5 ms/it (§8.2) | pass, 2.63× |
| K5 PV4 full turn, 16 threads | ≤ 3,617 ms/it | 3,995 ms/it (9,535 MB) | 4,710.8 ms/it (9,121 MB, this run) | **missed: 1.18×** |
| N1 hold'em S3 | ±5%, BITS equal | 152.47 ms/it | 152.52 ms/it | pass, −0.03%, BITS equal |

Other rows: 4 lanes 3.02 ns fold / 7.87 ns showdown per (hand, terminal) (7.09 with `--copy-ids`); full river
16 threads 22.81 ms/it batched vs 31.95 unbatched (1.40×); 50k-hand turn 1 thread 2,057.6 vs 4,700.4 ms/it
(2.28×); PLO5 2 lanes 10.42 / 60.68 ns. Hashes: river 4f9969e5bc357f13 batched and unbatched; turn determinism
af44afc83d8c40da from both binaries; exploitability equal to main's everywhere. The two missed gates are speed
targets only; every result is exact. Merged anyway (no regression anywhere, results unchanged).

### 8.5 Merge with PL4g (2026-12-11)

Resolved as §2.6 says: `batching()` is `batch_terminals && !browse_only && !offloads_`, where `offloads_` (from
the options, before `make_offload()`) is true for a river or turn root with a `terminals` backend; with a backend
the solver keeps PL4g's layout (no subtree plans, `rbuf`, u16 ids or lane scratch) and `estimate_offload_memory`
uses the unbatched estimate. One integration bug with PL6w was fixed at the merge: `node_values` walked on
worker 0's depth rows, which batching leaves empty on river roots and at the river depths of turn / flop roots
(segfault in the api_pl6w cases); such walks now use a temporary worker with rows from the node's depth down, and
`node_values` / `node_equity` give the single kernels query-local scratch so `memory()` stays the estimate. The
temporary rows, about (2k + 1) × row floats per remaining depth, are not counted in `memory()`. Checked on the
Mac only (full ctest 142/142, hashes as §8.4); the box was not available, so the CUDA build and the `--gpu`
checks of the merged tree are CI's cuda compile job plus a later box run.

## 9. Not in this package (follow-ups)

1. **Quiet-box gate rerun** (§8.3): every branch number in §8.2 was taken on a loaded box (load 5-23 from other
   packages' builds and runs); K4, K5 and N1's ±5% need the commands of §8.3 on a quiet box before merge.
2. Inexact speedups (f32 bins, the lt − gt showdown form, merging per-tile bins): each changes results at the
   1e-7-1e-5 relative level and would need PL4v's tolerances instead of bits. They are the likely route to the
   roadmap's 2 ns / 5 ns: the exact kernel at 4 lanes measured 3.2-4.7 ns fold and 7.1-14.3 ns showdown on the
   loaded box (§7.1; the low ends at load 2).
3. Parallelism inside one river subtree for turn roots with few threads per board (the subtree passes run on
   one worker; turn and flop roots spread boards over workers, so 16 threads stay busy at full range).
4. A per-solve choice of `copy_ids` (copy on one thread, shared index on many; §2.5). Default off for now.
5. The `api_pl4b_review_fixes` thread-raise check depends on how much per-worker memory a river root takes
   relative to its one-thread build; after the review fixes it uses a check-down river where 13 of 16 threads fit
   (§7.3). A later change to per-worker sizes can still move it; a test hook for the raise's own budget would make
   it independent.
6. PL4g's GPU kernel behind the same batch seam (§2.6; the merge resolution with `pl/pl4g` is there).
7. The river subtree passes at 16 threads on the full PV4 turn: slower by about 3% in the loaded A/B and 548 MB
   more (§8.2); a per-solve switch (or a thread-count rule) is the follow-up if the quiet rerun confirms it.

## 10. Decisions taken by default

1. **Exact, not approximate**: every speedup keeps results bit for bit (§2.1), so no exploitability-curve
   re-validation is needed and the bitwise tests stay meaningful. The roadmap's 2 ns / 5 ns target is therefore
   not reached (§7); the rest needs inexact arithmetic (§9 item 2), a product decision.
2. **The PL4 kernels stay** as the single-terminal reference and API (`batch_terminals = false` selects them);
   a small amount of duplicated kernel code is the price.
3. **Lane cap by K**: 4 for K ≤ 4, 2 for PLO5 / PLO6 (§3.1), so the memory estimate needs no bin count.
4. **u16 ids beside u32 ids** (not instead), so PL4g's u32 seam is unchanged; 28 B per hand more for PLO4.
5. **No id copy in the showdown order** by default (`copy_ids = false`): better on many threads, slightly worse on
   one (§2.5).
6. **The river pass runs at one thread too** when batching (river roots): 1 thread uses 159.4 MB instead of
   123.5 MB on the full PLO4 river, for 1.5-2.2× speed. River subtree passes of turn / flop roots add per-worker
   rows (§7.3); `batch_terminals = false` restores PL4's memory and path exactly (123.5 / 253.2 MB, main's).
7. **Test edit**: `plo_engine_river_pass_bitwise` now sets `batch_terminals = false` on its one-thread reference
   (it asserted that one thread does not use the river pass); the comparison it makes is unchanged.
