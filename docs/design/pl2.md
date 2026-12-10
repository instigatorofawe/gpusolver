# PL2: PLO ranges, taxonomy and categories, equity

Package PL2 of the PLO roadmap (plo_scope.md §8.2; contracts plo.md §4 and §6.4; takes over pl1.md §10's first
two rows). Built 2026-12-09 on branch `wf/pl2`, on the box (linux-clang, `-j6`). Everything is in gs_poker
(K-generic where it was cheap; PLO4 is the tested case), with a C1-additive facade in gpusolver_api and two
isolver commands.

## 1. What was built

| Part | Where | Section |
|---|---|---|
| Range parser, diagnostics, evaluation to per-hand weights | `plo_range.hpp/.cpp` | §2 |
| Top-% rankings (`plo4_eq_v1`, 16,432 classes) | `plo_ranking.hpp/.cpp`, `plo_ranking_data.cpp` | §3 |
| Preflop shape, per-board made categories, draw flags, nut rank | `plo_taxonomy.hpp/.cpp` | §4 |
| Exact equity (hands) and seeded Monte Carlo equity (ranges) | `plo_equity.hpp/.cpp` | §5 |
| Benchmarks, long PV0 check, ranking generator | `bench/plo_equity_bench.cpp` | §6 |
| API: `parse_hand_range`, `count_hands`, `hand_text` / `hand_index`, `equity`, `equity_mc`; `HandSpace` | `api/poker.hpp`, `api/types.hpp`, `src/api/plo_poker.cpp` | §7 |
| CLI: `isolver equity`, `isolver range count` | `tools/isolver/cmd_equity.cpp`, `cmd_range.cpp` | §8 |

Hold'em is untouched: `range.hpp`'s parser, the evaluators and every hold'em engine are unchanged (no existing
file in src/core changed; the API and CLI changes are additions). The full suite passes (§9).

## 2. Range grammar

### 2.1 The syntax check

plo.md §4 asked PL2 to check every operator and macro name against the published syntax of the odds-calculator
family plo_scope.md §3.5 names. The original tool's syntax page did not answer on 2026-12-09 (connection
refused); a public equity calculator that documents the same generic syntax did, and its page was used. What it
settled:

| Item | Published | plo.md §4 (PL0) | PL2 |
|---|---|---|---|
| Union, intersection, exclusion | `,` `:` `!`; `:` and `!` at one level, left to right; `( )` | same | same |
| Padding | short patterns topped off with wildcards | same | same |
| Suit variables | `w x y z`, distinct, and different from suits named explicitly in the pattern (`ssxx` = two spades and two of one other suit) | `w x y z`, distinct | published rule |
| Rank variables | `R O N P` (not `A K Q J T`), distinct, different from ranks named explicitly (`AARR` = aces plus another pair) | absent | added |
| A suit alone | a card of that suit (`ss**`) | absent | added |
| Rank sets | `[A,K,Q,J]`, `[A-T]` | `[AKQ]`, `[A-T]` | both spellings (commas optional) |
| `$ds` / `$ss` | double-suited `xxyy` / single-suited `xxyz` | same names | same |
| `$np` | no pair (`!RR`) | same | same |
| `$s` / `$o` | hold'em suited / offsuit | absent | not supported: error with a hint (§2.4) |
| Rundowns | `$0G`, `$1G`, `$2G` style | absent | `$0g` `$1g` `$2g` (§2.3) |
| Glued macro | `AA$ds` = `AA:$ds`, `15%$np` | absent | added |
| Weights | `@50` = 50 % (a percentage) | `@0.5` (a fraction) | **published: percent** (§2.3) |
| Top-% | `10%`, `5%-15%`, and a ranking name glued on (`15%6h` in the published family) | `top15%`, `top15%:plo4_eq_v1` | **published shape**: `15%`, `5%-15%`, `15%plo4_eq_v1` |
| `+` | "or better" in some calculators | absent | an error (§2.4) |

`$r` (rainbow), `$1p` (exactly one pair) and `$2p` (two pair) are not in the published list; they are kept from
plo.md §4.1 as our own macros, with the expansions in §2.3.

