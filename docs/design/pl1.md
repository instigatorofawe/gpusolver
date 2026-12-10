# PL1: the Omaha core in gs_poker (with PL0, the PLO contracts)

Packages PL0 and PL1 of plo_scope.md §8.2, built 2026-12-09 on branch `wf/pl01` (from main at f24089c).
PL0 is the contract document docs/design/plo.md. PL1 is the K-card hand layer beside the hold'em one in
`gs_poker`: variants, the K-card hand space with colex u32 indices, the Omaha evaluator (pair table and
from-scratch path), two oracles, the rule traps and the PV0 count goldens (plo_scope.md §6). No hold'em
source changed; the full suite runs unchanged (§7).

## 1. What was built

| Item | Where |
|---|---|
| Variant and limit names (`Variant`, `BetLimit`, `VariantInfo`, `deck_seat_limit`), header-only | `include/gpusolver/variant.hpp` |
| `HoleCards` (sorted K-card hand), hand text, colex index / unrank, K = 2 colex ↔ combo permutation, `HandSpace` (K = 2..6: size, index, live hands, allocation-free `for_each_live`) | `include/gpusolver/hand_space.hpp`, `src/core/hand_space.cpp` |
| Omaha evaluator: `evaluate_omaha` (from scratch), `OmahaBoardEval` (pair table; `rank`, `rank_list`, `rank_all` over a whole space in nested colex order) | `include/gpusolver/omaha_eval.hpp`, `src/core/omaha_eval.cpp` |
| Independent oracle (own five-card evaluator, own must-use-two loop, a translator checked over all 2,598,960 five-card hands) | `tests/omaha_oracle.hpp` |
| Tests (16 `plo_*`, 1 new `poker_*`) | `tests/test_plo_core.cpp`, `tests/test_poker_core.cpp` |
| Throughput benchmark and the long PV0 checks (`--check`, `--distinct`), CTest smoke | `bench/plo_eval_bench.cpp` |
| Library lists (`GS_POKER_HEADERS` / `SOURCES`, so the gs_poker layering guard covers the new files); link check touches the new translation units | `CMakeLists.txt`, `tests/core_link_check.cpp` |
| Contracts (PL0) | `docs/design/plo.md` |

## 2. Hand space

`HoleCards` holds up to six cards ascending plus the count; its text is descending card order (`"AsAhKsKh"`,
plo.md §3.2). The index is the colex rank `Σ C(c_i, i)` (a compile-time 53 × 7 binomial table; C(52,6) fits a
u32). `colex_hand` inverts it with one downward scan over the cards (each position's card is below the
previous one). `HandSpace(K)` is two integers: K and C(52,K). It keeps no hand table, because PLO6's would be
20.4M hands (163 MB of masks); per-board hand lists come from `live_hands(dead)` or `for_each_live(dead, f)`,
which enumerates K-subsets of the live cards in colex order (raise the lowest position that can move, reset
the ones below it), so indices come out ascending without sorting. `colex2_to_combo` / `combo_to_colex2`
convert K = 2 colex to the hold'em combo order (PV1 needs it). `HandSpace::numbering()` is `"colex"` for every
K, hold'em included; the API's `hand_space.order` is the order of the arrays an engine wrote and is `"combo"`
for the hold'em engines (plo.md §3.3, §6.2), so it is never filled from the core class.

## 3. Evaluator

### 3.1 From scratch

`evaluate_omaha(hole, board)`: the board's C(n,3) triples as OMPEval hands (each carrying `Hand::empty()`, which
holds OMPEval's suit-counter offset), then every hole pair added to every triple: 60 / 100 / 150 five-card
evaluations for PLO4 / 5 / 6 on a river. For ES deals (a few hands per board, plo_scope.md §3.2).

### 3.2 Pair table and nested ranking

`OmahaBoardEval(board)` evaluates every live hole pair with every board triple (river: 1,081 × 10) and keeps the
best per pair in a symmetric **52 × 52** u16 matrix (5.4 KB) instead of plo_scope's 1,326-entry combo table:
a row per card makes the innermost loop of `rank_all` read K − 1 contiguous rows at consecutive low cards,
which vectorizes. Diagonal and board rows / columns are 0, and a 52-entry live mask zeroes dead hands without a
branch.

