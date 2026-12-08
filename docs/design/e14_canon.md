# E14: Waugh Canonicalizer, Board Textures, 1,755-Flop Weights, and `spot_key` v2

Status: implemented on branch `v04/e14` (2026-12-06). **MC0b update:** `spot_key` v2 became spot key
**version 3** of gs.spot/2 (`src/spot/spot_key.{hpp,cpp}`, `gs::spot::spot_key` / `spot_key_of`,
`gs::api::spot_key_v3`; spot_v2.md §7); `spot_key_v2.{hpp,cpp}`, `spot_key_v2()` and key version 1 are gone, so
the v1 / v2 names below are history. Scope: `docs/design/gui.md` §4 row E14, D36, §5.1 (`SpotKey`, `FilterSet::texture`), `ReportTable` (1,755-flop aggregate reports), and review finding 8.

## 1. Files and Libraries

| Piece | Location | Library / Target |
|---|---|---|
| Waugh multi-round canonicalizer | `src/canon/canonicalizer.{hpp,cpp}` (moved by MC2 to `include/gpusolver/hand_indexer.hpp`, `src/core/hand_indexer.cpp`; the old header forwards, mc2.md §3) | `gpusolver_canon` (since MC2: `gs_poker`) |
| 1,755-flop multiplicity weights | `src/canon/flop_weights.{hpp,cpp}` | `gpusolver_canon` |
| Board texture tagger | `src/canon/textures.{hpp,cpp}` | `gpusolver_canon` |
| `spot_key` v2 (pure function; version 3 since MC0b) | `src/spot/spot_key.{hpp,cpp}` (was `spot_key_v2.{hpp,cpp}`) | `gpusolver_canon_api` (linked `PUBLIC` into `gpusolver_api`) |
| Public `gs::api` noexcept facade | `include/gpusolver/api/canon.hpp`, `src/canon/canon_api.cpp` | `gpusolver_canon_api` / `gpusolver_api` |
| Build integration & header check | `cmake/GpusolverCanon.cmake` (included from `CMakeLists.txt`) | `gpusolver_api_header_check_canon` |
| Core & exhaustive brute-force tests | `tests/test_canon.cpp` (`canon_*`) | `gpusolver_tests` |
| Facade & `spot_key` v2 tests | `tests/api/test_canon_api.cpp` (`api_canon_*`) | `gpusolver_tests` |

No existing files under `include/gpusolver/api/`, `src/api/`, `src/spot/`, `src/core/`, `src/gsol/`, `src/store/`, `src/nav/`, `src/session/`, `src/hybrid/`, `src/cuda/`, `src/metal/`, `bench/`, `apps/`, `src/app/`, `.github/`, or existing docs were modified. `spot_key` v1 and engine numerics are completely untouched.

---

## 2. Waugh-Style Canonicalizer Algorithm

Implements Kevin Waugh's multi-round hand isomorphism algorithm (*"A Fast and Optimal Hand Isomorphism Algorithm"*, AAAI Workshop on Computer Poker and Imperfect Information, 2013) in `gs::canon::RoundIndexer`.

### 2.1 Card and Permutation Conventions

- Cards follow `include/gpusolver/cards.hpp`: `Card = 4 * rank + suit`, `rank` in `0..12` (`2..A`), `suit` in `0..3` (`c, d, h, s`).
- Suit permutations follow `include/gpusolver/combos.hpp`: `perm[old_suit] = canonical_suit`, a bijection `{0,1,2,3} -> {0,1,2,3}`.
- Canonical cards within each round are sorted descending by `Card` index (`4 * rank + suit`), matching `src/spot/spot.cpp`'s normalized flop card order (e.g., `QsJh2h` canonicalizes to `QdJc2c`).

### 2.2 Multi-Round Representation and Dense Indexing

A `RoundSpec` specifies $R \in \{1..4\}$ disjoint rounds with card counts $(c_0, \dots, c_{R-1})$, $c_r \ge 1$, $\sum c_r \le 52$. `RoundIndexer` validates inputs strictly at construction: `RoundSpec` records the true round count without silently truncating lists longer than 4, rejecting $R = 0$, $R > 4$, any $c_r = 0$, $\sum c_r > 52$ (`std::invalid_argument`), and any `uint64_t` overflow in `suit_domain`, `block_card`, `cfg_size`, or `total_classes_` via checked arithmetic (`std::overflow_error`, e.g., `{13,13,13,13}` or `{4,4,4,4}`). For any input hand:

