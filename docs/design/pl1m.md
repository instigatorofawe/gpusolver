# PL1m: the flush-dead merged indexer for Omaha

Package PL1m of plo_scope.md §8.2, built 2026-12-10 on branch `pl/pl1m` (from main at 4f6b00e). It adds a
ranking function for plo_scope.md §5.1's flush-dead merged (hand, board) classes, the class space PL9's bucket
tables (`gs.abs/1`) are indexed by. plo.md §3.6 names the id space `"merged"`; this document is its contract.
No existing source changes; hold'em and the PL1 Omaha core are untouched.

Status: **design** (sections 1-7); results are added in section 8 once the code runs.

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
| G5 lookup cost (§9.2 risk) | box, one thread, Release, under ~/gpusolver/.measure.lock, one run | PLO4: prepared lookup ≤ 100 ns per hand; whole board (all live hands) ≤ 200 ms (PL9's bound; target ≤ 20 ms); from scratch (board + hand, ES-style) ≤ 1 µs. PLO5 / PLO6 reported |
| G6 unchanged | full `ctest` on the box (linux-clang) | no existing test changes or fails |

## 7. Test plan

`tests/test_plo_merged.cpp` (globbed into `gpusolver_tests`, prefix `plo_merged_`), target under 10 s in total:

- `plo_merged_counts`: G1 / G1b from the ranker and the in-test Burnside, for K = 4..6 and n = 3..5.
- `plo_merged_brute_force_boards`: derivation 3 on about 40 boards (adversarial: monotone, two-tone, rainbow,
  paired and trips flops; turns 2+2, 2+1+1, 3+1, four-flush, paired; rivers with and without a three-flush,
  four- and five-flush, paired) and random ones, PLO4 every live hand, PLO5 on a few.
- `plo_merged_round_trip`: every local id of those boards, and random global ids, K = 4..6.
- `plo_merged_suit_invariance_and_lossless_map`: G4.
- `plo_merged_examples`: hands that must merge (8c7c and 8d7c on a heart-spade flop; 9h and 9d on a spade turn)
  and must not (Ah vs Ac on AsKs7h: h is live); index(hole, board) = prepare(board).index(h); whole-board pass
  equals per-hand lookups; input validation throws.
- `plo_merged_numbering_pinned`: the fingerprint of section 3.

`plo_merged_bench`: `--smoke` in CTest (seconds), `--counts K n`, `--roundtrip K n`, timing by default.

## 8. Results

(pending)

## 9. Decisions for the user

1. Board stays lossless (section 2): the definition that reproduces the plan's counts.
2. K = 4..6 only: the flush-dead rule assumes exactly two hole cards play; hold'em (K = 2) is refused.
3. The id numbering is a contract once PL9 writes tables (section 3); it is pinned by a test.

## 10. Risks

- Lookup cost (plo_scope.md §9.2): measured by G5.
- Numbering drift: pinned (section 3).
- The definition is ours (the plan's reading of a commercial solver's documented concession); its strategic loss
  (card removal through dead-suit cards) is measured by PL10's Q5, not here.
