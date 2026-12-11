# PL1m: the flush-dead merged indexer for Omaha

Package PL1m of plo_scope.md §8.2, built 2026-12-10 on branch `pl/pl1m` (from main at 4f6b00e). It adds a
ranking function for plo_scope.md §5.1's flush-dead merged (hand, board) classes, the class space PL9's bucket
tables (`gs.abs/1`) are indexed by. plo.md §3.6 names the id space `"merged"`; this document is its contract.
No existing source changes; hold'em and the PL1 Omaha core are untouched.

Status: **done on branch `pl/pl1m`, not merged** (2026-12-10). Every gate of section 6 passes; results in section 8.

## 1. Scope

In:

- `gs::MergedIndexer` (gs_poker, `include/gpusolver/merged_index.hpp`, `src/core/merged_index.cpp`): the global
  merged id of a (K-card hand, n-card board) for K = 4, 5, 6 (PLO4 / PLO5 / PLO6) and n = 3, 4, 5, its inverse,
  the per-board class counts and offsets.
- `gs::MergedBoard`: a board prepared once (board class, offset, suit roles, card codes), then a fast local
  rank per hand and a whole-board pass over every live hand (the browser's and PL9's "all hands of one board").
- Merged-count goldens (PLO4 150,111,949 / 338,747,110 / 831,758,499; PLO5 and PLO6 new), each derived at least
  twice by methods that share no code with the ranker.
- Round-trip, coarsening (every lossless class maps to one merged class) and suit-invariance tests; a pinned
  numbering fingerprint.