1. **Per-suit rank bitmasks**: Extract the 13-bit rank mask $M_r(s)$ and count $n_r(s) = \text{popcount}(M_r(s))$ for each suit $s \in \{0..3\}$ and round $r \in \{0..R-1\}$.
2. **Within-suit dense index $I(s)$**: For round $r$, remove the $U_r(s) = \sum_{j < r} n_j(s)$ ranks already used by suit $s$ in earlier rounds (compressing $M_r(s)$ onto $\{0, \dots, 12 - U_r(s)\}$ while preserving rank order; single-card rounds use a 2-instruction `countr_zero` + `popcount` fast path) and look up its colexicographic subset index $g_r(s) \in \left[0, \binom{13 - U_r(s)}{n_r(s)}\right)$ in a compile-time 8,192-entry `kMaskToColex` table (16 KB). Combine $(g_0, \dots, g_{R-1})$ in mixed radix (round 0 most significant) into $I(s) \in [0, D(N(s)))$, where $D(N) = \prod_r \binom{13 - U_r}{n_r}$.
3. **Canonical suit sort**: Sort the 4 suits descending by `(N(s), I(s))` via a 5-comparison sorting network, breaking ties on equal `(N(s), I(s))` by original suit index ascending. Let `order[k]` be the original suit mapped to canonical suit `k`; then `suit_perm[order[k]] = k`.
4. **Configuration & block multiset encoding**: The sorted suit count vectors $(N_0 \ge N_1 \ge N_2 \ge N_3)$ uniquely identify a precomputed `Config` with base offset `cfg.offset`. Partition `{0,1,2,3}` into contiguous blocks of equal count vectors of length $b \in \{1..4\}$ and per-suit domain $D$. For weakly decreasing indices $D > x_0 \ge \dots \ge x_{b-1} \ge 0$, map to strictly increasing $y_k = x_{b-1-k} + k$ and compute the colexicographic multiset index:
   $$\text{block\_idx} = \sum_{k=0}^{b-1} \binom{x_{b-1-k} + k}{k+1} \in \left[0, \binom{D + b - 1}{b}\right)$$
   Combine block indices in mixed radix and add `cfg.offset` to obtain the dense index in `[0, total_classes())`.
5. **Orbit multiplicity & interchangeable suits**: Equal-`(N, I)` runs of lengths $r_1, \dots, r_m$ determine the stabilizer size $|G| = \prod r_j!$, orbit multiplicity $24 / |G|$, and the smallest interchangeable original suit `interchangeable[s]` for each suit `s`.
6. **Unindexing (`unindex`)**: Binary-search `configs_` by `offset`, unpack mixed-radix block indices, invert each block via binary search on `binom_u64` (overflow-safe via `std::gcd`), unpack per-round colex indices, and expand compressed rank bitmasks back onto the remaining available ranks.

`RoundIndexer::index()` provides an allocation-free fast path returning only the dense index.

### 2.3 Agreement with `src/core/isomorphism.cpp`

For any board (3, 4, or 5 cards) and full suit-symmetric ranges:
- Two suits $a, b$ are interchangeable in `gs::interchangeable_suits(board, ..., root_board_size)` iff they have identical per-round rank masks across `(root_set, dealt_card_1, ...)`.
- `board_interchangeable_suits(board, /*ordered_streets=*/false)` agrees identically with `root_board_size = board.size()`; `board_interchangeable_suits(board, /*ordered_streets=*/true)` agrees identically with `root_board_size = 3`.
- For `gs::next_card_outcomes` on flops (`root=3`) and turns (`root=3` or `root=4`), every instantiated `dealt` card lands in a distinct Waugh class (`[3,1]`, `[3,1,1]`, or `[4,1]`), and every skipped `IsoChild` maps to the exact same Waugh class as its `dealt[rep]`.

---

## 3. Verified Class Counts and 1,755-Flop Multiplicity Weights

All counts below were verified programmatically by exhaustive enumeration and/or independent Burnside's Lemma oracles in `tests/test_canon.cpp` (never hardcoded from memory without proof):

