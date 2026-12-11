# PL9: PLO card abstraction (features, hierarchical clustering, merged-index tables in gs.abs/1)

Package PL9 of plo_scope.md §8.2, branch `pl/pl9` (from main at eda7c06b). It extends MC9's pipeline
(docs/design/mc9.md) and the gs.abs/1 format (docs/design/gsabs_format.md) to Omaha: features per (board, hand)
in PL1m's flush-dead merged class space (docs/design/pl1m.md), a hierarchical clustering into the settings of
plo_scope.md §5.4, and bucket tables keyed by the merged index, with a lookup API for PL8's ES traversal, the
browser and PL10's streaming best response.

Status: **design** (this section is replaced by the results line once the package is built; results in §8).

## 1. Scope

In:

- **Features** (§3) for K-card Omaha hands, K = 4 (PLO4) and K = 5 (PLO5, reduced coverage only), per street,
  from one exact integer river kernel (equity against a uniform opponent with card removal, by inclusion-exclusion
  over the hero's card subsets; nut rank; equities against and blocked shares of the top of the river range),
  aggregated over the raw hands of each merged class.
- **Hierarchical clustering** (§4): a discrete partition into 8 cells (nut class × blocker class), then a
  deterministic weighted k-means per cell, the street's bucket budget split over the cells by mass;
  board-local flop buckets (B_f per canonical flop), global turn and river buckets.
- **Tables** (§5) keyed by the merged id of PL1m (id space `"merged"`, K, n, numbering version 1), written as
  gs.abs/1 files under the same framing, magic, version and cache as MC9's, with a **coverage** per street (every
  board class, or a sorted list of board classes) so that reduced abstractions (one flop and its turns and
  rivers, a few boards for the tests) use the same format and lookups.
- **Lookup API** `gs::cardabs::OmahaAbstraction` (§6): `prepare(board)` + `bucket(prepared, hand)` for ES,
  `street_buckets(hand, board5)`, `board_buckets(board, out)` for every live hand of a board (the browser's and
  PL10's all-hand lookup, the 200 ms gate), `mean_equity`.
- **Tool**: `gsabs plo-build`, `plo-info`, `plo-verify`, `plo-lookup` (§7); the existing commands are unchanged.
- **Bench** `bench/plo_abs_bench`: the all-hand lookup per board and the ES traversal lookups on a synthetic
  full-size PLO4 table (the lookup cost does not depend on the bucket values).

Out:

- A full-size PLO4 build in CI (hours of compute): the command and its estimate are documented (§7, §8); the
  tests build reduced coverage. PLO5 full tables (13.9 GB, pl1m.md §8.2) and PLO6 (64.8 GB; plo_scope.md §5.1:
  run-time features) are design-only; the code refuses K = 6 and builds PLO5 only on reduced coverage.
- OCHS over preflop opponent clusters (plo_scope.md §5.2 river row): replaced in this slice by equities against
  the top 50 / 20 / 5 % of the river range (§3.1), a strength-conditioned variant that needs no preflop clusters.
  OCHS-8 over the 16,432 preflop classes is a follow-up feature set for PL10's Q1 ladder.
- The multiway feature variant (equity against two hands; PL12), potential-aware EMD, GPU feature passes
  (MC9g), texture-merged flop buckets for 6-max (PL12).
- PL8's traversal itself; PL10's quality ladders (Q1-Q5) that choose between feature sets and bucket counts.

## 2. Inputs and invariants

- **Merged classes** (pl1m.md §2-§3): for K-card hands on an n-card board, `merged_indexer(K, n)`; board-major ids
  `offset[board class] + local`; `MergedBoard::rank_live` gives the local id of every live hand of a board in
  ascending colex order (HandSpace::for_each_live). The board class is `board_indexer(n)`'s (1,755 / 16,432 /
  134,459). PLO4 totals 150,111,949 / 338,747,110 / 831,758,499.
- **A merged class is a set of raw (hand, board) pairs.** For a board class with canonical board B_c and orbit
  size m (raw boards in the class), each raw board maps onto B_c by a suit permutation that maps its hands onto
  B_c's hands class-preservingly, so a class with c raw hands on B_c stands for **c × m raw pairs**: its weight.
