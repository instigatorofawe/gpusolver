# PLO contracts (package PL0)

Status: **contract, 2026-12-09** (package PL0 of plo_scope.md §8.2). It fixes the names, encodings, file
fields, API shapes and fixtures that the PLO packages build against, so they can run in parallel without
renegotiating. §2's C++ names and §3.1-§3.6 are **implemented** by PL1 in `gs_poker` (docs/design/pl1.md);
everything else is a contract for the package named in each section, not code. Nothing here changes a
hold'em contract: every NLHE spot, key, file and API payload stays byte for byte what it is (plo_scope.md G4).

Sources: plo_scope.md §2 (rules), §3 (hands), §4.3, §7.1-§7.3 (product), §6 PV0-PV1 (validation); spot_v2.md
(gs.spot/2), gsol_format.md §8 (gs.sol/2), nodeview.md, gui_contracts.md. Where this contract had to choose
between readings, the choice is marked **Decided (PL0)** with the reason; the user may overrule any of them
(§8).

## 1. Scope

| Section | Contract | Implemented by |
|---|---|---|
| §2 | variant and limit naming, defaults, engine routing, seat limits | PL1 (C++ names); spot reader with PL3 / PL4 |
| §3 | cards, hand text, `HandSpace`, colex indices, hand lists, the showdown rule, iso classes, range-weight encodings | PL1 (§3.1-§3.6); PL5 / PL6 (§3.7) |
| §4 | PLO range grammar, its API and diagnostics | PL2 |
| §5 | pot-limit meaning of the size grammar, cap modes, all-in rules, diagnostics | PL3, PL3r |
| §6 | gs.sol/2 `layout.hand_space`, u32 hands, oversize chunks; API `HandSpace`, `query_hands`, poker services | PL4, PL5, PL6 |
| §7 | fixtures and goldens, with units | each package |

## 2. Variants and limits

### 2.1 Spot fields (gs.spot/2, additive)

- **`game.variant`**: `"nlhe"` (today) | `"plo4"` | `"plo5"` | `"plo6"`. Lower case, exact match. A reader that
  knows only `"nlhe"` rejects the others (schema enum), which is correct. Reserved, not accepted: Omaha hi-lo
  (`game.split: "hilo8"` later, never a variant name), bomb pots, double board, straddles.
- **`game.limit`**: `"nl"` (no-limit) | `"pl"` (pot-limit). Absent means the variant's default: `nlhe` → `nl`,
  `plo*` → `pl`. `"fl"` (fixed-limit) is reserved and rejected. The field is separate from the variant so
  pot-limit hold'em (the PV1 cross-check) and no-limit Omaha stay expressible.
- **Normalization. Decided (PL0):** normalization writes `game.limit` for every spot **except** `nlhe` with
  `nl`, where it stays absent. plo_scope.md §2.4 says "written out by normalization so it enters the spot
  key"; writing it for hold'em too would change every existing hold'em spot key (version 3) and rebuild every
  library index for no gain. `limit` absent ≡ `nl` for `nlhe` is part of the canonical form, so a hold'em
  spot with an explicit `"limit": "nl"` normalizes to the same JSON and the same key.
- `game.variant` / `game.limit` enter the spot key through the normalized JSON (spot_v2.md §7); nothing else
  in the key changes. The postflop-rooted canonicalization (E14 board canonicalization, dead hands stripped,
  ranges permuted by the stabilizer) applies to PLO ranges with the K-card hand as the unit (PL5).

### 2.2 C++ names (implemented, `include/gpusolver/variant.hpp`)

```cpp
enum class Variant : uint8_t { kNlhe, kPlo4, kPlo5, kPlo6 };
enum class BetLimit : uint8_t { kNoLimit, kPotLimit };
struct VariantInfo { Variant variant; std::string_view name; int hole_cards; bool exactly_two; BetLimit default_limit; };
kVariants, variant_info(v), variant_name(v), hole_cards(v), parse_variant("plo4"),
limit_name(l), parse_limit("pl"), deck_seat_limit(v)    // (52 − 5) / K: 23 / 11 / 9 / 7
```

`exactly_two` is the showdown rule of §3.5. PL3 uses `BetLimit` in `TreeConfig` (plo_scope.md §2.3 named the
enum there; it lives in `gs_poker` so the spot reader, the tree builder and the MCCFR `GameVariant` share
one definition). The MCCFR `GameVariant` (plo_scope.md §4.1.1) is PL8's and builds on `VariantInfo`.

### 2.3 Engines and capabilities