| Round Specification | Description | Raw Hands | Verified Classes | Verification Method |
|---|---|---:|---:|---|
| `[3]` | Unordered flop | 22,100 | **1,755** | Exhaustive 22,100 vs 24-perm oracle; round-trip on all 1,755 |
| `[4]` | Unordered 4-card turn board | 270,725 | **16,432** | Exhaustive 270,725 vs 24-perm oracle & Burnside; round-trip on all 16,432 |
| `[3, 1]` | Ordered flop \| turn | 1,082,900 | **63,193** | Exhaustive 1,082,900 vs 24-perm oracle; round-trip on all 63,193 |
| `[5]` | Unordered 5-card river board | 2,598,960 | **134,459** | Exhaustive 2,598,960 vs Burnside; round-trip on all 134,459 |
| `[3, 1, 1]` | Ordered flop \| turn \| river | 51,979,200 | **2,554,656** | Exhaustive all 51,979,200 raw triples vs Burnside; exact multiplicity & round-trip on all 2,554,656 |
| `[2]` | Preflop hole cards | 1,326 | **169** | Exhaustive 1,326 combos vs Burnside; round-trip on all 169 |
| `[2, 3]` | Hole cards \| flop | 25,989,600 | **1,286,792** | Exhaustive all 25,989,600 raw hands vs Burnside (matches Waugh 2013 Table 1); exact multiplicity & round-trip on all 1,286,792 |
| `[6]` | Unordered 6-card set (PLO6 preflop) | 20,358,520 | **962,988** | Exhaustive all 20,358,520 6-card sets vs Burnside; exact multiplicity & round-trip on all 962,988 |

### 3.1 1,755-Flop Multiplicity Weights

Exposed via `gs::canon::flop_weights()` / `gs::api::flop_weights()` (returning `FlopWeights { status, weights }`) in canonical flop index order `0..1754`. Breakdown across the 3 flop configurations:

| Flop Type | Suit Config | Classes | Multiplicity per Class | Raw Flops |
|---|---|---:|---:|---:|
| Monotone | `(3, 0, 0, 0)` | 286 | 4 | 1,144 |
| Two-tone (unpaired + paired) | `(2, 1, 0, 0)` | 1,014 | 12 | 12,168 |
| Rainbow unpaired | `(1, 1, 1, 0)` | 286 | 24 | 6,864 |
| Rainbow paired | `(1, 1, 1, 0)` | 156 | 12 | 1,872 |
| Rainbow trips | `(1, 1, 1, 0)` | 13 | 4 | 52 |
| **Total** | | **1,755** | | **22,100** |

### 3.2 PLO4/5/6 Class Counts (`docs/design/plo_scope.md` §3.4 & §8.1 item 3)

Every entry in `plo_scope.md` §3.4 is verified in `canon_plo_class_counts_and_6card_exhaustive` through `RoundIndexer(RoundSpec{K, ...})` against an independent multi-round Burnside's Lemma oracle over $S_4$, plus round-trips and 24-permutation invariance across the index range (`[4]`, `[5]`, and `[6]` are also verified exhaustively over all raw hands):

| Rounds | PLO4 (`K=4`) | PLO5 (`K=5`) | PLO6 (`K=6`) |
|---|---:|---:|---:|
| Preflop `[K]` | 16,432 *(exhaustive)* | 134,459 *(exhaustive)* | 962,988 *(exhaustive)* |
| `[K, 3]` flop | 204,461,673 | 1,800,975,787 | 13,059,899,710 |
| `[K, 4]` turn (set) | 2,249,017,186 | 19,569,128,722 | 139,432,865,000 |
| `[K, 5]` river (set) | 19,569,128,722 | 167,273,925,676 | 1,167,281,576,890 |
| `[K, 3, 1]` perfect recall | 8,964,883,057 | 78,124,329,712 | 557,105,676,270 |
| `[K, 3, 1, 1]` perfect recall | 389,802,959,832 | 3,337,988,096,872 | 23,315,726,533,528 |

**Public API scope choice:** `include/gpusolver/api/canon.hpp` stays focused on 3-, 4-, and 5-card boards (no hole-card facade entry point yet), while internal `gs::canon::RoundIndexer` (`src/canon/canonicalizer.hpp`) provides the K-generic multi-round engine needed by MC2 and PLO.

---

## 4. Board Texture Definitions

Board-set textures and street-transition events are strictly separated:

- **Board-set textures (`gs::canon::classify_texture` / `gs::api::board_texture`)** classify any 3-, 4-, or 5-card board as an **unordered set of cards**. Every field, `TextureFlags` bit, and tag string is strictly invariant under **both** suit permutation ($S_4$) and card order — producing identical output on a raw board and on its canonical form (e.g., `QsJh2h8d` and canonical `QdJc8h2c` both produce identical flags and tags). Safe to cache next to `spot_key` v2.
- **Street-transition tags (`gs::canon::classify_transitions` / `gs::api::board_transitions`)** classify `turn-*` and `river-*` events interpreting `board[0..2]` as flop, `board[3]` as turn, and `board[4]` as river (empty on 3-card flops). They are invariant under suit permutation and flop-card order, **not** under arbitrary card reordering. **Always compute transition tags from the original street-ordered board, never from an unordered canonical board** (`canonicalize_board(..., kUnordered)` and `spot_key_v2().canonical_board` sort all cards descending and destroy street order).

### 4.1 Suitedness (`Suitedness`)

Let $s_0 \ge s_1 \ge s_2 \ge s_3$ be the sorted suit counts on a board of $n \in \{3, 4, 5\}$ cards:

| Enum | Tag | Rule |
|---|---|---|
| `kMonotone` | `"monotone"` | $s_0 = n$ (flop `3`, turn `4`, river `5`) |
| `kFourFlush` | `"four-flush"` | $s_0 = 4$ and $n = 5$ (`4-1`) |
| `kThreeFlush` | `"three-flush"` | $s_0 = 3$ and $n \in \{4, 5\}$ (`3-1`, `3-2`, `3-1-1`) |
| `kDoubleSuited` | `"double-suited"` | $s_0 = 2$ and $s_1 = 2$ (turn `2-2`, river `2-2-1`) |
| `kTwoTone` | `"two-tone"` | $s_0 = 2$ and $s_1 \le 1$ (flop `2-1`, turn `2-1-1`, river `2-1-1-1`) |
| `kRainbow` | `"rainbow"` | $s_0 = 1$ (flop `1-1-1`, turn `1-1-1-1`) |

### 4.2 Pairedness (`Pairedness`)

Let $r_0 \ge r_1 \ge \dots$ be the sorted distinct-rank counts:

| Enum | Tag | Rule |
|---|---|---|
| `kQuads` | `"quads"` | $r_0 = 4$ |
| `kFullHouse` | `"full-house"` | $r_0 = 3$ and $r_1 = 2$ |
| `kTrips` | `"trips"` | $r_0 = 3$ and $r_1 \le 1$ |
| `kTwoPair` | `"two-pair"` | $r_0 = 2$ and $r_1 = 2$ |
| `kPaired` | `"paired"` | $r_0 = 2$ and $r_1 \le 1$ |
| `kUnpaired` | `"unpaired"` | $r_0 = 1$ |

### 4.3 Connectedness (`Connectedness`) and Gap Metrics

Over the 10 five-card straight windows $W_0 = \{A,2,3,4,5\}, W_1 = \{2,3,4,5,6\}, \dots, W_9 = \{T,J,Q,K,A\}$, let $h_i = |W_i \cap \text{ranks}(\text{board})|$:
- `straight_windows_3` ($w_3$): count of windows with $h_i \ge 3$ (2-card straight possible).
- `straight_windows_2` ($w_2$): count of windows with $h_i = 2$ (straight-draw connectivity).
- $w_4$: count of windows with $h_i \ge 4$ (`kTexFourToStraight`); $w_5$: $h_i = 5$ (`kTexStraightOnBoard`).
- `min_gap`: minimum `ext[i+1] - ext[i] - 1` across distinct board ranks on the Ace-low/Ace-high axis `{A_low=0, 2=1, ..., K=12, A_high=13}` (`-1` if fewer than 2 distinct ranks).
- `total_gap`: minimum `ext[i+2] - ext[i] - 2` across any 3 distinct board ranks on the same axis (`-1` if fewer than 3 distinct ranks). On every 3-card flop, `straight_possible` holds iff `0 <= total_gap <= 2`.

| Enum | Tag | Rule | Examples (Flop) |
|---|---|---|---|
| `kHighlyConnected` | `"highly-connected"` | $w_3 \ge 2$ or $w_4 > 0$ | `987`, `T97`, `JT9` |
| `kConnected` | `"connected"` | $w_3 = 1$ and $w_4 = 0$ | `AKQ`, `J97`, `A32` |
| `kSemiConnected` | `"semi-connected"` | $w_3 = 0$ and $w_2 \ge 2$ | `QJ2`, `KQ5`, `887` |
| `kDisconnected` | `"disconnected"` | $w_3 = 0$ and $w_2 \le 1$ | `K72`, `A72`, `Q72`, `777` |