- **Members of a class can differ** in features: the merge drops the suits of dead-suit hole cards, which still
  remove opponent hands (plo_scope.md §5.1, "what the merge loses"). The hand's own rank does not differ (a dead
  suit cannot make a flush), so nut rank is a class invariant; equities and blocked shares are not. A class's
  feature is therefore the **mixture over its members**: integer sums over the c raw hands on B_c, divided
  once (§3.4). The bucket map is then a function of the merged id, hence suit-isomorphism invariant (the
  plo_scope.md §5.7 precondition).
- **Integers only**, as MC9 (mc9.md §2-§3): every feature is an exact integer function of the cards; k-means
  sums are u64 / u128, distances integers, random numbers counter-based (`counter_random`). Tables, centres and
  fingerprints are bitwise identical for every thread count and on arm64 and x86-64.

## 3. Features

### 3.1 The river kernel (one board, every live hand)

For a 5-card board and K-card hands: the live hands L (C(52 − 5, K): PLO4 178,365), their Omaha ranks
(`OmahaBoardEval::rank_list`), a counting sort by rank into **groups** (distinct ranks ascending, g = 0..G−1),
and a sweep over the groups in ascending order with **subset counters** W(S) = number of processed hands that
contain the card set S, for every S of 1..K−1 cards (PLO4: 52 + 1,326 + 22,100 u32). For a hero H the processed
hands disjoint from H are, by inclusion-exclusion over the subsets of H (plo_scope.md §3.3),

    D(H) = Σ_{S ⊆ H} (−1)^{|S|} W(S),   W(∅) = processed count, W(H) = [H processed].

Per hand H, exact integers:

| Quantity | Definition |
|---|---|
| `opp` | live hands disjoint from H: C(52 − 5 − K, K), a constant (PLO4 123,410) |
| `lt`, `le` | D(H) queried before / after H's group is added: opponents with a lower / lower-or-equal rank |
| `hs2` | lt + le = 2 wins + ties against a uniform opponent; equity = hs2 / (2 opp) |
| `nut` | G − 1 − g(H): the number of distinct live ranks above H's (0 = the nuts), over all live hands (card removal by H not applied) |
| top-x set T_x, x ∈ {50, 20, 5, 1} % | the groups from the top down until at least ⌈x · |L| / 100⌉ hands are included (whole groups): T_x = groups ≥ t_x |
| `top_x(H)` | hands of T_x disjoint from H = D_final(H) − D_snapshot_x(H), the snapshot taken when the sweep reaches t_x |
| `num_x(H)` | 2 wins + ties of H against T_x with card removal: lt + le − 2 D_snapshot_x(H) if g(H) ≥ t_x, else 0 |
| `blk_x(H)` | |T_x| − top_x(H): hands of T_x that H blocks (H itself included when H ∈ T_x) |

Cost per hand: two queries and one insert during the sweep, one final query and one query per snapshot:
(2^K − 1) gathers per query. Brute force in the tests: every opponent hand enumerated with its rank.

### 3.2 River feature vector (dim 8, metric L2, u16 fixed point, 65535 = 1)

| Coord | Value (class mixture, §3.4) |
|---|---|
| 0 | equity vs uniform: Σ hs2 / (2 · c · opp) |
| 1-3 | equity vs T_50, T_20, T_5: Σ num_x / (2 Σ top_x); 0.5 when Σ top_x = 0 |
| 4-6 | blocked share of T_20, T_5, T_1: Σ blk_x / (c · |T_x|) |
| 7 | nut score: (16 − min(nut, 16)) / 16 (nut is a class invariant) |

### 3.3 Turn and flop feature vector (dim 48, metric EMD = L1 between CDFs)

Over the **runouts** of the board (turn: the 48 river cards; flop: the 1,176 unordered turn-river pairs, or a
seeded sample of R of them, §7 presets), each live hand H receives, for every runout that does not touch H, its
river equity bin e = min(39, ⌊40 · hs2 / (2 opp)⌋) and its river nut class
n ∈ {0, 1, 2, 3-4, 5-8, 9-16, 17-32, ≥ 33} (8 classes) from the river kernel run on the runout's 5-card board.
PLO4: 44 runouts per turn hand, 990 per flop hand (all runouts).

| Coords | Value |
|---|---|
| 0-39 | CDF of the 40-bin river-equity histogram, 65535 = 1 |
| 40-47 | CDF of the 8-class river nut-class histogram, 65535 = 1 |

