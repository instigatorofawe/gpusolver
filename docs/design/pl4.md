# PL4: Engine B made K-generic (exact heads-up postflop PLO), first slice

Package PL4 of the PLO roadmap (plo_scope.md §8.2; engines §4.2 and §4.3, card removal §3.3, validation §6
PV1; contracts plo.md §2.3, §3.3-§3.5). Branch `pl/pl4` from main 4f6b00e4, 2026-12-10.

PL4 is the largest PLO package (estimate 2.0). This document plans the whole package, builds a coherent first
slice and lists the remainder precisely (§9). The slice is the engine core: everything below the API.

## 1. Scope

| Item (plo_scope.md PL4 row) | This slice | Where |
|---|---|---|
| `HandSpace` in the solver: hand lists, masks, subset ids (pl1.md §10) | **yes**: `HandSet` (u32 colex ids ascending, cards, masks, weights) and `SubsetIndex` (card-removal bin ids shared by both players, same-hand map) | `hand_set.hpp`, `omaha_terminal.hpp` |
| Omaha showdown / fold kernels: f64 bins, u8 rank groups, counting sort | **yes**, K = 2..6, Omaha rule for PLO4/5/6 and the hold'em rule at K = 2 (PV1) | `omaha_terminal.hpp/.cpp` |
| u32 indices | **yes**: hand ids, subset ids, counting-sort orders, same-hand map are u32 / i32 | same |
| An engine on the K-generic core | **yes**: `OmahaSolver` (CPU, DCFR, best response, exploitability, values, strategies), river / turn / flop roots, multithreaded over chance children, bitwise independent of the thread count | `solver_omaha.hpp/.cpp` |
| Hand-tiled river workspace | **no** (§9): the slice's traversal is depth-first with per-depth rows; terminals are 82-100% of the time (plo_scope.md §4.2.2), so tiling node operations waits for PL4k's profile |
| `hu_postflop_omaha` engine id (API, spot routing, JobCore backend) | **no** (§9) | |
| NLHE bit-identical, NLHE performance not regressed | **yes**: no hold'em source changes (only additions and list lines); bench gate §7.3 | |

Not in PL4 at all (other packages): terminal-kernel optimization toward fold 2 ns / showdown 5 ns (PL4k), the
CUDA kernel (PL4g), PV2-PV4 fixtures and the LP tool (PL4v), gs.sol/2 PLO saves (PL5), `query_hands` (PL6).

## 2. Contracts and data formats

### 2.1 `HandSet` (include/gpusolver/hand_set.hpp, gpusolver_core)

One player's private hands for a K-card engine, in **solver order = ascending colex id** (plo.md §3.3, §3.4):

```cpp
struct HandSet {
  int k = 0;                       // cards per hand, 2..6
  std::vector<HandIndex> ids;      // u32 colex ids, strictly ascending
  std::vector<HoleCards> cards;    // hand i's cards (ascending)
  std::vector<CardMask> masks;     // hand i's card mask
  std::vector<float> weights;      // initial weights, finite and > 0
};
HandSet hand_set_from_dense(const HandSpace&, std::span<const float> dense, CardMask dead);  // PloRangeExpr::evaluate output
HandSet make_hand_set(int k, std::span<const HoleCards>, std::span<const float> weights);   // any order; sorted
HandSet hand_set_from_holes(const PrivateHands&, std::vector<int>* to_input);                // K = 2 (PV1)
```

Hands with weight 0 or touching `dead` (the root board) are left out, as `private_hands` does for hold'em. Every
per-hand array of the engine (regret rows, strategies, cfv, root values) is indexed by the position in
`ids`; the dense colex array of plo.md §3.4 is a scatter through `ids`. `hand_set_from_holes` reorders a
hold'em hand list to colex order and returns the permutation (set position -> input position) so a K = 2
result compares with `hu_postflop`'s combo order.

### 2.2 `SubsetIndex`: card-removal bins (plo_scope.md §3.3)

For a hand H of K cards, compatible opponent reach = Σ over S ⊆ H of (−1)^|S| W(S), W(S) = opponent reach
over hands containing S. The index numbers every **proper non-empty** subset S (1 ≤ |S| ≤ K − 1) that occurs
in either player's hand list with a dense u32 **bin id ≥ 1**, shared by both players; bin 0 is a zero bin
(never written). Per hand it stores M = 2^K − 2 ids, grouped by subset size (the K singletons, then the
C(K, 2) pairs, ...), so the sign of entry m is fixed per K. It also stores `same_hand[p][i]`: the opponent's
position of the same hand, or −1 (i32).

- Ids are assigned in a fixed order (player 0's hands in order, then player 1's, subsets in per-hand order)
  through a dense map over Σ_{s<K} C(52, s) global subset slots (colex index of the subset plus a per-size
  offset; PLO4 23,478 u32, PLO6 2,893,163 u32 = 11.6 MB, freed after construction).