### 4.4 High Card Class (`HighCardClass`)

Based on `high_rank` $\in \{0..12\}$ (`2..A`), alongside `broadway_count` (distinct ranks in `{T, J, Q, K, A}`):
- `kAceHigh` (`"a-high"`, 12), `kKingHigh` (`"k-high"`, 11), `kQueenHigh` (`"q-high"`, 10), `kJackHigh` (`"j-high"`, 9), `kTenHigh` (`"t-high"`, 8), `kLow` (`"low"`, $\le 7$, i.e. 9-high and below).

### 4.5 Wetness (`Wetness`)

Defined crisply by the additive integer score `wetness_score = S + C + P`:
- **Suitedness $S$**: `+3` if $s_0 \ge 4$; `+2` if $s_0 = 3$ or ($n < 5$ and $s_0 = s_1 = 2$); `+1` if $n < 5$ and $s_0 = 2, s_1 \le 1$; `0` otherwise (rainbow, or river with $s_0 \le 2$).
- **Connectedness $C$**: `0` (`kDisconnected`), `+1` (`kSemiConnected`), `+2` (`kConnected`), `+3` (`kHighlyConnected`).
- **Pairedness $P$**: `0` (`kUnpaired`), `-1` (`kPaired`), `-2` (`kTwoPair`, `kTrips`, `kFullHouse`, `kQuads`).

Thresholds: `score <= 0` -> `kDry` (`"dry"`), `score in {1, 2}` -> `kMedium` (`"medium"`), `score >= 3` -> `kWet` (`"wet"`).

### 4.6 Board-Set Texture Flags (`TextureFlags`) and Street-Transition Flags (`TransitionFlags`)

**Board-set flags (`BoardTexture::flags`, order-free and suit-invariant):**

| Flag | Tag | Condition |
|---|---|---|
| `kTexFlushPossible` | `"flush-possible"` | $s_0 \ge 3$ |
| `kTexFourToFlush` | `"four-to-flush"` | $s_0 \ge 4$ |
| `kTexFlushDrawPossible` | `"flush-draw"` | $n < 5$ and $s_0 \ge 2$ |
| `kTexStraightPossible` | `"straight-possible"` | $w_3 > 0$ |
| `kTexFourToStraight` | `"four-to-straight"` | $w_4 > 0$ |
| `kTexStraightOnBoard` | `"straight-on-board"` | $w_5 > 0$ |

**Street-transition flags (`BoardTransitions::flags`, street-ordered board only):**

| Flag | Tag | Condition |
|---|---|---|
| `kTransTurnCompletesFlush` | `"turn-completes-flush"` | $n \ge 4$ and flop `[0..2]` had 2 cards of `suit(board[3])` |
| `kTransTurnAddsFlushDraw` | `"turn-adds-flush-draw"` | $n \ge 4$ and flop `[0..2]` had 1 card of `suit(board[3])` |
| `kTransTurnPairsBoard` | `"turn-pairs-board"` | $n \ge 4$ and `rank(board[3])` appears on flop `[0..2]` |
| `kTransRiverCompletesFlush` | `"river-completes-flush"` | $n = 5$ and flop+turn `[0..3]` had 2 cards of `suit(board[4])` |
| `kTransRiverPairsBoard` | `"river-pairs-board"` | $n = 5$ and `rank(board[4])` appears on flop or turn `[0..3]` |

---

## 5. `spot_key` v2

Implemented in `src/spot/spot_key_v2.{hpp,cpp}` and exposed via `gs::api::spot_key_v2` (history: since MC0b
`src/spot/spot_key.{hpp,cpp}` and `gs::api::spot_key_v3`, version 3 over gs.spot/2, no seat reordering).