The L1 distance over the concatenation is the EMD of the equity distribution plus the EMD of the nut-class
distribution (both with unit bin spacing). P(nuts) and P(top-3 nut classes) of plo_scope.md §5.2 are points of
the nut CDF.

### 3.4 Aggregation into merged classes (per board)

Per board class: the canonical board B_c (`board_indexer(n).unindex`), `MergedBoard::rank_live` for the local
ids of the live hands, the street kernel(s) for the per-hand integers, then per local id: c (raw hands), the
integer sums of §3.2 / §3.3, and the class weight w = c × m (§2). Fixed point: v = ⌊(num · 65535 + den / 2) /
den⌋ (u64; num ≤ den so v ≤ 65535). Equity statistics per class (for `mean_equity`): eq = the coordinate-0
river equity (river) or the mean runout equity (turn, flop), u16.

## 4. Hierarchical clustering

### 4.1 Cells (the discrete partition, plo_scope.md §5.2)

8 cells = nut class (4) × blocker class (2), per class:

| Street | Nut class (0..3) | Blocker class (0..1) |
|---|---|---|
| River | nut = 0; 1-2; 3-9; ≥ 10 | 1 iff blocked share of T_1 ≥ 1/2 (Σ blk_1 · 2 ≥ c · |T_1|) |
| Turn, flop | P(river nut = 0) = 0; in (0, 1/8); [1/8, 1/2); ≥ 1/2 (exact integer comparisons on the counts) | 1 iff H holds the highest rank of a suit s not on the board, for some suit with at least 2 board cards (the nut flush card of a flush draw or a made flush; class invariant: such suits are live) |

cell = 2 · nut class + blocker class.

### 4.2 Budgets

A street (global) or a board (board-local flop) has a budget B. Cells with points get
k_c = max(1, ⌊B · mass_c / mass⌋) by the largest-remainder rule (ties to the lower cell), capped at the cell's
point count, the cap's excess redistributed to uncapped cells in cell order; Σ k_c = min(B, points). Bucket ids:
cell c owns [base_c, base_c + k_c), base_c = Σ_{c' < c} k_{c'}. Requires B ≥ 8.

### 4.3 k-means per cell