`rank_all(space, out)` writes every slot of the space in index order with nested loops (highest card
outermost): each level keeps the best pair entry among the cards chosen above it, so the innermost card costs
K − 1 lookups and a max; a board card at an outer level fills its whole subtree, C(c, L − 1) slots, with 0.
Templated on K = 2..6. `rank_list(hands, out)` is method B (C(K,2) lookups per hand, any order); `rank(h)`
one hand. Ranks are hand_eval's OMPEval scale, so `rank_category` and hold'em comparisons apply.

## 4. Tests (`gpusolver_tests plo_`, box: 12.5 s at load average 33)

| Test | Checks |
|---|---|
| `plo_variant_table` | names round-trip, case-sensitive; K, `exactly_two`, default limits; deck seat limits 23 / 11 / 9 / 7 |
| `plo_hole_cards_parse_and_text` | parsing (any order), canonical text, mask, rejections (duplicates, 7 cards, bad text, card 52); `HandSpace(1)` / `(7)` throw |
| `plo_hand_space_colex_bijection` | K = 2..5 exhaustive: `for_each_live(0)` yields indices 0, 1, 2, … with `hand(i)` and `index` inverse and cards ascending (2.9M hands); K = 6: both ends and 1,000,000 random indices round-trip, first / last hands, `index_of` on 10,000 random unsorted hands, rejections |
| `plo_hand_space_k2_combo_permutation` | colex ↔ combo is a bijection mapping the same card pair |
| `plo_hand_space_live_hands` | C(52 − n, K) live hands on random flops / turns / rivers for K = 2, 4, 5, 6 (§3.1 counts), each disjoint and ascending (PLO6 river: 10,737,573 enumerated) |
| `plo_eval_rule_traps` | 21 cases (§4.1) on both paths and the oracle, each equal to `evaluate_hand` of the five cards that must play, with the expected category; two cases show hold'em differs; dead pairs and hole cards on the board give 0; bad boards throw |
| `plo_eval_pair_table_vs_naive` | every PLO4 hand on 16 adversarial rivers, 5 turns, 6 flops, 40 random rivers and 8 random flops / turns: `rank_all` = `rank` = `rank(span)` = `evaluate_omaha`; dead slots 0; `rank_list` on a reversed third of the hands. 13.86M hands, 0 mismatches |
| `plo_eval_other_k_vs_naive` | K = 2, 3, 5, 6 on the 136-rank board and a random flop, turn and river: `rank_all` = `rank` for every live hand, = `evaluate_omaha` on every hand (K ≤ 3), every 7th (PLO5), every 53rd (PLO6) |
| `plo_eval_vs_independent_oracle` | the oracle's five-card order equals OMPEval's (7,462 classes); every PLO4 hand on the 16 adversarial rivers, plus 100,000 (PLO4) / 20,000 (PLO5, PLO6) random deals per street: 3.27M hands, 0 mismatches |
| `plo_eval_suit_permutation_invariance` | 3,000 deals (K = 4..6, every street) × 24 suit permutations, both paths |
| `plo_eval_distinct_ranks_per_river` | distinct pair-table values over all 134,459 canonical rivers weighted by orbit size (= all 2,598,960): max 136, mean 106.6981; 2c2d3c3d4c has 136 |
| `plo_counts_hand_table` | plo_scope.md §3.1's table for all four variants |
| `plo_counts_preflop_classes_exhaustive` | every PLO4 / PLO5 hand through the Waugh indexer [K]: 16,432 / 134,459 classes, each hit, counts = orbit sizes; K72r live classes 16,429 |
| `plo_counts_flop_symmetry` | six flops: Burnside over the flop's stabilizer = distinct [4,3] indices of the 211,876 hands; §3.4's ratios; Σ over the 1,755 canonical flops = 204,461,673 |
| `plo_counts_taxonomy_and_range_goldens` | 1,820 rank multisets; suit patterns 28,561 / 158,184 / 36,504 / 44,616 / 2,860; pairing 183,040 / 82,368 / 2,808 / 2,496 / 13; range goldens as predicates 6,961 / 6,768 / 864, the short pattern `QQ` = `QQ**` 6,961, and plo.md §4.1's precedence goldens (`AAA*:$ds` 0, `$ds!AA**:KK**` 858; the rejected groupings 6,961 and 36,498) |
| `poker_indexer_burnside_counts_k_card` | test_poker_core's generating-function Burnside count for the 18 K-card specs of plo_scope.md §3.4 = the table = `RoundIndexer` totals (test_canon.cpp already checked the table with its own Burnside code: now two oracles) |