1. Validate and normalize the input `gs.spot/1` or `gs.spotdoc/1` via `gs::spot::check()` (identical to v1; the `spotdoc` envelope and `engine` options are stripped and excluded).
2. Drop all combos blocked by `hu.board` from both seats' ranges before canonicalization and tie-breaking (e.g., `AA` vs `AhAd,AhAc,AdAc` on `AsKd2c` produce identical live ranges and the same v2 key, and dead combos cannot bias stabilizer tie-breaking).
3. Canonicalize `hu.board` as an unordered root board (`[3]`, `[4]`, or `[5]`), matching `isomorphism.cpp`'s root-board semantics (`root_board_size = board.size()`), producing canonical board $B^*$ and suit permutation $\pi$.
4. Enumerate the canonical board's suit stabilizer $G_{B^*} = \{\tau \in S_4 : \tau(B^*) = B^*\}$ (size 1, 2, 6, or 24). Across all $\tau \in G_{B^*}$, compute `permute_range(live_OOP, tau o pi)` and `permute_range(live_IP, tau o pi)` and select the unique lexicographically minimum `(OOP.weights(), IP.weights())` pair.
   - This guarantees that two spots with suit-specific range tokens (e.g. `AsKh:0.5`) on symmetric boards (two-tone, paired, monotone, trips, quads) yield the exact same `spot_key` v2 **if and only if** the `(board, live ranges)` pairs are suit-isomorphic.
5. Canonicalize all seat-ordered arrays (`players`, `start.in_hand`, `tree.sizes.<street>`) by role (`OOP` first, `IP` second) regardless of input order; replace `start.board` with $B^*$ (descending `Card` order) and `ranges[seat]` with the canonical permuted live `Range::to_string()`, dump via `gs::spot::canonical()`, and return `"2:" + sha256_hex(canonical_json).substr(0, 32)`.
6. Idempotent: passing `canonical_json` back to `spot_key_v2()` returns the identical key, `canonical_json`, and identity suit permutation `{0,1,2,3}`.
7. `spot_key` v1 (`1:394a6d0198e185f18cfc5174502304f8` for the S3 `QsJh2h` example since its bb became 10) is completely untouched and byte-identical.

---

## 6. Public API (`include/gpusolver/api/canon.hpp`)

All functions live in `namespace gs::api`, are stateless, thread-safe, `noexcept` (using noexcept-safe status assignment with no string concatenation in `catch` blocks so OOM inside `catch` cannot `std::terminate`), and include only standard headers plus `gpusolver/api/types.hpp` (verified by `gpusolver_api_header_check_canon` and `gpusolver_api_noexcept_check`). Compile-time `static_assert`s in `src/canon/canon_api.cpp` tie every `gs::api` texture and transition enum/flag value to `src/canon/textures.hpp`.

- `CanonicalBoard canonicalize_board(const I32Vec& board, BoardOrder order = BoardOrder::kUnordered) noexcept`
- `std::optional<uint64_t> board_index(const I32Vec& board, BoardOrder order = BoardOrder::kUnordered) noexcept`
- `CanonicalBoard board_from_index(int32_t num_cards, uint64_t index, BoardOrder order = BoardOrder::kUnordered) noexcept`
- `uint64_t board_class_count(int32_t num_cards, BoardOrder order = BoardOrder::kUnordered) noexcept`
- `FlopWeights flop_weights() noexcept` (returns `{Status status; I32Vec weights;}`)
- `int32_t flop_weight(int32_t flop_index) noexcept`
- `BoardTexture board_texture(const I32Vec& board) noexcept` *(order-free, suit-invariant board-set texture)*
- `BoardTransitions board_transitions(const I32Vec& ordered_board) noexcept` *(street-ordered transitions; never pass a canonical board)*
- `SpotKeyV2 spot_key_v2(const std::string& spot_json) noexcept` (since MC0b: `SpotKeyV3 spot_key_v3(...)`)

---

## 7. Test Coverage and Verification

### 7.1 E14 Test List

