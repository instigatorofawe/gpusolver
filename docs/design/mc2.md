# MC2: poker core (results, 2026-12-07)

Spec: docs/design/preflop_scope.md §8 row MC2, §4.1 (terminal values), §5.1 (lossless indexer), §6 V0 (the
indexer, evaluator and showdown parts; the equity tables are MC2t), §7.1 (gs_poker contents); mccfr.md §2.3
(terminals); spot_v2.md §4 (chips, antes, rake). Branch `mc/mc2-poker-core`, on `main` at 67f172f (MC0 +
MC1 merged).

## 1. What was done

| Scope item | Result | Where |
|---|---|---|
| `hand_eval` (7-card rank, shared) | OMPEval behind an OMPEval-free header, the same ranks as the HU engine's river evaluation; kept after measuring (§2) | `include/gpusolver/hand_eval.hpp`, `src/core/hand_eval.cpp` |
| Waugh lossless indexer (= E14) | E14's `RoundIndexer` moved from `src/canon` into `gs_poker`, code unchanged; hold'em indexers for the four streets; Burnside counts, preflop and flop bijections as tests (§3) | `include/gpusolver/hand_indexer.hpp`, `src/core/hand_indexer.cpp` |
| N-seat showdown, 2-10 seats | `build_pots` / `settle_pots`: side pots, dead money, uncalled chips, ties, odd chips, rake with no-flop-no-drop, cap and cap tiers (§4) | `include/gpusolver/showdown.hpp`, `src/core/showdown.cpp` |
| Brute-force reference tests | 9 `poker_*` tests in `gpusolver_tests`: exhaustive 5- and 7-card evaluation, Burnside, orbit expansion, 36,000 random terminals for 2-10 seats against a chip-by-chip reference (§5.1) | `tests/test_poker_core.cpp` |
| Measurements | `bench/poker_core_bench` (§5.2); `bench/solve` gate on the box (§5.3) | `bench/poker_core_bench.cpp` |
| Guard | `gs_poker` links OMPEval PRIVATE; its header check lets `gs_poker` *sources* include `omp/` (against the real OMPEval headers), headers still may not (mc1.md decision 4); the link check touches the three new translation units | `CMakeLists.txt`, `tests/CMakeLists.txt`, `tests/core_link_check.cpp` |

`gs_poker` now holds everything an N-seat engine needs below the game tree: cards, combos, the 169 classes,
ranges, ranks, indices, pot settlement. Nothing in it assumes two seats; the HU engine is untouched (no
`gpusolver_core` source changed).

## 2. Hand evaluation (`hand_eval.hpp`)

```cpp
using HandRank = uint16_t;                         // OMPEval's value: higher wins, equal ties, 0 = no hand
enum class RankCategory : uint8_t { kHighCard = 1, ..., kStraightFlush = 9 };   // rank >> 12
HandRank evaluate_hand(std::span<const Card> cards);   // 5-7 distinct cards
HandRank evaluate_hand(CardMask cards);
class BoardEval {                                  // one board (3-5 cards), many hole pairs
  explicit BoardEval(std::span<const Card> board);
  HandRank rank(Card a, Card b) const;             // also rank(Hole), rank_or_none(Hole), rank_all(...)
};
```

* **Reuse, not replace.** The HU engine ranks river hands with OMPEval (`terminal_eval.cpp`: board hand plus
  two cards). The same evaluator is correct (§5.1: every 5-card hand ordered exactly as a brute-force
  evaluator; every 7-card hand's category counted) and fast (§5.2 as corrected in §9: 1.0 ns per seat inline, 1.9 ns
  through `BoardEval`, box), so `hand_eval` wraps it. The wrapper costs about 1 ns per rank (an out-of-line call and the
  function-local static's guard), negligible next to a traversal; no reason to write another evaluator.
* `BoardEval` keeps the board's `omp::Hand` as 16 opaque bytes, so the header stays free of OMPEval (the
  layout is `static_assert`ed in the .cpp). Named `RankCategory` because `gs::HandCategory` (the UI's
  made-hand classes, `hand_categories.hpp`) exists.
* Ranks of 5 or more cards are at least 4143 (7-5-4-3-2), so 0 is free for "no hand".

## 3. Waugh indexer (`hand_indexer.hpp`)