- Bins per solve = 1 + distinct subsets occurring: a full PLO4 river range has 1 + 47 + 1,081 + 16,215 =
  17,344 (plo_scope.md §4.2.5's figure); narrowed ranges fewer (the "renumber only the subsets that occur"
  item of §3.3, which bounds PLO6's bins by its range instead of 23.1 MB).
- Memory: M × 4 B per hand (PLO4 56 B: 10 MB for 178k hands per side). plo_scope.md priced u16 ids for PLO4
  (28 B per hand); one u32 layout for every K is kept here, PL4k may narrow it.

### 2.3 Rank groups per river board

`OmahaRiverRanks` holds, for every unique 5-card river board of a solve and both players' lists, a **u8 group
id per hand** (0xFF = the hand touches the board) and the board's group count G. Groups number the distinct
ranks of the union of both lists on that board in ascending rank order, so group ids compare across players.
G ≤ 136 for every Omaha river (pl1.md §4.2) and for hold'em at K = 2 (91 rank pairs + at most 45 flush
classes); construction throws if a board ever exceeds 255. Ranks: `OmahaBoardEval::rank_list` (Omaha rule) or
`BoardEval` (hold'em rule, K = 2). Memory 1 B per hand per unique river board per player (turn root, full
range: 48 × 194,580 × 2 = 18.7 MB; flop root: the 2,352 turn-major river instances are only C(49, 2) = 1,176
distinct 5-card boards, so 1,176 × 211,876 × 2 = 0.5 GB at full range, half of §4.2.1's 0.9 GB price).
Sorted orders are not stored: each showdown counting-sorts its hands by group in O(n) into per-thread
scratch. Note: G counts the distinct ranks of the **hands**, which can be fewer than the pair table's distinct
values that pl1.md §4.2 counted (a hand's rank is the best of its C(K, 2) pair entries, so some pair values never
win): the full PLO4 range on 2c2d3c3d4c, one of the 136-value boards, has **111** groups, and 40 random rivers had
at most 123. 136 stays the proven bound.

### 2.4 Kernels (include/gpusolver/omaha_terminal.hpp)

Opponent reach `reach` (n_opp floats), traverser output `out` (n_trav floats, **must not alias** `reach`),
`payoff` = the terminal's payoff / N (solver.hpp units), per-thread `TerminalScratch`:

- `k_fold(ix, trav, board_mask, reach, payoff, out, scratch)`: out[i] = payoff × Σ_{j compatible with i and the
  board} reach[j]: one accumulation pass (total and M scatters per live opponent hand with nonzero reach),
  then per traverser hand M gathers + (−1)^K reach[same_hand]. Any street (flop / turn folds use it too).
- `k_showdown(ix, ranks, trav, ub, reach, payoff, rake_pay, out, scratch)`: out[i] = payoff × (win − lose) +
  rake_pay × all, with win / lose / all the compatible opponent reach of lower / higher / any rank. One pass
  accumulates `all`; a second sweeps groups ascending: query "rank < r" for the group's traverser hands, add
  the group's opponent hands, query "rank ≤ r"; win − lose = lt + le − all. The identical hand always ties, so
  it drops out (its term cancels in le − all). Unraked trees pass rake_pay = 0.
- Every sum is f64 in a fixed order (the `all` pass in index order; the sweep by groups ascending, index order
  within a group); outputs round once to f32. Zero reach is skipped in accumulation (exact: adding 0.0 changes no f64 sum).
- Templated on K = 2..6 (unrolled subset loops); a runtime switch dispatches.

### 2.5 `OmahaSolver` (include/gpusolver/solver_omaha.hpp)

```cpp
OmahaSolver(const ActionTree&, std::vector<Card> board, std::array<HandSet, 2>, Variant, OmahaSolverOptions = {});
iterate(n), iterations(), best_response_values(), current_values(), exploitability(), exploitability_pct(),
root_values(), average_strategy(NodeRef, float*), current_strategy(...), set_average_strategy(...),
decision_instances(), num_boards(Street), board(Street, b), hands(p), num_combinations(), memory_bytes(),
num_threads(), set_num_threads(n), strategy_bytes(),
static estimate_strategy_bytes(tree, num_hands)   // regrets + cumulative strategy only (= strategy_bytes())
```

Semantics are `RefSolver`'s (docs/design/m3.md §2; solver.hpp): postflop-solver's DCFR (alpha 1.5, beta 0,
gamma 3, resets at powers of 4) with alternating updates, payoff (P/2 + commit)/N per unit of joint reach,
N = Σ w_i w_j over compatible pairs, chance factor 1 / (52 − board cards − 2K) (hold'em's 45 / 44 at K = 2),
exploitability as `Solver::exploitability` (mean best-response gain with rake), rake as SpotData (rake.md).
Boards are instantiated exactly like `TreeLayout`'s default provider (every card, ascending; flop roots
turn-major), so `NodeRef` board indices agree with the hold'em engines when isomorphism is off. Strategy
layout: num_actions × num_hands(actor), action-major (as `Solver::average_strategy`). The variant chooses the
showdown rule (`exactly_two`) and K; it must match the hand sets' K.

`estimate_strategy_bytes` counts strategy storage only; workspace rows, subset ids and rank groups are in
`memory_bytes()` after construction, and a full pre-build estimate is part of §9 item 1 (c).