- `tests/test_canon.cpp` (11 tests):
  1. `canon_flops_exhaustive_and_weights`: all 22,100 flops vs 24-perm oracle, 1,755 classes, multiplicity weights summing to 22,100, `suit_perm` verification, `index <-> board` round-trips.
  2. `canon_turn_unordered_brute_force`: all 270,725 4-card boards vs 24-perm oracle & Burnside (16,432 classes), round-trips on all 16,432.
  3. `canon_turn_ordered_brute_force`: all 1,082,900 `[3,1]` boards vs 24-perm oracle (63,193 classes), round-trips on all 63,193.
  4. `canon_river_unordered_exhaustive`: all 2,598,960 5-card boards vs Burnside (134,459 classes), round-trips on all 134,459, sampled 24-perm invariance.
  5. `canon_river_ordered_exhaustive`: genuinely exhaustive over all 51,979,200 raw `[3,1,1]` boards vs Burnside (2,554,656 classes), exact multiplicity and round-trips on all 2,554,656 classes.
  6. `canon_hole_and_board_exhaustive`: `[2]` preflop (169 classes, 1,326 combos) and genuinely exhaustive `[2,3]` hole+flop over all 25,989,600 raw hands vs Burnside (1,286,792 classes, Waugh Table 1), exact multiplicity and round-trips on all 1,286,792 classes.
  7. `canon_plo_class_counts_and_6card_exhaustive`: all 18 PLO4/5/6 specs from `plo_scope.md` §3.4 verified against independent Burnside's Lemma + sampled round-trips/24-perm invariance, plus full exhaustive enumeration of all 20,358,520 6-card sets `[6]` (962,988 classes) with exact multiplicity & round-trips on all 962,988 classes.
  8. `canon_agrees_with_core_isomorphism`: `interchangeable_suits` across all 1,755 flops and 200 random 3/4/5-card boards (`root=N` and `root=3`); `next_card_outcomes` agreement on diverse flops and turns (`root=3` and `root=4`).
  9. `canon_error_handling_and_timing`: invalid card counts, duplicates, out-of-range cards/indices, `RoundSpec` validation (0 rounds, `> 4` rounds `{3,1,1,1,1}`, zero-sized round, `> 52` cards, `uint64_t` overflow `{13,13,13,13}` and `{4,4,4,4}`), plus informational throughput measurement.
  10. `canon_textures_hand_picked_flops`: dry, medium, wet, rainbow, two-tone, monotone, wheel, broadway, paired, trips flops.
  11. `canon_textures_turn_river_and_invariance`: board-set texture vs street-transition separation (`QsJh2h8d` vs `QdJc8h2c`), turn/river suitedness/pairedness/transitions, wheel river (`As2d3c4h5s`), `straight_possible <=> total_gap in [0,2]` over all 1,755 flops, 6-ordering flop invariance, 24-perm suit invariance for textures & transitions, and board-set equality between raw, canonical, and shuffled boards across 1,500 random 3/4/5-card boards.
- `tests/api/test_canon_api.cpp` (3 tests):
  12. `api_canon_board_and_flop_weights`: `canonicalize_board`, `board_index`, `board_from_index`, `board_class_count`, `flop_weights` (with `Status`), `flop_weight`, unordered vs ordered turn distinction, explicit `Code::kInvalidArgument` error checks.
  13. `api_canon_board_texture`: `board_texture`, `board_transitions`, raw vs canonical board-set equality (`QsJh2h8d` vs `QdJc8h2c`), wheel river (`As2d3c4h5s`), explicit `Code::kInvalidArgument` error checks.
  14. `api_canon_spot_key_v2_isomorphism_and_v1_preserved`: `"2:<32 hex>"` format, idempotence, isomorphic flops/turns/rivers with suit-symmetric and suit-specific ranges, board-stabilizer tie-breaking on monotone/paired flops, role-canonical player ordering (OOP/IP) across `players`/`in_hand`/`tree.sizes`, dead-combo stripping (`AA` vs `AhAd,AhAc,AdAc` on `AsKd2c`, plus dead combos on monotone boards), non-isomorphic spots differing, `gs.spotdoc/1` engine options excluded, explicit `Code::kInvalidArgument` error paths, and `spot_key` v1 byte-identical preservation.
- CTest hygiene checks:
  - `gpusolver_api_header_check_canon` (compiles `include/gpusolver/api/canon.hpp` standalone with `-Wall -Wextra -Wpedantic -Werror` and verifies include closure).
  - `gpusolver_api_noexcept_check` (scans all headers in `include/gpusolver/api/` including `canon.hpp`).

### 7.2 Throughput and Release Test Timings (Apple Silicon, Release `-O3 -mcpu=native`)

Measured in `canon_error_handling_and_timing` (single-threaded, informational only, not a CI assertion):

| Operation | Boards | Throughput | Latency |
|---|---:|---:|---:|
| Flop `[3]` `canonicalize()` (full result + vector) | 442,000 | **19.67 M boards/s** | 50.8 ns/board |
| Flop `[3]` `index()` (allocation-free) | 442,000 | **36.54 M boards/s** | 27.4 ns/board |
| River `[5]` `canonicalize()` (full result + vector) | 200,000 | **12.41 M boards/s** | 80.6 ns/board |
| River `[5]` `index()` (allocation-free) | 200,000 | **23.01 M boards/s** | 43.5 ns/board |