The top-% open item (plo.md §4.1's `top15%:plo4_eq_v1` used `:`, which is intersection) is settled by the
published shape: the ranking name is glued to the percentage, `15%plo4_eq_v1`, and `15%:$ds` is an ordinary
intersection of `15%` with `$ds`.

### 2.2 Grammar

```
union    = inter { "," inter }
inter    = postfix { (":" | "!") postfix }          left to right, one level
postfix  = primary [ "@" number [ "%" ] ]
primary  = "!" primary                              every hand except
         | "(" union ")" { macro }
         | base { macro }                           a glued macro intersects: AA$ds
base     = percent | macro | pattern
percent  = number "%" [ "-" number "%" ] [ ranking ]      15%, 5%-15%, 15%plo4_eq_v1
pattern  = spec { spec }                            1 to K specs; padded with *
spec     = (rank | "[" set "]" | rankvar | "*") [ suit | suitvar ]  |  suit | suitvar
```

Whitespace is allowed between tokens, not inside a pattern (`AA **` is an error: "expected , : ! or @ before
'*'"). Macro names are case-insensitive (`$DS`); ranks are upper case (`a` is an error with a hint) and suits
lower case.

### 2.3 Semantics

- **Matching** (plo.md §4.1): a hand matches a pattern if the pattern's specs can be given **distinct** cards of
  the hand, each matching, with consistent variable bindings. The matcher orders specs by selectivity (explicit
  cards, then ranks with suits, ..., wildcards) and backtracks over the hand's cards and the variable bindings.
- **Macros**: `$np` = `!RR`, `$1p` = `RR!RRR!RROO`, `$2p` = `RROO!RRR`; `$0g` / `$1g` / `$2g` are rundowns: K
  different ranks spanning K − 1 + g ranks, the ace high only (`AKQJ` and `6543` are `$0g`, `A532` is not a
  rundown). The suit macros `$r`, `$ss`, `$ds` are the hand's suit class (`hand_shape(h).suits`, §4.1), so they
  are exclusive for every K and agree with the `suits` group key: `$r` no two cards of a suit, `$ss` exactly one
  suit with two cards, `$ds` exactly two, every other card in a suit of its own. PLO4: `wxyz`, `xxyz`, `xxyy`;
  PLO5: `$ss` = `xxyzw` (685,464 hands), `$ds` = `xxyyz` (949,104); PLO6: `$ds` = `xxyyzw` (6,169,176; the
  2-2-2 hands are triple-suited, not `$ds`). Where a class cannot occur the macro is an error ("$r is not defined
  for PLO5 hands"; `$r` for PLO5 / PLO6, `$ss` for PLO6, all three for hold'em). The first build padded the
  PLO4 expansions (`$ss` = `xxyz*` for PLO5), which made `$ss` and `$ds` overlap for K > 4 (review, §13).
- **Weights** are percentages 0..100: `AA@50`, `(AA,KK)@25`; a term's hands get weight w / 100 (default 1). A
  value between 0 and 1 gets a warning ("@0.5 is a weight of 0.5%; weights are percentages (@50 is half)"),
  since it was probably written as a fraction. Combination: in a union the **last** term that matches a hand sets
  its weight (as range.hpp); an intersection multiplies the two weights; an exclusion keeps the left weight; a
  weight on a group replaces its members' weights.
- **Top-%** (§3): whole classes of the ranking, best first, while their hands add up to at most p % of all hands;
  `5%-15%` is the top 15 % without the top 5 %. `15%` uses the variant's default ranking (`plo4_eq_v1` for PLO4);
  there is none for PLO5 / PLO6 yet, and `15%` there is an error.
- **Evaluation**: `evaluate(out)` fills a dense f32 array over the colex hand space (PLO4: 270,725 × 4 B); for
  PLO5 / PLO6 `for_each` streams (index, hand, weight) of the matched hands, so no dense array is needed. Both
  return the matched count, the weighted count and the warnings. Hands blocked by a board are not dropped here
  (plo.md §4.2: spot checks do that).
- **Normalized text**: `normalized()` prints the expression with explicit padding (`AA` → `AA**`), the default
  ranking named (`15%` → `15%plo4_eq_v1`), lower-case macro names, sets descending with runs of three or more as
  ranges (`[A,K,Q,J,T,5,4]` → `[A-T,5,4]`), numbers as the shortest plain decimal that reads back as the same
  double (`@0.0001`, never `1e-04`, which the grammar does not read), and parentheses only where the precedence
  needs them. It parses back to the same weights and the same text (tested, small weights and percentages
  included).

### 2.4 Diagnostics

Every diagnostic carries a byte offset and length into the text. Errors throw `PloRangeError`; warnings come
with the result.

| Condition | Message |
|---|---|
| a hold'em suitedness token | "AKs is a hold'em hand; did you mean AK**?" |
| too many cards | "AAKKQ has 5 cards; PLO4 hands have 4" |
| a card twice | "As appears twice" |
| unknown macro | "unknown macro $xyz" (`$s` / `$o` add "($s and $o are hold'em macros; write xx or xy)") |
| weight out of range | "weight 150 is outside 0 to 100" |
| percentage out of range | "150% is above 100%" |
| unknown ranking | "unknown ranking plo4_foo" |
| no ranking for the variant | "there is no ranking of PLO5 hands for top-% ranges" |
| grouping | "missing ) for this (", "unmatched )", "empty parentheses", "missing ] for this [" |
| syntax | "expected , : ! or @ before 'K'", "expected a hand pattern, found '#'", "expected a hand pattern at the end", "the range is empty" (no text) |
| lower-case rank | "ranks are upper case: write A" |
| `+` | "+ (or better) is not supported in PLO4 ranges; list the hands" |
| `-` outside brackets | "rank ranges go in brackets: [A-T]" |
| empty result (API / CLI) | "the range matches no hands" |
| (warning) a term or pattern that matches nothing | "KKKK* matches no hands" (once: a weighted pattern term such as `AxAx@50` warns for `AxAx` only) |
| (warning) a weight below 1 | see §2.3 |

### 2.5 Goldens

Through the parser now (PL1 checked them as predicates, pl1.md §4): `AA**` 6,961; `AA**!AAA*` 6,768;
`AA**!AAA*:$ds` 864; `AAA*:$ds` 0; `$ds!AA**:KK**` 858 and `$ds!(AA**:KK**)` 36,498; `AA` = `AA**`. Macros: `$ds`
36,504, `$ss` 158,184, `$r` 28,561, `$np` 183,040, `$1p` 82,368, `$2p` 2,808, `RRR` 2,509, `RRRR` 13, each also
checked hand by hand against a predicate on the hand's suit or rank pattern; the macro sets also equal the
taxonomy's (§4.1) sets. PLO5 `$ss` 685,464 and `$ds` 949,104 (hand by hand), PLO6 `$ds` 6,169,176; `$ss:$ds`,
`$r:$ss` and `$r:$ds` are empty.

## 3. Top-% rankings

`plo4_eq_v1`: the 16,432 PLO4 preflop classes (`RoundIndexer({4})`, plo.md §3.6) ordered by Monte Carlo equity
against one random hand, best first, ties by class id. Generated on the box by `plo_equity_bench --ranking`
with 100,000 deals per class (each class's representative hand, its own seed derived from 20261209 and the class
id): 102.9 s on 6 threads at load average about 45. The largest standard error is 0.0016; classes closer than
that are ordered by noise, which matters only at the edges of a band. Best `AdAcTdTc` 0.7195, then `AAJJds`,
`AAQQds`, `AA55ds`; worst `2222` 0.0919. (`AAKKds` is 0.707 against a random hand, below `AATTds`: the straight
cards matter more than the second pair against one random hand.)

The order is compiled into gs_poker (`src/core/plo_ranking_data.cpp`, 16,432 u16, about 32 KB of code). A build
without it (the data file's count 0) has no ranking, and top-% ranges are an error ("this build has no ranking
plo4_eq_v1 for top-% ranges"); the tests skip their top-% checks then. Names enter spot keys through the range
text, so a regenerated order needs a new name (`plo4_eq_v2`), never a rewrite of `plo4_eq_v1`. The generator
enforces it: `--ranking OUT.cpp` needs `--name NAME`, refuses `plo4_eq_v1`, any ranking the build has, a name
outside `[a-z][a-z0-9_]*`, and an `OUT.cpp` that exists (it opens the file create-only), all before any work; it
writes the order as `gs::detail::ranking_NAME::{kOrder, kCount, kSamples, kSeed}`, and registering the new
ranking (plo_ranking.cpp's `rankings()`, gs_poker's sources) is a reviewed manual step. CTest
`plo_equity_bench_ranking_*` checks the four refusals.

`1%` = 2,706 hands (the classes up to 2,707.25), `15%` = 40,590 hands of 270,725 (14.99 %), `5%-15%` = 27,066.

## 4. Taxonomy and per-board categories

### 4.1 Preflop shape

`hand_shape(h)`: `pair` (no pair / one pair / two pair / trips / quads, by the largest rank count), `suits`
(by the sorted suit counts c1 ≥ c2 ≥ c3: rainbow c1 = 1; single-suited c1 = 2, c2 < 2; double-suited c1 = c2 = 2,
c3 < 2; three of a suit c1 = 3; monotone c1 ≥ 4; triple-suited c1 = c2 = c3 = 2, PLO6 only, id 5), `high`,
`second`, `gaps` (rundowns, as `$0g`..), `broadways` (cards T or higher). These are the group keys of plo.md §6.3
that need no board; the iso key is `preflop_class` (plo_ranking.hpp). Counts over PLO4 match PV0's taxonomy
(plo_scope.md §6) and the macros (§2.5).

### 4.2 Made categories (scheme `plo/1`)

`OmahaBoardClassifier(board)` (3 to 5 cards) evaluates every live hole pair with every board triple once (the
pair table of omaha_eval.hpp plus the argmax triple), so a hand's category is that of the hole pair that makes its
best hand: what those two hole cards make with three board cards. Ids are stable (stored values):

high_card 0, board_pair 1, low_pair 2, underpair 3, second_pair 4, pp_below_top_pair 5, top_pair 6, overpair 7,
two_pair_board 8, two_pair 9, top_two_pair 10, board_trips 11, trips 12, set 13, top_set 14, straight 15,
nut_straight 16, flush 17, nut_flush 18, full_house 19, quads 20, straight_flush 21.

"Board" categories cover the Omaha cases where the board's pair or trips is part of the best five (a hand with no
pair of its own on a paired board is `board_pair`).

The nut notions count **card removal**: a value beats the hand only if two hole cards the hand does not hold
make it with the board. `nut_rank` is the number of distinct values above the hand's that such a pair makes
(0 = the nuts, and the `nuts` flag is `nut_rank == 0`); `nut_straight` / `nut_flush` mean no such pair makes a
higher straight / flush with any board triple (kickers count). So `As3s` on `Ts9s8s2d` is `nut_flush`: every
better flush (`AsKs`, `AsQs`, ...) needs the A♠ it holds, while `Ks3s` there is `flush`. On `Ks7s2s4d`, where
no straight flush or full house is possible, `As3s9c8d` is `nut_flush` with `nut_rank` 0 and the nuts flag
(the first build ignored the hand's own cards and called it a plain flush with `nut_rank` 8; review, §13). A
PLO5 hand holding all four jacks with a 7 on `Ts9h8c` has the nut straight, since `QJ` needs a jack.
`nut_value()` and `values()` stay board-level (what any hand could have). Cost: per value the classifier keeps
the pairs that make it and a greedy matching size (a hand blocks a value only if it holds a card of each matched
pair, so values with a matching above K never need a check), and files each value under the cards of its first
pair; a hand checks only the values filed under its own cards. The brute-force test recomputes all three
notions from the definition (every pair disjoint from the hand).

### 4.3 Draws

Flop and turn only, and only below what the draw makes. Flags: flush draw (the board has exactly two of a suit
and the hand at least two), nut flush draw (it holds that suit's highest rank not on the board), backdoor flush
(flop, one board card of a suit, two in the hand), gutshot / open-ended / wrap (one / two / three or more **out
ranks**: ranks one card of which completes a straight with two hole cards and three board cards; an out rank
counts only while an unseen card of it exists), nut flush blocker (any street), nuts. `straight_outs` counts the
unseen cards of the out ranks. The exclusive draw class takes the first that holds of combo (flush draw plus a
straight draw), nut flush draw, flush draw, wrap, open-ended, gutshot, backdoor, none.

The test (`plo_taxonomy_vs_brute_force`) recomputes categories from the definitions above with the independent
oracle's five-card keys, and draws by enumerating the next card: 22 hand-picked boards (straight flush, board
quads, four to a straight, four-flushes, wheels, paired and trips boards) and 9 random ones, a fixed stride of the
PLO4 hands on each (every 5th to 17th hand), and two PLO5 boards.

## 5. Equity

### 5.1 Exact

`exact_equity(variant, hands, board, threads)`: 2 to 10 hands, every runout, Omaha showdown for plo4/5/6, best
five of seven for hold'em. Integer counts: `share[i] / denominator` with denominator = boards × lcm(1..N), so
equities are exact fractions, eq(a vs b) + eq(b vs a) = 1 exactly, and the count does not depend on the thread
count (runouts are split by their first card). AsAhKsKh vs 9c8d7c6d preflop: 1,304,560 / 2,172,016 = 0.600622
over C(44,5) = 1,086,008 boards, no ties.

### 5.2 Monte Carlo

`mc_equity(variant, ranges, board, samples, seed, threads)`: each player is a weighted list of hands (a single
hand is a list of one; an **empty list is a random hand**, dealt from the remaining deck). A sample draws a hand
per ranged player from a Vose alias table, rejects the deal if two hands or a hand and the board share a card,
deals the random players, completes the board and scores ties split. Samples run in fixed chunks of 65,536, each
with its own splitmix64 generator from (seed, chunk), and the chunks are summed in order: the same bits for any
thread count. The standard error is the sample standard deviation / √samples. A deal that keeps being rejected
(1,000 × chunk + 100,000 attempts) stops with `PloDealError` (a `std::runtime_error` of its own type): ranges
that cannot be dealt together.

### 5.3 PV0

| Check | Result |
|---|---|
| Independent oracle (tests/omaha_oracle.hpp's five-card evaluator and must-use-two loop, its own recursive runout enumeration) | equal counts on AsAhKsKh vs 9c8d7c6d preflop; 12 adversarial cases at 1 and 3 threads (mirror hands and ties, board trips and quads, four straight cards and a four-flush on board, 3- and 4-way, PLO5, PLO6, two hold'em); 36 random PLO4 / PLO5 deals on flop, turn and river with 2 or 3 players; AsAh vs KdKc preflop hold'em (CI) |
| eq(a vs b) + eq(b vs a) = 1, player permutation, suit-permutation invariance | 40 random deals, flop to river, 2 and 3 players (CI) |
| External oracle: PHEvaluator (Apache-2.0, `pip install phevaluator` in a venv on the box) through `tools/plo_oracle/pv0_external.py` against `isolver equity --json` | AsAhKsKh vs 9c8d7c6d preflop (1,086,008 boards) plus 20 random flop / turn / river deals and 4 adversarial ones: **25 cases, 0 mismatches** (run once, 2026-12-09) |
| `plo_equity_bench --check --matchups 2` (preflop matchups plus 100 flop / turn deals vs the oracle) | 0 mismatches, 2,215,016 boards, 3.5 s |
| Monte Carlo vs exact (hand vs hand, hand vs range, range vs range, random hand vs the full range) | within 4 SE (CI) |

The external check is not in CI (it needs a Python package); §10 has the command.

## 6. Benchmarks

`plo_equity_bench --threads 6` on the box (Zen 5, linux-clang Release), one run at load average about 50 with other
jobs on the machine, so the figures are low-side. plo_scope.md sets no gate for PL2; this is a report.

| Measure | 1 thread | 6 threads |
|---|---|---|
| Exact HU preflop, AAKKds vs 9876ds (1,086,008 boards) | 0.193 s, 5.6 M boards/s | 0.062 s, 17.6 M boards/s |
| Exact HU flop (400 random flops, 820 boards each) | 0.152 ms per flop | |
| MC hand vs hand, preflop | 4.7 M samples/s | 13.7 M samples/s |
| MC hand vs random, preflop | 4.4 M samples/s | 13.1 M samples/s |
| MC hand vs a 21,031-hand range (2.6 deals per sample) | 4.0 M samples/s | 11.8 M samples/s |
| MC range vs range on Ks9h4c (1.4 deals per sample) | 2.1 M samples/s | 12.2 M samples/s |
| Range parse | 0.01-0.05 ms | |
| Range evaluate over all 270,725 PLO4 hands | 6 ms (`AA**`) to 54 ms (`RROO,AxKx**,$0g:$ds`) | |
| Categories, all 270,725 hands: flop / turn / river | 12.8 / 12.3 / 5.8 ms (47 / 45 / 22 ns per hand); classifier build 0.07-0.14 ms. With card removal in the nut notions (§13): 19.5 / 18.5 / 10.2 ms (72 / 68 / 38 ns per hand), build 0.10-0.17 ms (one run, load average 25-40) | |

plo.md §6.3's query budget (16 ms per PLO4 flop query after warm caches) holds the category pass only as a
per-board cache (it is one: categories are built once per board, about 20 ms with card removal); range evaluation
of a heavy filter (35-55 ms) does not, and PL6 should cache a filter's weights per expression (or match per
preflop class: matching depends only on the hand, so 16,432 class tests instead of 270,725 would do for
suit-symmetric expressions). Not needed by PL2.

## 7. API (C1 additive)

types.hpp: `U32Vec`, `U64Vec`, and `HandSpace{variant, cards, count, order}` as plo.md §6.2. poker.hpp:

- `parse_hand_range(variant, text)` → `HandRangeParse` as plo.md §4.5 (dense weights for plo4, ascending
  `hands` + `weights` for plo5 / plo6), plus `hands_matched` and `diagnostics` (`HandRangeDiagnostic{severity,
  offset, length, message}`) at the end. Errors are `kParseError` with `Status.location` = the byte offset as
  decimal text; a range with no hands is `kParseError` too; `nlhe` is `kInvalidArgument` (hold'em uses
  `parse_range`).
- `count_hands(variant, expr)` → `HandCount{status, hands, weighted, normalized, diagnostics}`; an empty result is
  ok with the error in `diagnostics` (a count of 0 is an answer).
- `hand_text(variant, index)` / `hand_index(variant, text)` → `HandText{status, text, index}` (plo.md §6.4).
- `equity(variant, hands, board)` → `HandEquity{status, exact, boards, attempts, equity, se, share,
  denominator, wins, ties}`: exact, all cores; plo4/5/6 and nlhe; locations `hands/<i>` and `board`.
- `equity_mc(variant, ranges, board, samples, seed, threads)`: PLO syntax for plo*, hold'em syntax for nlhe, `*`
  (or any range of every hand at weight 1) is a random hand; `kParseError` at `ranges/<i>`, `kInvalidArgument`
  at `ranges` for ranges that cannot be dealt together (`PloDealError` only); any other exception (a thread that
  cannot start, `std::system_error`) is `kInternal` with its message. A player that is one hand of the variant
  (`AsAhKsKhQsQh`) is taken as a list of one, and an expression that normalizes to K wildcards (`*`, `**`,
  `( ** )`) as a random hand, both before any scan of the hand space (the first build listed all 20.4 M PLO6
  hands for `*`: 382 MB and 1.4 s).

All `noexcept` (the noexcept check passes), any thread. Boards are card indices 0..51 as `classify_board`.

## 8. CLI

```
isolver equity [--variant plo4] AsAhKsKh 9c8d7c6d [--board Kc9h4c] [--json]
isolver equity "AA**:$ds" "15%" [--samples N] [--seed S] [--threads T] [--json]
isolver range count [--variant plo4] "AA**:$ds" [--json]
```

`equity` is exact when every player is a hand of the variant (`--mc` forces Monte Carlo), Monte Carlo otherwise;
`--variant nlhe` takes hold'em hands and ranges. `--samples` and `--seed` are whole numbers 0 to 2^64 − 1 (digits
only: `-1`, `abc`, `1e6` and values past 2^64 − 1 are usage errors, exit 2); `--threads` is at most 4,096. `range count` prints the count, the weighted count, the share of
all hands and the normalized text; diagnostics go to stderr with a caret line under the offending bytes; exit 1
for an error or an empty range. `--variant nlhe` counts hold'em combos through `parse_range`. Tested by the
`isolver_plo` CTest case.

## 9. Files and tests

New: `include/gpusolver/{plo_range,plo_ranking,plo_taxonomy,plo_equity}.hpp`, `src/core/{plo_range,
plo_ranking,plo_ranking_data,plo_taxonomy,plo_equity}.cpp`, `src/api/plo_poker.cpp`,
`tools/isolver/{cmd_equity,cmd_range}.cpp`, `bench/plo_equity_bench.cpp`, `tools/plo_oracle/pv0_external.py`,
`tests/{test_plo_range,test_plo_taxonomy,test_plo_equity}.cpp`, `tests/api/test_api_plo.cpp`. Changed:
`CMakeLists.txt` (gs_poker sources), `bench/CMakeLists.txt`, `cmake/GpusolverAPI.cmake`, `api/types.hpp`,
`api/poker.hpp` (additions only), isolver `main.cpp` / `cli.hpp`, `tests/CMakeLists.txt`,
`tests/api/CMakeLists.txt`, `tests/cli/*`, `tests/core_link_check.cpp`.

| Test | Covers |
|---|---|
| `plo_range_goldens`, `_suit_macros_exclusive`, `_precedence`, `_card_specs`, `_other_k`, `_weights`, `_top_percent`, `_diagnostics`, `_normalized` | §2: goldens and macro counts, precedence chains, variables and sets checked against brute-force predicates over all hands, PLO5 / PLO6 / hold'em K, weight rules, top-% bands, every diagnostic with its offset, normalized round trips |
| `plo_taxonomy_preflop_shape`, `_category_tables`, `_examples`, `_vs_brute_force` | §4 |
| `plo_equity_exact_preflop_vs_oracle`, `_exact_vs_oracle_cases`, `_symmetry`, `_mc_hand_vs_hand`, `_mc_ranges` | §5 |
| `api_plo_parse_hand_range`, `_count_hands`, `_equity`, `_equity_mc`, `_hand_text` | §7 |
| CTest `isolver_plo`, `plo_equity_bench_smoke` | §8, §6 |

Full suite on the box (`ctest -j4 --output-on-failure`, load average about 45 from other jobs): 1 of 108
CTest entries fails and 20 are skipped (data- or long-run-gated: schema validator, MC compat and reduction
cases, full equity and abstraction builds), the rest pass; inside
`gpusolver_tests` 487 of 488 pass, the failure being `api_e2b_job_core_fix_round_fake_clock`
(`q_done >= 40`), a wall-clock-dependent check in the session code that PL2 does not touch; rerun alone it
passed once and failed twice under the same load. `gpusolver_app_tests` 272 / 272.

## 10. Deferred runs (exact commands)

All on the box from `~/gpusolver/wf/pl2/build` (or a later build). None is needed for correctness; they widen the
checks.

```sh
# Long PV0 sweep against the in-tree oracle: 200 random preflop matchups (1,086,008 boards each) + 10,000 flop /
# turn deals; about 6 min on 6 threads.
./bench/plo_equity_bench --check --matchups 200 --threads 6 --seed 2

# External oracle, wider: PHEvaluator in a venv (Apache-2.0), 200 random postflop deals + the preflop golden.
python3 -m venv ../venv && ../venv/bin/pip install phevaluator
../venv/bin/python ../src/tools/plo_oracle/pv0_external.py ./isolver 200 2

# Quiet-box throughput (under ~/gpusolver/.measure.lock), replacing §6's loaded numbers.
flock ~/gpusolver/.measure.lock ./bench/plo_equity_bench --threads 6

# A new ranking (a new name and a new file, never plo4_eq_v1; ~100 s at 100,000 deals); then register it.
./bench/plo_equity_bench --ranking ../src/src/core/plo_ranking_data_v2.cpp --name plo4_eq_v2 --samples 100000 \
  --threads 6 --seed 20261210
```

## 11. Deviations from plo.md / plo_scope.md

1. **Weights are percentages** (`@50`), not fractions (`@0.5`): the published spelling wins (plo.md §4 said it
   would). plo.md §4.1 / §4.4 are updated; `@0.5` still parses, with a warning.
2. **Top-% spelling** `15%`, `5%-15%`, `15%plo4_eq_v1` instead of `top15%` / `top15%:plo4_eq_v1`.
3. **Rank variables, suit-only cards, glued macros, `!` prefix, `$0g`-`$2g`** added from the published syntax.
4. **PV0's external oracle** is PHEvaluator, run once by hand (§5.3), not a CI test; the in-tree independent
   oracle is the CI check. No commercial calculator was used.
5. `nut_flush` / `nut_straight` / `nut_rank` / nuts count card removal (§4.2): kickers count, and so do the
   hand's own cards; a looser "nut-suit" notion exists as the nut-flush-blocker flag.
6. `hand_text` / `hand_index` for `nlhe` use the colex numbering, not the 1326-combo order (the combo order has
   its own helpers in combos.hpp).
7. The suit classes gain `triple_suited` (id 5, PLO6's 2-2-2 hands) so that each PLO6 hand has one class and
   `$ds` can be exclusive (§2.3); plo.md §6.3's `suits` key lists it.

## 12. Decisions and open questions

Decided by the user after the review (recorded, not reopened):

1. **Weights stay percentages** (`@50`, the published spelling); `@0.5` parses as 0.5 % with a warning.
2. **An intersection multiplies** the two weights (`(AA@50):(AA**$ds@50)` is 25 %), not the minimum.
3. **Rundowns treat the ace as high only**: `A234` / `A2345` are not rundowns.
4. **`$s` / `$o` and `+` stay rejected**, each with a hint ("$s and $o are hold'em macros; write xx or xy", "+ (or
   better) is not supported in PLO4 ranges; list the hands").
5. **Heavy-filter evaluation speed is an input for PL6**: evaluating a heavy filter over all PLO4 hands takes
   35-55 ms (§6), over the 16 ms query budget; PL6 caches a filter's weights per expression, or matches per
   preflop class (16,432 tests instead of 270,725 for suit-symmetric expressions).

Open:

1. A rank variable differs from ranks named explicitly as single ranks, but not from members of a rank set in the
   same pattern (`[A-T]R` lets R be a broadway). The published text only speaks of explicit ranks.
2. `plo4_eq_v1` is Monte Carlo (SE up to 0.0016 per class); an exact ranking (every class against every hand,
   about 16,432 × 270,725 × 1.1 M boards) is out of reach on the CPU; a larger sample would only shrink the noise
   at band edges.
3. A `plo5` / `plo6` default ranking (top-% for those variants) is not generated: 134,459 PLO5 classes at
   100,000 deals each is about 15 minutes, a long run; PL13's.

## 13. Review fixes

The package review (verdict ready; 5 minor findings, 3 nits) was answered on the same branch:

| Finding | Fix | Test |
|---|---|---|
| `normalized()` printed small numbers with an exponent (`AA**@1e-04`), which does not parse back | fixed notation, shortest round trip (§2.3) | `plo_range_normalized`: `@0.0001`, `@0.00000123`, `@33.333333333333336`, `0.0001%`, `5%-12.5%` round trips |
| nut flags and `nut_rank` ignored the hand's own cards | card removal in all four (§4.2) | brute force recomputes them per hand; `plo_taxonomy_examples`: `As3s` on `Ts9s8s2d` and `Ks7s2s4d`, PLO5 `JJJJ7` on `Ts9h8c` |
| PLO5 / PLO6 `$ss` / `$ds` overlapped (padded PLO4 expansions) | the suit macros are the exclusive suit class; `triple_suited` added (§2.3, §4.1) | `plo_range_suit_macros_exclusive`: PLO4 / 5 / 6 counts, empty pairwise intersections, the errors |
| `equity_mc` listed all hands for `*` (PLO6: 20.4 M) | `*` and single hands short-circuit (§7) | `api_plo_equity_mc` (PLO6 hand vs `*` and `( ** )`), CTest `isolver_plo` |
| the ranking generator always wrote `plo4_eq_v1` | `--name`, refusals (§3) | CTest `plo_equity_bench_ranking_*` |
| two warnings for one weighted term | the weight node does not warn when its pattern does | `plo_range_diagnostics` |
| `--seed` by `stoull` (exit 1, `-1` wrapped), `--samples` capped at 2^32 − 1 | u64 parse, usage errors (§8) | CTest `isolver_plo` |
| every `runtime_error` from `mc_equity` reported as undealable ranges | `PloDealError`; others `kInternal` (§7) | `plo_equity_mc_ranges` catches `PloDealError`; `api_plo_equity_mc` checks the location and message |

After the fixes, on the box (linux-clang, load average about 25-40): `gpusolver_tests plo_` 39 / 39,
`api_plo` 5 / 5, and the full `ctest -j4 --output-on-failure` 112 entries, 0 failures, 20 skipped (the same
data- and long-run-gated ones as §9); `api_e2b_job_core_fix_round_fake_clock` passed in this run.