E14 had already implemented Waugh's indexer (`gs::canon::RoundIndexer`, e14_canon.md §2) with exhaustive
tests up to 52M hands. MC2 moves it into `gs_poker` instead of writing a second one: `git mv` of the two
files, namespace `gs::canon` → `gs`, nothing else in the algorithm changed (an experiment with a closed-form
binomial in `encode_block` gained nothing measurable and was dropped). `src/canon/canonicalizer.hpp` is now
a forwarding header with `using` declarations, so `gpusolver_canon`, spot_key v2 and `test_canon.cpp` compile
unchanged; `gpusolver_canon` no longer compiles the file.

Added for hold'em (own hole cards as round 0, the board as one set, the imperfect-recall indices of
preflop_scope.md §5.1; the same for any number of players):

| Accessor | Spec | Classes |
|---|---|---:|
| `preflop_hand_indexer()` | [2] | 169 |
| `flop_hand_indexer()` | [2,3] | 1,286,792 |
| `turn_hand_indexer()` | [2,4] | 13,960,050 |
| `river_hand_indexer()` | [2,5] | 123,156,254 |
| `hand_indexer(board_cards)` | by board size 0, 3, 4, 5 | |

Cards are passed as `[hole0, hole1, board...]`; `index()` validates (throws on duplicates), `unindex()`
inverts, `canonicalize()` also gives the suit permutation and the orbit size. The preflop index numbers the
169 classes differently from the 13×13 grid (`hand_class_of`): the partition of the 1,326 combos is the same
(tested), the numbering is not, and the preflop engines keep the grid.

## 4. Pot settlement (`showdown.hpp`)

```cpp
inline constexpr int kMaxSeats = 10;  using Chips = int64_t;  using SeatMask = uint32_t;
struct RakeRule { double rate; double cap = +inf; bool no_flop_no_drop = true;
                  RakeTierBy tier_by; int num_tiers; std::array<RakeTier, 10> tiers;
                  std::string validate() const; bool raked() const; double cap_for(int dealt, int saw_flop) const; };
struct PotInput { int num_seats; std::array<Chips, 10> committed, dead; SeatMask folded;
                  bool saw_flop; int players_saw_flop; Chips odd_chip_unit = 1; };
Pots build_pots(const PotInput&);                                     // pots, main first; returned chips
Settlement settle_pots(const PotInput&, std::span<const HandRank> ranks, const RakeRule&);
// Settlement: won[s] (chips back, before rake), rake_paid[s], net[s] (the utility), rake, pots
```

One call settles any terminal: a fold terminal (one live seat; ranks unread) or a showdown (two or more
live seats). Allocation-free, 23 / 74 / 134 ns for 2 / 6 / 10 seats with side pots and rake (§5.2). The
rules (normative text in the header):

1. **Pots.** `committed[s]` (blinds and bets, all streets) is layered at the distinct commitment levels; a
   layer goes to the live seats that reached its top; consecutive layers with the same eligible seats are one
   pot. A layer paid into by one live seat alone is uncalled and returned (never raked). Folded seats' chips
   stay in the layers they reached. A layer no live seat reached (impossible with legal betting) joins the
   pot below.
2. **Dead money** (`dead[s]`, the antes): in the main pot, which every live seat may win; never returned.
   This is spot_v2.md §4's "in the pot, never part of a street bet, never returned"; with a BB ante the big
   blind's ante therefore stays in the pot when its blind is not called in full (test "BB ante 100, SB
   all-in for 50"). Antes are not layered: a seat all-in for part of its ante contests all of them (§7
   question 4; recorded in spot_v2.md §4).