- `bench/plo_merged_bench`: the lookup microbenchmark (plo_scope.md §9.2's risk), and the long exhaustive checks
  (`--counts`: brute-force enumeration of every (board class, live hand); `--roundtrip`: every id).

Out (later packages): bucket tables and their file layout (PL9, `gs.abs/1`); features and clustering (PL9);
the ES deal path that calls this (PL8); the Q5 merge-loss measurement (PL10); a GPU ranker (not needed:
lookups go through tables built offline).

## 2. The merged class (definition)

plo_scope.md §5.1: a suit is **live** on a board of n cards if its board count plus the cards still to come is at
least 3, i.e. board count ≥ n − 2 (flop: present on the board; turn: two or more board cards; river: three or
more). Otherwise it is **dead**: no flush in that suit is possible by the river, and PLO plays exactly two hole
and three board cards, so the hole cards' suits there matter only through card removal.

The merged class of (hand H, board B):

1. **Board: lossless.** The board is its `RoundIndexer({n})` class (`board_indexer(n)`: 1,755 / 16,432 /
   134,459 classes); board cards in dead suits keep their suits.
2. **Merge (the pre-canonicalization step).** Each hole card in a dead suit keeps only its rank; the dead hole
   cards become a rank multiset D. Each hole card in a live suit keeps its suit: per live suit s the hole rank set
   H_s (so live singletons, e.g. the nut-flush blocker, survive).
3. **Canonicalize** under the board's stabilizer: the suit permutations that fix B. On the merged form they act
   only by permuting live suits with identical board rank sets (dead suits carry no hole information any more).

Two (hand, board) pairs are in one merged class iff their boards are in one board class and, after mapping both
boards onto the canonical board, the merged forms are equal up to that stabilizer. This is a coarsening of the
lossless `RoundIndexer({K, n})` class: suit-isomorphic inputs get one merged class.

**Decided (conservative, matches the plan's numbers):** the board stays lossless (step 1) rather than also
merging dead board suits. The prototype count of this definition reproduces all three of plo_scope.md §5.1's
scout counts exactly (150,111,949 / 338,747,110 / 831,758,499), so it is the definition behind the 2.64 GB
figure; merging dead board suits too would shrink turn and river further but changes the public board key that
the browser, the bucket tables and the board-major layout use. Listed in section 9 for the user.

## 3. Id space and layout (contract)

- Name: `"merged"` (plo.md §3.6), `MergedIndexer::id_space()`. Parameters: K and n (and the live rule above,
  version 1). A table indexed by merged ids must record K, n and the id-space name (PL9's `gs.abs/1` header).
- **Board-major:** `id = offset[board_class] + local`, `board_class = board_indexer(n).index(board)`,
  `offset[b] = Σ_{b' < b} classes_on_board(b')`, `local` in `[0, classes_on_board(b))`. A board's classes are
  one contiguous range, so PL9's per-board tables, the browser's all-hands pass and per-board slices need no
  extra map.
- Ids are u64 (PLO5 river 3.7e9 and PLO6 exceed u32); local ids are u32 (at most C(49, 6) = 13,983,816).
- The numbering inside a board (section 4) is part of the contract: tables written with it are read with it. A
  test pins it with a fingerprint (hash of the ids of every hand on fixed boards); changing it is a format
  change (a new id-space version), never silent.

## 4. Algorithm (Waugh-style, the merge first)

Waugh (2013) ranks a suit-isomorphism class as: a *configuration* (the per-suit card counts, sorted), then per
suit a colex index of its cards within the suit, with suits of equal counts ranked as a multiset of those
indices. Here the merge comes first, then the same scheme over the live suits, then one more component for D.

**Per board (the signature).** Live suits are ordered into *slots* by their board rank mask, descending (13-bit
masks); suits with equal masks form a *block* (they are the stabilizer's interchangeable suits). Slot s has
f_s = 13 − |board ranks in s| free ranks. Each rank r has a dead capacity cap(r) = number of dead suits without
rank r on the board (D may hold rank r at most cap(r) times). The signature is (m, f_0..f_{m−1}, the block
boundaries, cap(0..12)); m ≤ 3 (flop), ≤ 2 (turn), ≤ 1 (river). Boards of one class share a signature, and
signatures are shared between classes (built once each).

**Configurations.** A configuration is the vector of live sizes k_s = |H_s| (sorted non-increasing within each
block), with d = K − Σ k_s dead cards. Configurations are enumerated in lexicographic order of (k_0, ..., k_{m−1})
and each holds a contiguous range of local ids; empty ones (k_s > f_s, or no D of size d fits the caps) are
skipped. Within a configuration the id is mixed radix over:

1. per group of slots with the same block and the same size k (in slot order; sizes of 0 skipped): the multiset of
   the slots' subset indices, each the colex index of H_s compressed to the f_s free ranks (radix
   D = C(f_s, k)), ranked as a multiset: ascending values u_1 ≤ ... ≤ u_b, w_i = u_i + i − 1,
   rank = Σ C(w_i, i), radix C(D + b − 1, b);
2. D, a multiset of d ranks with multiplicities m_r ≤ cap(r): ranks high to low, rank = Σ_r Σ_{x < m_r}
   N_r(j_r − x), where N_r(j) is the number of capped multisets of size j over ranks below r and j_r the size
   left before rank r; radix N_13(d).

Within a block, slots are sorted by (size, subset index) descending before ranking, which is the
canonicalization (the stabilizer only permutes slots of one block).

**Prepared board (`MergedBoard`).** Board class (RoundIndexer's allocation-free `index`), offset, signature
pointer, and a 52-entry card code: for each card, its slot and compressed rank, or dead with its rank. A lookup
is one pass over the K cards (OR a bit into the slot's mask, or count the dead rank), a popcount and a table
colex per slot, a sort of at most three slots, a configuration table lookup ((K + 1)^m entries) and the
mixed-radix sum. No allocation.

**Inverse.** `unindex(id)`: board class by binary search on the offsets, canonical board from
`board_indexer(n).unindex`, configuration by binary search, then each component unranked (colex unrank of
subsets and multisets, the D multiset through N_r). The hand returned is a representative: live cards in their
slots' suits of the canonical board, each dead rank given to the lowest dead suits that lack it on the board.

**Construction.** `MergedIndexer(K, n)` walks every board class once (unindex, signature, count): river PLO4
134,459 classes, about 1.6 MB of offsets and signature ids. `merged_indexer(K, n)` returns a cached instance
(thread-safe, built on first use). All lookups are const and thread-safe.

## 5. Independent derivations (how the goldens are trusted)

1. **Ranker sum:** Σ over board classes of the configuration counts (section 4).
2. **Burnside (closed form, in the test):** per canonical board, Σ_d M(d) × L(K − d), where M is the capped
   multiset generating function of the dead part and L the product over blocks of the Pólya cycle-index
   polynomial of a block of b interchangeable suits with (1 + x)^f each (b = 1: P(x); b = 2: (P(x)² + P(x²)) / 2;
   b = 3: (P(x)³ + 3 P(x²) P(x) + 2 P(x³)) / 6). Shares no code with the ranker beyond the board enumeration.
3. **Brute force (`plo_merged_bench --counts`, and on sampled boards in the unit test):** for every board class
   and every live hand, a naive key: the merged form (dead rank counts, 4 live-suit hole masks) of π(H) for every
   one of the 24 suit permutations π with π(B) = B, minimum over π. Per board, the map key → ranker local id must
   be a bijection onto [0, classes_on_board): every local id hit, each by one key. This checks the partition, not
   just the count.
4. **plo_scope.md §5.1's scout counts** (`deadsuit.cpp`, a separate program) for PLO4.

## 6. Gates

| Gate | Check | Threshold |
|---|---|---|
| G1 counts | PLO4 totals from derivations 1, 2 and 3 | all equal 150,111,949 / 338,747,110 / 831,758,499 |
| G1b | PLO5, PLO6 totals, derivations 1 and 2 (3 for PLO5 flop if the box allows) | equal; recorded as goldens |
| G2 round trip | `index(unindex(i)) == i` | every id of PLO4 flop, turn and river (check tool); unit test: every id of the sampled boards plus 200,000 random ids per (K, n) |
| G3 partition | derivation 3's bijection | every PLO4 board class (check tool); unit test: sampled boards |
| G4 coarsening | merged id constant under all 24 suit permutations of (H, B); the lossless canonical representative `RoundIndexer({K, n}).unindex(...)` has the same merged id as the original | 0 mismatches on random deals, every street, K = 4..6 |
| G5 lookup cost (§9.2 risk) | box, one thread, Release, under ~/gpusolver/.measure.lock, one run | PLO4: prepared lookup ≤ 100 ns per hand; whole board (all live hands) ≤ 200 ms (PL9's bound; target ≤ 20 ms); one ES traversal's index computations (fresh deal: flop, turn and river prepared cold, both seats looked up on each, i.e. plo_scope.md §4.1.3's six bucket computations) ≤ 750 ns, half of the 1.5 µs per traversal that also pays the deal, two evaluations and six table reads. PLO5 / PLO6 and 6-max (18 lookups) reported. The first pass's "from scratch ≤ 1 µs" per call was replaced in the review fix pass: at six calls per traversal it allowed 6 µs |
| G6 unchanged | full `ctest` on the box (linux-clang) | no existing test changes or fails |

## 7. Test plan

`tests/test_plo_merged.cpp` (globbed into `gpusolver_tests`, prefix `plo_merged_`), target under 10 s in total:

- `plo_merged_counts`: G1 / G1b from the ranker and the in-test Burnside, for K = 4..6 and n = 3..5.
- `plo_merged_brute_force_boards`: derivation 3 on about 40 boards (adversarial: monotone, two-tone, rainbow,
  paired and trips flops; turns 2+2, 2+1+1, 3+1, four-flush, paired; rivers with and without a three-flush,
  four- and five-flush, paired) and random ones, PLO4 every live hand, PLO5 on a few.
- `plo_merged_round_trip`: every local id of those boards.
- `plo_merged_round_trip_random`: 200,000 random global ids per (K, n), K = 4..6 (G2's unit-test part; the only
  round-trip coverage of PLO5 turn / river and PLO6).
- `plo_merged_suit_invariance_and_lossless_map`: G4.
- `plo_merged_examples`: hands that must merge (8c7c and 8d7c on a heart-spade flop; 9h and 9d on a spade turn)
  and must not (Ah vs Ac on AsKs7h: h is live); index(hole, board) = prepare(board).index(h); whole-board pass
  equals per-hand lookups; input validation throws, including `MergedBoard::local` on a hand of the wrong size,
  one overlapping the board, duplicate or invalid cards and a default-constructed board (checked in every build).
- `plo_merged_numbering_pinned`: the fingerprint of section 3.

`plo_merged_bench`: `--smoke` in CTest (seconds), `--counts K n`, `--roundtrip K n`, timing by default.

## 8. Results

### 8.1 What was built

| Item | Where |
|---|---|
| `MergedIndexer` (counts, offsets, `prepare`, `index`, `unindex`), `MergedBoard` (`local`, `index`, `rank_live`), `merged_indexer(K, n)` cache | `include/gpusolver/merged_index.hpp`, `src/core/merged_index.cpp` (gs_poker; `GS_POKER_HEADERS` / `SOURCES`, so the header and link checks cover it) |
| Independent references: naive key over the 24-permutation stabilizer, Burnside / Pólya count | `tests/merged_oracle.hpp` |
| Seven tests `plo_merged_*` (7.3 s in total on the loaded box; under ASan + UBSan at -O1 on the Mac the longest case is `plo_merged_round_trip` at 5.5 s, `plo_merged_round_trip_random` 3.2 s) | `tests/test_plo_merged.cpp` |
| Timing (incl. cold prepares and ES traversals), `--memory`, `--counts`, `--roundtrip`, `--smoke` (CTest `plo_merged_bench_smoke`, 0.8 s; 3.1 s on the loaded box after the fix pass added the ES rows) | `bench/plo_merged_bench.cpp` |
| Link check touches `merged_index.cpp` | `tests/core_link_check.cpp` |
| plo.md §3.6's `"merged"` line points here | `docs/design/plo.md` |

### 8.2 Counts (G1, G1b)

| | Flop | Turn | River | Total (u16 tables) |
|---|---:|---:|---:|---:|
| PLO4 | 150,111,949 | 338,747,110 | 831,758,499 | 1,320,617,558 (2.64 GB) |
| PLO5 | 1,193,164,583 | 1,990,430,299 | 3,749,037,578 | 6,932,632,460 (13.9 GB) |
| PLO6 | 7,927,364,302 | 9,988,569,877 | 14,470,208,324 | 32,386,142,503 (64.8 GB) |
| Signatures (any K) | 7 | 1,927 | 6,280 | |

- PLO4: the ranker's sum, the Burnside closed form (unit test), the brute-force enumeration (`--counts`, every
  board class and every live hand: 3.72e8 / 3.20e9 / 2.40e10 hands, 0 mismatches) and the scout's counts of
  plo_scope.md §5.1 are all equal. **G1 pass.**
- PLO5 and PLO6: ranker = Burnside for every street (unit test); PLO5 flop also by brute force (3.35e9 hands,
  0 mismatches). **G1b pass.** plo_scope.md §5.1's sampled PLO5 estimates were flop ≈ 1.18e9 (exact 1.19e9),
  turn ≈ 1.99e9 (exact 1.99e9) and river ≈ 2.94e9: the exact river is **3.75e9, 27% higher**, outside the stated
  ±10-20%, so PLO5 merged tables are 13.9 GB, not about 12 GB (PL13 sizing).
- The unit test also pins 75,543 canonical rivers without a three-flush (plo_scope.md §5.1) and 1,815 classes on
  AsKhQd2c3s (C(16, 4) − 5).

### 8.3 Partition, round trip, coarsening (G2-G4)

Box, `plo_merged_bench --counts --roundtrip --threads 4` (nice 10), 2026-12-10:

| Run | Result | Time |
|---|---|---:|
| PLO4 flop: bijection naive key ↔ local id on all 1,755 boards; `index(unindex(id)) == id` for all 150,111,949 ids | PASS, PASS | 5.3 s, 27.3 s |
| PLO4 turn: 16,432 boards; 338,747,110 ids | PASS, PASS | 39.9 s, 57.6 s |
| PLO4 river: 134,459 boards; 831,758,499 ids | PASS, PASS | 244.5 s, 126.0 s |
| PLO5 flop: 1,755 boards; 1,193,164,583 ids | PASS, PASS | 96.5 s, 306.4 s |

Unit tests: the bijection on 31 fixed and 12 random PLO4 boards plus four PLO5 / PLO6 boards; every id of those
boards and 200,000 random ids per (K, n) round-trip (G2's threshold; the first pass ran 30,000, raised in the
review fix pass); 1,500 random deals per (K, n) × 24 suit permutations give one
id, and the lossless `RoundIndexer({K, n})` canonical representative of each deal gets the same id (**G4 pass**,
0 mismatches). The numbering fingerprints (section 3) are equal on macOS (Apple clang) and Linux (clang).

### 8.4 Lookup cost (G5, plo_scope.md §9.2's risk)

`plo_merged_bench --boards 32 --seed 1`, box (Ryzen 7 9700X, linux-clang Release), one thread, one run under
~/gpusolver/.measure.lock, 2026-12-10 22:15, **load average 15** (other packages' builds and tests; the first
pass ran at 50). Release build with the precondition checks of section 8.7. "Warm" cycles the same 32 boards
20,000 times; "cold" prepares a fresh random board per call, as ES does; index() is from scratch (validation,
board class, prepare, local) on 4,096 random deals.

| Row | prepare ns warm | prepare ns cold | local ns (random order) | rank_live ns / hand | ms / board | index() ns | unindex ns |
|---|---:|---:|---:|---:|---:|---:|---:|
| PLO4 flop | 131 | 160 | 43.3 | 26.3 | 5.6 | 251 | 553 |
| PLO4 turn | 119 | 141 | 41.4 | 21.7 | 4.2 | 232 | 547 |
| PLO4 river | 111 | 163 | 40.4 | 20.3 | 3.6 | 257 | 902 |
| PLO5 flop | 130 | 156 | 45.1 | 26.2 | 50.0 | 190 | 426 |
| PLO5 turn | 73 | 86 | 39.3 | 16.2 | 27.7 | 182 | 446 |
| PLO5 river | 73 | 163 | 42.6 | 21.9 | 33.5 | 300 | 841 |
| PLO6 flop | 136 | 163 | 54.6 | 31.8 | 444.4 | 315 | 639 |
| PLO6 turn | 120 | 143 | 49.4 | 26.5 | 325.2 | 290 | 648 |
| PLO6 river | 106 | 177 | 33.7 | 23.6 | 253.7 | 268 | 649 |

The index computations of one ES traversal (200,000 fresh deals, each used once: the flop, turn and river
prepared cold, every seat looked up on each; ns per traversal, same run):

| Variant | 3 prepares only | HU: 2 seats, 6 lookups | 6-max: 6 seats, 18 lookups |
|---|---:|---:|---:|
| PLO4 | 383 | **948** | 1,526 |
| PLO5 | 480 | 972 | 1,719 |
| PLO6 | 404 | 1,043 | 2,179 |

- **Per hand and per board: pass** for PLO4 (local ≤ 43 ns against 100; whole board ≤ 5.6 ms against 200 ms and
  the 20 ms target). The browser side of plo_scope.md §9.2 is retired for PLO4; PLO5 fits the 200 ms bound
  (28-50 ms per board, reported, not gated); PLO6's whole board (10.7M-14.0M hands) takes 0.25-0.44 s, over it,
  which matches plo_scope.md §5.1 (PLO6 uses run-time features or board-local schemes, not these tables).
- **ES traversal: fail on the box** (PLO4 HU 948 ns against 750). The first pass said an ES deal pays "about
  0.1-0.6 µs per street for the board and 40 ns per seat" and called the risk retired; that statement is
  withdrawn: it used the warm prepare and did not add the streets up, and its gate (from scratch ≤ 1 µs per
  call) allowed 6 µs per traversal. Breakdown: three cold prepares 383 ns (about 130 ns each); the first lookup
  on a fresh board about 140 ns (its signature's tables are cold; likely the dependent chain signature →
  configuration key table → configuration), each further seat about 48 ns. 948 ns is 63% of the 1.5 µs per
  traversal that plo_scope.md §4.1.3 gives the deal, two Omaha evaluations (2 × 30 ns) and six bucket
  computations, before the six reads into the 2.64 GB tables (DRAM misses unless overlapped). A plausible HU
  traversal is then 1.7-2.3 µs, about 7.2-8.4 µs per SRP PL1 iteration instead of 6.8 (+6-24%): inside the ×3-10
  the plan already applies to its iteration times, so not a blocker, but **the ES side of §9.2 is quantified,
  not retired**. The Mac (Apple clang, no lock, not a gate figure) gives 231 / 464 / 866 ns for PLO4, which
  passes; the box's shared L3 under load is the likely difference, so the quiet-box rerun (section 8.6) decides
  the gate. PL8 follow-ups if it stays over: share the flop's slot analysis across the turn and river of one
  deal, keep a signature's configuration tables inside the signature object (one cold line instead of a chain),
  prefetch the signature in prepare, and overlap the table reads.

Construction of a cached indexer: 0.05 s for a river (134,459 board classes).

Memory per indexer, measured (`plo_merged_bench --memory`: the RSS growth of building each uncached indexer,
first thing in the process, construction's transient map included): river 17.0-17.1 MB on the box (19.5-19.8
MB on the Mac), turn 4.8-5.0 MB (5.7-6.0), flop 0.2 MB; all nine indexers about 66 MB on the box, 76 MB on the
Mac. The first pass's layout estimate (15 MB river, 7 MB turn) is replaced; the reviewer's macOS max-RSS
figure (19.1 MB river) agrees with the Mac row. Most of it is the 6,280 signatures × about 2.5 KB (the
dead-multiset tables) plus 12 B per board class (1.6 MB).

### 8.5 Full suite (G6)

Box, `ctest -j4` (linux-clang, Release, nice 10): **123/123 passed, 0 failed** (20 skipped with exit code 77 as on
main: generated-on-request MCCFR / equity / gs.abs fixtures and the schema validator), 790 s. No existing source,
test expectation or result changed (the only edits to existing files are the two library-list lines, the bench
target, one link-check line and plo.md's id-space line). The Mac built and ran the new sources standalone (Apple
clang, also under ASan + UBSan: 6/6); there is no GUI or Metal change, so no Mac app build was needed.

After the review fix pass (section 8.7): box `ctest -j4` (linux-clang, Release, nice 10, load average 15-30):
**123/123 passed, 0 failed**, the same 20 skipped, 463 s (`gpusolver_tests` 387 s, `plo_merged_bench_smoke` 3.1 s,
`gs_core_link_check` passes). The build is clean (no warnings). The Mac built the new sources standalone with
`-Wall -Wextra -Wpedantic` (clean) and ran the seven `plo_merged_*` cases under ASan + UBSan at -O1, with and
without `-DNDEBUG`: all pass.

### 8.6 Long runs (commands)

```sh
cd ~/gpusolver/wf/pl1m/build/linux-clang
# G1 / G2 / G3 (ran, section 8.3): per street, PLO4; PLO5 flop.
./bench/plo_merged_bench --counts --roundtrip --cards 4 --street river --threads 4
# Not run (follow-ups, each over 15 minutes on 4 threads): PLO5 turn / river brute force (2.8e10 / 2.0e11 hands)
# and round trips (2.0e9 / 3.7e9 ids).
./bench/plo_merged_bench --counts --roundtrip --cards 5 --street turn --threads 8
# Quiet-box timing (section 8.4 ran at load average 15; it decides G5's ES criterion); take the lock.
flock ~/gpusolver/.measure.lock ./bench/plo_merged_bench --boards 32 --seed 1
# Memory per indexer (no lock needed; section 8.4).
./bench/plo_merged_bench --memory
```

### 8.7 Review fix pass (2026-12-10)

An independent review found no correctness bug in the gated paths and five smaller issues, all confirmed and
fixed:

| Finding | Fix |
|---|---|
| The ES half of "§9.2 risk retired" did not add up (warm prepare, streets not summed; G5's from-scratch ≤ 1 µs per call allowed 6 µs per traversal) | G5's third criterion is now per ES traversal (section 6); the bench measures cold prepares and whole HU / 6-max traversals; section 8.4 restates the result (ES criterion fails on the loaded box, passes on the Mac; quantified, not retired) |
| G2's unit test ran 30,000 random ids per (K, n), the gate says 200,000 | `plo_merged_round_trip_random` runs 200,000 (1.4 s on the box, 3.2 s under ASan + UBSan on the Mac, under the fast subset's 8 s) |
| `MergedBoard::local` checked its precondition only with a debug assert: in Release a PLO5 hand on a PLO4 board read past the configuration table (ASan heap overflow), an overlapping hand returned another hand's id, a default-constructed board dereferenced null | Checked in every build: hand size, card < 52, distinct, disjoint from the board, board prepared; `std::invalid_argument` otherwise (also `rank_live` on an unprepared board). Tests in `plo_merged_examples_and_validation`; the Mac's `-DNDEBUG` ASan + UBSan build passes them. Cost: a few ns at most (PLO4 local 40-43 ns at load 15, against 38-43 ns at load 50 without the checks; not separately measured) |
| Memory was a layout estimate (15 MB river) | Measured (`--memory`): about 17 MB per river indexer on the box, 19.5 MB on the Mac (section 8.4) |
| Section 10 said the risk was retired for PLO4 and PLO5 | Section 10 now says what section 8.4 shows |

### 8.8 Quiet-box rerun (2026-12-11)

`bench/plo_merged_bench --boards 32 --seed 1` on main 297fb822 (linux-clang), box idle (load 0.49), measure lock,
one run. ns per traversal: 3 prepares only 257 / 258 / 258 (PLO4 / 5 / 6); heads-up (6 lookups) **509** / 547 /
578; 6-max (18 lookups) 897 / 1,015 / 1,110. PLO4 per-hand local lookup 29 - 31 ns, at most 4.2 ms per board;
PLO5 21 - 33 ms per board, PLO6 153 - 253 ms (reported, not gated). **G5 passes: 509 ns against the 750 ns
gate** (the loaded-box 948 ns of §8.7 was the load), so the §9.2 risk is retired for ES on PLO4 too.

## 9. Decisions for the user

1. **Board stays lossless** (section 2): the definition that reproduces the plan's counts. Merging dead board
   suits too would shrink turn and river tables but change the public board key.
2. **K = 4..6 only:** the flush-dead rule assumes exactly two hole cards play; hold'em (K = 2) is refused.
3. **The id numbering is a contract** once PL9 writes tables (section 3); pinned by `plo_merged_numbering_pinned`.
   PL9 should store `id_space = "merged"`, K, n and a numbering version (1) in the `gs.abs/1` header.

## 10. Risks and follow-ups

- Lookup cost (plo_scope.md §9.2): see section 8.4. Retired for the browser and per-hand lookups, PLO4 gated
  and PLO5 reported (not gated); the ES side is measured per traversal there, not retired by this package.
- Numbering drift: pinned (section 3).
- The definition is ours (the plan's reading of a commercial solver's documented concession); its strategic loss
  (card removal through dead-suit cards) is measured by PL10's Q5, not here.
- Not done here: PLO5 turn / river brute force and round trips (section 8.6; the Burnside count and sampled checks
  cover them); sharing the dead-multiset tables between signatures with equal caps (memory, about 17 MB per river
  indexer now); PLO6 whole-board speed (not a target); a faster ES path if the quiet-box rerun still misses
  750 ns (section 8.4's PL8 follow-ups).
