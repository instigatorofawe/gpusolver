# PL9: PLO card abstraction (features, hierarchical clustering, merged-index tables in gs.abs/1)

Package PL9 of plo_scope.md §8.2, branch `pl/pl9` (from main at eda7c06b). It extends MC9's pipeline
(docs/design/mc9.md) and the gs.abs/1 format (docs/design/gsabs_format.md) to Omaha: features per (board, hand)
in PL1m's flush-dead merged class space (docs/design/pl1m.md), a hierarchical clustering into the settings of
plo_scope.md §5.4, and bucket tables keyed by the merged index, with a lookup API for PL8's ES traversal, the
browser and PL10's streaming best response.

Status: **done on branch `pl/pl9`, not merged** (2026-12-11). Features, hierarchical clustering, merged-index gs.abs/1 tables and the lookup API are built and tested (G1-G7 pass, §8.1); the all-hand lookup takes 2.4-4.0 ms per board on a full-size PLO4 table (gate 200 ms); hold'em files and fingerprints are unchanged. The full-size PLO4 build did not fit the 30-minute budget on the shared box and is a documented follow-up (§8.1, §8.4).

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
(`OmahaBoardEval::rank_all` over the whole hand space for PLO4, `rank_list` over the live hands for PLO5), a
counting sort by rank into **groups** (distinct ranks ascending, g = 0..G−1),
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
(2^K − 1) gathers per query. Brute force in the tests and in every build's self-checks
(`omaha_brute_force_river`): every live hand ranked with `evaluate_omaha`, then one loop over them.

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
k_c = min(points_c, max(1, ⌊B · mass_c / mass⌋)); then, while Σ k_c < min(B, points), one more bucket to each
cell below its cap in largest-remainder order (remainder of B · mass_c / mass, ties to the lower cell), round
after round; while Σ k_c exceeds it (the minimum of 1 can overshoot), one fewer to each cell above 1 in
smallest-remainder order. So Σ k_c = min(B, points), and the cap's excess goes in largest-remainder order, not in
cell order. Bucket ids: cell c owns [base_c, base_c + k_c), base_c = Σ_{c' < c} k_{c'}. Requires B ≥ 8.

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
  features in a streaming pass (when the fit sample covered every board, the stored points are used). A class
  whose cell got no bucket (k_c = 0: no fit point in that cell, which happens only with reduced or tiny fits)
  goes to the nearest centre of the whole street, so its bucket lies in another cell's range and `cells/`
  does not describe it. Memory (v1 turn, estimate): the fit sample's points (4,096 × 2,000 × 96 B = 0.79 GB,
  plus weights and cells), a copy of one cell's points while that cell is clustered (up to the same size), the
  river table already built (831,758,499 × 2 B = 1.66 GB), then the turn table (0.68 GB) during the
  assignment: roughly 3.5-4 GB peak, not 0.79 GB; the write adds the compressed file bytes.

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
(brute-force samples per street, the table-vs-features check on one board per street, failures = 0; §8.5), `streets` (per street: dim, metric, nonempty buckets), optional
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
ab.num_buckets(ca::Street::kFlop);              // bucket ids of a street (u32; board-local: 1,755 x B_f)
ab.num_dense_buckets(ca::Street::kFlop);        // covered buckets only (one-flop file: B_f): infoset layout
ab.dense_bucket(street, bucket); ab.dense_bucket(pb, hole);  // dense id (global streets: the bucket id)
ca::OmahaBoard pb = ab.prepare(board);          // 3-5 cards; std::out_of_range if not covered
uint32_t b = ab.bucket(pb, hole);               // ES: one MergedBoard::local + one table read
std::array<uint32_t, 3> s = ab.street_buckets(hole, board5);
ca::OmahaDeal d = ab.prepare_deal(board5);      // the 3 prepared streets of one dealt board
std::array<uint32_t, 3> t = ab.street_buckets(d, hole_cards);  // per seat: 3 table reads
ab.board_buckets(board, out);                   // every live hand, ascending colex order (C(52-n, K) entries)
ab.covers(board); ab.mean_equity(street, bucket);
```

Dense ids number the covered buckets only (the stats rows: coverage position × B_f + local for the board-local
flop, the bucket id itself on global streets), so a solver sizes its storage by `num_dense_buckets` and a
one-flop bring-up allocates B_f flop buckets instead of 1,755 × B_f. Everything is const after loading and
thread-safe. `OmahaBoard` is a small value (the `MergedBoard`, a pointer to
the board's table slice and the bucket base); prepare once per street of a deal and look up every seat on it.

## 7. Presets and tool

| Preset | Flop | Turn | River | Runouts | Coverage | Estimate (box, 16 threads) |
|---|---|---|---|---|---|---|
| `plo4-v1` | board-local 64 | 2,000 | 2,000 | all | all | roughly 1-2 h on the whole box (estimate, §8.1) |
| `plo4-bringup` | board-local 32 | 500 | 500 | flop 128 sampled, turn all | all | roughly 30-60 min on the whole box (estimate, §8.1) |
| `plo4-flop` | as v1 | as v1 | as v1 | all | `--flops` closure (§7.1) | about 2 min for 2 flops (Mac, 8 threads) |

`gsabs plo-build --preset P [--flops F1,F2,...] [--cards K] [--buckets F,T,R] [--iters N] [--seed S]
[--flop-runouts R] [--fit-per-bucket N] [--threads N] [--out FILE | --dir DIR] [--no-provenance]`, then
`plo-info FILE` (the header only, no table decoded), `plo-verify FILE [--samples N] [--feature-boards N]`
(§8.5), `plo-lookup FILE HAND BOARD` (reads the whole file). `--cards 5` needs `--flops` or `--boards`: a
full-size PLO5 build is refused.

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
| G4 determinism | reduced builds with 1 and 3 threads; Mac vs box | identical fingerprint and bytes |
| G5 invariance | bucket of (σH, σB) = bucket of (H, B) for random suit permutations σ on covered boards; `board_buckets` = per-hand lookups | 0 mismatches |
| G6 format | round trip, reproducible bytes, provenance outside the fingerprint, damage refused, hold'em ↔ Omaha refusals | pass |
| G7 suite | full ctest on the box (linux-clang) and the Mac (Metal) | no existing test changes or fails |

### 8.1 Results (2026-12-11, branch `pl/pl9`)

Machines: the box (Ryzen 9700X, 8 cores / 16 threads, `linux-clang`, Release; shared with other packages, load
5-16 during the runs) and the Mac (M4 Pro, `macos` preset).

| Gate | Result |
|---|---|
| G1 lookup | **pass**. Box, one thread, measure lock, one run, synthetic full-size PLO4 table (2.64 GB, built in 9.1 s), 64 random raw boards per street: `board_buckets` mean / max **3.60 / 4.01 ms** (flop, 211,876 live hands), **2.71 / 3.37 ms** (turn, 194,580), **2.35 / 2.73 ms** (river, 178,365): 50× under the 200 ms gate and under the 20 ms target. Cold `prepare` 108-165 ns, prepared lookup 33-41 ns. ES traversal on fresh deals (`prepare_deal` = 3 cold prepares, then 3 lookups per seat): **1.13 µs** HU (6 lookups), **2.22 µs** 6-max (18 lookups). Mac (one run, not under a lock): 4.0 / 3.0 / 2.4 ms, ES 0.66 / 1.29 µs. |
| G2 hold'em unchanged | **pass**. `gs_abs_tests` in both full suites, `gs_abs_golden_cached` on the Mac (skipped on the box: no cached file there); on the box `GPUSOLVER_ABS_FULL_TESTS=1 ctest -L abs_full`: `gs_abs_full_build` (a fresh `gsabs build --preset bringup`, 4 threads) + `gs_abs_full_golden` (`check-golden` against `tests/fixtures/abs/bringup.golden`) passed, 47 s. The only change to the hold'em code is the reader's refusal of `"merged"` files, before any hold'em parsing. |
| G3 features | **pass**, 0 mismatches: the river kernel against an enumeration of every opponent (PLO4 on monotone, paired, rainbow and random boards; PLO5 on one board: hs2, lt, le, nut, top / num / blk for the four top sets), the turn and flop runout histograms against a per-runout brute-force equity, class aggregation against a brute-force grouping by merged id; every build also self-checks sampled hands against brute force (`checks` in the header; since the review fixes every kernel quantity, §8.5). |
| G4 determinism | **pass**: the reduced build of `small_build_threads_and_lookups` is identical with 1 and 3 threads, and its fingerprint `sha256:66338f6b…9e8b9a` is pinned and equal on the Mac (arm64) and the box (x86-64). |
| G5 invariance | **pass**: random suit permutations of (hand, board) on covered boards give the same bucket; `board_buckets` equals the per-hand lookups; `gsabs plo-verify` repeats both on a built file (CTest `gs_abs_omaha_tool_verify`). These checks test the lookup path and PL1m's indexer, not the build: the table-vs-features check of §8.5 covers that. |
| G6 format | **pass**: round trip, reproducible bytes, provenance outside the fingerprint, damaged bytes and bad headers refused, a hold'em file refused by `OmahaAbstraction` and an Omaha file refused by `Abstraction`, each naming the other class. |
| G7 suite | **pass**: box `linux-clang` ctest 131/131 (opt-in tests skipped as on main); Mac `macos` ctest 132/132 (the same opt-in skips); no warning from the new files. New tests: `gs_abs_omaha_tests` (11 cases, about 4 s), `gs_abs_omaha_tool_build` + `gs_abs_omaha_tool_verify`, `plo_abs_bench_smoke`. After the review fixes (§8.5): box `linux-clang` ctest **133/133** (the same opt-in skips; `gs_abs_omaha_tests` 13 cases, 12.4 s with ctest -j4 on the loaded box, the pinned fingerprint still equal on x86-64), no warning; Mac `macos` the Omaha tests and the four `gs_abs_omaha_tool_*` entries pass, and under `macos-asan` (ASan + UBSan) `gs_abs_omaha_tests` passes in 50 s and the tool entries pass, no report. |

**Feature kernel** (box, one thread, measure lock, `plo_abs_bench --kernel --boards 32 --flop-runouts 64`):
river kernel 5.97 ms per board in full mode (178,365 hands, the four top-set snapshots), 3.08 ms lean; river
features 9.8 ms per board, a turn board 198 ms (48 runouts), a flop board 306 ms for 64 runouts (so about 5.6 s
with all 1,176). One-thread estimate of the full PLO4 feature pass: river 0.37 + turn 0.90 + flop 2.7 (all
runouts; 0.3 with the bring-up's 128) core-hours. The kernel optimizations of this slice (ranks of the whole
hand space by `rank_all` instead of a list, subset ids written once in sweep order, compile-time signs) took the
full kernel from 14.7 to 7.3 ms on the Mac with identical outputs (the pinned fingerprint did not move). PLO5
(Mac): 328 ms per river board (1,533,939 hands), about 54 core-hours for full-size features: reduced coverage
only, as designed.

**Reduced builds**: the CTest reduced build (1 flop with 24 runouts, 3 turns, 8 rivers) takes about 1 s; a
two-flop closure (`--preset plo4-flop --flops AhKd7c,9s8s4h`: 2 flops, 85 turns, 1,849 rivers, v1 bucket counts,
Mac, 8 threads) 105 s (river k-means 49 s, flop features 5 s, checks 21 s), file 3.7 MB, peak RSS 1.0 GB.

**Full-size build: not completed (over the 30-minute budget).** One attempt on the box:
`gsabs plo-build --preset plo4-bringup --threads 6 --out out/plo4-bringup.gsabs` (nice 10, load 5-16). The river
(134,459 boards: features of a 319-board fit sample, k-means per cell, then streaming features + assignment of
831,758,499 classes) finished in 351 s; the turn's assignment pass (16,432 boards) was still running at 26:40 and
was stopped (user CPU 2.66 core-hours, peak RSS 2.8 GB). Six threads on the shared box ran about 2× slower per
thread than the one-thread kernel timing (likely memory bandwidth: the runout kernel streams about 10 MB of
subset ids per runout per thread). Rough estimates on the whole box, unshared: bring-up 30-60 min, `plo4-v1`
(all flop runouts, 2,000 turn and river buckets) 1-2 h. Commands for the follow-up run:

```
gsabs plo-build --preset plo4-bringup --threads 16 --dir ~/gpusolver/abs_cache   # 30-60 min, about 3 GB peak
gsabs plo-build --preset plo4-v1      --threads 16 --dir ~/gpusolver/abs_cache   # 1-2 h
gsabs plo-verify <file> --samples 100000; plo_abs_bench --file <file>            # G5 and G1 on real values
```

### 8.2 Decisions taken by default (for the user to revisit)

1. **River features**: equity against the uniform river range, nut rank class, and equities against / blocked
   shares of the top 50 / 20 / 5 / 1 % of the river range (dim 8, L2), instead of OCHS-8 over preflop opponent
   clusters (needs PL8's preflop clustering first; a follow-up feature set for PL10's Q1).
2. **Turn and flop features**: the CDF of 40 equity bins plus the CDF of 8 river nut classes over the runouts
   (dim 48, EMD as L1 between CDFs); not potential-aware (next-street-cluster) histograms.
3. **Cells** = 4 nut classes × the nut-flush-card blocker flag, thresholds of §4.1 (ours, untuned).
4. **Class features are mixtures** over the raw member hands (weight = raw hands × board multiplicity), so the
   bucket map is a function of the merged id.
5. **Flop runouts**: v1 uses all 1,176; the bring-up preset samples 128 (counter-based, sorted). With a small
   sample a class whose hands touch every sampled runout takes the board's pooled histogram (counted as
   `unsampled_classes` in the header's clustering report).
6. **A separate class** `OmahaAbstraction` in the same gs.abs/1 framing and cache rather than extending
   `Abstraction`; each refuses the other kind. MC9's I/O helpers are duplicated in `omaha_abstraction.cpp`, not
   refactored out of `abstraction.cpp` (keeps the hold'em file untouched apart from the refusal).
7. **Bucket ids**: board-local flop ids are global (`flop class × B_f + local`, 112,320 for v1); turn and river
   global (≤ 2,000).
8. **Own k-means** (`omaha_kmeans`, u32 weights, no Hamerly bounds), separate from MC9's `kmeans.cpp` (u8
   weights; UA7 edits that file). Global streets fit on a seeded board sample of about 4,096 × B classes and
   assign the rest by a streaming pass.
9. **PLO5** builds only on reduced coverage (the kernel is tested; the builder refuses PLO5 without `flops` or
   `boards`); **PLO6** refused (`hole_cards` 4..5 in the builder; the reader accepts 4..6 for later run-time
   features).
10. `gsabs` grows `plo-build`, `plo-info`, `plo-verify`, `plo-lookup`; the hold'em commands are unchanged.

### 8.3 Shared files touched (merge notes)

`cmake/GsAbs.cmake` (3 headers and 3 sources appended, `tools/gsabs/plo.cpp` added to `gsabs`),
`tests/abs/CMakeLists.txt` (appended), `bench/CMakeLists.txt` (one block before the PL2 block),
`tools/gsabs/main.cpp` (a `plo-` dispatch and a usage line), `src/abs/abstraction.cpp` (the merged-file refusal,
4 lines), `docs/design/gsabs_format.md` (§7 appended), `docs/design/plo_scope.md` (the PL9 row). Everything
else is new: `include/gpusolver/abs/omaha_{features,abstraction,build}.hpp`, `src/abs/omaha_*.cpp`,
`tools/gsabs/plo.cpp`, `tests/abs/test_omaha_abs.cpp`, `bench/plo_abs_bench.cpp`.

### 8.4 Remaining (follow-ups)

- The full-size `plo4-bringup` and `plo4-v1` builds (commands above) on an unshared box, then `plo-verify` and
  `plo_abs_bench --file` on the real tables.
- Build speed: compute the PLO4 subset ids on the fly in the runout sweep (no 10 MB stream per runout), and
  bound-based pruning (Hamerly / Elkan) in the global assignment.
- OCHS-8 river features and potential-aware turn / flop features for PL10's Q1 ladder; feature quality is
  unmeasured here (PL10's Q1-Q5).

### 8.5 Review fixes (2026-12-11)

An independent review found the branch ready, with three minor findings and three nits; each was checked against
the code and confirmed, then fixed:

| Finding | Fix |
|---|---|
| Nothing compared built table entries with the features: `plo-verify`'s "lookup differs from the table" check took the same path as `bucket()` (it could not fail), and suit invariance tests PL1m's indexer, not the build; only the pinned fingerprint guarded the output | `omaha_check_assignment(abstraction, street, board class)` recomputes a covered board's features from the file's `features` header and requires every table entry to be the nearest centre in its class's cell (the whole street for a cell without buckets, §4.4). Used by the new test `omaha_abs_table_is_the_nearest_centre_of_recomputed_features` (every covered board of the reduced build and of a one-board-fit variant: streaming assignment, cells without fit points; a damaged in-range entry on each street and a shifted river slice are caught), by every build's self-checks (one seeded board per street, `checks.assignment`), and by `gsabs plo-verify --feature-boards N` (default 2 per street; CTest checks every board). `plo-verify`'s table check now uses the from-scratch `MergedIndexer::index` and the table directly |
| The builder accepted a full-size PLO5 build (days of CPU, over 14 GB) | `build_omaha_abstraction` refuses `hole_cards` 5 without `flops` or `boards` (`std::invalid_argument`); tests: `omaha_abs_plo5_needs_reduced_coverage`, CTest `gs_abs_omaha_tool_plo5_refused` |
| `num_buckets(kFlop)` is 1,755 × B_f whatever the coverage, so PL8 sizing by it over-allocates 1,755× on a one-flop bring-up | Dense ids (§6): `num_dense_buckets(street)`, `dense_bucket(street, bucket)`, `dense_bucket(prepared, hole)`: covered buckets only (the stats rows); bucket ids are unchanged. Tested in `omaha_abs_small_build_threads_and_lookups` and by `plo-verify` |
| `plo-info` and `plo-lookup` decoded every table | `OmahaAbstraction::read_header_json(path)` reads the preamble and header only (checks magic, version, schema, Omaha kind); `plo-info` uses it (2 MB RSS on the two-flop file). `plo-lookup` still reads the whole file (documented in its usage; a one-street partial reader is a follow-up if needed). CTest `gs_abs_omaha_tool_info` |
| The build's self-checks covered only part of each vector (flop / turn: the 40 equity bins and hs2; river: hs2) | `omaha_brute_force_river` (every live hand ranked with `evaluate_omaha`): the river check now compares hs2, opponents, nut rank and, for the four top sets, \|T_x\|, top_x, num_x and blk_x; the turn and flop checks all 48 bins (equity and nut classes). Each street's failure count is in `checks`. Tested against the test file's own reference |
| Doc details | §8 G4 says 1 and 3 threads; §4.2 describes the largest-remainder redistribution; §3.1 names `rank_all` for PLO4; §4.4 gives the real peak estimate and documents the k_c = 0 fallback (also commented in `build_global`) |

The pinned reduced-build fingerprint did not move (the tables are unchanged; `checks` is outside the identity).
Timings after the fixes: `gs_abs_omaha_tests` 13 cases in about 7 s on the Mac (two extra reduced builds); the
two-flop closure build (`plo4-flop`, Mac, 8 threads) 99 s in total with 18.8 s of self-checks, as before
(the table check recomputes one flop with all 1,176 runouts: about 4-6 s); `plo-verify --feature-boards 2` on it
8.4 s (flop 3.9 s per board, turn 0.18 s, river 0.01 s), 0 mismatches.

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
- `omaha_abs_table_is_the_nearest_centre_of_recomputed_features`: every covered board of the reduced build and of
  a one-board-fit variant (streaming assignment, cells without fit points): table = nearest centre in the cell of
  recomputed features; a damaged entry and a shifted slice are caught.
- `omaha_abs_plo5_needs_reduced_coverage`; dense ids in `omaha_abs_small_build`.
- `omaha_abs_format`: round trip, reproducible bytes, provenance, damage, cross-kind refusals, header checks,
  `read_header_json`.
- `plo_abs_bench --smoke` in CTest (a reduced synthetic table).

## 10. Risks

- **Feature quality is unmeasured here** (PL10's Q1-Q5 measure it). The river set replaces OCHS by top-x
  equities; the cells' thresholds are ours.
- **Full-build time**: features dominate (plo_scope.md §5.3: 8-10 core-hours with clustering); this slice
  measures the kernel per board and extrapolates; the k-means has no Hamerly bounds.
- **Memory**: full PLO4 tables 2.64 GB in memory (plus the file bytes while reading or writing: a full-size read
  peaks at about table + compressed file); PLO5 13.9 GB is out of scope.
- **Mixture features** hide within-class differences by design (the merge's loss, Q5).