3. **Winners:** the eligible seats with the highest rank; ties share.
4. **Odd chips** (mccfr.md §2.3: "odd chips to the first live seat in postflop order"): per pot, in units of
   `odd_chip_unit` (the spot's `chip_unit`), one extra unit to each of the first `units mod k` winners in seat
   order; a remainder below one unit to the first winner. Seat order is gs.spot/2's, i.e. postflop order
   (spot_v2.md §3), so heads-up the BB (seat 0) gets it.
5. **Rake** (spot_v2.md §4, rake.md §1): when `raked()` and (`saw_flop` or not `no_flop_no_drop`):
   R = min(rate × P, cap), P = every chip in the pots (antes included, returned chips excluded), not rounded,
   as in the HU engine. So a heads-up terminal settles exactly as rake.md values it (winner pays R, a split
   R/2 each; test "heads-up fold after a bet" is rake.md's "starting pot + 2 × matched"). Multiway, each pot
   pays R in proportion to its size and its winners share that equally. `cap_for(dealt, saw_flop)`: the
   last tier whose `players_gte` is at most the count (players dealt in, or who saw the flop, per `tier_by`)
   replaces `cap`; no such tier → `cap`. A zero cap is no rake.
6. **Utility:** `net[s] = won[s] − committed[s] − dead[s] − rake_paid[s]`, chips; Σ net = −R.

The caller decides `saw_flop` (true for every postflop terminal and for a preflop all-in, which deals a
board; false for a preflop fold terminal) and `players_saw_flop` (the live seats at the flop root, or at a
preflop all-in; when kSawFlop cap tiers read it, `settle_pots` asserts it lies between the live seats and
`num_seats`, so a caller cannot leave it at 0 by accident).

Mapping from gs.spot/2 `game.rake {pct, cap, no_flop_no_drop, cap_tiers}`: `rate = pct / 100`, `cap: null`
→ +infinity, `cap_tiers.by` → `tier_by`, `cap_tiers.tiers` → `tiers` (ascending, `validate()` checks).

## 5. Tests and measurements

### 5.1 Correctness (tests/test_poker_core.cpp, CTest `gpusolver_tests`)

| Test | Checks | Mac time |
|---|---|---:|
| `poker_eval_5card_exhaustive` | all 2,598,960 5-card hands: OMPEval's rank orders them exactly as a brute-force evaluator (equal iff equal, larger iff better), same category, 7,462 distinct ranks | 0.31 s |
| `poker_eval_7card_exhaustive_counts` | all 133,784,560 7-card hands through `BoardEval`: the category counts (41,584 straight flushes … 23,294,460 high cards) and 4,824 distinct ranks | 0.24 s |
| `poker_eval_random_6_7_and_board_eval` | 200,000 random 6/7-card hands = best 5-card subset, brute-force category; 20,000 showdowns of 2-10 seats on one board, every pair compared against brute force; 3/4-card boards, board collisions, a default-constructed `BoardEval` (fix round), named hands | < 1 s |
| `poker_indexer_burnside_counts` | Burnside over S4 (a generating-function count written for this test, independent of test_canon's): 169 / 1,286,792 / 13,960,050 / 123,156,254, perfect recall 55,190,538 / 2,428,287,420, boards 1,755 / 134,459; the indexers' totals | < 0.1 s |
| `poker_indexer_preflop_bijection` | 1,326 combos → 169 indices, a bijection with the orbits, the same partition as the grid classes, multiplicities 4/6/12, round trips | – |
| `poker_indexer_flop_bijection_by_orbits` | every [2,3] class expanded by the 24 suit permutations: orbits disjoint, cover all 25,989,600 hands once, each member indexes to its class, orbit size = multiplicity (complements test_canon's forward enumeration) | 0.85 s |
| `poker_indexer_turn_river_sampled` | 20,000 random hands per street: index in range, invariant under card order within a round and under suit permutations, `unindex` in the same orbit (so no two sampled orbits share an index), `canonicalize` agrees; `index(unindex(j)) == j` for 20,000 random classes j (fix round) | – |
| `poker_showdown_hand_picked` | HU pot, HU fold with rake and no-flop-no-drop, HU split with cap, zero cap, classic side pot, odd chips (1 and 5-chip units), BB ante, ante-only all-in, folded seats' layers, rake over two pots, cap tiers, `validate()` | – |
| `poker_showdown_random_vs_reference` | 4,000 random terminals per seat count 2-10 (36,000): one deck (true card removal), random commitments (legal-looking and arbitrary), folds, antes, chip units, rake / caps / tiers / no-flop-no-drop; library (OMPEval ranks) = chip-by-chip reference (brute-force ranks) exactly in chips and to 1e-9 in rake; chips conserved, Σ net = −rake, folded seats get nothing, without rake the unique best live hand never loses | 1.2 s |

The same nine tests also ran in a separate `-O1 -fsanitize=address,undefined` build with assertions on
(scratch, not committed): clean.

### 5.2 Cost per call (`bench/poker_core_bench`, one thread, one run each)

Release builds (`macos` / `linux-clang-cuda` presets, `-mcpu/-march=native`), 2e7 operations per row over
2^20 pre-dealt random hands, ns per operation. Mac: M4 Pro, macOS 26, load average 1.96 (another package's
work on the machine). Box: Ryzen 7 9700X, Linux, Clang 18, load average 0.54, GPU idle.

| Operation | Mac | Box |
|---|---:|---:|
| `gs::evaluate_hand`, 7 cards from scratch | 4.46 | 3.58 |
| OMPEval inline, 7 cards from scratch | 1.97 | 1.84 |
| `gs::BoardEval`: board once, rank per seat (6 seats per board) | 2.54 † | 2.45 † (1.89 corrected, §9) |
| OMPEval inline: board once, rank per seat (the HU engine's code path) | 1.67 † | 1.70 † (0.97 corrected, §9) |
| `RoundIndexer::index` [2] (169) | 25.5 | 22.5 |
| `RoundIndexer::index` [2,3] (1,286,792) | 41.3 | 37.9 |
| `RoundIndexer::index` [2,4] (13,960,050) | 43.3 | 39.4 |
| `RoundIndexer::index` [2,5] (123,156,254) | 44.9 | 40.3 |
| `settle_pots`, 2 seats, side pots + rake | 23.3 | 28.1 |
| `settle_pots`, 6 seats | 74.4 | 76.4 |
| `settle_pots`, 10 seats | 134 | 247 |
| A 6-max deal: shuffle 17 cards, 6 ranks, 18 hand indices (flop, turn, river per seat) | 776 | 724 |

† Measured by the first version of the bench, which skipped hole pairs colliding with the board but counted
them, and paid a mispredicted branch for each skip; the fix round's bench (§9) deals six disjoint pairs per
board, and the box gives 1.89 / 0.97 ns. The Mac was not re-measured (benchmarks run on the box).

Reading:

* The evaluator is not worth replacing: about 2 ns per seat (1.9 on the box), more than ten times below the
  "about 25 ns" preflop_scope.md §3.2 assumed. The wrapper's ~1 ns over inline OMPEval could be removed by exposing an inline path; not
  worth a third-party type in a gs_poker header today.
* Hand indices dominate a deal (18 × ~40 ns of ~750 ns). They are the bucket-table keys of MC9/MC10, and a
  traversal computes them only for the seats and streets it reaches (about 4.9 heads-up subgames per 6-max
  iteration, scope §3.8), so the per-iteration cost is a few µs against 360-560 node visits. If MC10's
  profile says otherwise, a hold'em-specific fast path (fixed [2,k] layout, no validation, a direct
  configuration table instead of the binary search) is the place to look; the experiment tried here (a
  closed-form binomial in the block encoding) changed nothing.
* 10-seat settlement is slower on the box than on the Mac (random inputs, branchy layering); 10-way
  terminals are a small fraction of samples, so it does not matter for throughput. The preflop_scope.md
  §3.8 arithmetic now uses these numbers (§3.2, §3.8 updated).

### 5.3 HU engine unchanged (bench gate)

`gs_poker` is shared code (gpusolver_core links it), so the HU gate of mc1.md §4.1 was run on the box, one
run per configuration, base (`main` 67f172f, `bench/solve` built from a clean `git archive`) and branch
interleaved, `--backend cpu --bits`, same preset (`linux-clang-cuda`), 16 threads (S1: 1, a river spot):

| Spot | Bits (every check line and the BITS line) | ms/iter base | ms/iter branch | Load (1 min) at start, base / branch |
|---|---|---:|---:|---|
| S3 QsJh2d, 50 iterations, check every 10 | identical | 153.74 | 153.66 | 0.45 / 2.84 (the base run's own 16 threads, decaying) |
| S2 QsJh2h8d (`S2.pfsref`), 410 iterations | identical | 0.197 | 0.193 | 0.53 / 0.53 |
| S1 QsJh2h8d3c (`S1.pfsref`), 1010 iterations | identical | 0.018 | 0.016 | 0.53 / 0.53 (timer resolution) |

All 13 `gpusolver_core` object files and the 5 `gs_poker` / `gs_platform` objects both builds share are
byte-identical (`cmp`); the branch's `gs_poker` adds `hand_eval.o`, `hand_indexer.o`, `showdown.o`. No HU
source changed, so no Mac run of the gate (the HU objects cannot differ).

### 5.4 Full test runs

| Platform | Build | Result |
|---|---|---|
| macOS 26, M4 Pro, `macos` preset (Metal), `-j3`, Ninja | full build; the only warning is the existing `ld: warning: ignoring duplicate libraries` | 42 tests: 40 passed, `gpusolver_schema_validate` and `_v2` skipped (no jsonschema on the Mac; as on `main`); `gpusolver_tests` 79 s |
| Linux box, Ryzen 7 9700X + RTX 5070, Clang 18, CUDA 13, `linux-clang-cuda` preset, `-j6`, clean tree from `git archive` | full build, 0 warnings | 43 tests: 41 passed, including `gpusolver_cuda_tests` (16.2 s; GPU idle before, the only GPU use), the same two schema tests skipped; `gpusolver_tests` 66 s |

The `poker_*` tests take about 3.5 s in total on either machine (box: 5-card 0.23 s, 7-card 0.24 s, flop
orbits 0.94 s, settlement 0.81 s, at load 5.3 from other packages); the guard tests
`gs_core_header_check_gs_poker` (now compiling `hand_eval.cpp` against the real OMPEval) and
`gs_core_link_check` pass on both.

## 6. Deviations from the plan

* **Indexer moved, not written.** §5.1 said "own implementation … in the shared poker core (absorbs gui.md
  E14)". E14 had written exactly that, in `src/canon`; MC2 moved it (same algorithm, same tests) rather
  than writing a second one.
* **Showdown conventions the plan left open**, chosen here and listed as questions (§7): rake spread over
  pots by size, dead money winnable by every live seat, how tiers combine with `cap`, rake not rounded.
* **`hand_categories` stays in `gpusolver_core`** (mc1.md open question 2 still open): it still calls OMPEval
  directly; moving it onto `hand_eval` would change no behaviour and touches the GUI's category code, so it
  waits for the answer.
* No change to §3.8's plan; its per-deal estimate is replaced by the measurement (preflop_scope.md §3.2,
  §3.8 updated).

## 7. Open questions for the user

The user gave the two rake structures on 2026-12-07 (preflop_scope.md §9.1 #3): 5 % capped at 8bb (25NL) and
5 % capped at 0.6bb (500NL), one cap each. Items 1-3 keep the conventions below as working assumptions until
the user says otherwise.

1. **Multiway rake attribution.** Each pot pays the rake in proportion to its size, shared equally by its
   winners (heads-up this is the HU engine's rule). Sites differ (some take it from the main pot first). Keep
   proportional until the reference structures arrive (spot_v2.md §4 cap tiers)?
2. **Cap tiers and `cap`.** A tier replaces `cap` when its `players_gte` is reached; below the first tier
   `cap` applies. Confirm when the real structures are copied in (spot_v2.md says their semantics are
   confirmed then).
3. **Rake rounding.** Rake is a real number of chips (min(rate × pot, cap)), as in the HU engine. Real sites
   round (often down, to the cent). Rounding would need a unit in the spot; not planned unless wanted.
4. **Short antes.** Antes are dead money any live seat may win, so a seat all-in for part of its ante still
   contests every ante. That is right for `ante.mode = bb` (the BB's ante is everyone's dead money), but for
   `mode = each` standard side-pot treatment lets such a seat win only what it matched from each opponent
   (review example: antes 1 / 10 / 10, the short seat best: it wins 21, standard is 3). Irrelevant for the
   first game (no ante) and for push/fold (no stack shorter than its ante). Changing it needs the ante mode
   in `PotInput` (a flag: layer `dead` at its own levels before the bet layers; pots up to 2 × kMaxSeats).
   Recommendation: do it when a spot can have a stack shorter than its ante; until then the convention is
   stated in spot_v2.md §4 and showdown.hpp. Layer for `each`, or keep?
5. Still open from MC1: move `hand_categories` into `gs_poker` on top of `hand_eval` (it depends on the
   `gs::api` category enum)?

## 8. Merge notes

* **Files:** `CMakeLists.txt` (`GS_POKER_HEADERS` / `GS_POKER_SOURCES`, OMPEval PRIVATE on `gs_poker`, the
  library comment), `cmake/GpusolverCanon.cmake` (drops `canonicalizer.cpp`), `tests/CMakeLists.txt`
  (`test_poker_core.cpp` appended to `TEST_SOURCES`; the header-check function takes `_gs_check_inc`; the
  `gs_poker` check gets `omp`), `tests/core_link_check.cpp`, `bench/CMakeLists.txt` (appended target), new
  files in `include/gpusolver/`, `src/core/`, `tests/`, `bench/`. MC3 and MC4 add libraries and test files in
  the same lists: conflicts there are list merges (keep both).
* **Moved:** `src/canon/canonicalizer.cpp` → `src/core/hand_indexer.cpp`, `src/canon/canonicalizer.hpp` →
  `include/gpusolver/hand_indexer.hpp` (the old header now forwards). A branch that edits the canonicalizer
  re-applies the edit in the new files. U7 (`ui/u7-range-explorer`) and the browser follow-up
  (`ui/browser-followup`) touch none of these files.
* **Names now in namespace `gs`** for the sibling packages to reuse, not redefine: `kMaxSeats` (10), `Chips`
  (int64), `SeatMask` (u32, bit s = seat s), `PotInput`, `Pot`, `Pots`, `Settlement`, `RakeRule`, `RakeTier`,
  `RakeTierBy`, `build_pots`, `settle_pots`, `HandRank`, `kNoHandRank`, `RankCategory`, `evaluate_hand`,
  `BoardEval`, `RoundSpec`, `RoundIndexer`, `CanonicalResult`, the board and hand indexer accessors.
* **Sibling seat limits (checked at the fix round, §9).** MC3 defines `gs::mccfr::rules::kMinSeats = 2` and
  `kMaxSeats = 10` (rules.hpp, deliberately standard-library-only); MC4 defines `gs::mccfr::bench::kMaxSeats
  = 10` (bench/mccfr_bench_nlhe.hpp). Nested namespaces, so no ODR clash, but three sources of truth. At
  merge: MC4's bench constant becomes `using gs::kMaxSeats;` (the bench already reaches gs_poker through
  gpusolver_api); MC3 keeps its standard-library-only header and the first translation unit that sees both
  (MC6) adds `static_assert(gs::mccfr::rules::kMaxSeats == gs::kMaxSeats)`. Applied at the MC2-MC4 merge
  (`mc/int-mc2-mc4`): bench/mccfr_bench_nlhe.hpp has `using gs::kMaxSeats;` and includes showdown.hpp; the
  `static_assert` stays with MC6 (preflop_scope.md §8).
* **For MC4/MC6 terminals:** fold and all-in terminals call `settle_pots` with the line's commitments
  (antes in `dead`), `saw_flop` and `players_saw_flop` as in §4 and the traverser's `net`; one `BoardEval`
  per deal ranks every live seat. MC4's `NlheBenchGame::showdown` (bench/mccfr_bench_nlhe.cpp) has its own
  side-pot code (antes in the first live layer, fractional splits, no odd chips, no rake): fine for a
  throughput benchmark, but MC6's real game routes every fold and all-in terminal through `gs::settle_pots`
  so there is one settlement rule (rake, odd chips, uncalled chips included); the bench may switch too once
  MC2 is merged. **For MC9/MC10:** `hand_indexer(board_cards).index({h0, h1, board…})` is the bucket-table
  key.
* On merge, flip "on branch `mc/mc2-poker-core`, pending merge" to "done" in preflop_scope.md (status line,
  §7.1, the §8 MC2 row).

## 9. Review fix round (2026-12-07)

The review of 9e869a6 and 72013dc found no blocker and no major issue: 4 minor issues and 5 nits. Each was
checked against the code first.

| Finding | Verdict | Change |
|---|---|---|
| Minor 1: a default-constructed `BoardEval` ranks garbage (zero bytes are not OMPEval's empty hand; `rank_all` never checked the board) | confirmed | `BoardEval()` is defined in the .cpp and copies `omp::Hand::empty()`; `rank_all` asserts a 3-5 card board like `rank` (and `rank_or_none` through it). Kept rather than deleted: an array of evaluators assigned later is a natural use (tested) |
| Minor 2: the per-rank bench rows counted skipped hole pairs | confirmed; the cost was over-reported, not under-reported | The bench pre-deals 2^18 6-max deals (6 disjoint pairs and a board from one deck) and ranks every pair. Box: `BoardEval` 2.45 → 1.89 ns, inline 1.70 → 0.97 ns. The skipped pairs were not free: each skip was a data-dependent branch taken about 18.5% of the time at random, i.e. a misprediction about once a deal, which outweighed the ranks it saved. Same-load A/B (load 4.8, pre-fix binary built from 72013dc, then the branch): old 2.52 / 1.78, new 1.93 / 1.00. §2, §5.2 and preflop_scope.md §3.2 updated ("about 2 ns"); the 6-max deal row always used disjoint pairs and is unchanged |
| Minor 3: short antes are not layered | confirmed (the report's question 4) | Not changed: the right rule depends on the ante mode (unlayered is correct for `bb` antes, layered is standard for `each`), so a fix needs the mode in `PotInput` and is a user decision. The convention is now stated in showdown.hpp, §4 and spot_v2.md §4; §7 question 4 gives the reviewer's example and the fix |
| Minor 4: merge notes out of date about MC3 / MC4 | confirmed | §8: MC3's `gs::mccfr::rules::kMaxSeats`, MC4's `gs::mccfr::bench::kMaxSeats` and `NlheBenchGame::showdown`, what to do at merge |
| Nit 1: turn/river test does not check injectivity | partly: the existing check (`unindex(i)` lies in the sampled hand's orbit) already rules out two sampled orbits sharing an index | Added the cheap checks anyway: `canonicalize(h).index` and re-indexing its canonical form give i; `index(unindex(j)) == j` for 20,000 random classes j per street |
| Nit 2: stale canonicalizer locations | confirmed | e14_canon.md §1 table and README.md layout note the move to `gs_poker` |
| Nit 3: "5-6 minutes" arithmetic | confirmed | preflop_scope.md §3.8: "about 5-6 minutes" |
| Nit 4: `players_saw_flop` defaults to 0 | confirmed | `settle_pots` asserts `live ≤ players_saw_flop ≤ num_seats` when `saw_flop` and kSawFlop tiers are set; header and §4 say so |
| Nit 5: box `evaluate_hand(7)` timing | noted | This round's box run: 3.67 ns at load 0.99 (report 3.58, reviewer 2.78): run-to-run spread of the out-of-line call, no conclusion changes; the §5.2 table keeps the first round's values for the rows the fixes cannot change |

Re-verification:

* **macOS** (M4 Pro, `macos` preset, `-j3`, incremental build): the only warning is the existing duplicate
  libraries one; ctest 42 tests: 40 passed, the two schema tests skipped as on `main`; `gpusolver_tests`
  79.9 s. `poker_*` tests: 5-card 0.30 s, 7-card 0.24 s, flop orbits 0.89 s, settlement 1.27 s.
* **Box** (`linux-clang-cuda`, `-j6`, sources from `git archive` of the fix commits): 0 warnings; ctest 43
  tests: 41 passed, including `gpusolver_cuda_tests` (16.9 s; GPU at 0% and 108 MiB before), the same two
  skipped; `gpusolver_tests` 103.5 s (load 15-20 from other packages during the run).
* **Assertions and sanitizers** (box, scratch `Debug` build with `-O1 -fsanitize=address,undefined`, not
  committed): the ten `poker_*` tests pass with assertions on (the new `players_saw_flop` and board-size
  asserts included), no sanitizer report. libstdc++ 14's `std::stable_sort` temporary buffer trips ASan's
  alloc-dealloc check under Clang 18 (in the test's brute-force evaluator, not in gs_poker); that check was
  turned off for the run (`ASAN_OPTIONS=alloc_dealloc_mismatch=0`).
* **HU engine:** no `gpusolver_core` source changed in this round; the only library changes are
  `hand_eval.cpp` and `showdown.cpp` (an assert, compiled out in Release), so the §5.3 gate was not re-run.
* **Bench** (box, one run, load 0.99 at start and end, GPU idle): evaluate_hand(7) 3.67, inline 7 cards
  1.78, `BoardEval` per seat 1.89, inline board + 2 0.97, index [2] 22.0, [2,3] 37.3, [2,4] 38.5, [2,5]
  39.4, `settle_pots` 2 / 6 / 10 seats 18.6 / 71.4 / 242, 6-max deal 709 ns. A targeted repeat right after
  ran into a load spike (3.3 → 4.4) and gave 3.25 / 1.51 for the two evaluator rows; the same-load A/B above
  settles it.
* **Formatting:** a last commit runs clang-format over MC2's own sources, bench and tests (layout and include
  order only). After it, on both machines: build clean (box 0 warnings), the ten `poker_*` tests and the 20
  header and link guard tests pass.