### 4.1 Rule traps

Four-flush board with one suited hole card (no flush); two suited hole cards on a three-flush board (flush);
four suited hole cards with two on board (no flush); five straight cards on board (do not play); one
straight card in hand (no straight) and two (straight); wheel with two hole cards; board trips with a pocket
pair (full house) and without (trips, two hole kickers); board quads (trips), with a pocket pair (full house),
kings full beating twos full; three kings in hand and one on board (trips, not quads); quads with two hole
cards; three suited hole cards (the best two play); straight flush with two hole cards; royal flush on board
(a straight); four to a royal on board with one hole heart (straight) and two hole hearts (flush); quads
two-and-two; one ace in hand on a paired-ace board (trips, the second hole card kicks).

### 4.2 Plan numbers checked, and what differed

- Distinct ranks per river: max **136** and mean **106.6981** confirm plo_scope.md §3.2 (136, 106.7). But 136 is
  not one worst board: **715,128 of the 2,598,960 rivers (27.5%)** reach it (e.g. 6s5s5c2s2c);
  2c2d3c3d4c is one of them. Both the canonical sweep (test) and the raw sweep (`--distinct`, all boards
  enumerated, 11.5 s on 6 threads) agree. The u8 rank-group design is unaffected (136 < 256).
- Flop symmetry (§3.4, given as ratios): AsKh7d 211,876 classes (1.000×), AsAh7d 114,096 (1.857×), AsKs7h and
  Ts9s8h 112,049 (1.891×), AsKs7s 41,537 (5.101×), AsAhAd 43,761 (4.842×).
- Every other count of §3.1, §3.4 and PV0 (16,432; 204,461,673; 2,249,017,186; 19,569,128,722; PLO5 134,459;
  16,429; the taxonomy; the range goldens) matched exactly.

## 5. Measurements (`plo_eval_bench`, box, one thread, one run)