Release test runtimes for the 14 E14 tests (`./build/macos/tests/gpusolver_tests canon_`):

| Test | Coverage | Release Time |
|---|---|---:|
| `canon_river_ordered_exhaustive` | All 51,979,200 `[3,1,1]` boards, all 2,554,656 classes | 1.93 s |
| `canon_hole_and_board_exhaustive` | All 1,326 `[2]` + all 25,989,600 `[2,3]` hands, all 1,286,792 classes | 0.84 s |
| `canon_plo_class_counts_and_6card_exhaustive` | All 18 PLO4/5/6 specs + all 20,358,520 `[6]` sets, all 962,988 classes | 0.78 s |
| Remaining 11 E14 tests combined (`canon_*` + `api_canon_*`) | `[3]`, `[4]`, `[3,1]`, `[5]`, iso, errors, textures, facade, `spot_key` v2 | 0.47 s |
| **Total (all 14 E14 tests)** | | **4.02 s** |

### 7.3 Build & Test Verification

- **macOS (Apple Silicon, Apple Clang 21, Metal offline `metal3.2`, Release, `-j4`)**: 0 warnings in E14 files; `ctest --preset macos`: 22/22 passed (1 skipped: `gpusolver_schema_validate` without Python `jsonschema`), including `gpusolver_tests` (264/264), `gpusolver_app_tests`, `gpusolver_api_header_check_canon`, `gpusolver_api_noexcept_check`, and all `isolver_*` tests.

---

## 8. Open Issues and Downstream Integration

1. **SQLite `Store` rescan integration (`src/store/`, C11 / E7b)**:
   - Because `Store` is being built in parallel, rescan integration is intentionally left out of E14.
   - Integration path (history; since MC0b the Store stores the header's version 3 key or `gs::spot::spot_key`, and
     rows are keyed by the exact spot, gs.index.v1.sql): during `Store::rescan()`, for each indexed `.isol` / `.ispot` spot JSON, call `gs::api::spot_key_v2(spot_json)` (or `gs::spot::spot_key_v2(spot_json)`), store `spot_key = res.spot_key` with `spot_key_v = 2`, and optionally cache `board_index`, `canonical_board`, and order-free board-set `board_texture(res.canonical_board).tags` (identical to `board_texture(original_board).tags`). If street-transition tags (`turn-*`, `river-*`) are also indexed, compute `board_transitions(original_ordered_board).tags` from the **original street-ordered board**, never from `res.canonical_board`. Nothing stored outside `index.sqlite` changes because favorites and deep links hold `SolutionID`s (D36).
2. **GUI / `src/app/` integration**:
   - `ReportTable` / 1,755-flop aggregate reports: consume `gs::api::flop_weights().weights` (checking `.status.ok()`) or `flop_weight(idx)` and `board_index(flop)` to weight per-flop frequencies/EVs across the 1,755 canonical flops.
   - `FilterSet::texture`: filter report rows and Library queries using `gs::api::board_texture(board).tags` (order-free board-set tags) and, for street-ordered runout views, `gs::api::board_transitions(ordered_board).tags`.
   - Canonical-board deduplication / lookup in Library browser: query by `spot_key_v = 2`.
3. **Suite / Preflop / PLO extensions (v0.4+)**:
   - `RoundIndexer` already supports multi-round hole+board specs (`[2]`, `[2,3]`, `[4]`, `[5]`, `[6]`, `[K,3]`, `[K,4]`, `[K,5]`, `[K,3,1]`, `[K,3,1,1]`) internally and is tested across all 18 PLO4/5/6 specs; exposing a general `canonicalize_rounds(...)` in `gs::api/canon.hpp` can be added additively when the study/preflop/PLO engine pins `HandSpace`.

## 9. Doc Changes Needed Elsewhere (Deferred to Avoid Merge Conflicts)

- `docs/design/gui.md`: mark §4 row E14 as implemented (link to `docs/design/e14_canon.md`), note `include/gpusolver/api/canon.hpp` in §3.3 / C1 additive surface, and reference the exact texture tag vocabulary under `FilterSet` (§5.1).
- `docs/design/spot_adapter.md`: add a short cross-reference in §4 noting `spot_key` v2 (`src/spot/spot_key_v2.cpp`, `docs/design/e14_canon.md §5`) while v1 remains unchanged.
- `README.md`: optionally list `src/canon/` in the Layout table once merged to `main`.
