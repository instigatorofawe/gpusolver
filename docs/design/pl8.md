# PL8: MCCFR variant plumbing (K-card deals, Omaha showdown, 16,432-class preflop)

Package PL8 of the PLO roadmap (plo_scope.md §8.2; engine A §4.1.1-§4.1.3, preflop §5.5, multiway §5.6; contracts
plo.md §2, §3.3-§3.6; what PL3r left, pl3r.md §9.5; the merged index, pl1m.md). Branch `pl/pl8` from main
`eda7c06b`, 2026-12-11. PL9 (PLO abstraction tables) is built in parallel on `pl/pl9`.

Status: **core slice done on branch `pl/pl8`, not merged** (2026-12-11): the core slice of §1 is built, every gate of §5 passes and the review's findings are fixed (§9.6); the backend port is the next slice (§8, §9.5). Design §1-§8, results §9.
Second slice (§10): **done on branch `pl/pl8b`, not merged** (2026-12-11): the PL9 adapter and the backend port (items 1 and 2 of §9.5); `nlhe_mccfr` solves Omaha and pot-limit preflop spots through the API. Design §10.1-§10.8, results §10.9.

## 1. Scope

PL8 makes the ES-MCCFR core play Omaha: the deal, the classes, the showdown, the pots, the pot-limit trees and the
postflop buckets, below the API. The `nlhe_mccfr` backend (JobCore jobs, gs.sol/2 `nlhe_preflop` /
`nlhe_blueprint` files, `tree/v2`, the 13x13 queries, values, LBR, locks, the GUI) stays hold'em; porting it to
16,432 classes is the next slice (§8).

