# PL8: MCCFR variant plumbing (K-card deals, Omaha showdown, 16,432-class preflop)

Package PL8 of the PLO roadmap (plo_scope.md §8.2; engine A §4.1.1-§4.1.3, preflop §5.5, multiway §5.6; contracts
plo.md §2, §3.3-§3.6; what PL3r left, pl3r.md §9.5; the merged index, pl1m.md). Branch `pl/pl8` from main
`eda7c06b`, 2026-12-11. PL9 (PLO abstraction tables) is built in parallel on `pl/pl9`.

Status: **design** (this section and §1-§8); results in §9.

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
| Golden infoset counts for 16,432 classes | **yes**: a test over every pot-limit case of `tree_counts.json` (the fixture's `infosets` stay × 169, pl3r.md §6) | `tests/mccfr_engine/test_pl8_*.cpp` |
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
  uint64_t members(uint32_t cls) const;            // hands in the class (orbit size)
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
  virtual uint32_t buckets(int slot) const = 0;                  // slot 0 flop, 1 turn, 2 river
  virtual uint32_t bucket(int slot, const HoleCards& h, const Card* board) const = 0;  // board: 3 + slot cards
  virtual const std::string& fingerprint() const = 0;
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
- The per-deal cache holds one bucket per (seat, street) as in the NLHE game.

### 2.4 Spot layer

- `spot::check_preflop_variant(text)`: `check_preflop` without the two PL3r refusals. Its normalized JSON writes
  `game.variant` (the canonical name), `game.limit` for every spot except `nlhe` + `nl` (plo.md §2.1), the `allow`
  bit as `"max"` under pot-limit (pl3r.md §3.1: no-limit keeps `"allin"`, so no hold'em key changes), and Omaha
  ranges as `PloRangeExpr::normalized()` (full ranges absent). Seat-count limits per deck come from the rule
  layer. For `nlhe` + `nl` its output equals `check_preflop`'s byte for byte (tested).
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
| G4 deal | no shared card in 10^5 deals (K = 4, 5, 6; 2-10 / 2-9 / 2-7 seats); HU PLO4 class frequencies over 2^20 deals against the orbit sizes: chi-square z-score within ±6; weighted ranges deal only weighted hands, with frequencies within 5 sigma of the weights |
| G5 K = 2 regression (PV1 for ES) | the variant game with variant `nlhe` gives the NLHE game's store hash after deterministic training: HU push/fold, a 3-seat mixed tree with antes and rake, weighted ranges, a MC10 blueprint with synthetic buckets, a MC14 three-way blueprint; and equal utilities on 10^4 deals of every terminal. 0 differences |
| G6 PLO training | Trainer on HU `plo_pot_2_100bb` PLO4: store layout 197,184 / 542,256; deterministic mode bitwise equal at 1 and 3 threads; after 2^21 iterations the SB's average raise frequency is higher for AAKK double-suited than for 7-2-3-8 rainbow-ish trash (well-separated classes); a pot-limit blueprint with the merged placeholder trains and its postflop infosets equal decisions × B |
| G7 infoset goldens | every pot-limit case of `tree_counts.json`: `StoreLayout.infosets` = decision_nodes × 16,432 and infoset_actions = actions × 16,432 (PLO4), × 134,459 (PLO5) |
| G8 NLHE unchanged | full ctest on the box (linux-clang): every existing store hash, golden, path vector, spot key; `check_preflop_variant` = `check_preflop` on every no-limit golden case; projections of no-limit spots byte-identical |
| G9 microbenchmark (provisional, reported) | one run per configuration under `~/gpusolver/.measure.lock`, load recorded. Planning figure (plo_scope.md §4.1.3): deal + 2 Omaha ranks + 6 bucket computations of one HU PLO4 iteration ≤ 1.5 µs; reported, not failed, because the box is shared |

## 6. Test plan

`tests/mccfr_engine/test_pl8_classes.cpp` (G1), `test_pl8_game.cpp` (G2-G4, G6, G7), `test_pl8_regression.cpp`
(G5), `test_pl8_spot.cpp` (spot layer: variant normalization, `max`, PLO ranges, the projection's limit, the API
refusals unchanged, hold'em equality). `tools/mccfr/pl8_plo.cpp` (`bench`, `classes --cards 6`, `train`: a
pot-limit spot through the whole chain with timing). All tests in Release in seconds; the 2^21-iteration
training check about 10 s on 4 threads (in the sanitizer fast-skip list if it is slow there).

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
4. **PLO6 weighted ranges refused** in the game (a dense alias over 20M hands per seat); PLO6 full ranges work.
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