`omaha_kmeans` (new, `src/abs/omaha_build.cpp`; MC9's `kmeans` takes u8 weights, here a class weighs up to
c · m ≈ 6,000 and changing MC9's file would conflict with UA7's edits to it): u32 weights, dims 8 (L2) and 48
(L1), seeded k-means++ on at most `init_sample` points, Lloyd until no assignment changes or `max_iters` updates,
centres the rounded weighted means (u64 sums), ties to the lowest centre, an empty cluster reseeded at the point
farthest from its centre (lowest index on ties), points split over the threads in fixed chunks with integer
reductions. No Hamerly bounds in this slice (follow-up if the full build's Lloyd time needs them).

### 4.4 Board-local flop, global turn and river

- **Flop (board-local, B_f per canonical flop, plo_scope.md §5.4):** per covered flop class: features (§3.3),
  cells, budgets with B = B_f, k-means per cell, table entries. Bucket id = flop class × B_f + local bucket
  (u32; 1,755 × 64 = 112,320 ids for v1), the same id whatever the coverage. Flops run in parallel, one flop per
  task (k-means inside a flop single-threaded), so the result does not depend on the thread count.
- **Turn, river (global, B_t, B_r):** **fit** on a seeded sample of covered boards (ascending board order),
  added until the sample holds `fit_points` classes (default 4,096 × B) or every covered board is in; cells and
  budgets from the sample's masses; k-means per cell on the sample (threads over points). **Assign**: every
  covered board's classes go to the nearest centre of their own cell (ties to the lowest id), recomputing the
  features in a streaming pass (when the fit sample covered every board, the stored points are used). Memory:
  the fit sample only (4,096 × 2,000 × 96 B = 0.79 GB for the turn) plus the table.

## 5. gs.abs/1 for merged-index tables (contract)

Same preamble, header framing, section alignment, `chunked` / `raw` / `json` codecs, cache directory and
content-addressed file name as gsabs_format.md. A reader tells the two kinds apart by `identity.indexer.name`:
`"waugh2013"` (hold'em, `Abstraction`) or `"merged"` (Omaha, `OmahaAbstraction`); each refuses the other's with
a `FormatError` naming the right class. The hold'em writer, reader and files are unchanged.

`identity` (fingerprint = "sha256:" + sha256 of its canonical JSON):

```json
{"schema": "gs.abs/1",
 "indexer": {"name": "merged", "id_space": "merged", "numbering_version": 1, "variant": "plo4", "hole_cards": 4,
             "live_rule": "suit live iff board count >= n - 2", "boards": "waugh2013 {n}"},
 "streets": {
   "flop":  {"board_cards": 3, "scope": "board", "buckets_per_board": 64, "buckets": 112320,
             "classes": 150111949, "board_classes": 1755, "coverage": "all", "table_sha256": "<hex>"},
   "turn":  {"board_cards": 4, "scope": "global", "buckets": 2000, ...},
   "river": {"board_cards": 5, "scope": "global", "buckets": 2000, ...}}}
```

- `id_space`, `hole_cards` (K), `board_cards` (n) and `numbering_version` (1) are pl1m.md §9.3's request.
- `coverage`: `"all"` or `"sha256:<hex>"` of the `coverage/<street>` section's board list; `board_classes` is
  the number of covered board classes; `classes` = Σ of their `classes_on_board`.
- `buckets`: the number of bucket ids (global: Σ k_c ≤ B; board-local: 1,755 × B_f, `buckets_per_board` = B_f).

Sections (per street; `<s>` = flop, turn, river):

| Name | Codec | Content |
|---|---|---|
| `coverage/<s>` | raw | u32 mode (0 all, 1 list), u32 0, u64 count, count × u64 board classes ascending |
| `buckets/<s>` | chunked | u16 local bucket per entry, covered boards in coverage order, each board's `classes_on_board` entries in local-id order (full coverage: entry = merged id) |
| `centroids/<s>` | raw | u32 rows, u32 dim, rows × dim u16; rows = buckets (global) or covered boards × B_f (board-local; unused rows zero) |
| `cells/<s>` | raw | u32 groups (1 global, covered boards board-local), u32 8, groups × 8 × (u32 base, u32 k) |
| `stats/<s>` | raw | u32 rows (as centroids), u32 65535, rows × (u64 mass, u64 eq_sum): mass = Σ class weights, eq_sum = Σ weight × eq (u16); mean equity = eq_sum / (mass × 65535) |

Header members outside the identity: `features` (definitions and runout counts), `clustering` (per street: B,
scope, cells, seeds, k-means settings, iterations, converged, inertia as a string, fit sample), `checks`
(brute-force samples, failures = 0), `streets` (per street: dim, metric, nonempty buckets), optional
`provenance` (tool, git, created, machine, threads, timings, peak RSS), `sections`.

Reading rules: those of gsabs_format.md §5, plus: `identity.indexer` must be `merged` with numbering version 1,
K in 4..6, each street's `board_cards` 3 / 4 / 5; a covered board list strictly ascending and below
`board_indexer(n).total_classes()`; `classes` equal to Σ `classes_on_board` (`merged_indexer(K, n)`) before any
table is allocated; every u16 entry < its board's bucket range (board-local: < B_f; global: < buckets).

## 6. Lookup API (for PL8, the browser, PL10)

```cpp
#include "gpusolver/abs/omaha_abstraction.hpp"
namespace ca = gs::cardabs;
const ca::OmahaAbstraction ab = ca::OmahaAbstraction::load(fingerprint);  // or read_file(path)
ab.hole_cards();                                // K
ab.num_buckets(ca::Street::kFlop);              // bucket ids of a street (u32): infoset layout
ca::OmahaBoard pb = ab.prepare(board);          // 3-5 cards; std::out_of_range if not covered
uint32_t b = ab.bucket(pb, hole);               // ES: one MergedBoard::local + one table read
std::array<uint32_t, 3> s = ab.street_buckets(hole, board5);
ab.board_buckets(board, out);                   // every live hand, ascending colex order (C(52-n, K) entries)
ab.covers(board); ab.mean_equity(street, bucket);
```

Everything is const after loading and thread-safe. `OmahaBoard` is a small value (the `MergedBoard`, a pointer to
the board's table slice and the bucket base); prepare once per street of a deal and look up every seat on it.

## 7. Presets and tool

| Preset | Flop | Turn | River | Runouts | Coverage | Estimate (box, 16 threads) |
|---|---|---|---|---|---|---|
| `plo4-v1` | board-local 64 | 2,000 | 2,000 | all | all | §8 (features about 4-5 core-hours, plo_scope.md §5.3) |
| `plo4-bringup` | board-local 32 | 500 | 500 | flop 128 sampled, turn all | all | §8 |
| `plo4-flop` | as v1 | as v1 | as v1 | all | `--flops` closure (§7.1) | seconds per flop |

`gsabs plo-build --preset P [--flops F1,F2,...] [--cards K] [--buckets F,T,R] [--iters N] [--seed S]
[--flop-runouts R] [--fit-per-bucket N] [--threads N] [--out FILE | --dir DIR] [--no-provenance]`, then
`plo-info FILE`, `plo-verify FILE [--samples N]`, `plo-lookup FILE HAND BOARD`.

### 7.1 Coverage closure

`--flops` takes flop texts; coverage = their flop classes, every turn class reachable from them (flop + one
card) and every river class reachable (flop + two cards). An ES run dealing only those flops (PL8 bring-up on a
fixed flop) then finds every board it deals. The tests use explicit per-street board lists (a few boards).

## 8. Gates

| Gate | Check | Threshold |
|---|---|---|
| G1 lookup (roadmap row) | all-hand bucket lookup (`board_buckets`) per board, PLO4, full-size table (synthetic values), box, one thread, Release, measure lock, one run | ≤ 200 ms per board on every street (target ≤ 20 ms); ES traversal (3 cold prepares, 6 lookups with table reads) reported |
| G2 hold'em unchanged | `gs_abs_tests`, `gsabs check-golden` of the bring-up golden on a fresh `gsabs build --preset bringup` (the opt-in `gs_abs_full_build` + `gs_abs_full_golden` pair) | pass, bit for bit |
| G3 features | river kernel vs brute force (every opponent enumerated) on random boards and hands, PLO4 and PLO5; turn and flop runout histograms vs an independent per-runout equity | 0 mismatches |
| G4 determinism | reduced builds with 1 and 4 threads; Mac vs box | identical fingerprint and bytes |
| G5 invariance | bucket of (σH, σB) = bucket of (H, B) for random suit permutations σ on covered boards; `board_buckets` = per-hand lookups | 0 mismatches |
| G6 format | round trip, reproducible bytes, provenance outside the fingerprint, damage refused, hold'em ↔ Omaha refusals | pass |
| G7 suite | full ctest on the box (linux-clang) and the Mac (Metal) | no existing test changes or fails |

## 9. Test plan

`tests/abs/test_omaha_abs.cpp` in a new executable `gs_abs_omaha_tests` (appended to tests/abs/CMakeLists.txt):

- `omaha_abs_river_kernel_vs_brute_force`: PLO4 boards (monotone, paired, rainbow, random), sampled hands:
  hs2, lt, le, nut, top_x, num_x, blk_x against enumeration; PLO5 on one board.
- `omaha_abs_runout_histograms_vs_brute_force`: a turn and a flop (sampled runouts): per-hand equity bins and nut
  classes against a per-runout brute-force equity.
- `omaha_abs_class_aggregation`: class weights sum to the raw counts (c summed over a board = live hands; w over
  covered boards = raw pairs); class features equal the mixture recomputed from a brute-force grouping by merged id.
- `omaha_abs_kmeans`: thread-count independence, fixed point at convergence, budgets (sum, caps, minimum 1).
- `omaha_abs_small_build`: a reduced build (1 flop with sampled runouts, 3 turns, 8 rivers): 1 vs 3 threads
  identical; lookups in range; suit invariance; `board_buckets` = per-hand; uncovered board refused; pinned
  fingerprint (Mac = box).
- `omaha_abs_format`: round trip, reproducible bytes, provenance, damage, cross-kind refusals, header checks.
- `plo_abs_bench --smoke` in CTest (a reduced synthetic table).

## 10. Risks

- **Feature quality is unmeasured here** (PL10's Q1-Q5 measure it). The river set replaces OCHS by top-x
  equities; the cells' thresholds are ours.
- **Full-build time**: features dominate (plo_scope.md §5.3: 8-10 core-hours with clustering); this slice
  measures the kernel per board and extrapolates; the k-means has no Hamerly bounds.
- **Memory**: full PLO4 tables 2.64 GB in memory (plus the file bytes while reading or writing: a full-size read
  peaks at about table + compressed file); PLO5 13.9 GB is out of scope.
- **Mixture features** hide within-class differences by design (the merge's loss, Q5).