It does not implement `gs::Solver` (whose `hands()` returns `std::vector<Hole>` and whose `layout()` is the
hold'em `TreeLayout`); a shared interface is a §9 item for the API engine.

## 3. Algorithms

### 3.1 Storage

Regrets and cumulative strategy, f32, one array each: decision node × board instance × action × padded hands
of the actor (rows padded to 16 floats). Memory = 8 B × Σ (action instances × padded hands), §4.2.1's
formula. No scratch rows in the arena.

### 3.2 Traversal: depth-first, per-depth rows

`walk(node, board, reach, out)` as `RefSolver::walk`, with per-worker rows indexed by depth: the child reach
row (opponent decisions, chance), k child cfv rows and k strategy rows, and an f64 accumulator at chance
depths. Rows are sized by the largest action count at each depth and the larger hand count. A traverser
decision passes its own reach row to its children (no copy).

### 3.3 Threads (deterministic)

At the **first chance node on a path** (turn deal of a flop root, river deal of a turn root) the children
(one per dealt card) run as pool tasks (`ThreadPool::parallel_for`), each on its worker's rows, writing its
cfv into a per-child slot; the parent sums the slots in child order in f64. Deeper chance nodes run serially
inside their task with the same child-order f64 sum. Each (node, board) instance is touched by one task, and
every sum has a fixed order, so results are bitwise identical for every thread count (gate §7.1 G5). Worker
w > 0 allocates rows only below the first chance depth. River roots run on one thread (no chance node);
parallel terminals are PL4k's.

### 3.4 Setup

`SubsetIndex` once; the unique river boards (5-card masks, first appearance) and their rank groups, built in
parallel over boards; N and each hand's compatible opponent weight with the fold kernel's inclusion-exclusion
over the subset bins, written out in the constructor (weights scattered into bins, M gathers per hand plus the
identical-hand term; `k_fold` itself is not called), so setup is O(n · 2^K), not O(n²).

## 4. Gates (numeric)

| Id | Check | Threshold |
|---|---|---|
| G1 | `k_fold` / `k_showdown` (raked and unraked) vs an independent O(n_trav · n_opp) f64 brute force (masks, `evaluate_omaha` / `evaluate_hand` per pair) on random and adversarial boards, K = 2 (hold'em rule), 4, 5, 6, random subsets of hands with zero and nonzero reach | max \|kernel − naive\| ≤ 1e-6 × max_i \|naive_i\| |
| G2 | Rank groups: on 2c2d3c3d4c with the full PLO4 range the groups equal the distinct from-scratch ranks (`evaluate_omaha`), ascending, ≤ 136; ≤ 136 on 40 random full-range rivers; group order = rank order on every G1 board. (Planned as "exactly 136"; amended: §2.3's note) | equal |
| G3 | `SubsetIndex`: every id decodes to its subset; full PLO4 river range has 17,344 bins | equal |
| G4 | PV1 (K = 2): `OmahaSolver` (Variant::kNlhe) vs `RefSolver` on river and turn spots: (a) on RefSolver's average profile loaded into OmahaSolver, best-response values, current values and per-hand root EVs; (b) independent training against RefSolver's f64 terminal mode: current strategies and exploitability after 10 iterations, exploitability after 60 | (a) \|Δ\| ≤ 1e-5 × pot (values), ≤ 1e-4 × pot per hand; (b) strategies ≤ 1e-3, exploitability relative ≤ 1e-4 at 10; \|Δ\| ≤ 0.05% pot at 60. (Planned (b): relative ≤ 2% against RefSolver's default mode; amended, §7.1) |
| G5 | Thread-count determinism on a PLO4 turn root: 1, 3, 8 threads, regrets and cumulative strategies bitwise, BR values bitwise | equal bits |
| G6 | An independent brute-force best response (per traverser hand, explicit opponent hand loop, its own chance and payoff code) vs `best_response_values()` on PLO4 river and turn roots, on a pseudo-random profile and on a trained one | relative ≤ 1e-5 |
| G7 | Convergence: PLO4 river, 2,000-4,000 hands per side, pot-limit sizes | ≤ 0.5% pot within 300 iterations; exploitability falls |
| G8 | Zero-sum (unraked): current_values sum | \|cur0 + cur1\| ≤ 1e-6 × pot |
| G9 | Suit permutation of board and hands | exploitability after 50 iterations equal within 1e-4 relative |
| G10 | NLHE: no hold'em source changed; the hold'em engine's object files byte-identical to main's; `solve --ref S3 --backend cpu --bits` on main and on the branch, one run each under the measure lock | BITS lines equal; ms/it within ±5% |

## 5. Test plan

`tests/test_plo_engine.cpp` (`plo_engine_*`, in gpusolver_tests): G1-G9 at CI sizes (a few seconds in
total). `bench/plo_solve.cpp`: kernel ns per (hand, terminal) for fold and showdown on full PLO4 / PLO5 rivers,
iteration time and exploitability of a full-range PLO4 river solve, a turn root with narrowed ranges;
`plo_solve_smoke` in CTest. Full `ctest` on the box (linux-clang); the Mac builds the core and runs the
`plo_engine_` tests (no GUI or Metal source changes).

## 6. Risks

1. **Kernel speed**: the slice's kernels are the straightforward O(n · 2^K) form (3 queries per traverser
   hand, 2 accumulation passes). PL4k's target (fold 2 ns, showdown 5 ns) needs multi-terminal lanes and
   tiling; this slice reports its own numbers (§8) as PL4k's baseline.
2. **Workspace memory** of the depth-first rows: rows × depth × H × 4 B per worker (turn root PLO4 full range
   about 50-100 MB per worker). Reported by `memory_bytes()`; workers above the first chance depth do not
   allocate the upper rows.
3. **f32 strategies at 178k hands**: the plan's f32 storage is kept; terminal sums are f64 (§3.3 of the scope
   measured f32 bins at 1.5e-5 relative on a full range, which f64 avoids).
4. **No suit isomorphism**: turn and flop roots deal every card (up to 1.9× more work on two-tone boards).

## 7. Results

### 7.1 Gates

`gpusolver_tests plo_engine` (18 tests after the review fixes of §7.4; 11.6 s on the box under load, 5.4 s on the
Mac): all pass on both.

| Id | Result |
|---|---|
| G1 | pass: 6 boards × (PLO4 1,200 hands, hold'em 600), PLO5 900 × 2 boards, PLO6 700 × 2, K = 3, 6 random PLO4 rivers at 1,500; folds on flop / turn / river prefixes, showdowns raked and unraked; every output within 1e-6 × the largest |
| G2 | pass: 2c2d3c3d4c full PLO4 range 111 groups = the distinct from-scratch ranks, ascending; 40 random full-range rivers at most 123 |
| G3 | pass: 17,344 bins on a full PLO4 river; ids decode to their subsets; PLO5 narrowed lists use only the subsets that occur |
| G4 (a) | pass: best-response values agree to 3e-6 chips (pot 100, so 3e-8 pot) on the river and 1.3e-6 on the turn; current values likewise; per-hand root EV max \|Δ\| 6.1e-5 / 3.8e-5 chips |
| G4 (b) | pass: after 10 iterations current strategies within 1.1e-5 (river) / 6.2e-5 (turn) and exploitability equal to 7 digits; after 60, 0.3659 vs 0.3669 and 0.3037 vs 0.2942 % pot |
| G4 raked | pass (`plo_engine_pv1_k2_vs_ref_raked`, 5% rake capped at 3 chips, pot 40, river and turn): (a) best-response and current values within 3e-6 chips, exploitability (the raked branch) within 1e-5 pot, per-hand EVs within 1.5e-5 chips; (b) current strategies and exploitability identical after 10 and 30 iterations (1.519920 / 3.919723 % pot on both engines) |
| G4 flop | pass (`plo_engine_pv1_k2_vs_ref_flop`, flop root, pot 60, stack 120, pot sizes): (a) best-response values within 3.2e-6 chips, per-hand EVs within 7.6e-6 chips; (b) exploitability after 10 iterations 6.2563 vs 6.2549 % pot (bound 1e-3 relative). The current strategies are not compared: the narrow ranges leave exactly tied actions on many river boards (regrets 7e-12 against 0 after one iteration, differently rounded sums in the two engines), so regret matching flips from iteration 1, the same effect as G4 (b)'s note |
| G5 | pass: 1, 3 and 8 threads give bitwise equal regrets, cumulative strategies and best-response values (PLO4 turn root, 300 / 250 hands); on a PLO4 flop root (85 nodes, chance nodes at two depths) 1 and 6 threads, and one solver switched 1 → 5 → 2 threads between iterations, likewise |
| G6 | pass: PLO4 river (random and trained profile, BR and current values), PLO4 turn root, PLO5 and PLO6 rivers: relative differences 1e-9 to 4e-8; PLO4 flop root (6 × 5 hands, the brute force deals every turn and river card) within 1.9e-7 relative (bound 1e-6); a weighted PLO4 river from `hand_set_from_dense` (about 400 hands each, weights 1 or in (0.05, 1.05)) within 1e-5. `estimate_strategy_bytes` equals `strategy_bytes()` on river, turn and flop roots |
| G7 | pass: PLO4 river 3,000 × 3,000, pot-limit 50% / pot, raise pot: 0.0886 / 0.0273 / 0.0159 % pot after 100 / 200 / 300 iterations (box; the Mac's hand sample differs, 0.171 / 0.055 / 0.032) |
| G8 | pass (\|cur0 + cur1\| ≤ 1e-6 pot; game values sum to the pot within 1e-4 pot) |
| G9 | pass: exploitability equal to 8 digits after 50 iterations (turn root, 200 hands each) |
| G10 | pass: §7.3 |

Also: `plo_engine_pv1_plhe_equals_nl` (the K = 2 engine on a pot-limit and a no-limit tree with the same
explicit sizes: bitwise equal solutions on a river and a turn; PL3 had shown it with `hu_postflop`). This
checks the trees, not the engine: both sides run the same engine, so an engine error would cancel. The K = 2
engine's PV1 evidence is G4.

**G4 (b) amended.** Against RefSolver's default mode (f32 prefix-scan terminals) the training runs part
after the first iteration on the turn spot (current strategies up to 0.67 apart at iteration 2), and
RefSolver's own f64 mode parts from its default mode in exactly the same way: regrets near zero change sign
under rounding and regret matching flips. Against the f64 mode the K-generic engine tracks to 6e-5 for 10
iterations. So the gate compares with the f64 mode, which is the like-for-like reference (both sum terminals
in f64).

### 7.2 Full suite

Box, `ctest -j4` in `build/` (linux-clang Release, CPU build): **123/123 passed, 0 failed** (20 skipped with
exit code 77: the MCCFR validation tests whose equity tables are generated on request and the schema validator
without Python jsonschema, as on main), 978 s at load average 40-53; `gpusolver_tests` 750 s, `plo_solve_smoke`
0.07 s. Mac (Apple clang, Metal build): `gpusolver_tests plo_engine` 14/14; no GUI, Metal or API source
changed, so the Mac's full suite was not run.

After the review fixes (§7.4), box again: **123/123 passed, 0 failed**, the same 20 skipped with exit code 77,
439 s at load average 15-25; `gpusolver_tests` 327 s (plo_engine 18/18 in 11.6 s), `plo_solve_smoke` 0.04 s.
Mac: `gpusolver_tests plo_engine` 18/18 and `plo_solve --smoke`.

### 7.3 NLHE bench gate

No hold'em source changed: the diff adds files and three source lines to `gpusolver_core`'s list, one bench
target and doc rows. The object files of `solver_cpu`, `solver_ref`, `terminal_eval`, `tree_layout`,
`action_tree` and `solver_common` built on the branch are **byte-identical** (md5) to those built from main
4f6b00e4 on the box. `solve --ref tests/data/pfs_ref/S3.pfsref --backend cpu --bits`, one run each under
the measure lock: **BITS lines equal** (`gv=0x1.560202b81p+4,0x1.0cfefea8d8p+5 arena=ea3caada38a71f66
current+ev=6ae8e8637eee95fd`), 170 iterations, 0.29789% pot, EVs 21.375491 / 33.624509 on both. Timing:
main 344.9 ms/it, branch 307.8 ms/it, 16 threads, at load average 28 and 43 (other packages were building;
the box was never quiet in this session). The 11% difference is load noise in the branch's favour. With
identical object code a regression is implausible, but the ±5% timing gate itself is **not confirmed**: it
needs the quiet-box rerun of §8.2 (one command each, under the measure lock).

### 7.4 Review fixes

An independent review found no correctness bug; its findings, each checked before fixing:

1. **Flop roots and rake had no engine-level test** (confirmed: every `OmahaSolver` test used a river or turn
   root and an unraked tree). Added `plo_engine_pv1_k2_vs_ref_raked`, `plo_engine_pv1_k2_vs_ref_flop`,
   `plo_engine_flop_root_brute_force_and_threads` and `plo_engine_dense_weights_brute_force` (results in
   §7.1 under G4, G5, G6), and an exploitability comparison in G4 (a) for the raked branch. Mutation checks
   on the Mac: setting the raked showdown's tie term to 0 fails the raked test; mapping river instances to
   the wrong unique board fails the K = 2 flop and PLO4 flop brute-force tests. `plo_solve --smoke` also
   runs a K = 2 solve now.
2. **`omaha_terminal.cpp` allowed FP contraction** (confirmed: the raked showdown's `payoff * v + rake_pay *
   whole` may fuse on arm64 / FMA targets). Added `#pragma clang fp contract(off)`, as in solver_omaha.cpp
   and the hold'em engines. The unraked outputs were already exact multiplications by ±1 sums, and every
   gate result above is unchanged.
3. **`plo_solve --k 2` / `--k 3` aborted** (confirmed: `variant_of` mapped both to PLO6). k = 2 now solves
   with the hold'em rule (`Variant::kNlhe`); k = 3 is accepted for `--kernels` only and otherwise rejected
   with a message and exit code 2.
4. **Doc mismatches** (confirmed, fixed): §2.5 now names `estimate_strategy_bytes(tree, num_hands)` and says
   what it counts; §3.4 says N is computed by the constructor's own inclusion-exclusion loop; §2.3 prices a
   flop root's rank groups at the 1,176 distinct rivers it stores (0.5 GB at full range, not 0.9 GB).
5. **PLHE = NL checks the trees, not the engine** (correct): the test comment and §7.1 now say so; the K = 2
   engine's PV1 evidence is G4.

## 8. Measurements

### 8.1 Box, one run per configuration, under the measure lock, **load average 28-56**

Ryzen 7 9700X, linux-clang Release. Other packages' builds ran throughout, so absolute numbers are high by an
unknown factor (pl1.md measured 3× at load 77); ratios within one row set are the useful part.

Kernels (`plo_solve --kernels`, one river board Th8h4s3c2h, both lists the same size, best of 5 calls):

| Lists | bins | groups | fold | showdown (first version) | showdown (pass 1 in index order) |
|---|---:|---:|---:|---:|---:|
| PLO4 full river, 178,365 | 17,344 | 111 | 2.17-2.44 ms, **12.2-13.7 ns/hand** | 30.5 ms, 170.8 ns/hand | 16.2 ms, **90.9 ns/hand** |
| PLO4, 20,000 random | 17,343 | 110 | 0.15-0.24 ms, 7.5-12.0 ns/hand | 1.02 ms, 50.9 ns/hand | 0.74 ms, 37.0 ns/hand |
| PLO5, 300,000 random | 195,709 | 103 | 9.2 ms, 30.6 ns/hand | 147 ms, 491 ns/hand | |
| PLO6, 200,000 random | 1,413,614 | 94 | 54.9 ms, 274 ns/hand | 208 ms, 1,040 ns/hand | |

Solves (`plo_solve`, pot-limit, pot 100, stack 1000 unless noted, sizes "50%,pot" / raise "pot"):

| Spot | Hands | Threads | Strategy / total memory | ms per iteration | Exploitability |
|---|---|---:|---|---:|---|
| PLO4 river Th8h4s3c2h, full range (45 nodes) | 178,365 each | 1 | 62.8 / 123.5 MB | 638 (first kernels), **461** | 0.409 / 0.104 / 0.048 / **0.030 % pot** after 50 / 100 / 150 / 200 |
| PLO4 turn Jc8d5d2s, pot / pot (92 nodes) | 20,000 each, random | 16 | 495 / 576 MB | 1,183 (first kernels) | 0.392 / 0.091 % pot after 50 / 100 |

Reading: the fold kernel at 12-14 ns per hand is near plo_scope.md §3.3's one-terminal-per-pass figure (8.4
ns, quiet Mac). The showdown kernel is 4-9× its plan figure (20.8 ns): its sweep reads the per-hand id lists
in group order, a random walk over 10 MB per side at full range, and the box's L3 was shared with up to 50
runnable threads. Making the first pass sequential halved it; making the sweep sequential (gathering the id
lists into group order once, or the multi-terminal lanes) is PL4k's work, and PL4k's gate should be set
from a quiet-box run. The full-range river solve at 0.46 s per iteration (one thread) reaches 0.03% pot in
200 iterations, 92 s: plo_scope.md §4.2.3 planned 1-3 s for 200 iterations with optimized kernels and all
threads; river roots run on one thread in this slice (§3.3).

### 8.2 Commands (for a quiet-box rerun; take ~/gpusolver/.measure.lock)

```sh
cd ~/gpusolver/wf/pl4
flock ~/gpusolver/.measure.lock base/build/bench/solve --ref base/tests/data/pfs_ref/S3.pfsref --backend cpu --bits
flock ~/gpusolver/.measure.lock build/bench/solve --ref tests/data/pfs_ref/S3.pfsref --backend cpu --bits
flock ~/gpusolver/.measure.lock build/bench/plo_solve --kernels --reps 5
flock ~/gpusolver/.measure.lock build/bench/plo_solve --kernels --reps 3 --k 5 --hands 300000
flock ~/gpusolver/.measure.lock build/bench/plo_solve --iters 200 --check-every 50
flock ~/gpusolver/.measure.lock build/bench/plo_solve --board Jc8d5d2s --hands 20000 --bet pot --raise pot --iters 100 --check-every 50 --threads 16
```

Longer runs not done here (each over the 15-minute budget or needing a quiet box): a full-range PLO4 turn root
(PL1: about 6.6 GB of strategies, plo_scope.md §4.2.3) and PLO5 / PLO6 full river solves; they belong to PL4v
(PV3, PV4) after PL4k's kernels.

### 8.3 Quiet-box hold'em speed gate (G10 timing, 2026-12-11)

`bench/solve --ref tests/data/pfs_ref/S3.pfsref --backend cpu --bits` (linux-clang), box idle (load 0.48), measure
lock, one run each: main before PL4 (e7bcc10b) 152.44 ms/iteration, after (297fb822) 152.46 (+0.01%; steady
151.79 both); both reach 0.2979% pot at 170 iterations and the BITS lines are equal (as §7.3). **G10 passes.**

## 9. Remainder of PL4 (not in this slice)

1. **`hu_postflop_omaha` engine id** (plo.md §2.3, plo_scope.md §7.3): (a) the spot layer: `check_spot`
   routes on `game.variant` before anything variant-specific (the HU engine's "nlhe only" message moves to
   each engine's check), a `plo4` spot defaults to `limit: "pl"`, seat ranges parse with `PloRangeExpr`
   (PL2) into dense weights and `hand_set_from_dense`; (b) `Capabilities.variants` / `limits` (C1, additive,
   defaults `["nlhe"]` / `["nl"]`) and the registry row; (c) `estimate()` from
   `OmahaSolver::estimate_strategy_bytes` plus workspace and rank-group bytes; (d) a `SolveBackend`: build,
   iterate, measure (exploitability_pct / chips, EVs, best-response values), threads; navigate / line /
   chance on the tree and boards; `node()` and per-hand queries wait for PL6's `query_hands`, save / open for
   PL5. The shared interface between `gs::Solver` and `OmahaSolver` (hands as `HandSet`, no `TreeLayout`)
   is decided there. Touches spot.cpp, registry.cpp and api types, so it is best done when the parallel spot
   packages (PL3r, chip-unit) have merged.
2. **Hand-tiled, level-synchronous river workspace** (CpuSolver-style river batches with node operations
   tiled over hands) and parallel terminals on river roots: after PL4k profiles the kernels; the slice is
   depth-first with per-depth rows and parallel only over chance children.
3. **Suit isomorphism at chance nodes** for K-card hands (u32 hand permutations; up to 1.9× on two-tone
   turns and flops, plo_scope.md §3.4).
4. **Node locking (E10) and public chance sampling (MC15a)** in the K-card engine.
5. **f16 / bf16 strategy storage** (plo_scope.md §4.2.4, opt-in) and a memory check before building.
6. Kernel speed (PL4k, already its own package): multi-terminal lanes, sequential sweep, u16 subset ids for
   PLO4; and the quiet-box measurements of §8.2.

## 10. Decisions taken by default

1. **A separate class, not `gs::Solver`**: `OmahaSolver` has its own interface (§2.5) because `gs::Solver`
   exposes `std::vector<Hole>` and the hold'em `TreeLayout`; generalizing that interface touches every hold'em
   backend and the API. The API engine (§9) decides the shared interface.
2. **u32 subset ids for every K** (PLO4 could use u16: 28 B instead of 56 B per hand).
3. **Rank groups over the union of both players' ranks** per board (one numbering per board, so the
   showdown sweep compares groups directly).
4. **No suit isomorphism, node locking or public chance sampling** in the K-card engine yet.

## 11. Second slice (PL4b): the `hu_postflop_omaha` API engine, memory check, parallel river roots

Package PL4b, branch `pl/pl4b` from main eda7c06b, 2026-12-11. The remainder of §9 in its priority order: (1) the
API engine, (2) a memory check before building, (3) parallel terminals on river roots and the hand-tiled river
workspace, (4) suit isomorphism if time allows. Node locking and public chance sampling stay out (§9 item 4), and
so do PL4k (kernels), PL4v (fixtures, LP tool, full-range runs), PL5 (saves), PL6 (`query_hands`, per-hand
NodeView) and PL7 (GUI).

### 11.1 Scope

| Item | This slice | Where |
|---|---|---|
| Spot layer: `check_spot` routes on `game.variant` (plo.md §2.3); `plo4` / `plo5` / `plo6` spots default to `limit: "pl"`, seat ranges are PloRangeExpr text (PL2), normalized and keyed | yes | `src/spot/spot.cpp`, `spot_key.cpp` |
| The "HU engine supports nlhe only" error moves to each engine's check | yes: `hu_postflop` refuses PLO at `/game/variant` (build and estimate), `hu_postflop_omaha` refuses hold'em | `src/session/hu_spot.cpp`, `src/spot/engine.cpp`, `src/spot/omaha_engine.cpp` |
| `Capabilities.variants` / `limits` (C1, additive, defaults `["nlhe"]` / `["nl"]`), registry row | yes | `types.hpp`, `registry.cpp` |
| `estimate()` with memory (strategies, workspaces, subset ids, rank groups, scratch) | yes | `OmahaSolver::estimate_memory`, `src/spot/omaha_engine.cpp` |
| `SolveBackend` for the engine (build, iterate, measure, values, threads; navigate / line / chance / node on the tree and boards; save kUnsupported) | yes | `src/session/omaha_backend.{hpp,cpp}` |
| CLI: `isolver check` / `solve` pick the engine from the variant; `solve --no-save` | yes | `tools/isolver` |
| Memory check before building | yes | `OmahaBackend::build` |
| Parallel terminals on river roots, hand-tiled river workspace | yes: level-synchronous river pass (§11.4) | `solver_omaha.cpp` |
| Suit isomorphism for K-card hands | no unless time allows (§11.9) | |

### 11.2 Decision: an adapter, not a common Solver interface (pl4.md §10 decision 1)

`OmahaSolver` stays a separate class and is served through its own `session::SolveBackend` (`OmahaBackend`); no
common C++ interface is extracted from `gs::Solver`. Reasons: (a) `SolveBackend` (C8) is already the
engine-neutral seam: JobCore, the facade, Progress, metrics, queries and the CLI see only it, exactly as the MCCFR
engines plug in; (b) `gs::Solver` exposes `std::vector<Hole>`, the hold'em `TreeLayout` (arena offsets,
isomorphic boards, river batches), node locks and the 1,326-combo value evaluator, none of which a K-card engine
has, so a common base would either be a thin subset (iterate / exploitability, which `SolveBackend` already
abstracts) or force hold'em changes; (c) every hold'em backend stays bit for bit unchanged without having to argue
it (no hold'em solver source is touched). Cost: the per-hand queries (`query_hands`, PL6), saves (PL5) and value
passes are written once more for the K-card engine; they would have to be K-generic anyway.

### 11.3 Contracts

**Spot (gs.spot/2, plo.md §2.1).** `game.variant` ∈ {`nlhe`, `plo4`, `plo5`, `plo6`} (anything else: error at
`/game/variant`, "must be ..."). `game.limit` absent = the variant's default (`plo*` → `pl`). For a PLO variant
`seats[].range` is parsed with `PloRangeExpr::parse(text, K)`; a `PloRangeError` is an error at
`/seats/<i>/range` (message with the byte offset). `check()` does **not** evaluate PLO ranges (PLO6 evaluation
takes seconds, pl2.md §6): "the range matches no hands" and "no hand of the range is left on this board" are
reported by the engine's build and estimate at the same pointer. Normalization: `variant` as given, `limit`
written for every spot except hold'em no-limit (as PL0 decided: hold'em spots normalize and key exactly as
before), `seats[].range` = `PloRangeExpr::normalized()`. The tree, sizes, pot, stacks, rake and the pot-limit
diagnostics are the hold'em spot's (PL3), unchanged. `spot::HuSpot` gains `variant` and `plo_ranges` (normalized
text per engine player); its `ranges` / `hands` stay empty for PLO.

**Spot key.** A PLO spot's key is version 3 of the normalized text hashed as is (the preflop / three-way rule):
no board canonicalization, because permuting a PLO range text by a suit permutation is PL5's work (plo.md §2.1:
"the postflop-rooted canonicalization ... applies to PLO ranges with the K-card hand as the unit (PL5)"). Two
suit-isomorphic PLO spots therefore get different keys until PL5; hold'em keys are unchanged.

**Engine `hu_postflop_omaha`.** `EngineInfo`: name "Heads-up postflop PLO (exact CFR)", `caps.variants =
["plo4", "plo5", "plo6"]`, `caps.limits = ["nl", "pl"]` (no-limit Omaha is expressible and solves the same way),
`exact_values`, `exploitability`, `resumable = false`, `isomorphism = false`, `node_locking = false`,
`tree_editing = false`, `save_modes = 0`; metrics `exploitability_pct` (primary), `exploitability_chips`,
`ev_seat0/1`, `mes_seat0/1` with the hold'em engine's meanings (nodeview.md §5). Options (`engine_json`):
`{"memory_check": true}`; `"memory_check": false` skips the check of §11.5; unknown members are errors (the
estimate's error is at `/engine/options`; a gs.spotdoc/2 without `engine_id` has its `engine.options` checked with
the parser of the engine its spot's variant solves on).
`hu_postflop`'s `caps.variants` / `limits` are `["nlhe"]` / `["nl", "pl"]` (PL3 made it solve pot-limit hold'em).

**Solutions.** `Solution::capabilities()` of a PLO solve carries `variants = [<the spot's variant>]` and
`limits = [<its limit>]` (a hold'em solution, live or opened, names its own limit too); the facade's "runouts on
every heads-up backend" rule (E9) applies to hold'em only, and `Solution::runouts()` on a PLO solution answers
kUnsupported. NodeView of a PLO solve (until PL6): the
header, flags, line and `resolved_path` from the tree (the navigator in tree-only mode: boards are instantiated
like the hold'em engines without isomorphism, so paths and chance views are the same), plus range-level
`seat_combos` and, with `kStrategy`, `action_freq` / `action_combos` of the actor (reach-weighted over the
actor's hands that do not touch the node's board); no per-hand arrays (they are 1,326-sized in C1; PL6's
`query_hands` serves hands). `seat_ev` is filled at the root after a value pass. Save: `kUnsupported` ("saving
PLO solutions is PL5"). `Job::check_locks` / `apply_locks`: kUnsupported (the default).

**Hold'em-only entry points.** The paths that compile a spot for the hold'em engine refuse a PLO spot at
`/game/variant`: `spot_outline` (and the template tree behind a live solution's preview), `spot::compile`
(blueprint projections, gs.sol loads), and `export_pio_config` (the tree configuration text has no PLO form,
whatever the limit). `describe_tree` builds the tree from `check()` alone and serves PLO spots (outline, node
counts, key). In the app, `estimate_engine_id` maps only the hold'em test ids (`hu_postflop_stub*`,
`hu_postflop_fixtures`) to `hu_postflop`; `hu_postflop_omaha` is its own.

### 11.4 Parallel river roots: the level-synchronous river pass

A river root has no chance node, so §3.3's parallelism over chance children gives it one thread. With more than
one thread a river root now runs each traversal in three phases over the whole tree (the tree is small: 20-60
nodes), all per-node arithmetic exactly the depth-first walk's:

1. **Reach (top-down, tiled over opponent hands).** For every opponent decision node in pre-order, its strategy
   (`normalize` of the regret or cumulative row) and each child's opponent reach = strategy × parent reach; a
   traverser node's children share its reach row. The operations are per hand, so one `parallel_for` over tiles
   of 2,048 opponent hands runs every node for its tile.
2. **Terminals (parallel).** Every fold and showdown node evaluates `k_fold` / `k_showdown` on its reach row
   into its own output row, one terminal per task (showdowns first, the larger tasks), each on its participant's
   `TerminalScratch`.
3. **Values and updates (bottom-up, tiled over traverser hands).** Decision nodes in reverse pre-order: a
   traverser node combines its children's rows (best response: the max; otherwise the strategy-weighted sum in
   action order) and, when training, updates its cumulative strategy and regrets; an opponent node copies child
   0's row and adds the others in action order. One `parallel_for` over tiles of 2,048 traverser hands.

Each terminal kernel sees the same reach row as in the depth-first walk and every per-hand sum has the same order,
so the regrets, strategies and values are **bitwise identical to the one-thread walk** for every thread count (gate
P1). One thread keeps the depth-first walk (no extra rows). Workspace: one reach row per node that has its own
reach (the root and the children of opponent decisions) plus one output row per non-root node, padded to 16
floats; workers other than participant 0 hold only their terminal scratch. This is the "hand-tiled
level-synchronous river workspace" of §9 item 2 for river roots; turn and flop roots keep the depth-first walk
parallel over chance children (their river subtrees run inside one task each).

### 11.5 Memory model and the check before building

`OmahaSolver::estimate_memory(tree, num_hands, K, threads, num_bins = 0)` (static) returns the bytes of every part the
constructor allocates, computed with the constructor's own sizing code: strategies (`estimate_strategy_bytes`),
per-worker depth rows and f64 accumulators, chance slots, the river pass rows (§11.4), terminal scratch (two f64
bin arrays plus per-hand arrays), subset ids (M × 4 B per hand, same-hand maps, bin masks with the bin count
bounded by min(Σ_{1≤s<K} C(52 − board, s), M × (n0 + n1)) + 1 unless the caller passes the exact count), and rank
groups (one byte per hand per unique river board, 1 / 48 / 1,176 unique boards for river / turn / flop roots, only
with showdowns). With the exact bin count (`SubsetIndex::count_bins`, used by the solver tests) the estimate equals
the build byte for byte; the API's estimate uses the bound (no subset pass before building), which is exact when
every subset occurs (full ranges) and an upper bound otherwise (0.1-0.6% above on the narrowed B3 cases).
Inputs (the hand sets: 72 B per hand per seat) are added on top.

`OmahaBackend::build` evaluates the ranges, builds the hand sets and the tree, then compares the estimate with
`platform::available_memory_bytes()` **before** constructing the solver: above it the build fails with
`kOutOfMemory` ("this spot needs X GB, Y GB is available"), unless `memory_check` is false. `estimate()` reports
the same bytes; `fits_ram` uses the hold'em rule (≤ 70% of the available memory) and warns above it.
Conservative default: refuse rather than swap (a PLO turn root at full range is 6.6 GB of strategies alone).

A thread-count raise after the build (`Job::set_performance`) adds workspaces, terminal scratch and, on river
roots, the river-pass rows. With `memory_check` the backend applies the largest count between the current one and
the requested one whose extra bytes (`OmahaSolver::memory_at_threads`, exact: the solver's own bin count) fit in
the memory available now, and logs a warning when it applies fewer; lowering the count is never checked.

### 11.6 Gates

| Id | Check | Threshold |
|---|---|---|
| B1 | Spot layer: plo4 / plo5 / plo6 spots check, normalize (variant, `limit: "pl"` written, normalized range text) and key (stable; re-checking the normalized text gives the same JSON and key); range syntax errors at `/seats/<i>/range`; unknown variant at `/game/variant`; every existing hold'em spot test, golden and key unchanged | equal / all pass |
| B2 | Engine routing: `hu_postflop` refuses a PLO spot (build, estimate) at `/game/variant`; `hu_postflop_omaha` refuses a hold'em spot there; a range with no live hand on the board fails at `/seats/<i>/range` | codes and pointers as stated |
| B3 | Estimate vs build: `estimate()` bytes (minus inputs) vs the built solver's `memory_bytes()` on river, turn and flop roots, 1 and several threads; at the solver level with the exact bin count | API: ≥ actual, equal on full-range rivers; solver: equal for every part |
| B4 | Memory check: a build whose estimate exceeds the available memory (test hook `_test_available_bytes`) fails with kOutOfMemory before allocating; `memory_check: false` builds | as stated |
| B5 | API end to end: `job_create("hu_postflop_omaha")`, build, go to a target on a PLO4 river and a PLO4 turn spot; the reported exploitability equals an `OmahaSolver` run directly on the same inputs and iteration count; navigate / line / chance / node (seat_combos, action_freq summing to 1) / outline; save kUnsupported | bitwise equal metric; freq sum within 1e-6 |
| B6 | CLI: `isolver check` on a plo4 spot prints the engine and memory; `isolver solve --no-save` solves it to the target, exit 0; `solve -o` refuses with a message; `check` exits 1 when the estimate refuses the spot (a dead range) | as stated |
| P1 | River pass determinism: regrets, cumulative strategies, best-response and current values after 10-20 iterations, 1 thread (depth-first) vs 2, 3, 8 and 16 threads (river pass): PLO4 raked and unraked, PLO5, K = 2 | equal bits |
| P2 | River speed: full-range PLO4 river Th8h4s3c2h (178,365 hands each), ms per iteration at 16 threads vs 1 thread, one run each under the measure lock, load recorded | ≥ 4× faster (loaded box: reported, not failed) |
| N1 | NLHE: hold'em solver objects (`solver_cpu`, `solver_ref`, `terminal_eval`, `tree_layout`, `action_tree`, `solver_common`) byte-identical to main's; `solve --ref S3 --backend cpu --bits` BITS lines equal and ms/it within ±5% (quiet-box rerun before merge) | equal; ±5% |

### 11.7 Test plan

`tests/api/test_api_pl4b.cpp` (globbed into `gpusolver_tests`, prefix `api_pl4b_`): B1-B5. `tests/test_plo_engine.cpp`: P1 and the
B3 estimate-vs-build checks at the solver level (`plo_engine_river_pass_*`, `plo_engine_estimate_memory`).
B6: by hand (§11.10), then automated in the `isolver_plo` ctest (§11.11). `bench/plo_solve --threads`: P2.
`api_pl4b_review_fixes`: the review fixes of §11.11.
Full `ctest` on the box (linux-clang); the Mac builds and runs `gpusolver_tests plo_engine` and the API tests
(no GUI or Metal source changes).

### 11.8 Risks

1. **Shared spot code**: `spot.cpp` is shared by every engine; the PLO branch is confined to the variant, the
   range block, normalization and the key, and every existing spot test must pass unchanged (B1).
2. **River pass memory**: about (nodes + opponent-decision children) rows, e.g. 45-node tree at full PLO4 river
   ≈ 60-70 MB beside 63 MB of strategies; only allocated with more than one thread, and counted by the estimate.
3. **Range evaluation at build**: PLO6 full ranges evaluate in seconds (dense 81 MB array, freed after the hand
   sets are built); PLO5 / PLO6 full-range solves exceed the box's memory and the check refuses them.
4. **NodeView without per-hand data** until PL6: a GUI would show only the tree and range-level frequencies.

### 11.9 Not in this slice (remaining after PL4b)

1. **Suit isomorphism for K-card hands** (§9 item 3): not started. Every chance card is its own child (1 / 48 /
   2,352 board instances for river / turn / flop roots); the estimate and the memory check count them so.
2. **Node locking and public chance sampling** (§9 item 4): unchanged, out.
3. **Per-hand node data** (`query_hands`, NodeView per-hand arrays, hand-level EV): PL6. NodeView carries the
   range-level fields of §11.3 only; `seat_ev` at the root after a value pass.
4. **Saves and resume** (gs.sol/2 PLO): PL5. `save` is kUnsupported, `caps.save_modes = 0`, `isolver solve`
   needs `--no-save`. **Saves done by PL5** (pl5.md: Standard / No rivers, browse-only opens); resume (Full
   saves) stays out.
5. **PLO spot-key canonicalization** (suit permutations of K-card range text): PL5 (§11.3).
6. **`spot_outline` before building** refuses a PLO spot at `/game/variant` (it compiles the hold'em spot);
   `describe_tree` already serves PLO spots (its outline, counts and key come from `check()`), and a PLO solve's
   `Solution::outline` works. PL7's tree preview for PLO should use `describe_tree`.
7. **Turn and flop roots** keep the depth-first walk, parallel over chance children only; a level-synchronous
   pass inside each river subtree (the same three phases) is PL4k's, with the kernels.
8. **Memory**: the river pass rows grow memory with the thread count (full PLO4 river 123.5 MB at 1 thread,
   211 MB at 8, 253 MB at 16); they are counted by the estimate. Sharing them across iterations' traversers or
   tiling them over hands is a PL4k option if PLO5 / PLO6 rivers need it.

### 11.10 Results (2026-12-11)

Commits on `pl/pl4b`: 7017d71d (design), 87f96456 (river pass, estimate_memory), 462e844b (API engine, CLI),
c8b24528 (registry tests), the schema / doc commits after them.

| Gate | Result |
|---|---|
| B1 | `api_pl4b_spot_layer`: plo4 / plo5 / plo6 check; normal form is a fixed point; spacing and macro case normalize alike; explicit `nl` kept and keyed apart; errors at `/seats/<i>/range` and `/game/variant`; hold'em normal form unchanged (no `limit` for nl). Every existing spot test and key golden passes. **Pass** |
| B2 | `api_pl4b_engine_routing`: estimate and build of each engine refuse the other's variant at `/game/variant`; a range whose every hand touches the board fails at `/seats/0/range`; unknown option refused; registry row as §11.3. **Pass** |
| B3 | `api_pl4b_estimate_vs_build` (API, bins bound): full PLO4 river at 1 / 3 threads 54,283,481 / 76,242,505 B, equal to the build; turn (4 threads) 94,921,948 vs 94,419,964 (+0.53%); flop (3 threads) 68,090,160 vs 67,987,344 (+0.15%). `plo_engine_estimate_memory` (solver, exact bins): equal for every part. **Pass** |
| B4 | `api_pl4b_memory_check`: 1 MB available → kOutOfMemory before allocating (`memory_bytes` 0); `memory_check: false` builds; estimate `fits_ram` false with a warning. **Pass** |
| B5 | `api_pl4b_solve_end_to_end`: river and turn spots, 40 iterations at 3 threads; reported exploitability bitwise the direct one-thread `OmahaSolver` (river 0.333119%, turn 0.170000% pot); root `action_freq` equal to the reach-weighted average strategy within 1e-9 and sums to 1; line, child node, chance view, a dealt river node, outline; root `seat_ev` sums to the pot; save kUnsupported. **Pass** |
| B6 | By hand (Mac): `isolver check` on a plo4 river spot prints "memory: 23.5 MiB (fits, ...; engine hu_postflop_omaha)"; `solve -o x.isol` exits 1 with "hu_postflop_omaha cannot save solutions yet: solve with --no-save" before building; `solve --no-save --target 0.3 --threads 4` reaches 0.0849% pot in 110 iterations, 0.3 s, exit 0. **Pass** |
| P1 | `plo_engine_river_pass_bitwise`: PLO4 raked / unraked, PLO5, K = 2 at 2, 3, 8, 16 threads (and switching thread counts between iterations) bitwise the one-thread walk. Also the P2 runs: 5.55097% pot at 1 / 8 / 16 threads. **Pass** |
| P2 | Box, measure lock, one run each, load average 29 (other packages building): full PLO4 river (178,365 hands each, 45 nodes), 20 iterations: 1 thread 342.9 ms/it, 8 threads 72.8, 16 threads 57.9 → **5.9×**. **Pass** |
| N1 | No hold'em solver source changed; `solver_cpu`, `solver_ref`, `terminal_eval`, `tree_layout`, `action_tree`, `solver_common` objects md5-identical to main's (box, linux-clang). S3 `--bits` under the lock, one run each: BITS lines equal (`arena=ea3caada38a71f66 current+ev=6ae8e8637eee95fd`), 0.2979% pot at 170 iterations both; main 249.67 ms/it at load 10-24, branch 226.02 at load 24-32 (−9.5%: load noise, the objects are identical). Bits **pass**; the ±5% timing needs the quiet-box rerun before merge (commands below). |

Suites: box full `ctest` (linux-clang) 127/127 passed (20 skipped by their data or option gates; `gpusolver_schema_validate` skips without `jsonschema`, so the schema edit is checked only as JSON), at
load average 8-11; Mac `gpusolver_tests api_ spot_ plo_` 290/290 and `gpusolver_app_tests` 310/310.

Quiet-box rerun (take ~/gpusolver/.measure.lock):

```sh
cd ~/gpusolver/wf/pl4b
flock ~/gpusolver/.measure.lock base/build/bench/solve --ref base/tests/data/pfs_ref/S3.pfsref --backend cpu --bits
flock ~/gpusolver/.measure.lock build/bench/solve --ref tests/data/pfs_ref/S3.pfsref --backend cpu --bits
flock ~/gpusolver/.measure.lock build/bench/plo_solve --iters 20 --check-every 20 --threads 1
flock ~/gpusolver/.measure.lock build/bench/plo_solve --iters 20 --check-every 20 --threads 16
```

Quiet-box rerun, done 2026-12-11 03:55 (box, linux-clang, measure lock, one run each; load average 0.3 at the
start, 6-9 later as another package began building): S3 CPU main 152.06 ms/it, `pl/pl4b` 151.97 ms/it (**−0.06%,
N1 passes**), BITS lines equal, 0.2979% pot at 170 iterations both. Full PLO4 river, 20 iterations: 1 thread
159.9 ms/it, 16 threads 32.6 ms/it (**4.9×**), 5.55097% pot at both.

### 11.11 Review fixes (2026-12-11)

An independent review of 9cb79ea9 found no blocker and twelve minor issues or nits. Each was checked against the
code before fixing; all twelve held. Fixes (commit "pl4b: review fixes", then a clang-format pass over the
branch's lines):

| # | Finding | Fix |
|---|---|---|
| 1 | `api_pl4b_solve_end_to_end` takes about 88 s under ASan+UBSan, inside the per-PR fast subset | listed in `tools/sanitizers/fast_skip.txt` (runs nightly) |
| 2 | `export_pio_config` exported a no-limit PLO spot as hold'em text with PLO ranges | refused at `/game/variant` for every non-hold'em variant |
| 3 | `isolver check` printed "valid" and exited 0 for a PLO spot whose range has no live hand (only the estimate sees it) | every `hu_postflop_omaha` estimate refusal, and an engine refusing the variant, is an error (exit 1); PLO option errors are at `/engine/options` |
| 4 | `Solution::runouts()` on a PLO solution answered OK with all-zero weights | `runout_report` answers kUnsupported when the backend's variants do not list `nlhe` |
| 5 | The app's `estimate_engine_id` mapped `hu_postflop_omaha` to `hu_postflop` (prefix test) | only the test ids (`hu_postflop_stub*`, `hu_postflop_fixtures`) map |
| 6 | The river pass was not in the TSan label | `plo_engine_river_pass_bitwise` added to `tsan_gpusolver_tests` |
| 7 | Include conflict with main in `facade.cpp` | the facade uses `detail::holdem_variant` (v02_queries.cpp); `facade.cpp` no longer touches its includes |
| 8 | §11.9 item 6 said the tree previews refuse PLO; in fact `spot_outline` refused with an empty location and `describe_tree` works | `spot_tree` refuses at `/game/variant`; §11.3 and §11.9 name `describe_tree` as the PLO preview |
| 9 | A pot-limit hold'em solution reported `limits ["nl"]` | `HuBackend` and opened hold'em solutions report their own limit |
| 10 | A PLO spot document's `engine.options` without `engine_id` were checked with the hold'em parser | the parser of the engine the spot's variant solves on |
| 11 | CLI: hold'em flags silently ignored for PLO, `--save` accepted with `--no-save`, top-level help "NLHE solver", lines over the column limit | a note for `--backend` / `--no-isomorphism`; `--save` with `--no-save` is a usage error; help names PLO and `--no-save`; clang-format on the branch's lines |
| 12 | A thread raise after the build allocated without the memory check | §11.5: the largest count that fits, with a log warning |

Also: `spot::compile` (the hold'em engines' input: blueprint projections, gs.sol loads) refuses a PLO spot at
`/game/variant`. Tests: `api_pl4b_review_fixes` (items 2, 4, 8, 9, 10, 12 and the option pointer), `isolver_plo`
gains the PLO CLI path (check, a dead range exit 1, `--engine hu_postflop` exit 1, `solve --no-save`, `-o`
refused, `--save` with `--no-save`, the flag note, pio export refused) so B6 is automated, and
`app_tree_estimate_view` checks `estimate_engine_id`. Item 12 on the river spot: build 6.30 MB at one
thread, available (test value) 8.22 MB, 16 threads would need 10.09 MB more; 12 threads are applied and a warning
is logged; without `memory_check` all 16.

Suites after the fixes: box full `ctest` (linux-clang) 127/127 passed (20 skipped by their data or option gates,
as before); Mac `gpusolver_tests spot_ api_ plo_` 291/291, `gpusolver_app_tests` 310/310, `isolver_*` CLI tests,
and every target (GUI, Metal) builds without new warnings. Box ASan+UBSan (linux-clang-asan): the `api_pl4b_*`
cases except the end-to-end one, `plo_engine_river_pass_bitwise`, `plo_engine_estimate_memory`, `spot_`, `pio`,
`api_e9`, `api_v02`, `api_facade` (80 cases; `api_pl4b_review_fixes` and its six neighbours 4.4 s together) and
the `isolver_plo` / `pio` / `check_*` / `usage` CLI tests pass with no reports. Not rerun: TSan (the river pass is
unchanged since the review's clean TSan run; the thread-raise check runs on the job's worker only), the quiet-box
S3 timing (§11.10).