Ryzen 7 9700X, Release (`linux-clang`, `-march=native`), 64 random rivers, seed 1. **The box was heavily
loaded (load average 77 on 16 threads**, other agents' builds and a validation job), so absolute numbers are
high by an unknown factor (the from-scratch path is about 3× the plan's Mac figure); the ratios between rows
are the useful part. A quiet rerun is one command (§6).

| Row | PLO4 | PLO5 | PLO6 |
|---|---:|---:|---:|
| Pair table build per river | 18.4 µs (plan, Mac: 5.1-5.4) | | |
| A: `evaluate_omaha` from scratch, ns per hand | 99.3 (plan 30.2) | 158.1 (62.7) | 217.9 (185) |
| B: pair table, hand list in random order, ns per hand | 6.43 (+0.21 build) (plan 2.55) | 8.76 (4.58) | 11.65 (7.19) |
| C: `rank_all`, ns per live hand (per slot) | **0.60** (0.39) (plan 0.78) | 0.85 (0.50) (1.11) | 1.08 (0.57) (1.40) |
| C: ms per board (whole space) | 0.11 | 1.30 | 11.6 |
| Hold'em 7-card `BoardEval::rank_all`, ns per hand | 2.05 (MC2, quiet box: 1.89) | | |

Method C beats the plan's figures even under load (the 52 × 52 row layout vectorizes the inner loop); B and A
are 2-3× the plan, consistent with the load and with B's random access. Ranking all PLO4 hands on one river
takes 0.11 ms. plo_scope.md sets no gate for the evaluator; none is added.

## 6. Long runs (commands; the first two were run, the third is for a quiet box)

```sh
cd ~/gpusolver/wf/pl01
# PV0 evaluator check (plo_scope.md §6): every PLO4 hand on 1,000 random rivers (1.78e8 hands) through
# rank_all, evaluate_omaha and the independent oracle, then 1e8 random (hand, river) deals.
build/bench/plo_eval_bench --check --boards 1000 --pairs 100000000 --threads 6 --seed 1
#   ran 2026-12-09: 178,365,000 hands 0 mismatches (74 s), 1e8 deals 0 mismatches (159 s), PASS, 233 s, 6 threads
# Distinct pair-table ranks over all 2,598,960 rivers (raw enumeration).
build/bench/plo_eval_bench --distinct --threads 6
#   ran: max 136 on 715,128 boards (e.g. 6s5s5c2s2c), mean 106.6981, 11.5 s
# Throughput on a quiet box (the §5 table was measured at load average 77); take ~/gpusolver/.measure.lock.
build/bench/plo_eval_bench --boards 64 --seed 1
```

CTest adds `plo_eval_bench_check_smoke` (2 boards, 20,000 deals, 2 threads).

## 7. Hold'em unchanged

No existing source, header or test expectation changed: the new files are additions to `gs_poker` (and the
link check and the gs_poker header guard cover them). Full `ctest -j4` on the box: §9.

## 8. Deviations from the plan

1. **`HandSpace` holds no hand list, masks or subset ids** (plo_scope.md §4.3 lists them). Lists are made per
   board on demand (PLO6's full table would be 163 MB); subset ids are card-removal data and belong to PL4's
   terminal kernels.
2. **`BetLimit` lives in gs_poker** (`variant.hpp`), not in `TreeConfig` (§2.3 named it there): one definition
   for the spot reader, the tree builder (PL3) and the MCCFR `GameVariant` (PL8). PL3 uses it.
3. **Pair table as a 52 × 52 matrix** rather than 1,326 entries indexed by `combo_index` (§3.2): same data,
   row access for the nested loops.
4. **Not in PL1 (PV0 items that need PL2):** hand-vs-hand exact equity over C(44,5) boards against an external
   oracle, eq(a vs b) + eq(b vs a) = 1, and the range grammar itself (its goldens are checked here as
   predicates). The merged-index counts and ranker are PL1m.
5. **K-generic Burnside / indexer counts** were already in test_canon.cpp (E14 tested all 18 PLO4/5/6 specs and
   PLO6 preflop exhaustively); PL1 added the second Burnside implementation's rows, the exhaustive PLO4 / PLO5
   preflop orbits and the per-flop Burnside checks rather than repeating E14's.
6. The PV0 random-pairs check compares the from-scratch path with the oracle on all 1e8 deals and the pair table
   on one deal in 64 (building a table per deal costs 18 µs); the pair table is checked exhaustively on the
   1,000 boards.

## 9. Full suite

Box, `ctest -j4` in `build/` (linux-clang, Release): **104/104 passed, 0 failed** (20 of them skipped with exit code 77: MCCFR validation tests whose equity tables are generated only on request, and the schema validator without Python jsonschema; unrelated to this package), 758 s at load average 75-86. `gpusolver_tests` 750.6 s (includes the 16 `plo_*` tests, about 13 s), `gs_core_header_check_gs_poker` and `gs_core_link_check` pass with the new files, `plo_eval_bench_check_smoke` 1.1 s.

## 10. Deferred (not in PL1)

| Item | Goes to | Note |
|---|---|---|
| PV0 exact hand-vs-hand equity (e.g. AsAhKsKh vs 9c8d7c6d over C(44,5) boards) against an external oracle, and eq(a vs b) + eq(b vs a) = 1 | PL2 | needs PL2's equity service (plo.md §6.4); plo.md §7 row "hand-vs-hand equity" is open. **Done by PL2** (pl2.md §5.3) |
| The PLO range parser (plo.md §4); its goldens and macro counts are checked here only as predicates on the hand table | PL2 | PL2 parses the same expressions and must reproduce the predicate counts. **Done by PL2** (pl2.md §2.5) |
| `HandSpace` hand lists, card masks and subset ids (plo_scope.md §4.3's runtime `HandSpace`) | PL4 | §8.1: lists are per board on demand; subset ids belong to the terminal kernels |
| Quiet-box throughput rerun of §5 (under ~/gpusolver/.measure.lock) | before PL4k sets its gate | §5's figures are from one run at load average 77 |
| A Mac build of the new files | next Mac build | only the box (linux-clang) built PL1 |

## 11. Open questions

1. The five contract choices in plo.md §8 (spot-key-preserving `limit` normalization, `@w` weights, dense
   u16 range blobs, `max` under no-limit, file `game` names) need the user's yes or no before PL2 / PL3 / PL5.
2. 136 distinct ranks is the common case on paired low boards (27.5% of rivers), not an outlier; PL4's u8
   rank groups are still lossless, but anything sized "for the worst board" should plan for 136 everywhere.
3. A quiet-box throughput run (§6) would replace §5's loaded numbers; PL4k's gate should be set from it.