**Implemented (PL4b, pl4.md §11):** check_spot's variant routing, `Capabilities.variants` / `limits`, the
`hu_postflop_omaha` registry row (`variants: ["plo4", "plo5", "plo6"]`, `limits: ["nl", "pl"]`; `hu_postflop`:
`["nlhe"]` / `["nl", "pl"]`), each engine's error at `/game/variant`. A PLO spot's key hashes its normalized text
as is until PL5 canonicalizes K-card ranges (pl4.md §11.3).

- `Capabilities.variants` (StringVec of variant names) and `Capabilities.limits` (StringVec of limit names),
  both additive with defaults `["nlhe"]` / `["nl"]` so existing engines need no change. The GUI offers an
  engine for a spot when the spot's variant and limit are both listed; features are still enabled by
  capability, never by engine id.
- `check_spot` routes on `game.variant` before anything variant-specific: the message "the HU engine supports
  "nlhe" only" moves from spot.cpp to each engine's check (at `/game/variant`, error), and a limit the engine
  does not list is an error at `/game/limit`.
- Engine ids: `hu_postflop` stays hold'em only (its goldens, `engines.json`, bench gates untouched).
  `hu_postflop_omaha` (PL4) is the exact K-card engine: `variants: ["plo4"]` in v1 (`plo5`, `plo6` with PL13),
  `limits: ["pl"]` (and `["nl", "pl"]` if PV1's K = 2 run is exposed as an engine; it is a test path, not a
  product path). The MCCFR engine id rename `nlhe_mccfr` → `mccfr` stays open (plo_scope.md §9.1 #6); either
  id lists the variants it supports.
- Seats: a spot with more seats than `deck_seat_limit(variant)` is an error at `/seats` ("PLO6 deals at most
  7 players from one deck"; PLO5: 9); gs.spot/2's own limit (10) applies first, so only PLO5 and PLO6 can hit
  it (hold'em's 23 and PLO4's 11 never do).

## 3. Hands and encodings

### 3.1 Cards

Unchanged (cards.hpp): `Card = 4 × rank + suit`, ranks `2..A` = 0..12, suits `c d h s` = 0..3, text `"As"`.
Card masks are u64 bit sets.

### 3.2 Hand text (implemented: `parse_hole_cards`, `hole_cards_string`)

- Input: K concatenated cards in any order and case of `parse_card` (`"KsAhKhAs"`); duplicates, unknown
  characters or the wrong count are errors.
- Canonical output: **descending card index**, i.e. by rank, then suit `s > h > d > c`: `"AsAhKsKh"`. Every
  file, API string and display label uses it; the GUI may space or colour cards but keeps the order.

### 3.3 Hand space and indices (implemented: `include/gpusolver/hand_space.hpp`)

A **hand space** is the set of K-card hands, K = 2..6, numbered by **colex rank**: for cards
c₁ < c₂ < … < c_K, `index = C(c₁,1) + C(c₂,2) + … + C(c_K,K)` (Knuth, TAOCP 4A §7.2.1.3), a bijection onto
[0, C(52,K)): 1,326 / 270,725 / 2,598,960 / 20,358,520 for K = 2 / 4 / 5 / 6. **Indices are u32** everywhere
(files, API, engine lists). Index order is lexicographic on (c_K, …, c₁), the order of nested loops with the
highest card outermost.

Its description, in files and the API:

```json
"hand_space": {"variant": "plo4", "cards": 4, "count": 270725, "order": "colex"}
```

| Field | Meaning |
|---|---|
| `variant` | §2.1 name (the showdown rule; `cards` alone does not say it) |
| `cards` | K |
| `count` | C(52, K): the length of every dense per-hand array |
| `order` | `"colex"` (this section) or `"combo"` (combos.hpp's lexicographic 1,326 order; hold'em only) |

Hold'em engines keep the combo order and write no `hand_space` (absent ≡ `{"variant": "nlhe", "cards": 2,
"count": 1326, "order": "combo"}`). A K-generic engine at K = 2 uses colex; `colex2_to_combo` /
`combo_to_colex2` convert (the PV1 regression compares through that permutation). `order` names the order of
the **arrays written**, so it comes from the engine, not from the variant: the core `gs::HandSpace` always
numbers colex (its `numbering()` is `"colex"`, also for `HandSpace::of(Variant::kNlhe)`), and a writer that
filled `order` from it would mislabel a hold'em engine's combo-ordered arrays.

### 3.4 Hand lists and per-hand arrays

- A **dense per-hand array** has `count` entries in index order; hands touching the board are present with
  value 0 and a `present` flag of 0 (nodeview.md §2's rule with u32 indices).
- A **hand list** (an engine's per-spot hands, a page of `query_hands` rows, the gs.sol `hands` section) is
  u32 indices **in ascending order**; the live hands of a board are `HandSpace::live_hands(board_mask)`:
  C(52 − n, K) of them (PLO4: 211,876 / 194,580 / 178,365 on flop / turn / river).
- PLO5 and PLO6 dense arrays (10.4 MB / 81 MB of f32) are never sent through the API (§6.2).

### 3.5 Showdown rule and ranks (implemented: `include/gpusolver/omaha_eval.hpp`)

Normative: a PLO hand plays **exactly two hole cards and exactly three board cards**; the hand's value is the
best such five-card hand. Consequences the tests pin (pl1.md §4): a board four-flush with one suited hole card
is no flush; five board cards never play; board quads give trips (or a full house with a hole pair); three
hole kings and one on the board are trips. Ranks use hand_eval.hpp's scale (OMPEval's 16-bit value of the five
cards, `rank >> 12` = `RankCategory`, 0 = no hand), so hold'em and Omaha ranks compare and print alike. Ties
split. On one river board the hands take at most **136** distinct values (exhaustive over all 2,598,960
rivers; pl1.md §4.2), so a u8 group id per hand plus a value table is lossless (PL4). 136 (91 hole rank pairs +
45 suited pairs of a three-flush suit) is reached on 27.5% of rivers, so buffers are sized for it everywhere.

### 3.6 Suit-isomorphism classes

- **Preflop class id** of a K-card hand = the Waugh indexer `RoundIndexer({K})` dense index (hand_indexer.hpp):
  16,432 / 134,459 / 962,988 classes for PLO4 / 5 / 6. This is the id of `iso_f32_b64` (§3.7), of preflop
  blueprint rows (gs.sol/2 `layout.classes` becomes 16,432 for PLO4) and of the `iso` group key (§6.3).
- **Classes on a board** = `RoundIndexer({K, n})` indices of (hand, board); on a fixed board the number of
  classes is the Burnside count over the board's stabilizer (AsAh7d: 114,096, pl1.md §4.2).
- The flush-dead merged index (PL1m) is a separate id space with its own name (`"merged"`), implemented in
  `include/gpusolver/merged_index.hpp`: board-major, id = offset of the `board_indexer(n)` board class + a local id
  within the board; PLO4 150,111,949 / 338,747,110 / 831,758,499 classes; the numbering is pinned (pl1m.md §2-§4).

### 3.7 Range-weight encodings (contract for PL5 / PL6; plo_scope.md §7.2)

A seat gives its range as text (`seats[].range`, §4) **or** as `seats[].range_weights` (never both: error at
`/seats/<i>/range_weights`). Weights are in [0, 1].

| Encoding | Bytes (before base64, RFC 4648 with padding) | Use |
|---|---|---|
| `iso_f32_b64` | `f32[classes]` little-endian, in preflop class id order (§3.6); every hand of a class gets its weight | suit-symmetric ranges (preflop-derived): PLO4 65,728 B |
| `hands_u16_zstd_b64` | one zstd frame of `u16[count]` little-endian, dense in colex order (§3.3), weight = q / 65,535 | ranges below a postflop node: PLO4 541,450 B raw, zeros compress |

```json
"range_weights": {"encoding": "hands_u16_zstd_b64", "data": "KLUv/..."}
```

Decoding errors (bad base64, wrong length, a zstd error, a value above 1 for f32) are errors at
`/seats/<i>/range_weights/data`. Normalization keeps the encoding and data as given (so the key is stable)
and drops weights that are all ones (a full range stays absent, as for text ranges). **Decided (PL0):** the
u16 encoding is dense over the whole space rather than a (index, weight) list: one layout, no ordering rule,
and the zeros of a narrowed range compress; its ratio is unmeasured (plo_scope.md §7.2), PL5 measures it.

## 4. PLO range grammar (contract for PL2)

The syntax is a subset of the generic Omaha range syntax of the odds-calculator family that plo_scope.md
§3.5 names. **PL2 checked every operator and macro name against a published syntax page of that family
(2026-12-09, pl2.md §2.1)**; where they differed the published spelling won and this section was updated
(weights as percentages, the top-% spelling, rank variables, suit-only cards, glued macros, rundowns). The
parser is selected by the variant: `nlhe` keeps range.hpp's syntax unchanged. Implemented:
`include/gpusolver/plo_range.hpp` (full grammar in its header comment and pl2.md §2.2).

### 4.1 Tokens

| Form | Example | Matches |
|---|---|---|
| Specific cards | `AsKsQhJh` | exactly that hand (fewer than K cards: hands containing them) |
| Rank | `A` | one card of that rank |
| Wildcard | `*` | any one card |
| Suit | `s`, `ssxx` | one card of that suit (a suit alone is a card spec) |
| Suit variable | `AxKx`, `AxKxQyJy` | same letter = same suit, different letters = different suits, and none equals a suit named explicitly in the pattern; letters `w x y z` |
| Rank variable | `RROO`, `AARR` | same letter = same rank, different letters = different ranks, none equal to a rank named explicitly; letters `R O N P` |
| Rank set / range | `[AKQ]`, `[A,K,Q]`, `[A-T]`, `[A-T,5]` | one card with a rank in the set |
| Pattern | `AA**`, `AK*` | a hand matches if the pattern's cards can be assigned to **distinct** cards of the hand, each matching; a pattern shorter than K is padded with `*` (the published family's rule, "implicitly topped off with wildcards": `AA` = `AA**`, `QQ` = `QQ**`, `AK` = `AK**` in PLO4) |
| Union | `AA**,KK**` | either |
| Intersection | `AA**:$ds` | both |
| Exclusion | `AA**!AAA*` | the first and not the second |
| Weight | `AA**@50`, `(AA**,KK**)@25` | a **percentage** 0..100 (the published spelling; PL0 had fractions): the weight of the hands the term matches (default 100); a hand matched by several terms of a union takes the **last** weight, as range.hpp; an intersection multiplies, an exclusion keeps the left weight |
| Group | `( … )` | grouping |
| Not | `!AA` | every hand except (a leading `!`) |
| Macros | `$ds` = `xxyy`, `$ss` = `xxyz`, `$np` = `!RR` (published); `$r` = `wxyz`, `$1p` one pair, `$2p` two pair, `$0g` / `$1g` / `$2g` rundowns, the ace high only (ours) | names case-insensitive; a macro glued to a term intersects it: `AA$ds` = `AA:$ds`. `$s` / `$o` (hold'em) are errors. The suit macros are the hand's suit class, exclusive for every K: `$ss` exactly one suit with two cards, `$ds` exactly two, the rest single (PLO5 `$ss` = `xxyzw`, `$ds` = `xxyyz`; PLO6 `$ds` = `xxyyzw`); where a class cannot occur (`$r` for PLO5 / PLO6, `$ss` for PLO6) the macro is an error |
| Top-% | `15%`, `5%-15%`, `15%plo4_eq_v1` | the best whole classes of a ranking (§4.3) up to 15% of all hands; a band; a named ranking glued on (default: the variant's, `plo4_eq_v1`) |

**Precedence**: grouping first, then `:` and `!` at one level, left to right, then `,` last. This is the order
a calculator of the same syntax family publishes (checked 2026-12-09; the original tool's page was unreachable,
so PL2's check of §4 covers it too), and the one the goldens need. `@w` is postfix and binds to the term or
group just before it. So `AA**!AAA*:$ds` is `(AA**!AAA*):$ds`, exactly two aces and double-suited (864, §4.2);
were `:` tighter than `!` it would read `AA**!(AAA*:$ds)`, and since three aces always cover three suits
`AAA*:$ds` is empty, which leaves all 6,961 of `AA**`. Left to right also fixes chains: `$ds!AA**:KK**` is
`($ds!AA**):KK**` (858), not `$ds!(AA**:KK**)` (36,498), and `X!Y!Z` is `(X!Y)!Z`; `X,Y:Z` is `X,(Y:Z)`.

**Decided (PL0, scale changed by PL2):** weights use `@w` rather than range.hpp's `:w` because `:` is
intersection here, and `w` is a percentage as the published syntax has it (`@50` is half; `@0.5` parses as 0.5%
with a warning). `:` is always intersection, and an intersection multiplies its two weights. **Settled (PL2):** the top-% ranking name is glued to the percentage
(`15%plo4_eq_v1`), as the published family does, so PL0's `top15%:plo4_eq_v1` (which used `:`, the intersection
operator) is gone; `15%:$ds` is an ordinary intersection.

### 4.2 Semantics and output

- A range is a weight per hand of the hand space; parsing fills a dense f32 array (PLO4 1.08 MB) or, for
  PLO5 / PLO6, a sparse (index, weight) list. Hands blocked by the spot's board are dropped later (spot
  checks), not by the parser.
- `count_hands(variant, expr)` returns the number of matching hands and the weighted count.
- **Goldens** (plo_scope.md §3.5, checked by PL1 as predicates, pl1.md §4): `AA**` 6,961; exactly two aces
  (`AA**!AAA*`) 6,768; exactly two aces, double-suited (`AA**!AAA*:$ds`, read `(AA**!AAA*):$ds`) 864;
  precedence (§4.1): `AAA*:$ds` 0, `$ds!AA**:KK**` 858 (the other grouping would give 36,498). Macro counts:
  `$ds` 36,504, `$ss` 158,184, `$r` 28,561, `$np` 183,040, `$1p` 82,368, `$2p` 2,808. All checked through the
  parser by PL2 (tests/test_plo_range.cpp).

### 4.3 Top-% rankings

A ranking is a named, versioned order of the preflop classes (§3.6): `plo4_eq_v1` (equity against a random
hand by Monte Carlo, 100,000 deals per class, compiled into gs_poker with its sample size and seed; pl2.md §3)
first; blueprint-EV rankings later, named `<variant>_bp_<solution id>`. A top-% term takes whole classes, best
first, while their hands add up to at most the percentage of all hands. The normalized expression names the
ranking (`15%` → `15%plo4_eq_v1`), so the name enters the spot key and a changed order needs a new name. A
ranking name the build does not have is an error; PLO5 / PLO6 have no ranking yet.

### 4.4 Diagnostics (all at `/seats/<i>/range`, error unless noted)

Short rank patterns are not hold'em tokens: `QQ` and `AK` are valid and padded (§4.1), with no diagnostic. Only
the suitedness suffix is rejected; `AKs` would otherwise read as an ace plus the K♠, which is never what a
hold'em player means (write `KsA` for an ace and the K♠).

| Condition | Message (user-facing; no product names) |
|---|---|
| a hold'em suitedness token: a term of exactly two ranks followed by `s` or `o` (`AKs`, `T9o`) | "AKs is a hold'em hand; did you mean AK**?" |
| more pattern cards than K | "AAKKQ has 5 cards; PLO4 hands have 4" |
| a specific card twice in a pattern | "As appears twice" |
| an unknown macro | "unknown macro $xyz" |
| a weight outside [0, 100] | "weight 150 is outside 0 to 100" |
| (warning) a weight between 0 and 1 | "@0.5 is a weight of 0.5%; weights are percentages (@50 is half)" |
| an unknown ranking | "unknown ranking plo4_foo" |
| empty result | "the range matches no hands" |
| (warning) a term that matches nothing | "KKKK* matches no hands" |

### 4.5 API (C1, additive; poker.hpp)

```cpp
struct HandRangeParse { Status status; HandSpace space; FloatVec weights; U32Vec hands; std::string normalized; double hands_weighted = 0; };
HandRangeParse parse_hand_range(const std::string& variant, const std::string& text) noexcept;  // weights dense for plo4, hands+weights sparse for plo5/6
struct HandCount { Status status; uint64_t hands = 0; double weighted = 0; };
HandCount count_hands(const std::string& variant, const std::string& expr) noexcept;
```

`parse_range(text)` stays the hold'em parser. `Status.location` holds the byte offset of the offending token
as a decimal string. **PL2 additions** (at the ends of the structs): `HandRangeParse::hands_matched`,
`HandRangeParse::diagnostics` and `HandCount::normalized` / `diagnostics`, a list of
`HandRangeDiagnostic{severity, offset, length, message}` (warnings, and the error). `count_hands` returns ok with
0 hands for an empty range (its error in `diagnostics`); `parse_hand_range` returns `kParseError` for it. All
other diagnostics in pl2.md §2.4.

## 5. Pot-limit betting (contract for PL3, PL3r)

### 5.1 Rules (plo_scope.md §2.1, normative)

- Maximum bet = the pot; maximum raise-to = `hi + pot + (hi − mine)` where `pot` includes every bet on the
  table; heads-up with street-start pot P₀ and opponent's street total h: `P₀ + 3h`. An all-in is legal only
  when the stack is at most that maximum.
- Minimum bet and raise as no-limit (`min_bet`, the last full increment). Preflop, blinds are bets and antes
  are pot. Amounts stay integer chips.

### 5.2 Size grammar under `limit: "pl"`

- Every computed size (`N%`, `Nx`, `Nc`, `e`, `a`) is clamped to `cap_to = min(stack, pot-limit max)`.
- New aliases, valid in both limits: `pot` = `100%`. `max` = the largest legal amount: under `pl` the pot-limit
  maximum (an all-in when the stack is smaller), under `nl` the all-in (= `a`). Normalization writes `pot` as
  `100%` and keeps `max`.
- Under `pl`, `a` means `max` (plo_scope.md §2.3). The path label `A` stays reserved for amount == stack; a
  non-all-in maximum is `B<amount>` / `R<amount>`. C4 path tokens are unchanged.
- **All-in rules, "conservative"** (plo_scope.md §2.3, user decision §9.1 #5 pending; conservative is the
  default): `add_allin_spr` / `add_allin` add the all-in only when the stack is at most `cap_to`;
  `force_allin_spr` and `allin_threshold_pct_stack` convert a size to all-in only when the all-in is legal.
- `cap_mode`: `"limit"` (after the last allowed raise only fold and call) is valid in both limits; `"nl"`
  ("the last allowed raise is all-in") is rejected under `pl`; new `"max"` = the last allowed raise is the
  maximum legal raise (under `nl` identical to `"nl"`). gs.spot/2's schema enum becomes `["nl", "limit", "max"]`.
- Rules trees (`tree.kind: "rules"`, MC3): the raise maximum is a function of `game.limit`, the cap vocabulary
  does not hard-code all-in (the rules' cap uses `"max"`), `max_postflop_players` up to 3 for PLO (PL3r).
  **Implemented by PL3r** (docs/design/pl3r.md): `allow` gains `"max"` (= `"allin"`, the largest legal raise);
  the cap (rule 1) and rule 7 offer it; rule sizes above the maximum play as it; goldens for caps 2 and 3. The
  preflop engines refuse pot-limit spots until PL8.
- `min_bet` default stays off (the pfs convention); real-rules presets set 1bb.

### 5.3 Diagnostics (check_spot)

| Pointer | Severity | Condition |
|---|---|---|
| `/game/variant` | error | a variant the engine does not support |
| `/game/limit` | error | `"fl"` or an unknown string; a limit the engine does not support |
| `/tree/sizes/<street>/<i>/bet/<j>`, `…/raise/<j>` | warning | `N%` above 100 under `pl` ("150% is above the pot limit; it plays as pot") |
| same | warning | `e` (geometric) above the pot under `pl` (clamped) |
| same | info | `a` under `pl` ("all-in plays as the pot-limit maximum") |
| `/tree/cap_mode` | error | `"nl"` under `pl` ("use max: an all-in is not always legal in pot-limit") |
| `/tree/add_allin_spr`, `/tree/force_allin_spr` | info | under `pl`, the rule fires only where the all-in is legal |
| `/tree/preflop/<r>/raise/<j>` | warning | a preflop size above the pot-limit maximum (clamped; PL3r, emitted by the rule compiler) |
| `/seats` | error | more seats than `deck_seat_limit(variant)` (§2.3) |

Pointers follow spot_v2.md §8's style; the exact wording of each message is PL3's, without product names.

## 6. Files and API

### 6.1 gs.sol/2 (contract for PL5; gsol_format.md §8 additions)

- Header `layout.hand_space` (§3.3) on every non-hold'em file; absent on hold'em files, which keep writing
  exactly today's bytes.
- `hands` section: with `hand_space`, `u32` colex indices (ascending), instead of u16 combo indices.
- `game`: `"hu_postflop_omaha"` for exact K-card solutions (the reader routes on it as it does on
  `"hu_postflop"`); blueprint and preflop files keep `"nlhe_*"` names for hold'em and use `"plo4_preflop"` /
  `"plo4_blueprint"` for PLO, with `layout.classes` = 16,432.
- **Oversize records:** "chunks hold whole records, ≤ 1 MiB raw" becomes "a record larger than 1 MiB forms
  its own chunk, at most 64 MiB raw" (a PLO4 flop record with 4 actions is 1,271,256 B). Hold'em files never
  have such records, so their bytes do not change.
- `strategy/<street>` records keep the quantization rules; their per-hand rows follow the `hands` order.
- Flop-root exact saves default to "No rivers" (E12) for PLO; river and turn roots save Standard.

**Implemented (PL5, pl5.md; gsol_format.md §8.8):** `hu_postflop_omaha` files with `layout.hand_space`, u32 hands
and oversize chunks; Standard for every root, No rivers (rivers re-solved on demand when browsed) for turn and
flop roots, the CLI's default for flop roots; opened files are browse-only. The u16 range-weight encoding (§3.7)
is not used by saves (hands carry f32 weights), so its ratio stays unmeasured.

### 6.2 API types (C1 additive, types.hpp)

```cpp
struct HandSpace { std::string variant = "nlhe"; int32_t cards = 2; uint32_t count = 1326; std::string order = "combo"; };
// Solution and NodeView gain `HandSpace hand_space;` (default = hold'em, so existing payloads are unchanged).
```

`gs::api::HandSpace` describes a solution's arrays (§3.3); the core `gs::HandSpace` is a numbering. They share a
name but not the hold'em `order`: the API default is `"combo"`, the core numbering is always `"colex"` (§3.3).

- `kNumCombos` stays hold'em's 1,326. For hold'em nothing changes.
- **NodeView for PLO:** range-level fields (`seat_combos`, `action_freq`, `action_ev_avg`, …) always; per-hand
  arrays (`present`, `reach`, `strategy`, `ev`, …) only when the request sets `NodeRequest::per_hand` **and**
  the space is PLO4; then they are dense over `count` (17.9 MB for 4 actions and 2 seats, plo_scope.md §7.1).
  For PLO5 / PLO6 a per-hand request returns `kUnsupported` ("use query_hands"). Hands are always reached
  through `query_hands`.

### 6.3 `query_hands` (contract for PL6)

```cpp
struct HandTableQuery {
  std::string path;              // node path (node_paths.md); chance steps as in navigate
  int32_t seat = -1;             // -1 = the node's actor
  StringVec group_by;            // outermost first; empty = one row per hand
  std::string within;            // a row key of an earlier page: rows below that group only ("" = top level)
  std::string filter;            // §4 expression over the seat's present hands ("" = all)
  std::string sort_key = "reach";// "label" | "combos" | "reach" | "freq:<i>" | "ev" | "action_ev:<i>" | "equity"
  bool descending = true;
  uint32_t offset = 0, limit = 200;  // limit 1..5,000
  uint32_t fields = 0;           // bits of HandTableField: kFreq, kEv, kActionEv, kEquity, kEqr, kBucket
};
struct HandTableRow {
  std::string key, label;        // key: stable within (path, seat, group_by); label: display text
  uint32_t hands = 0;            // hands in the row (present ones)
  double combos = 0, reach = 0;  // weighted counts (initial weight; reach along the path)
  DoubleVec freq, action_ev;     // per action of the actor, reach-weighted (empty unless asked)
  double ev = 0, equity = 0, eqr = 0;
  int32_t bucket = -1;           // blueprints: the shared bucket, -1 when the row spans several
  bool leaf = false;             // a single hand (no further group level)
};
struct HandTablePage { Status status; uint64_t total_rows = 0; std::vector<HandTableRow> rows; StringVec actions; HandSpace space; };
HandTablePage Solution::query_hands(const HandTableQuery&) const noexcept;  // also on a live job's snapshot
```

- **Group-by keys** (each a function of the hand and the node's board): preflop `pair` (no pair / one pair / two
  pair / trips / quads), `high` (top rank), `top2` (top two ranks), `suits` (rainbow / single-suited /
  double-suited / three of a suit / monotone / triple-suited, the last PLO6 only; the same classes as the
  `$r` / `$ss` / `$ds` macros), `iso` (preflop class, §3.6), `hand`; postflop also `made` and
  `draw` (engine-defined `CategoryDef`s, gui_contracts.md §4.2: the E6 table generalized), `iso_board` (§3.6).
  An unknown key is `kInvalidArgument` at location `group_by/<i>`.
- Rows aggregate the seat's **present** hands; `freq` and `action_ev` are reach-weighted means; `combos` are
  initial weights; EVs in nodeview.md §1's units. Totals over the top level equal the NodeView range-level
  fields (an invariant test).
- Sorting is stable with `key` as the tie-break; `offset` / `limit` page the sorted rows. A `within` key that no
  longer exists (another iteration regrouped nothing, keys are stable) is `kNotFound`.
- Budget (plo_scope.md §7.1, measured): one query on a PLO4 flop node ≤ 16 ms after the per-board caches
  (features, categories) are warm; the caches live on the worker, per board, built lazily.
- Values on a live job are as of the snapshot's iteration (`values_iteration` as NodeView).

### 6.4 Poker services (poker.hpp, additive)

`parse_hand_range`, `count_hands` (§4.5); `hand_text(variant, index)` / `hand_index(variant, text)` (§3.2-§3.3);
`equity(variant, hands[], board)` exact equity of 2 to 10 hands (all C(52 − used, 5 − n) runouts, exact
fractions: `share[i] / denominator`); `equity_mc(variant, ranges[], board, samples, seed, threads)` seeded Monte
Carlo equity of 2 to 10 ranges with standard errors, the same bits for any thread count. All `noexcept`,
callable from any thread; `nlhe` is accepted by the three equity / text functions (implemented by PL2,
pl2.md §7).

## 7. Fixtures and goldens

Every fixture names its unit (plo_scope.md §6). Integers are exact; equities are exact fractions.

| Fixture | Content | Unit | Package | Status |
|---|---|---|---|---|
| hand counts | §3.1 table of plo_scope.md (C(52,K), live per street, pairs, five-card hands) | hands | PL1 | done (tests/test_plo_core.cpp) |
| Burnside / indexer | 18 K-card specs, PLO4 [4] 16,432 … [4,3,1,1] 389,802,959,832 | classes | PL1 | done (test_poker_core.cpp, test_canon.cpp) |
| preflop classes | PLO4 / PLO5 exhaustive orbits; K72r live classes 16,429 | classes | PL1 | done |
| flop symmetry | AsKh7d 211,876 … AsAhAd 43,761 classes; sum over 1,755 flops = 204,461,673 | classes | PL1 | done |
| taxonomy | 1,820 rank multisets; suit patterns; pairing | hands | PL1 | done |
| range goldens | 6,961 / 6,768 / 864; precedence 0 / 858 (§4.1); macro counts (§4.2) | hands | PL1 / PL2 | done (predicates PL1; through the parser, tests/test_plo_range.cpp) |
| rule traps | 21 hand / board cases with the five cards that must play | rank | PL1 | done |
| evaluator oracles | pair table = from scratch = independent oracle | rank, 0 mismatches | PL1 | done (CI about 19M hands; 1.8e8 + 1e8 in the long run, pl1.md §6) |
| distinct ranks per river | max 136, mean 106.6981 over 2,598,960 rivers | values | PL1 | done |
| hand-vs-hand equity | AsAhKsKh vs 9c8d7c6d preflop over C(44,5) = 1,086,008 boards = 1,304,560 / 2,172,016 (0.600622, no ties); eq(a,b) + eq(b,a) = 1 | exact fraction | PL2 | done (tests/test_plo_equity.cpp vs the independent oracle; once vs PHEvaluator, pl2.md §5.3) |
| pot-limit ladder | 10 chips/bb, 6-max open 35, pot 3-bet 110 (BB) / 120 (IP), 4-bet 335, 5-bet all-in at 1,000; SPR 1 / 4 / 13 after 1 / 2 / 3 called pot bets | chips | PL3 / PL3r | done: postflop SPR ladder (PL3, `pl3_golden_spr_ladder`); preflop ladder (PL3r, `pl3r_ladder_6max`, pl3r.md §6) |
| PLHE ≡ NL | same explicit ≤ pot sizes, all-in rules off: identical trees and solution bits on a river and a turn | nodes, bits | PL3 | done (`spot_pl3_pv1_solution_bits_equal`, pl3.md §5) |
| K-card kernels | `k_fold` / `k_showdown` vs an O(n²) brute force, K = 2..6, raked and unraked; full PLO4 river 17,344 bins | chips, within 1e-6 relative | PL4 | done (tests/test_plo_engine.cpp, pl4.md §7.1) |
| K = 2 engine vs `hu_postflop` (PV1) | `OmahaSolver` (hold'em rule) vs RefSolver on a river, a turn and a flop root, unraked and raked: same profile, and training | chips, % pot | PL4 | done (`plo_engine_pv1_*`, pl4.md §7.1) |
| spot examples | `schemas/examples/v2/plo4_river_srp.ispot`, `plo4_turn_srp.ispot`, `plo4_hu_preflop.ispot` | gs.spot/2 | PL3 / PL4 / PL8 | open |
| range weights | one `iso_f32_b64` and one `hands_u16_zstd_b64` round trip, with their spot keys | bytes | PL5 | open |
| query_hands | a PLO4 river node: top-level `suits` rows equal the range-level fields; a drill-down page | combos, chips | PL6 | done on branch pl/pl6 (`plo_query_omaha_river_invariant`, pl6.md §7); through `Solution::query_hands`: `tests/fixtures/plo/api/query_hands_plo4_{river,river_within,turn,flop}.json` (PL6w, pl6.md §10) |

## 8. Open questions (for the user; defaults stated)

1. `game.limit` omitted for `nlhe` + `nl` in the normalized spot (§2.1) to keep hold'em spot keys; the
   alternative rebuilds every library index once.
2. ~~Weight syntax `@w` (§4.1)~~ decided: percentages as published (`@50`); `@0.5` parses with a warning
   (pl2.md §12).
3. `hands_u16_zstd_b64` dense (§3.7) versus an index list; PL5 measures both on narrowed ranges.
4. `max` under `nl` as an alias of `a` (§5.2): accepted so one menu text works in both limits.
5. File `game` names `plo4_preflop` / `plo4_blueprint` (§6.1) versus one `mccfr` name with `hand_space`;
   decide with the engine id rename (plo_scope.md §9.1 #6).