| Item (plo_scope.md PL8 row, pl3r.md §9.5) | This package | Where |
|---|---|---|
| `GameVariant` (plo_scope.md §4.1.1) on `VariantInfo` | **yes**: variant, K, showdown rule, limit, preflop class count, the class function | `src/mccfr_engine/game_variant.{hpp,cpp}` |
| 16,432-class PLO4 preflop, lossless suit-isomorphic | **yes**: class id = `RoundIndexer({K})` dense index (plo.md §3.6), a colex lookup table for PLO4 / PLO5, the indexer for PLO6; counts verified independently (§5.1) | same |
| K-card deals | **yes**: PLO4 / PLO5 / PLO6, any seat count up to the deck's limit; full ranges by a partial Fisher-Yates shuffle, weighted ranges (PLO4 / PLO5) by per-seat alias tables over hands with rejection on a card conflict | `src/mccfr_engine/variant_game.{hpp,cpp}` |
| Omaha showdown (exactly two hole + three board) in ES traversal and in the N-seat showdown / side pots / rake | **yes**: `evaluate_omaha` per live seat (lazily, once per deal), the same `Terminal` records and settlement arithmetic as the NLHE game (main and side pots, uncalled chips, antes, odd chips, rake with cap tiers) | same |
| Pot-limit trees from PL3r's compiler wired through | **yes, to the engine boundary**: `spot::check_preflop_variant` normalizes pot-limit and Omaha preflop spots (`game.variant`, `game.limit`, `allow` `"max"`, PLO ranges); the postflop projection carries `game.limit`, so MC10 / MC14 templates are pot-limit trees; the game runs on PL3r's compiled tree. `check_preflop` (the API path) keeps its two refusals until the backend is ported (§7, decision 1) | `src/spot/spot.cpp` |
| Postflop for PLO blueprints until PL9 lands | **yes**: a `CardBucketing` interface keyed by (K hole cards, board) with two placeholders: the flush-dead merged index (PL1m) mod B, the id space PL9's tables use, and the lossless Waugh index mod B | `src/mccfr_engine/kcard_buckets.{hpp,cpp}` |
| Golden infoset counts for 16,432 classes | **yes**: pinned PLO4 / PLO5 infoset and infoset-action counts for every pot-limit case of `tree_counts.json` (the fixture's `infosets` stay × 169, pl3r.md §6), plus per-node class and bucket counts on HU and three-way blueprints | `tests/mccfr_engine/test_pl8_*.cpp` |
| PLO deal-and-bucket microbenchmark | **yes**: `pl8_plo bench` (deal, classes, ranks, buckets, ES iterations), one run per configuration under the measure lock | `tools/mccfr/pl8_plo.cpp` |
| NLHE bit for bit unchanged | **yes**: no hold'em game, trainer or store source changes; the variant game at K = 2 reproduces the NLHE game's store hashes (§5.4) | |
| PLO5 / PLO6 | **where cheap**: classes, deals, showdown and placeholders take K = 5, 6; PLO6 weighted ranges refused (dense alias of 20M hands); no PLO5 / PLO6 benchmarks gated | |
| The GUI's `preflop_spot_json` writing `nlhe` / no-limit | **no**: the preflop tab has no variant or limit control and the backend refuses Omaha; it belongs with PL7a's variant selector (§8) | |

## 2. Contracts and data formats

### 2.1 `GameVariant` and preflop classes

```cpp
namespace gs::mccfr::variant {
struct GameVariant {
  Variant variant;           // gs::Variant (variant.hpp)
  int hole_cards;            // K
  bool exactly_two;          // Omaha showdown rule
  BetLimit limit;            // gs::BetLimit
  uint32_t preflop_classes;  // 169 / 16,432 / 134,459 / 962,988
  static GameVariant of(Variant v, BetLimit limit);
};
class PreflopClasses {       // immutable, shared (cached per variant)
  uint32_t count() const;
  uint32_t of(const HoleCards& h) const;          // class id
  uint32_t members(uint32_t cls) const;            // hands in the class (orbit size)
};
const PreflopClasses& preflop_classes(Variant v);
}
```

- **PLO class id** = `RoundIndexer({K}).index(cards)`, the contract of plo.md §3.6 (the id of `iso_f32_b64`, of
  preflop rows, of the `iso` group key). PLO4 / PLO5 look it up in a table indexed by colex hand id (u16 for PLO4:
  541 KB; u32 for PLO5: 10.4 MB; built on first use, 0.1 s / 1 s); PLO6 calls the indexer (a table would be 81 MB).
- **Hold'em class id** = `hand_class_of` (the 13x13 grid order the NLHE game uses), not the Waugh order: the
  variant game at K = 2 must number infosets as the NLHE game does for the regression (§5.4). The two partitions
  are the same (hand_indexer.hpp).

### 2.2 The variant game (`gs::mccfr::variant::VariantGame`)

A `gs::mccfr::Game` (game.hpp) over a compiled `rules::PreflopTree`, the NLHE `PreflopGame`'s semantics with the
card layer replaced:

| | NLHE `PreflopGame` | `VariantGame` |
|---|---|---|
| Hand | `Hole`, combo index (u16) | `HoleCards` (K ascending cards); hand id = combo index for hold'em, colex index for Omaha (u32) |
| Class | u8, 169 | u32, `PreflopClasses` |
| Deal, full ranges | Fisher-Yates over 2N + 5 cards | over KN + 5 cards (same stream use at K = 2) |
| Deal, weighted ranges | alias over combos, rejection | alias over hand ids, rejection; PLO6 refused |
| Showdown rank | `BoardEval` 7-card | hold'em: the same `BoardEval`; Omaha: `evaluate_omaha` (plo_scope.md §3.2: the naive path below about 184 hands per board) |
| Terminals, pots, rake | `Terminal` + `seat_net` | the same records and the same arithmetic (copied, §6) |
| Flop roots without postflop | equity leaf (dealt board), EQR, `hu_combo`, independent classes | equity leaf (dealt board) only; EQR, `hu_combo` and independent classes need class tables that do not exist for PLO (plo_scope.md §5.5): refused |
| Postflop (MC10 / MC14) | `Blueprint` + `nlhe::Bucketing` | the same `Blueprint` (pot-limit templates through the projection, §2.4) + `CardBucketing` |
| Restricted flop sets (MC11c) | yes | yes (`deal_fixed`) |

`GameSettings` for the variant game: `variant`, `rake`, per-seat dense weights (hand-id order; empty = full
ranges), `blueprint` + `buckets` (both or neither), `prune_c`, `flops`. Utilities are chips, zero-sum without rake.

### 2.3 `CardBucketing` (the PL9 seam)

```cpp
class CardBucketing {
 public:
  virtual ~CardBucketing();
  virtual int hole_cards() const = 0;
  struct BoardState { alignas(16) unsigned char bytes[128]; };   // per (deal, street); trivially copyable data
  virtual uint32_t buckets(int slot) const = 0;                  // slot 0 flop, 1 turn, 2 river
  virtual const std::string& fingerprint() const = 0;
  virtual void prepare(int slot, const Card* board, BoardState& st) const = 0;  // board: 3 + slot cards, once per deal
  virtual uint32_t bucket(int slot, const HoleCards& h, const BoardState& st) const = 0;  // one hand, < buckets(slot)
  uint32_t bucket(int slot, const HoleCards& h, const Card* board) const;  // convenience: prepare + bucket
};
std::shared_ptr<const CardBucketing> merged_mod_bucketing(int k, std::array<uint32_t, 3> buckets);  // "synthetic:merged:K:F,T,R"
std::shared_ptr<const CardBucketing> iso_mod_bucketing(int k, std::array<uint32_t, 3> buckets);     // "synthetic:iso:K:F,T,R"
std::shared_ptr<const CardBucketing> holdem_bucketing(std::shared_ptr<const nlhe::Bucketing>);      // K = 2 adapter
```

- **Placeholder (until PL9):** bucket = merged id (`merged_indexer(K, 3 + slot)`, PL1m) mod B. No card-abstraction
  quality, but the same id space and the same lookup path as PL9's `gs.abs/1` tables (`table[merged id]`), so the
  microbenchmark measures the real index cost. PL9 implements `CardBucketing` over its tables (a subclass in its
  own files); nothing in the game changes. `iso_mod` (lossless Waugh index of (hand, board) mod B) is the NLHE
  synthetic map's K-card twin and the one that reproduces `nlhe::Bucketing::synthetic` at K = 2.
- The per-deal cache holds one prepared `BoardState` per street and one bucket per (seat, street), as the NLHE game
  caches its buckets.

### 2.4 Spot layer

- `spot::check_preflop_variant(text)`: `check_preflop` without the two PL3r refusals. Its normalized JSON writes
  `game.variant` (the canonical name), `game.limit` for every spot except `nlhe` + `nl` (plo.md §2.1), the `allow`
  bit as `"max"` under pot-limit (pl3r.md §3.1: no-limit keeps `"allin"`, so no hold'em key changes), and Omaha
  ranges as `PloRangeExpr::normalized()` (full ranges absent). Seat-count limits per deck come from the rule
  layer. Omaha ranges the game would refuse are refused here: PLO6 explicit ranges other than the full one (no
  20M-hand evaluation), and ranges that cannot be dealt together (`gs::hands_dealable`: a counting bound per card,
  rank and suit, then the exact search of `ranges_dealable` over K-card masks; kUnknown warns as for hold'em). For `nlhe` + `nl` its output equals `check_preflop`'s byte for byte (tested).
- `check_preflop` = `check_preflop_variant` + the refusals (unchanged messages and pointers).
- `postflop_root_spot` / `postflop_root_spot_n` copy `game.limit` from the normalized spot when present (absent for
  every hold'em no-limit spot, so their output is byte-identical; tested). The projection keeps `variant: "nlhe"`
  and hold'em full ranges: a template is a betting tree, its cards never matter (`kTemplateBoard`); Omaha ranges
  in projected spots are PL5/PL10's (the browser's projection of a PLO blueprint, §8).

## 3. Algorithms

### 3.1 Deal

Full ranges: a partial Fisher-Yates shuffle of the deck, `K × N + 5` swaps (`rng.below(52 - i)`), seat s gets
cards `[K s, K s + K)` sorted ascending, the board the next five. At K = 2 this consumes the stream exactly as
the NLHE game does. Weighted ranges: per seat a Walker alias table over the hand ids with positive weight (the
NLHE construction with u32 ids), one uniform for the slot and one for the coin; the whole deal again on a card
conflict, capped at `kMaxDealTries`; a constructor check makes sure a deal comes out of `kTrialDeals` trial deals.
Restricted flops: the flop first, then the holes around it (as NLHE `deal_fixed`).

### 3.2 Classes, ranks, buckets (lazy, per deal)

Classes are computed in the deal (the trainer asks for the actor's class at every preflop decision). Ranks are
computed on the first showdown that needs a seat; buckets on the first postflop decision of a seat on a street.

### 3.3 Settlement

Unchanged from the NLHE game (`nlhe_game.cpp` `seat_net`, `post_utility`): a preflop terminal's pots are built once
(`build_pots`), a showdown awards each pot to its best eligible ranks, odd chip units to the first winners in seat
order, rake on the whole pot when a board was seen (or always without no-flop-no-drop) with the cap of the
players dealt in / at the flop, split by pot share and winners. Heads-up postflop terminals use the closed form
(one pot, dead money, uncalled chips); three-way ones the `Terminal` records (MC14). Only the rank source differs.

## 4. Sizes

Preflop infoset-actions × 12 B, from PL3r's goldens (plo_scope.md §5.5 with pl3r.md §9.2's counts):

| Tree | Decisions / actions | PLO4 infosets / infoset-actions | Store |
|---|---:|---:|---:|
| `plo_pot_2_100bb` (HU) | 12 / 33 | 197,184 / 542,256 | 6.6 MB |
| `plo_pot_6_100bb` (cap 2) | 945 / 2,036 | 15,528,240 / 33,455,552 | 0.40 GB |
| `plo_pot_6_100bb_cap3` | 2,919 / 6,572 | 47,965,008 / 107,991,104 | 1.3 GB |
| `plo_menu_6_100bb_cap3` | 12,775 / 29,310 | 209,918,800 / 481,621,920 | 5.8 GB |

(Store bytes include 4 B of padding per infoset with an odd action count: exact figures in §9 from `StoreLayout`.)

## 5. Gates

| Gate | Threshold |
|---|---|
| G1 classes | Burnside over S4 (fixed-point polynomial, independent of the indexer): 169 / 16,432 / 134,459 / 962,988. Brute-force orbits (min colex id over the 24 suit permutations) for K = 4 (all 270,725 hands) and K = 5 (all 2,598,960): orbit count equal, the class id constant on every orbit and injective across orbits, class sizes sum to C(52, K); the table equals the indexer on every hand. K = 6 by the tool (20M hands), not in CTest |
| G2 settlement | every terminal of 3 trees × seats {2, 3, 6} × antes {0, 7} × 64 deals, PLO4 and PLO5: `utility` = `gs::settle_pots` with `evaluate_omaha` ranks within 1e-9, payoffs sum to minus the rake |
| G3 Omaha ranks | the game's ranks equal an independent brute force (tests/omaha_oracle.hpp) on 2,000 deals |
| G4 deal | no shared card in 20,000 deals per configuration (K = 4, 5, 6 at 2 seats and at the deck's limit 10 / 9 / 7); HU PLO4 class frequencies over 2^20 deals against the orbit sizes: chi-square z-score within ±6; weighted ranges deal only weighted hands, with frequencies within 5 sigma of the weights |
| G5 K = 2 regression (PV1 for ES) | the variant game with variant `nlhe` gives the NLHE game's store hash after deterministic training: HU push/fold, a 3-seat mixed tree with antes and rake, weighted ranges, a MC10 blueprint with synthetic buckets, a MC14 three-way blueprint; and equal deals, classes and utilities at every terminal on 1,500 deals per configuration (600 for the HU blueprint, 400 for the three-way one). 0 differences |
| G6 PLO training | Trainer on HU `plo_pot_2_100bb` PLO4: store layout 197,184 / 542,256; deterministic mode bitwise equal at 1 and 3 threads; after 2^21 iterations the SB's average raise frequency over the top 5% of hands (plo4_eq_v1 bands) exceeds the bottom 30%'s by more than 0.2; a pot-limit blueprint with the merged placeholder trains and its postflop infosets equal decisions × B |
| G7 infoset goldens | every pot-limit case of `tree_counts.json`: `StoreLayout.infosets` and infoset-actions equal pinned PLO4 and PLO5 literals (decision nodes and actions × 16,432 / × 134,459, written into the test); the decisions and actions recounted on the compiled tree; every preflop decision of the game carries the variant's class count, every postflop decision of HU and three-way blueprints its street's bucket count, and sampled deals give classes below the node's count |
| G8 NLHE unchanged | full ctest on the box (linux-clang): every existing store hash, golden, path vector, spot key; `check_preflop` pinned to main: spot key and hashes of the normalized JSON, the diagnostics and the blueprint projections on every hold'em no-limit golden case and four more spots, recorded by the same test built on main `eda7c06b` (`tests/fixtures/mccfr/pl8_check_preflop_nl.json`); `check_preflop_variant` = `check_preflop` on those cases |
| G9 microbenchmark (provisional, reported) | one run per configuration under `~/gpusolver/.measure.lock`, load recorded. Planning figure (plo_scope.md §4.1.3): deal + 2 Omaha ranks + 6 bucket computations of one HU PLO4 iteration ≤ 1.5 µs; reported, not failed, because the box is shared |

## 6. Test plan

`tests/mccfr_engine/test_pl8_classes.cpp` (G1), `test_pl8_game.cpp` (G2-G4, G6, G7), `test_pl8_regression.cpp`
(G5), `test_pl8_spot.cpp` (spot layer: variant normalization, `max`, PLO ranges, the projection's limit, the API
refusals unchanged, hold'em equality, Omaha ranges the game would refuse), `test_pl8_spot_golden.cpp` (G8's pin
to main). `tools/mccfr/pl8_plo.cpp` (`bench`, `classes --cards K`). All tests in Release in seconds; the
2^21-iteration training check about 1.5 s on the box.

## 7. Decisions (conservative defaults; for the user)

1. **The API keeps refusing pot-limit and Omaha preflop spots.** The core plays them; the backend (`tree/v2` with
   169 classes, `nlhe_preflop` files, the 13x13 queries, values, LBR, locks, GUI) does not yet. Lifting the refusal
   for pot-limit hold'em alone would also need an audit of every place that treats the last action as the all-in
   (pl3r.md §9.5). Next slice.
2. **A copy, not a template.** The variant game copies the NLHE game's settlement and postflop wiring instead of
   templating `PreflopGame` on the card layer: the NLHE hot path stays the same object code, and the K = 2
   regression (G5) pins the copy to the original. Unifying them is a refactor for after the backend port.
3. **Placeholder postflop = merged index mod B** (not equity buckets): PL9 owns abstraction quality; the
   placeholder only fixes the interface and the lookup cost. Blueprints trained on it are for plumbing tests.
4. **PLO6 weighted ranges refused** in the game (a dense alias over 20M hands per seat) and in the spot layer
   (any range but the full one); PLO6 full ranges work.
5. **No EQR leaves for PLO** (plo_scope.md §5.5): flop roots without postflop pay the dealt-board showdown.
6. **Hold'em class numbering stays the 13x13 grid order** inside the variant game (not Waugh's), for G5.

## 8. Risks and what remains

- Backend port (next slice): engine id routing (`nlhe_mccfr` lists `variants` / `limits`), `tree/v2` with the
  variant's class count, gs.sol/2 PLO preflop rows (`layout.classes` 16,432, plo.md §3.6), queries by class id,
  root / node values, locks, the GUI's variant and limit controls (`preflop_spot_json` keeping `game.variant` and
  `game.limit`), then lifting `check_preflop`'s refusals.
- Projection of PLO blueprints for browsing (`Blueprint::root_spot` writes hold'em spots): PL5 / PL10.
- 6-max PLO4 stores are GBs (§4): no test trains one; the tool reports sizes.
- Visits per preflop infoset are 97× fewer than hold'em (plo_scope.md §5.5): convergence is PL11's measurement.

## 9. Results (2026-12-11)

### 9.1 What was built

| Item | Files |
|---|---|
| `GameVariant`, `PreflopClasses` (PLO4 u16 / PLO5 u32 colex tables, PLO6 indexer; hold'em grid order), `preflop_classes(v)` | `src/mccfr_engine/game_variant.{hpp,cpp}` |
| `CardBucketing` (prepare per board and street, bucket per hand; 128-byte `BoardState`), `merged_mod_bucketing`, `iso_mod_bucketing`, `holdem_bucketing` | `src/mccfr_engine/kcard_buckets.{hpp,cpp}` |
| `VariantGame` (K-card deals, classes, Omaha / hold'em ranks, the NLHE game's terminals, MC10 / MC14 postflop, MC11c flop sets, pruning thresholds) | `src/mccfr_engine/variant_game.{hpp,cpp}` |
| `check_preflop_variant`; `check_preflop` = it + the PL3r refusals; Omaha ranges (PLO grammar, warnings passed through); `game.limit` in the projections | `src/spot/spot.{hpp,cpp}` |
| Tests (26 cases after the review fixes, about 3 s in Release on the box) | `tests/mccfr_engine/test_pl8_{classes,game,regression,spot,spot_golden}.cpp`, `pl8_testing.hpp`, `tests/fixtures/mccfr/pl8_check_preflop_nl.json` |
| `pl8_plo bench` / `classes`; CTests `gpusolver_pl8_bench_smoke`, `gpusolver_pl8_classes_plo4` | `tools/mccfr/pl8_plo.cpp`, `cmake/GpusolverMccfr.cmake`, `tests/mccfr_engine/CMakeLists.txt` |

No hold'em game, trainer, store, backend, GUI or Metal source changed; `spot.cpp` changes only paths that a hold'em
no-limit spot never takes (pinned by G8).

### 9.2 Gates

| Gate | Result |
|---|---|
| G1 classes | Burnside 169 / 16,432 / 134,459 / 962,988. Brute-force orbits: PLO4 270,725 hands and PLO5 2,598,960 hands, orbit count = class count, 0 hands off their orbit's class, 0 classes shared by two orbits, sizes sum to C(52, K), table = indexer on every hand (`pl8_classes_plo4_orbits`, `pl8_classes_plo5_orbits`); PLO6: see §9.4 |
| G2 settlement | 472,192 terminal settlements (PLO4 and PLO5; 2, 3, 6 seats; antes 0 / 7; pot and menu trees; rake 5% cap 300), 217,344 with side pots: utility = `settle_pots` within 1e-9, sums = minus the rake |
| G3 ranks | 6,300 seat ranks (PLO4 / PLO5 / PLO6) equal the independent oracle |
| G4 deal | no shared card, ascending hands, PLO4 / PLO5 / PLO6 at 2 seats and at the deck's limit (10 / 9 / 7); seats beyond the limit refused; HU PLO4 class chi-square 16,485 on 16,431 df (z 0.30) over 2^20 deals; weighted ranges P(As) 0.6801 against 0.6800 ± 0.0015; PLO6 weighted ranges refused, all-equal weights accepted as full |
| G5 K = 2 regression | 0 mismatches in deals, classes, buckets and utilities, equal store hashes and node-visit counts: push/fold HU (`23696eb59ce38a02`), mixed 3 and 6 seats with antes and rake, weighted ranges, restricted flops, MC10 HU blueprint with pruning, MC14 three-way blueprint, pot-limit hold'em blueprint |
| G6 PLO training | `plo_pot_2_100bb`: 197,184 infosets, 542,256 infoset-actions, 7,098,624 B; deterministic mode equal at 1 and 3 threads; after 2^21 Hogwild iterations the SB raises 50.4% of the top 5% (plo4_eq_v1) against 19.7% of the bottom 30% (which folds 46.1%); a pot-limit blueprint on `synthetic:merged:4:16,32,32` trains with pruning, every template raise is within the pot-limit maximum and some sit exactly at it (the entry's raise `a` would be an all-in under no-limit) |
| G7 infoset goldens | all 9 pot-limit cases, PLO4 and PLO5: the store layout equals the pinned literals (table below; PLO5 up to 1,717,713,725 infosets / 3,940,993,290 infoset-actions for `plo_menu_6_100bb_cap3`), decisions and actions recounted on the compiled tree, every preflop decision at the variant's class count; HU and three-way PLO4 blueprints: 12 / 69 preflop and 822 / 7,851 postflop decisions at their counts, 53,376 / 506,880 sampled classes all below their node's count (§9.6) |
| G8 NLHE unchanged | `check_preflop` pinned to main `eda7c06b`: 43 hold'em no-limit spots (39 golden cases, ranges with antes and rake, a range conflict, HU and three-way blueprints with 2 / 14 projected roots), 0 differ in spot key, normalized-JSON hash, diagnostics or projections (§9.6); `check_preflop_variant` = `check_preflop` on the golden cases; full suite in §9.3 |
| G9 microbenchmark | §9.4 (provisional: shared box) |

G7, PLO4 (store bytes from `StoreLayout`, padding included):

| Case | Infosets | Infoset-actions | Store |
|---|---:|---:|---:|
| `plo_pot_2_100bb` | 197,184 | 542,256 | 7.1 MB |
| `plo_pot_2_30bb` | 164,320 | 443,664 | 5.8 MB |
| `plo_menu_2_100bb` | 279,344 | 788,736 | 10.3 MB |
| `plo_pot_6_10bb` | 4,798,144 | 9,908,496 | 0.12 GB |
| `plo_pot_6_100bb_ante` | 15,495,376 | 33,356,960 | 0.41 GB |
| `plo_pot_6_100bb` | 15,528,240 | 33,455,552 | 0.41 GB |
| `plo_pot_6_100bb_cap3` | 47,965,008 | 107,991,104 | 1.34 GB |
| `plo_menu_6_100bb` | 48,014,304 | 104,852,592 | 1.29 GB |
| `plo_menu_6_100bb_cap3` | 209,918,800 | 481,621,920 | 6.0 GB |

### 9.3 Suite

- Box (linux-clang, Release, `nice -n 10`, `ctest -j4`): **129/129 passed, 0 failed**, the same 20 skipped by their
  own guards as on main (generated-on-request MCCFR / equity / gs.abs fixtures, the schema validator), 419 s. After the
  last source change (PLO range warnings in `check_preflop_variant`): `gpusolver_mccfr_tests pl8_` 23/23,
  `gpusolver_tests spot` 47/47, the spot / API / PL8 CTests 12/12. The build is clean (no warnings).
- Mac (Apple clang, `macos-asan`: ASan + UBSan, RelWithDebInfo): `gpusolver_mccfr_tests pl8_` 23/23 in 7.8 s (no case
  near the fast subset's 8 s cut, so nothing joins `fast_skip.txt`), `pl8_plo classes --cards 4` and `bench --smoke`
  clean. The deterministic store hashes of G5 are the same on the Mac (arm64) as on the box (x86-64). No GUI or Metal
  source changed, so no app build.
- `pl8_plo classes` (box, 4 threads): K = 6 brute force over 20,358,520 hands, 962,988 orbits, 0 off-class, 0 shared,
  5.6 s; K = 5 0.6 s; K = 2 169 orbits. G1 is now brute-force verified for every K.

### 9.4 Microbenchmark (G9; provisional)

`pl8_plo bench --seconds 2 --threads 4`, box (Ryzen 9700X, linux-clang), under `~/gpusolver/.measure.lock`, one
run, load average 3.8 at the start and 4.8 at the end (other packages running): **provisional**. ns per operation.

| Row | Hold'em | PLO4 | PLO5 | PLO6 |
|---|---:|---:|---:|---:|
| deal, HU (classes included) | 80 | 114 | 217 | 234 |
| deal, 6 seats | 163 | 273 | 571 | 641 |
| preflop class: table / indexer | | 2.4 / 26.7 | 3.3 (table, 10.4 MB: cache misses) | 32.0 (indexer) |
| river rank, `evaluate_omaha` per hand | | 53.7 | 82.9 | 120.0 |
| `OmahaBoardEval` build per board | | 7,767 | 7,792 | 7,809 |

- HU PLO4 postflop buckets per deal (3 streets × 2 seats): merged index mod B (3 prepares + 6 lookups) **563**,
  lossless Waugh index mod B 332. The merged figure matches PL1m's quiet-box 509 ns per HU traversal.
- **Deal + bucket, HU PLO4** (deal with classes, 2 Omaha ranks, 6 merged buckets): **967 ns against the 1.5 µs
  planning figure** of plo_scope.md §4.1.3: passes (provisional).
- `evaluate_omaha` per hand is slower than the plan's Mac figure (30 ns) on this box; the pair table pays off above
  7,767 / (53.7 − about 2.5) ≈ 150 hands per board, so ES keeps the naive path (plo_scope.md §3.2's rule holds).
- ES (Hogwild), µs per MCCFR iteration (two traversals), 1 thread / 4 threads:

| Game | Infoset-actions | 1 thread | 4 threads |
|---|---:|---:|---:|
| HU hold'em, `plo_pot` tree as pot-limit hold'em, equity leaves | 5,577 | 0.378 | 0.106 |
| HU PLO4, `plo_pot_2_100bb`, equity leaves | 542,256 | 0.912 | 0.200 |
| HU hold'em blueprint (bet 50%, raise max, cap 1; `synthetic:iso` 64 / 2,000 / 2,000) | 3,540,873 | 5.60 | 1.13 |
| HU PLO4 blueprint, same tree, `synthetic:merged` 64 / 2,000 / 2,000 | 4,077,552 | 9.55 | 2.14 |

  PLO4 costs 1.7× hold'em per iteration on the same blueprint tree (card work: 4-card deals, Omaha ranks, merged
  lookups); the plan's line model (6.8 µs per thread-iteration on SRP PL1, plo_scope.md §4.1.3) is the right order.
  These replace the plan's estimates for this tree only; the PL11 run measures the real blueprint.

Rerun 2026-12-11 03:56 on the merged review-fix build (box, measure lock, one run; load average 8.8 at the start
and 5.9 at the end, from another package building, so still not a fully quiet box): deal + 2 ranks + 6 merged
buckets, HU PLO4, **956.5 ns** (plan 1,500); merged buckets 561.9 ns, lossless 336.9 ns per deal; ES HU PLO4
preflop 0.871 / 0.199 µs per iteration at 1 / 4 threads, HU PLO4 blueprint on the placeholder 6.436 / 1.558
(hold'em twin 5.554 / 1.012). Deal, class, rank and bucket rows are within about 1% of the first run; the
blueprint ES rows are faster than its loaded-box 9.55 / 2.14. G9 passes.

### 9.5 Decisions for the user, and what remains

Decisions (conservative defaults taken, §7): (1) the API keeps refusing Omaha and pot-limit preflop spots until the
backend is ported; (2) the variant game is a copy of the NLHE game's settlement and postflop code, pinned to it by the
K = 2 regression, not a template of `PreflopGame`; (3) the PLO placeholder postflop is the merged index mod B;
(4) PLO6 weighted preflop ranges are refused; (5) no EQR leaves for PLO; (6) hold'em classes keep the grid order.

Remaining for PL8's next slice (each item small and independent of PL9's quality work):

1. **PL9 adapter** (after both branches merge): a `CardBucketing` over `cardabs::OmahaAbstraction` (pl/pl9's
   `omaha_abstraction.hpp`): `prepare` stores its `OmahaBoard` (a `MergedBoard` + slice pointer + base, about 104 B,
   trivially copyable: fits `BoardState`'s 128 B), `bucket` = `abs.bucket(board, hole)`, `buckets(slot)` =
   `num_buckets(street)` (u32: board-local flop ids are board classes × B_f, 112,320 for PLO4 at 64). About 40 lines;
   a test that its buckets equal `street_buckets` on random deals.
2. **Backend port**: `nlhe_mccfr` (or the renamed `mccfr`) lists `variants` / `limits`; its engine and backend run
   `VariantGame` for Omaha spots; `tree/v2` with the variant's class count; gs.sol/2 PLO preflop rows (`layout.classes`
   16,432, plo.md §3.6); queries, values, LBR and locks by class id; then `check_preflop` lifts its refusals (an audit
   of "last action = all-in" assumptions first, pl3r.md §9.5).
3. **GUI**: `preflop_spot_json` keeping `game.variant` / `game.limit`, with PL7a's variant selector.
4. **Projection of PLO blueprints for browsing** (`Blueprint::root_spot` writes hold'em spots with hold'em ranges):
   PL5 / PL10.
5. A quiet-box rerun of `pl8_plo bench` for a non-provisional G9.

### 9.6 Review fixes (2026-12-11)

An independent review found no blocking defect and seven minor or nit findings; each was checked before acting.

| Finding | Verified | Fix |
|---|---|---|
| G7 goldens tautological (the test multiplied the numbers the game used) | yes | The 18 PLO4 / PLO5 infoset and infoset-action counts are pinned literals in the test; decisions and actions are recounted on the compiled tree; every preflop decision must carry the variant's class count. New `pl8_game_class_ranges`: on HU and three-way PLO4 blueprints every postflop decision carries its street's bucket count (16 / 32 / 48, never 16,432) and the classes of sampled deals stay below their node's count (catches a wrong count or an overflowing id) |
| G8 cannot see a change to `check_preflop`'s no-limit output | yes | `test_pl8_spot_golden.cpp` pins `check_preflop` to main: the same test, built on main `eda7c06b` (with only `pl8_testing.hpp`'s `build()` pointed at `check_preflop`), wrote `tests/fixtures/mccfr/pl8_check_preflop_nl.json` (spot key, FNV-1a of the normalized JSON, diagnostics count and hash, hash of every projected root for the blueprint spots; 43 spots). The branch reproduces it exactly |
| Spot layer accepts Omaha ranges the game refuses | yes (PLO6 "AA****" accepted after an 81 MB evaluation; "AsAhAdAc" twice accepted) | `check_preflop_variant` refuses PLO6 explicit ranges other than the full one without evaluating them, and checks Omaha dealability with the new `gs::hands_dealable` (range.hpp): a counting bound (per card, rank and suit, the seats' minimum holdings against the deck) answers "AA**" for three seats and "AAA**" + "AA***" at once, then `ranges_dealable`'s exact search over K-card masks (kUnknown warns, as for hold'em). Omaha ranges are scanned with `for_each` (no dense vector). `VariantGame` uses the same search before its trial deals, so "AsAhAdAc" twice now fails with "cannot be dealt together" |
| `VariantGame` keeps a copy of the dense weights | yes | The constructor releases `settings_.weights` once the alias tables are built (documented on `GameSettings::weights`); the test moves its settings in. `pl8_game_weighted_ranges` max RSS: 502 MB before, 264 MB after (box, `/usr/bin/time -v`; what remains is the test's own 2 × 81 MB PLO6 vectors and the class tables) |
| Design text disagrees with code and tests | yes, (a)-(g); (h) half: the row's bold status without a separator follows the PL3r row's convention | §2.1 `members` is u32, §2.3 shows the prepare / bucket interface, §5 G4-G6 give the tests' sample sizes and bands, §6 drops the `train` subcommand, the tool and CMake comments say about 6 s for K = 6, the status line says "core slice" as the roadmap row does |
| Bench load average "n/a" on macOS | yes | `getloadavg` (Linux and macOS): the Mac smoke prints "load average 3.33 4.53 4.91" |
| New cases join the TSan run unmeasured | yes (no TSan build here either) | `pl8_classes_plo5_orbits` (single-threaded, 2.6M hands × 24 permutations twice) is deny-listed in `tsan_gpusolver_mccfr_tests`; the Hogwild training case stays in, it is the one TSan should see |

Suites after the fixes: box (linux-clang, Release, `nice -n 10`, `-j4`, load average about 10) build clean with 0 warnings, full ctest **129/129 passed**, the same 20 skipped by their own guards, 582 s; `gpusolver_mccfr_tests pl8_` 26/26, `gpusolver_tests spot` 47/47. Mac `macos-asan` (ASan + UBSan): `gpusolver_mccfr_tests pl8_` 26/26 in 7.9 s.

## 10. Second slice (pl8b): the PL9 adapter and the backend port

Branch `pl/pl8b` from main `8013fb98`, 2026-12-11: items 1 and 2 of §9.5 (both PL8's core slice and PL9 are
merged). Out of scope: the GUI (item 3, PL7), projections of PLO blueprints for browsing (item 4, PL5 / PL10).
PL5 (`pl/pl5`, PLO exact saves) also touches gs.sol/2; it had no design document when this slice started, so the
gs.sol/2 changes here are additive only (new `game` values, `layout.hand_space` on non-hold'em files only, the
`classes` count as a parameter) and follow plo.md §6.1, the contract both packages implement.

### 10.1 Scope and delivery order

The task's order, each step usable on its own; anything not ported keeps refusing through the API:

| Step | Item | Where |
|---|---|---|
| 1 | **PL9 adapter**: `table_bucketing(shared_ptr<const cardabs::OmahaAbstraction>)`, a `CardBucketing` over PL9's tables, sized by `num_dense_buckets` with `dense_bucket` ids (PL9's open note: board-local flop ids are board classes x B_f, 112,320 at PLO4 / 64, while a reduced table covers a few boards); a test against `street_buckets`; a reduced-table HU PLO4 blueprint training smoke | `src/mccfr_engine/omaha_table_buckets.{hpp,cpp}`, `tests/mccfr_engine/test_pl8b_adapter.cpp` |
| 2 | **Engine and backend**: `nlhe_mccfr` lists `variants` {nlhe, plo4, plo5, plo6} and `limits` {nl, pl}; an Omaha spot routes (`SolveBackend::route`, as MC14's three-way spots) to a new `VariantBackend` over `VariantGame` + MC4's trainer (`variant::Engine`); pot-limit hold'em stays on the NLHE backend (169 classes, every feature) after the audit of §10.4; `tree/v2` with the variant's class count | `src/mccfr_engine/variant_engine.{hpp,cpp}`, `variant_backend.{hpp,cpp}`, `preflop_backend.cpp` (routing, caps), `src/mccfr/preflop_tree.cpp` |
| 3 | **gs.sol/2 PLO preflop rows**: game `plo4_preflop` (`plo5_preflop`, `plo6_preflop`), `layout.classes` = the variant's class count, `layout.hand_space`; Full / Standard / Preflop-only saves, checkpoints, opening, continuing | `src/mccfr_engine/preflop_solution.{hpp,cpp}` (parameterized), `variant_backend.cpp`, `src/api/registry.cpp` |
| 4 | **Queries and values by class id**: resolve / line / navigate / node / chance / canonical paths on the preflop tree; NodeView range-level fields (`seat_combos`, `action_freq`, `action_combos`, `line_freq`) from class rows weighted by class sizes (plo.md §6.2: no per-hand arrays for PLO); the root EVs by sampling; per-class rows for tests and for PL6 / PL7 | `variant_backend.cpp` |
| 5 | **LBR and locks**: hold'em pot-limit has them (NLHE backend); Omaha refuses with kUnsupported (capability `node_locking` false; `lbr_runner`, `policy_snapshot`, `project`, `abstract_policy` the interface's refusals) | |
| 6 | **Lifting `check_preflop`'s refusals** after the audit; `pushfold_exact` refuses Omaha itself (its tables are 169-class) | `src/spot/spot.cpp`, `preflop_backend.cpp`, `preflop_estimate.cpp` |

### 10.2 Contracts

**Adapter** (`gs::mccfr::variant`):

```cpp
// K = the table's hole cards; fingerprint = the table's ("sha256:..."); buckets(slot) = num_dense_buckets(street).
// prepare: OmahaAbstraction::prepare (std::out_of_range for a board the table does not cover) stored in BoardState;
// bucket: dense_bucket(board, hole). covers_all(): every street covers every board class.
std::shared_ptr<const TableBucketing> table_bucketing(std::shared_ptr<const cardabs::OmahaAbstraction> abs);
```

`OmahaBoard` is trivially copyable and must fit `BoardState` (128 B): a `static_assert`. Dense ids are the
storage contract: a blueprint's postflop infosets per street are decisions x `num_dense_buckets`, so a one-flop
table trains a 64-bucket flop, not 112,320. Turn and river are global streets (dense id = bucket id). A
reduced table can be dealt only boards it covers: the game must restrict its flops (MC11c `flops`) to covered
flops whose turn / river closure is covered (`OmahaBuildConfig::flops` coverage); the backend accepts only
tables with `covers_all()` (it has no flop restriction option) and refuses others with kUnsupported.

**Engine options** (the `nlhe_mccfr` schema, unchanged keys): `abstraction.fingerprint` of an Omaha spot is either
a synthetic placeholder (`synthetic:merged:K:F,T,R`, `synthetic:iso:K:F,T,R`, §2.3) or the sha256 fingerprint
of a gs.abs/1 Omaha file (`abstraction.file_hint` or the abstraction cache, `OmahaAbstraction::load`). The
hold'em synthetic form `synthetic:mod:F,T,R` is refused for Omaha. `terminal_model` must be `true_game`;
`showdown: "expected"` has no Omaha table and is ignored (dealt boards, logged), EQR leaves are refused (§7 5).

**Capabilities.** `nlhe_mccfr_info()`: `variants` {nlhe, plo4, plo5, plo6}, `limits` {nl, pl}; `pushfold_exact`:
{nlhe} / {nl, pl}. A solution names its own (PL4b's rule): a hold'em no-limit solution keeps the defaults
({nlhe} / {nl}: unchanged bytes and values), a pot-limit one {nlhe} / {pl}, an Omaha one {plo4} / {pl or nl}. An
Omaha solution: `preflop`, `multiway`, `sampled`, `card_abstraction` (with postflop), `resumable` (Full saves
of preflop-only trees), `exact_values` / `exploitability` / `node_locking` / `runouts` false, save modes Full,
Standard, Preflop-only without postflop, Preflop-only with it (§10.6 2).

**tree/v2.** `rules::tree_v2_bytes(tree, classes = 169)`: the first-value index of a decision advances by
`classes x (k - 1)`; the 169 default gives today's bytes.

**gs.sol/2 PLO preflop files** (plo.md §3.6, §6.1):

| Key | Hold'em (unchanged) | Omaha |
|---|---|---|
| `game` | `nlhe_preflop` / `nlhe_blueprint` | `plo4_preflop` / `plo5_preflop` / `plo6_preflop` |
| `layout.classes` | 169 | 16,432 / 134,459 / 962,988 |
| `layout.hand_space` | absent | `{"variant": "plo4", "cards": 4, "count": 270725, "order": "colex"}` (plo.md §3.3) |
| `strategy/preflop` | per decision 169 x (k - 1) f32 | per decision `classes` x (k - 1) f32 in class-id order (`RoundIndexer({K})`, §2.1); a record over 1 MiB is its own chunk (the writer's existing rule; the reader's bound 64 MiB) |
| `state/regrets`, `state/averages` | 169 x k | `classes` x k (PLO6 Full saves refused when a record passes 64 MiB) |
| `summary/preflop` | per decision: path, actor, actions, `action_freq`, `seat_combos` | the same fields (range level, class-size weighted) |

`PreflopSaveInput` gains `classes` (169) and `game` ("" = the hold'em name), `PreflopFile` `classes` and
`hand_space_json`; `read_profile` / `read_state` / `verify_tree` take the file's class count. A hold'em file is
written and read by the same code path with 169, byte for byte.

**Queries.** Paths, lines, chance views and the McTree node form are the hold'em backend's (the stub's
`parse_mc_spot` learns to skip hold'em range parsing for an Omaha spot). NodeView of an Omaha preflop node:
header, flags, `resolved_path`, seats; `seat_combos` (sum of each seat's class weight x its own strategy along
the line), and with `kStrategy` the actor's `action_freq` / `action_combos`; header `line_freq`. Card removal
between seats is ignored, as for hold'em `line_freq` (§8.3 of gsol_format.md: `summary/preflop`). Per-hand arrays
stay empty (plo.md §6.2, PL4b). `seat_ev` at the root after a value pass (sampled root values of the game, with
`ev_se`); `values_estimated` true. A postflop node of a PLO blueprint answers kUnsupported (item 4). Per-class
rows: `VariantBackend::class_rows(path)` (tests now; PL6's `query_hands` `iso` key after it merges).

### 10.3 Algorithms

- **Routing**: `PreflopBackend::route` returns a `VariantBackend` when `kind == kMccfr` and the spot's
  `game.variant` (read by `check_preflop_variant`) is an Omaha one. `open_backend` routes files whose game is
  `plo*_preflop` to `open_variant_solution`.
- **Training**: `variant::Engine` = `Trainer<VariantGame>` on its own pool, the options of `nlhe::default_options`
  and the same option parser; metrics `avg_pos_regret_mbb`, `samples`, `pruned_pct`, `ev_seat<s>` from
  `variant::root_values` (deals from (seed + 7919, purpose kValuePass), a policy walk enumerating preflop actions
  and sampling postflop ones, as `nlhe::root_values`).
- **Range-level class weights**: seat s's weight of class c = the number of hands of c with full ranges
  (`members(c)`), else the sum of the hand weights of the class (a pass over the dense weights at build).

### 10.4 Audit: "the last action is the all-in" (pl3r.md §9.5)

Every reader of preflop edges was checked for an index-based all-in: `tree_v2_bytes` (incoming kind 7 only for
`ActKind::kAllIn`), the McTree action form (`make_action`: label, size bucket by kind), the NLHE backend's
postflop action form, `play::action_code`, LBR's `kind_code`, the pushfold terminal model (terminal kinds), the
locks (actions named by token), the app's spot selector (by `ActionKind`), the navigator (by kind), the
blueprint's template key, EQR pot types (raise level). None takes the last edge as the all-in; pot-limit `R<to>`
maxima below the stack are `kRaise` everywhere. A test pins it: on pot-limit trees every edge's McTree action
kind is kAllIn exactly when the compiled edge's kind is kAllIn, and some decision ends in a `kRaise`.

### 10.5 Gates

| Gate | Threshold |
|---|---|
| G10 adapter | on a reduced PLO4 table (one flop, its turn / river closure): `buckets(slot)` = `num_dense_buckets`; 3,000 random deals x 2 seats x 3 streets: bucket = `dense_bucket(street, street_buckets(hole, board)[street])` and < `buckets(slot)`, 0 mismatches; an uncovered flop throws std::out_of_range from `prepare`; the fingerprint is the table's |
| G11 reduced-table blueprint smoke | HU PLO4 pot-limit blueprint (`small_entry`) on the table with `flops` = the covered flop: the store's postflop infosets = Σ decisions x dense counts; deterministic mode bitwise equal at 1 and 3 threads after 4 rounds of 1,024; every sampled bucket < its node's count |
| G12 backend | API job (`nlhe_mccfr`) on HU `plo_pot_2_100bb` PLO4, deterministic: store hash after 3 rounds equals a direct `Trainer<VariantGame>` run with the same options; `capabilities` {plo4} / {pl}; root `action_freq` = class-size-weighted rows within 1e-9 and sums to 1; `seat_combos` = 270,725 at the root for a full range; line / navigate / chance / canonical paths; a three-seat PLO4 job builds and iterates; a PLO blueprint job on the merged placeholder trains |
| G13 gs.sol/2 | Full, Standard and Preflop-only saves: header `game` `plo4_preflop`, `layout.classes` 16,432, `layout.hand_space`; reopening gives the saved rows exactly (f32); a Full save continues bit for bit in deterministic mode (3 + save + 3 rounds = 6 rounds' store hash); Save As of an opened file reproduces the sections |
| G14 hold'em unchanged | full ctest on the box; every NLHE store hash, gs.sol/2 golden and fixture; `tree_v2_bytes(t) == tree_v2_bytes(t, 169)`; `check_preflop` on the 43 pinned hold'em no-limit spots (`pl8_check_preflop_nl.json`) unchanged; `nlhe_mccfr` hold'em solutions' capabilities unchanged |
| G15 pot-limit hold'em | an API job on a pot-limit hold'em HU spot: build, solve, node values, LBR, locks, Full save + reopen + continue; capabilities {nlhe} / {pl}; the audit test of §10.4 |
| G16 refusals | `pushfold_exact` refuses an Omaha spot (build and estimate, at /game/variant); an Omaha solution's LBR, locks, projection and head-to-head answer kUnsupported; a reduced Omaha table in a build is refused; the hold'em synthetic fingerprint is refused for Omaha |

### 10.6 Decisions (conservative defaults)

1. **A separate backend for Omaha, routed from `nlhe_mccfr`.** The hold'em backend's queries, values, LBR and
   locks are 1,326-combo code; porting each to K-card classes in place would touch every hold'em path. The
   Omaha backend serves the preflop tree with range-level views (PL4b's rule for PLO solutions), so no hold'em
   object code changes beyond routing. Pot-limit hold'em stays on the hold'em backend with every feature.
2. **PLO blueprints save Preflop-only** (a `plo4_preflop` file of the preflop strategy) until item 4 browses
   PLO blueprints: a `plo4_blueprint` file would carry postflop rows no reader serves yet. Standard / Full saves
   and checkpoints of a PLO blueprint answer kUnsupported, so PLO blueprints do not continue across sessions yet.
3. **Values**: the root EVs only (sampled); node values, EQR and equity at other nodes are absent for Omaha
   (the hold'em estimator is per class of 169 and per combo of 1,326 postflop).
4. **Locks and LBR for Omaha: refused.** A gs.locks/1 document names hold'em hands; an Omaha lock language and
   an Omaha LBR responder are new work (§10.8).
5. **`check_preflop` lifts both refusals** once steps 1-5 are in: pushfold_exact refuses Omaha in its own build
   and estimate, every unported feature refuses through its capability and kUnsupported.

### 10.7 Test plan

`tests/mccfr_engine/test_pl8b_adapter.cpp` (G10, G11: one reduced table built once per process, about seconds),
`test_pl8b_backend.cpp` (G12, G13, G16 through `gs::api`), `test_pl8b_holdem_pl.cpp` (G15, §10.4's audit
test), the existing `test_pl8_spot.cpp` / `test_spot_pl3.cpp` refusal cases updated to the lifted behaviour, and
G14 by the full suite.

### 10.8 Risks

- The reduced-table build in G10 / G11 must stay small (one flop, sampled runouts, small budgets): measured
  in §10.9; if it is too slow for the suite it moves behind an option.
- PLO6 Full saves of wide trees pass the reader's 64 MiB chunk bound: refused at save time.
- Memory: a 6-max PLO4 store is GBs (§4); the backend's estimate reports it with the variant's class count.

### 10.9 Results (2026-12-11)

Every step of §10.1 is in; nothing in the delivery order was left for later. Box linux-clang (Zen 5, loaded by
other work), one run per configuration.

| Gate | Result |
|---|---|
| G10 adapter | reduced PLO4 table (flop Jh8h4c, its turn / river closure; 8 / 16 / 24 buckets) built in 5.8-6.4 s at 4 threads, fingerprint `sha256:42acf71e…`; dense counts 8 / 16 / 24; 3,000 deals x 2 seats x 3 streets = 18,000 lookups, **0 mismatches**; an uncovered flop throws from `prepare` |
| G11 reduced-table blueprint | HU PLO4 pot-limit blueprint with rake, `flops` = the covered flop: 214,688 infosets (= the formula), 311,089 decision visits after 4 rounds of 1,024; store hash `c5d56f0ee92e3656` at 1 and 3 threads (bitwise equal); every sampled bucket below its node's count |
| G12 backend | `nlhe_mccfr` routes `plo_pot_2_100bb` PLO4 to the variant backend; after 3 deterministic rounds all 16,432 x 3 root class rows equal a direct `Trainer<VariantGame>` run bit for bit (the rows are the averaged store, so this is the store-hash gate read through the backend); root `action_freq` = class-size-weighted rows within 1e-9, sums to 1, `seat_combos` 270,725, no per-hand arrays; capabilities {plo4} / {pl}; `ev_seat0 + ev_seat1` = 0 (mbb), root `seat_ev` sums to the 150-chip pot; line / navigate / chance / canonical paths / fold terminal / postflop path kNotFound; a three-seat PLO4 job trains; a PLO4 blueprint on `synthetic:merged:4:16,32,32` trains, its postflop paths answer kUnsupported |
| G13 gs.sol/2 | Full / Standard / Preflop-only saves: `game` `plo4_preflop`, `layout.classes` 16,432, `layout.hand_space` `{"cards":4,"count":270725,"order":"colex","variant":"plo4"}`, 12 `summary/preflop` nodes; reopened rows = the live rows rounded to f32 exactly (every class, every action but the remainder); Save As of an opened Standard file reproduces `strategy/preflop` byte for byte; Full save after 3 rounds + 3 more = 6 uninterrupted rounds: `strategy/preflop`, `state/regrets`, `state/averages` byte-identical, `parent_solution_id` set; the hold'em loader refuses the file (kFormat) |
| G14 hold'em unchanged | full ctest on the box (linux-clang, -j4): **137 / 137 passed** on the final code (507 s; a run before the last test additions: 137 / 137 in 463 s; 20 skipped: the reference-data and long-build entries main skips too); every NLHE store hash, gs.sol/2 golden and fixture in it; `tree_v2_bytes(t) == tree_v2_bytes(t, 169)` (NL and PL hold'em trees; since §10.10 also pinned to main's bytes); the 43 pinned hold'em no-limit `check_preflop` spots unchanged (`test_pl8_spot_golden.cpp`: "43 hold'em no-limit spots, 0 differ from main"); hold'em no-limit solutions' capabilities `variants` {nlhe} / `limits` {nl} (the defaults); `api_pl4b` caps tests pass |
| G15 pot-limit hold'em | HU 20 bb pot-limit menu blueprint (`synthetic:mod:8,8,8`): 2 rounds, capabilities {nlhe} / {pl}, root strategy 1,326 x k, root `seat_ev`, the root's last action a `kRaise` (the pot-limit maximum), a lock document at the root checks (1,326 rows), LBR 2,388 ± 452 mbb on 200 deals; Full / Standard saves (`layout.classes` 169) reopen (root strategy within 1e-6, f32), the Full save continues 2 + 2 = 4 rounds byte for byte |
| §10.4 audit test | 1,146 decisions of three-seat pot-limit hold'em and PLO4 trees (10 / 20 / 100 bb, the pot and menu profiles): 306 all-in edges, 230 decisions end in a raise, McTree action kind = compiled edge kind and child ids equal everywhere: **0 mismatches** |
| G16 refusals | `pushfold_exact` refuses an Omaha spot in estimate (kInvalidArgument at /game/variant) and build (job failed, "hold'em"); an Omaha solution's locks, LBR, head-to-head answer kUnsupported, projection fails; `synthetic:mod` and `synthetic:merged:5` refused for PLO4; a reduced gs.abs/1 Omaha table in a build: kUnsupported ("covers only some boards"); `terminal_model` other than `true_game` refused; `nlhe_mccfr` estimate of HU PLO4 = 7,098,624 bytes (§9.2), `preflop_classes` 16,432 in the details |

**Sanitizers.** Box linux-clang-asan (ASan + UBSan, the suite's options): every `pl8b_` case, `pl8_spot*` and
`spot_pl3*` pass clean. The three adapter cases take 19-23 s each under ASan (each process builds the reduced table
once); they join `tools/sanitizers/fast_skip.txt` (the nightly full run keeps them); the backend cases take 0.1-1.5 s.

**What changed for existing tests.** `spot_pl3_refusals` and `pl8_spot_variant_normalization` asserted the two
refusals; they now assert that `check_preflop` accepts the same spots and equals `check_preflop_variant` (the
pot-limit example with a `cap_mode: "allin"` postflop tree is still refused, at `/cap_mode`, by the rule layer).

**Follow-ups (not in this slice).** PLO blueprint Standard / Full saves and browsing their postflop (item 4,
decision 2); an Omaha lock language and LBR responder (decision 4); per-class rows through `query_hands` (PL6's
`iso` key, after PL6 merges); a full-size PLO4 table for blueprints (PL9's follow-up build); the GUI (item 3).

### 10.10 Review fixes (2026-12-11)

An independent review of the branch found no blocking issue and seven smaller ones. Each was checked against the
code before it was fixed; all seven held.

1. **Estimate and memory with a gs.abs/1 Omaha table.** The estimate took bucket counts only from `synthetic:`
   placeholders. A real table's fingerprint kept the hold'em default of 1,000 per street, about 100x too few for a
   full-size PLO4 / 64 flop (112,320 board-local ids). It also left the table's memory out of the bytes. The
   backend's memory figure left the table out too. Fix: `table_header_info` (omaha_table_buckets.hpp) reads the
   table's header alone (`OmahaAbstraction::read_header_json`; no table is decoded) and gives the dense counts per
   street, full coverage or not, and the loaded table's bytes. `table_file` finds the file the way the build does
   (file hint, else the cache), and the build now uses the same function. The estimate counts the postflop store
   with the table's counts and adds the table's bytes, which are also in the details as `postflop.table_bytes`. It
   warns when the table covers only some boards or has another K, since the build refuses both, and when the file
   cannot be read. `TableBucketing::table_bytes()` gives the same figure from a loaded table, and the variant
   backend adds it to `memory_bytes`. Tests: the estimate on the reduced table (buckets 8 / 16 / 24, bytes = a
   placeholder's + the table's, the reduced-table warning, a missing file's warning); the header sizes equal the
   loaded table's; a full-size header gives 1,755 x B_f flop ids.
2. **Dev tools lost their Omaha guard.** `mc10_blueprint`, `mc11c_converge` and `mc12a_lbr` call `check_preflop`
   and build `nlhe::PreflopGame` / `nlhe::Engine`. After the refusals were lifted they would have trained hold'em
   on a PLO tree. Fix: `nlhe::PreflopGame` refuses a tree whose `game.variant` is not `nlhe` (std::invalid_argument
   at `/game/variant`). That covers every tool and any later caller. Pot-limit hold'em is unaffected. Test:
   `pl8b_holdem_game_refuses_omaha_tree`.
3. **Capabilities with no test.** New tests: `pl8b_backend_pushfold_pot_limit` (pushfold_exact on a heads-up 10 bb
   pot-limit hold'em spot: estimate, 20 iterations, nashconv finite, EVs sum to 0, capabilities {nlhe} / {pl});
   `pl8b_backend_plo5_save_and_open` (a PLO5 job: Full save with game `plo5_preflop` and 134,459 classes, reopened
   with the same root frequencies, root `seat_combos` C(52, 5)); and `pl8b_backend_weighted_range_and_reach_views`
   (a PLO4 seat with range `AA**`: root `seat_combos` 6,961 = 6 x 1,128 + 4 x 48 + 1, the other seat 270,725).
   PLO6 jobs are still not in the suite: a heads-up PLO6 store alone is about 416 MB.
4. **Reach copies in summaries and queries.** `summary_preflop` copied every seat's class-reach vector for each node
   on its stack (7.7 MB per seat per node at PLO6). It now walks depth-first with one reach vector per seat,
   updated in place. Each level saves only the actor's vector, to restore after each child. The products are the
   same, in the same order. A node header with `line_freq` used to rebuild the reach once per earlier decision.
   It now makes one pass, collecting the taken actions' frequencies as it goes. Test: the reach-views case above
   compares every summary node's `action_freq` and `seat_combos` with the class rows' weighted sums. It also checks
   every node's `line_freq` against the product along `line()`.
5. **Gates that checked themselves.** `pl8b_holdem_tree_bytes_unchanged` now pins the FNV-1a 64 of the NL and PL
   hold'em trees' bytes: `ec396952b14eac49` and `ba7c3e3f865e507b`. These were checked against main's own
   `tree_v2_bytes` (8013fb98, built in place of the delegating overload for one run on the box), so the gate no
   longer compares the function with itself. The audit now also reads the incoming-kind byte of every tree/v2
   record (7 exactly for an all-in edge, 6 for a raise). On hold'em trees it also checks `play::action_code` for
   every edge: 1,420 codes, 0 mismatches. LBR's `kind_code`, the navigator, the template key and EQR pot types are
   still audited by hand only (§10.4); they are internal to their files.
6. **Shared scratch directory.** The pl8b tests now write to a per-process directory (`gs::test::ScopedTempDir`),
   removed when the process exits, so parallel runs never share files and nothing is left in /tmp.
7. **Roadmap row.** The PL8 and PL9 rows now say their first slices are merged. The PL8b text says which variants
   the suite covers (PLO4 and PLO5; PLO6 untested).

The merge note is unchanged: PL5 may need a small merge in preflop_solution.{hpp,cpp} and registry.cpp.

**Results of the fixes.** These ran on the box (linux-clang, loaded by other work), one run per configuration.
- Full ctest: **137 / 137 passed** in 463 s, with the same 20 skips as main.
- The `pl8b` cases: 16 / 16 pass in 10 s in one process. The original numbers are unchanged: 18,000 lookups with 0
  mismatches, 214,688 infosets, store hash `c5d56f0ee92e3656`, the audit's 1,146 / 306 / 230, and LBR 2,388 ± 452.
- pushfold_exact on the 10 bb pot-limit spot: nashconv 10.14 mbb after 20 iterations.
- ASan + UBSan (linux-clang-asan, the preset's options): every `pl8b_` and `pl8_spot` case and `spot_pl3` passes
  clean. The new header-info case builds the reduced table, so it joins `fast_skip.txt` with the other adapter
  cases.
- AppleClang `-fsyntax-only -Wall -Wextra -Wpedantic` on the changed sources and tests: no new warnings.
