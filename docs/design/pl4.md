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
range: 48 × 194,580 × 2 = 18.7 MB; flop root 2,352 boards, about 0.9 GB at full range, as §4.2.1 priced).
Sorted orders are not stored: each showdown counting-sorts its hands by group in O(n) into per-thread
scratch.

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
- Every sum is f64 in a fixed order (opponent index order within a group, groups ascending); outputs round
  once to f32. Zero reach is skipped in accumulation (exact: adding 0.0 changes no f64 sum).
- Templated on K = 2..6 (unrolled subset loops); a runtime switch dispatches.

### 2.5 `OmahaSolver` (include/gpusolver/solver_omaha.hpp)

```cpp
OmahaSolver(const ActionTree&, std::vector<Card> board, std::array<HandSet, 2>, Variant, OmahaSolverOptions = {});
iterate(n), iterations(), best_response_values(), current_values(), exploitability(), exploitability_pct(),
root_values(), average_strategy(NodeRef, float*), current_strategy(...), set_average_strategy(...),
decision_instances(), num_boards(Street), board(Street, b), hands(p), num_combinations(), memory_bytes(),
num_threads(), set_num_threads(n), static estimate_bytes(tree, num_hands, board_cards, threads)
```

Semantics are `RefSolver`'s (docs/design/m3.md §2; solver.hpp): postflop-solver's DCFR (alpha 1.5, beta 0,
gamma 3, resets at powers of 4) with alternating updates, payoff (P/2 + commit)/N per unit of joint reach,
N = Σ w_i w_j over compatible pairs, chance factor 1 / (52 − board cards − 2K) (hold'em's 45 / 44 at K = 2),
exploitability as `Solver::exploitability` (mean best-response gain with rake), rake as SpotData (rake.md).
Boards are instantiated exactly like `TreeLayout`'s default provider (every card, ascending; flop roots
turn-major), so `NodeRef` board indices agree with the hold'em engines when isomorphism is off. Strategy
layout: num_actions × num_hands(actor), action-major (as `Solver::average_strategy`). The variant chooses the
showdown rule (`exactly_two`) and K; it must match the hand sets' K.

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
parallel over boards; N with the fold kernel on the root board (reach = weights), so setup is O(n · 2^K), not
O(n²).

## 4. Gates (numeric)

| Id | Check | Threshold |
|---|---|---|
| G1 | `k_fold` / `k_showdown` (raked and unraked) vs an independent O(n_trav · n_opp) f64 brute force (masks, `evaluate_omaha` / `evaluate_hand` per pair) on random and adversarial boards, K = 2 (hold'em rule), 4, 5, 6, random subsets of hands with zero and nonzero reach | max \|kernel − naive\| ≤ 1e-6 × max_i \|naive_i\| |
| G2 | Rank groups: 2c2d3c3d4c with the full PLO4 range has exactly 136 groups; group order = rank order on every tested board | equal |
| G3 | `SubsetIndex`: every id decodes to its subset; full PLO4 river range has 17,344 bins | equal |
| G4 | PV1 (K = 2): `OmahaSolver` (Variant::kNlhe) vs `RefSolver` on river and turn spots: (a) on RefSolver's average profile loaded into OmahaSolver, best-response values, current values and per-hand root EVs; (b) exploitability after the same number of iterations | (a) \|Δ\| ≤ 1e-5 × pot (values), ≤ 1e-4 × pot per hand; (b) relative ≤ 2% |
| G5 | Thread-count determinism on a PLO4 turn root: 1, 3, 8 threads, regrets and cumulative strategies bitwise, BR values bitwise | equal bits |
| G6 | An independent brute-force best response (per traverser hand, explicit opponent hand loop, its own chance and payoff code) vs `best_response_values()` on PLO4 river and turn roots, on a pseudo-random profile and on a trained one | relative ≤ 1e-5 |
| G7 | Convergence: PLO4 river, 2,000-4,000 hands per side, pot-limit sizes | ≤ 0.5% pot within 300 iterations; exploitability falls |
| G8 | Zero-sum (unraked): current_values sum | \|cur0 + cur1\| ≤ 1e-6 × pot |
| G9 | Suit permutation of board and hands | exploitability after 50 iterations equal within 1e-4 relative |
| G10 | NLHE: no hold'em source changed; `solve --ref S3 --backend cpu --bits` on main and on the branch, one run each under the measure lock | BITS lines equal; ms/it within ±5% |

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

(filled in after the runs)

### 7.2 Full suite

(filled in after the runs)

### 7.3 NLHE bench gate

(filled in after the runs)

## 8. Measurements

(filled in after the runs)

## 9. Remainder of PL4 (not in this slice)

(filled in at the end)

## 10. Decisions taken by default

1. **A separate class, not `gs::Solver`**: `OmahaSolver` has its own interface (§2.5) because `gs::Solver`
   exposes `std::vector<Hole>` and the hold'em `TreeLayout`; generalizing that interface touches every hold'em
   backend and the API. The API engine (§9) decides the shared interface.
2. **u32 subset ids for every K** (PLO4 could use u16: 28 B instead of 56 B per hand).
3. **Rank groups over the union of both players' ranks** per board (one numbering per board, so the
   showdown sweep compares groups directly).
4. **No suit isomorphism, node locking or public chance sampling** in the K-card engine yet.
