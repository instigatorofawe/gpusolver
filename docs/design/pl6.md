# PL6: PLO query layer and app core (`query_hands`, per-board caches, HandTableModel, FilterSet `hand_expr`)

Package PL6 of the PLO roadmap (plo_scope.md §8.2 row PL6; contracts plo.md §6.3 and plo_ui.md §6.1, §7.1, §7.4,
§7.5). Branch `pl/pl6` from main 24678496, 2026-12-11. PL4b (the `hu_postflop_omaha` API engine) is built in
parallel on `pl/pl4b`, so PL6 codes against `OmahaSolver` / `HandSet` and a narrow per-node view that PL4b's
backend fills (§2.2); PL6 does not add the engine, and it does not add `Solution::query_hands` (§9, the wiring
step after both merge). PL6x (plo_ui.md §7.2: `top2s`, `flag`, `eq:` / `ev:` / `eqq:` / `custom` / `bucket` /
`holds` keys, `flatten`, `HandFilterSpec`, leaf feature fields) and every Slint view (PL7a-e) are out of scope:
the user marked them not scheduled.

## 1. Scope

| Item (PL6 row) | This package | Where |
|---|---|---|
| `query_hands` aggregation for K-card hands | **yes**: group by `pair`, `high`, `top2`, `suits`, `iso`, `hand`, `made`, `draw`, `iso_board`; `within` drill-down; filter; sort; paging; fields `freq`, `ev`, `action_ev`, `equity`, `eqr` (`bucket` accepted, always -1: exact engines). K = 2..6, PLO4 tested in depth, PLO5 smoke | `include/gpusolver/api/hand_query.hpp` (API types), `include/gpusolver/hand_query.hpp` + `src/api/hand_query.cpp` (engine side) |
| Per-board caches | **yes**: `HandQueryCache`, a byte-bounded LRU (default 128 MiB) of per-list preflop facts, per-(list, board) categories and draw classes, lazily `iso_board` ids, and compiled PL2 term bitsets; entries are shared_ptr so an evicted entry in use stays valid | same |
| App-core `HandTableModel` | **yes**: toolkit-free (no Slint), flat visible rows over a group chain, pages of 200 with one page prefetched, LRU of 64 pages, expand-all cap 20,000, stale `within` handling, refresh with frozen order, change notifications for a later `slint::Model` adapter | `src/app/hand_table_model.hpp/.cpp` |
| FilterSet `hand_expr` | **yes**: `FilterSet::hand_expr` (a PL2 expression for PLO, hold'em range text for hold'em), the PLO filter text for `query_hands` (`plo_filter_text`) with diagnostics, the engine-side PLO filter grammar (whole-box PL2 or the NLHE outer grammar with `{PL2}` terms), view-state persistence | `src/app/filter_set.*`, `src/app/view_state.cpp`, `src/api/hand_query.cpp` |
| An `OmahaSolver` adapter | **yes**: per-seat reach along a path, matchups (card removal), the actor's average strategy, river equity, root EV, into the per-node view | `omaha_query_data()` in `include/gpusolver/hand_query.hpp` |
| `Solution::query_hands`, `SolveBackend` routing | **no** (§9): touches PL4b's files; a five-line forwarder once both are merged | |
| PL6x keys and fields, `hu_postflop_omaha_stub`, Slint views | **no** (not scheduled) | |

Hold'em is untouched: no hold'em engine, NodeView, filter result or saved view state changes. `FilterSet`
gains one field whose default (empty) leaves every hold'em code path and the view-state text byte for byte as
before (§5.4, tested).

## 2. Contracts and data formats

### 2.1 API types (`include/gpusolver/api/hand_query.hpp`, C1 additive, new header)

As plo.md §6.3, with three additions marked (+):

```cpp
enum class HandTableField : uint32_t { kFreq = 1, kEv = 2, kActionEv = 4, kEquity = 8, kEqr = 16, kBucket = 32 };
struct HandTableQuery {
  std::string path; int32_t seat = -1;
  StringVec group_by;          // outermost first; rows group by group_by[0]; empty = one row per hand
  std::string within;          // a row key of an earlier page ("" = top level)
  std::string filter;          // the PLO filter grammar (§3.4); "" = all
  std::string sort_key = "reach"; bool descending = true;
  uint32_t offset = 0, limit = 200;   // limit 1..5,000
  uint32_t fields = 0;                // HandTableField bits
};
struct HandTableRow {
  std::string key, label; uint32_t hands = 0; double combos = 0, reach = 0;
  DoubleVec freq, action_ev; double ev = 0, equity = 0, eqr = 0; int32_t bucket = -1; bool leaf = false;
  uint64_t order = 0;          // (+) natural order of the row's value (made: category id, iso: class id, ...)
};
struct HandTablePage {
  Status status; uint64_t total_rows = 0; std::vector<HandTableRow> rows; StringVec actions; HandSpace space;
  HandTableRow totals;         // (+) the aggregate of every hand the query selects (filter and within applied)
  uint32_t available = 0;      // (+) HandTableField bits that carry data (asked for and provided by the source)
};
struct HandFilterCheck { Status status; bool whole_pl2; std::string normalized; HandRangeDiagnosticVec diagnostics; };
HandFilterCheck check_hand_filter(const std::string& variant, const std::string& text) noexcept;
StringVec hand_group_keys() noexcept;   // the keys query_hands accepts, in documentation order
```

`totals` gives "612 hands at this node" and the range-level invariant without summing pages; `order` lets the
app sort siblings without re-parsing keys; `available` tells the views which columns to grey out (a source
without node values: EV columns off). `check_hand_filter` is the parse-only path for the filter field
(diagnostics on every keystroke, plo_ui.md §6.2), the same parser `query_hands` uses.

### 2.2 The narrow per-node interface (`include/gpusolver/hand_query.hpp`, engine side)

```cpp
struct HandQueryView {            // one seat at one node; spans index the seat's HandSet positions
  Variant variant; std::span<const Card> board;     // the node's board, 3..5 cards
  const HandSet* hands;                             // ids ascending, cards, masks, initial weights
  uint64_t hands_key = 0;                           // a stable id of the hand list (0: hashed from ids)
  std::span<const float> reach;                     // own reach along the path (0 for blocked hands)
  std::span<const float> matchups;                  // compatible opponent reach (empty: values weighted by reach)
  StringVec actions; std::span<const float> strategy;   // actor only: actions x n, action-major
  std::span<const float> ev, equity, action_ev;     // optional (empty = not available); action_ev actions x n
  double pot = 0;                                   // chips at the node (ev% and eqr)
};
api::HandTablePage query_hands(const HandQueryView&, const api::HandTableQuery&, HandQueryCache&) noexcept;
class HandQueryCache { explicit HandQueryCache(size_t max_bytes = 128 << 20); size_t bytes() const; ... };
struct OmahaQueryData { ... per seat: reach, matchups, ev, equity; actor strategy; actions; pot; board;
                        HandQueryView view(int seat) const; };
OmahaQueryData omaha_query_data(OmahaSolver&, NodeRef at, const OmahaQueryOptions& = {});
```

PL4b's `OmahaBackend` already walks a path into per-seat reach (`PathState`); it fills a `HandQueryView`
from that, owns one `HandQueryCache` on its worker, and calls `query_hands`. `path` and `seat = -1` are
resolved by the backend (the view is already one seat at one node); `query_hands` ignores both.

### 2.3 Row keys

A key is the row's chain of `group:value` components joined by `/`, outermost first: `pair:one_pair`,
`pair:one_pair/suits:double_suited`, `made:top_set/draw:nut_flush_draw/iso:1234`, `hand:270000`. Values:
`pair` / `suits` / `made` / `draw` their stable keys (plo_taxonomy.hpp), `high` a rank character, `top2` two
rank characters (`AK`, `AA` for a pair of aces on top), `iso` the preflop class id, `iso_board` the
RoundIndexer({K, n}) index of (hand, board), `hand` the colex id. `within` is any such key: the query keeps
the hands that match every component, then groups by `group_by[0]`, and the returned keys extend `within`.
Keys depend only on the hand, the board and the chain, so they are stable across iterations and filters
(plo.md §6.3). A `within` whose hands are all gone (filter, reach 0) is `kNotFound` at `within`; a malformed
one (unknown group, bad value) is `kInvalidArgument` at `within`.

`leaf` is true for single-hand rows (`group_by` empty or `["hand"]`). Labels: `pair` "One pair", `high`
"A high", `top2` "AK", `suits` "Double-suited", `iso` the class pattern (`AxAyKxKy`: the lexicographically
smallest suit-variable form over the 24 suit permutations, a valid PL2 pattern matching exactly the class),
`hand` the canonical text, `made` / `draw` the plo/1 labels, `iso_board` the canonical text of the group's
first hand in colex order (PL7 appends "×N" from `hands`).

### 2.4 Aggregation (nodeview.md §3-§5 rules)

Over the seat's **present** hands (initial weight > 0, not touching the node's board, reach > 0), after the
filter and `within`: `hands` = count, `combos` = Σ initial weight, `reach` = Σ reach; `freq[a]` = Σ reach ·
s_a / Σ reach (combo frequency); with value weights w = reach × matchups (reach alone when the source gives no
matchups): `ev` = Σ w · ev / Σ w, `equity` likewise, `eqr` = ev / (equity × pot) (0 when equity or pot is 0),
`action_ev[a]` = Σ w · s_a · aev_a / Σ w · s_a (0 when no hand takes `a`). Sums in f64 in hand order. The top
level's `totals` therefore equal the NodeView range-level fields (`seat_combos`, `action_freq`, `seat_ev`,
`seat_equity`, `action_ev_avg`): the invariant test (§5).

### 2.5 Sorting and paging

`sort_key`: `label` (the natural `order`), `hands`, `combos`, `reach`, `freq:<i>`, `ev`, `action_ev:<i>`,
`equity`, `eqr`; ties broken by `order` ascending, then key: stable and deterministic. `descending` applies to
the primary key only. `offset + limit ≤ 5,000` uses a partial sort, deeper pages a full sort. Unknown sort keys,
`freq:<i>` beyond the actions, `limit` 0 or above 5,000 are `kInvalidArgument` at `sort_key` / `limit`.

## 3. Algorithms

### 3.1 Per-board caches (`HandQueryCache`)

| Entry | Key | Content (PLO4 flop, 211,876 hands) | Built |
|---|---|---|---|
| List facts | (K, hands_key) | per hand: pair class, suit class, high, second (4 B) and preflop class (u32): 1.7 MB | first query on the list |
| Board facts | (K, hands_key, board mask) | per hand: made id, draw class, draw flags (4 B): 0.85 MB; lazily `iso_board` (u32): 0.85 MB | first query on the board (made / draw / iso_board key or a category filter term) |
| PL2 term | K ≤ 4: (K, normalized text) dense bitset over C(52, K) (34 KB for PLO4); K ≥ 5: (K, hands_key, text) bitset over the list | first filter that uses it |
| Filter result | (K, hands_key, board, filter text) bitset over the list, when the filter reads no values (`eq` / `ev` re-evaluate) | first query with that filter |

One LRU over all entries, bounded by bytes (default 128 MiB: about 70 PLO4 flop boards with their filters);
insertion evicts least-recently used entries until the total fits; a single entry larger than the bound is
returned but not kept. Entries are `shared_ptr<const ...>`: a query holds what it uses, so eviction by another
thread never frees data in use. A mutex guards the map; building happens outside the lock (two threads may
build the same entry once each; the first insert is kept and returned to both, the results being equal). The classifier is PL2's
`OmahaBoardClassifier::classify` per listed hand (72 ns per hand with card removal, pl2.md §6), so only the
hands the engine lists are classified, for every K.

### 3.2 Query

1. Validate (group keys, sort key, limit), resolve the facts each group key or filter term needs.
2. Present mask, then the filter bitset (cached or evaluated), then `within`.
3. Ordinal per selected hand for `group_by[0]` (bounded domains `pair` 5, `high` 13, `top2` 169, `suits` 6,
   `made` 22, `draw` 8, `iso` ≤ 962,988: a dense slot table; `iso_board`: the board-iso cache entry stores a
   dense group id per hand and the sorted iso index per group, so it uses a slot table too). Rows are columns
   (one vector per field, action sums flat), and only the fields the query asks for or sorts by are summed.
   Levels of ≤ 2,048 rows sum every column in one pass (totals = sum of the rows); larger levels (`iso`,
   `iso_board`) sum the sort key only, keep each row's hands (CSR), and aggregate the page's rows afterwards in
   the same hand order, so a row's values equal its sort key exactly. `hand`: sort keys straight from the hand
   arrays; rows are built for the page only.
4. Selection: `nth_element` at the page start, then a partial sort of the page, under a strict total order
   (value, then natural order), so the page equals that slice of the full sort; keys and labels are built only
   for the page.

### 3.3 `omaha_query_data`

Walks from `at` to the root through `TreeNode::parent` and `BoardInstance::parent`, multiplying each seat's
reach by its average strategy on the edge taken (`OmahaSolver::average_strategy`), and zeroes hands touching
the node's board. Matchups: `k_fold` with payoff 1 over a `SubsetIndex` of both lists (card removal by
inclusion-exclusion, pl4.md §2.2). River nodes: equity from `k_showdown` with payoff 1 (win − lose) and the
matchups, equity = (win − lose + all) / (2 all). Root node: EV from `OmahaSolver::root_values()` when asked.
Turn and flop equity and inner-node EVs are not available from the solver (they come with PL4b's value pass);
`available` says so.

### 3.4 The PLO filter grammar (plo_ui.md §6.1)

The NLHE outer grammar (`&&`, `||`, `!`, `( )`, `made:` / `draw:` / `flag:` keys, bare keys resolving made →
draw class → draw flag, `eq` / `ev` comparisons in percent of equity / of the pot) where hold'em accepts range
text, PLO accepts a PL2 hand expression:

- **whole box PL2** when the text has none of `&&`, `||`, `{`, `"`, a `made:` / `draw:` / `flag:` prefix, an
  `eq` / `ev` comparison or a bare category key: `AA**:$ds` just works;
- otherwise PL2 text goes **inside braces** as one term, and the whole PL2 expression is inside them:
  `{(AA**,KK**):$ds} && made:top_set` (plo_ui.md's example `{AA**,KK**}:$ds && ...` reads `:$ds` outside the
  braces, which the outer grammar has no operator for; it is an error pointing at the `:`).

An `eq` / `ev` term on a node whose view has no equity / no EV (or pot 0) is refused with `kUnsupported` at
`filter` rather than evaluated as false (its negation would select everything): flop and turn nodes have no
equity and inner nodes no EV until PL4b's value pass (§3.3). Keys are plo/1's (plo_taxonomy.hpp). Quoted custom
group names are refused with "custom groups are not
available for PLO yet" (PL6x). Diagnostics carry byte offsets into the whole text (PL2 offsets shifted by the
brace), one error at most (PL2 stops at the first), PL2 warnings passed through. A PL2 term matches a hand
when its weight is above 0 (`AA@0` matches nothing; weights are ignored in filters).

### 3.5 FilterSet `hand_expr` (app core)

`FilterSet::hand_expr`: one more clause, ANDed with the picks / typed expression and the suit rows.

- **Hold'em:** hold'em range text (`parse_range`), compiled into a combo term; an invalid text is the filter's
  error ("hand filter: ...") and the clause is left out, as for a typed expression.
- **PLO:** `plo_filter_text(f, variant)` builds the `query_hands` filter: `(<picks or typed>) && {<hand_expr>}`,
  each part only when present; the typed part goes through `check_hand_filter` so its diagnostics have the
  typed text's offsets; `hand_expr` is validated as PL2 with its own offsets. PLO picks use the row ids as
  terms (`made:top_set`), OR-ed within a group and AND-ed across groups as hold'em; suit rows are hold'em's
  per-card rows and do not apply to PLO (PLO suit chips are PL7c), so they are ignored with a note.
- **View state:** `&hand=<encoded>` is written only when `hand_expr` is non-empty, so every existing view
  string is unchanged; older strings parse as before.

### 3.6 HandTableModel (plo_ui.md §7.4; no Slint)

Groups form a tree of levels; level d lists the rows of `group_by = chain[d..]` within its parent's key. The
model keeps the flat list of visible rows (placeholders for rows not loaded), the expanded keys, and per level
the loaded pages. The host drives it: `requests()` returns the queries the viewport needs (pages of 200, one
page ahead, deduplicated against in-flight and the 64-page LRU), the host runs them (a `QueryWorker` in PL7b,
synchronously in tests) and calls `deliver(query, page)`; the model records `Change{reset | inserted | removed |
changed, index, count}` for the view adapter (`take_changes()`). Rules from plo_ui.md §7.4: expand-all stops at
20,000 visible rows and says so in `status()`; a `kNotFound` on a level collapses it into its parent with
"Group no longer present"; a values refresh (`set_values_stamp`) re-requests the loaded pages with order frozen
(rows updated in place by key, `changed` only). Chain, sort, filter, seat or path changes reset the model.

Refresh details (review fixes): every request carries the values stamp it was made under. Frozen (solving):
a page answered after the stamp changed is applied (its rows are in the frozen order) and its level refreshed
again; a refresh answered after a newer stamp is dropped. Not frozen: loaded pages become *stale* (shown until
they reload when in view); a page answered under an old stamp is dropped and asked again (or, as a level's
first page, shown as stale); a page applied at a level turns rows of other pages carrying one of its keys into
placeholders (their pages go stale), so a key shows at most once per level and an expanded key is never walked
twice. Expand-all works breadth first in row order: while it runs every page above the last level is
requested; a row expands only once its child count is known (a `hand` child level: the row's `hands`, shown as
placeholders until their pages come into view; other levels: their first page, at most 32 probes in flight)
and fits; it stops at the first row that does not fit, with the status line.

## 4. Gates (numeric)

| Gate | Threshold | How |
|---|---|---|
| G1 aggregation exact | every key's rows equal a brute-force aggregation (hands and combos exactly, sums within 1e-9 relative) on synthetic views, PLO4 flop / turn / river and a PLO5 river | `plo_query_vs_brute_force` |
| G2 invariant | top-level `totals` (and the sum of the top-level rows) equal the range-level fields computed independently from the solver: seat_combos, action_freq, root seat_ev = `root_values().game_value` within 1e-6 relative | `plo_query_omaha_river_invariant` (plo.md §7 fixture "query_hands") |
| G3 filters | whole-box PL2 selects exactly `PloRangeExpr` matches; category terms exactly the classifier's; offsets of errors pinned | `plo_query_filter_*`, `app_pl6_filter_*` |
| G4 cache bound | bytes never exceed the bound after an insert; hits return the same pointer; evicted entries in use stay valid | `plo_query_cache_*` |
| G5 latency | one warm query on a PLO4 flop node, full range (211,876 hands), 4 actions, ≤ **16 ms** for each of: `made`, `made` within a made key by `draw`, `iso` top 200 by reach, `hand` page sorted by EV, a cached heavy PL2 filter (plo.md §6.3); cold board build reported | `bench/plo_query_bench`, box, under the measure lock, one run |
| G6 hold'em unchanged | every existing test passes; view-state strings and hold'em filter masks unchanged with `hand_expr` empty | full ctest on the box; `app_pl6_filter_holdem_unchanged` |
| G7 model | expand / collapse / expand-all cap / prefetch / stale within / frozen refresh behave as §3.6 | `app_pl6_hand_table_*` |

## 5. Test plan

- `tests/test_plo_query.cpp` (`plo_query_*`): brute force per key on random synthetic views (random lists,
  reach with zeros, strategies, EV, equity), `within` chains and their keys, sort ties and paging (pages
  concatenate to the full sorted list), partial sort equals full sort, errors and locations, filter grammar
  (whole-box detection, braces, offsets, warnings, eq / ev), cache bound and sharing, PLO5 smoke.
- `tests/api/test_api_pl6.cpp` (`api_pl6_*`): `check_hand_filter`, `hand_group_keys`; an `OmahaSolver` river
  root and a turn root on narrow ranges: G2 invariants, river equity against a brute-force pairwise oracle,
  matchups against brute force, a drill-down page.
- `tests/app/test_app_pl6_*.cpp` (`app_pl6_*`): HandTableModel against a fake page server built on a fixed
  table (no engine), FilterSet `hand_expr` (hold'em mask, PLO text and diagnostics, view state).
- Bench `plo_query_bench` (G5); a CTest smoke at a small size.

## 6. Risks

- **Contract drift with PL4b.** PL4b may shape its backend's per-node data differently; the view is spans
  plus a HandSet pointer, which any engine can fill without copying. The wiring (§9) stays small.
- **PL2 evaluation cost** (6-54 ms per heavy expression over PLO4): paid once per expression and cached; PLO5
  / PLO6 match listed hands only.
- **Memory**: board facts are per listed hand, not dense over C(52, K), so PLO5 / PLO6 lists cost what the
  engine already holds; the LRU bound caps the total.
- **Grammar ambiguity**: a PL2 text that looks like a category key (no PL2 token is a lower-case word with an
  underscore, so none) or uses `{`: PL2 has no braces, so braces are free.

## 7. Results

2026-12-11, branch pl/pl6. Box (Zen 5, linux-clang, Release), one run per configuration.

| Gate | Result |
|---|---|
| G1 aggregation exact | pass: `plo_query_vs_brute_force`, `plo_query_within_chain`, `plo_query_sort_and_pages`, `plo_query_other_k` (a PLO5 river list and a K = 2 hold'em view; PLO6 is not tested) |
| G2 invariant | pass: `plo_query_omaha_river_invariant` (PLO4 river root, board Kh9h4c2d7h, narrow ranges: `totals.ev` = game value 68.355097 / 31.644903 chips within 1e-5 relative, looser than the planned 1e-6 because per-hand EVs are f32; combos, reach and action frequencies equal the range-level sums within 1e-9; matchups and equity against a brute-force pairwise oracle), `plo_query_omaha_turn_paths` (turn root, child board paths). These live in `tests/test_plo_query.cpp`, not `tests/api` as §5 planned (they need engine headers). |
| G3 filters | pass: `plo_query_filters` (also: `eq` / `ev` terms on a view without those values are `kUnsupported`), `plo_query_filter_check`, `plo_query_errors`, `api_pl6_check_hand_filter`, `app_pl6_filter_*` (also: deep links carry `hand_expr`) |
| G4 cache bound | pass: `plo_query_cache_bound` (bytes within the bound after every insert, evicted entries in use stay valid, hits return the same pointer, a second insert under a key returns the first entry) |
| G5 latency | pass: worst warm query 5.35 ms (`iso_board`; gate 16 ms) in the review-fix run at load 4.0; 12.8 ms in the first run at load 7.7 (table below) |
| G6 hold'em unchanged | pass: full ctest on the box, 131 tests, 0 failed (111 passed, 20 skipped by their own guards as on main), before and after the review fixes; `app_pl6_filter_holdem_unchanged` |
| G7 model | pass: `app_pl6_hand_table_*` (9 tests; the page server runs the real `query_hands` on a synthetic PLO4 turn node rather than a fixed table) |

Test counts: `plo_query_*` 11, `api_pl6_*` 2, `app_pl6_*` 14. New sources pass `clang-format` (ColumnLimit 110), the
API per-header check (`gpusolver_api_header_check_hand_query`), `gpusolver_api_noexcept_check` and
`gpusolver_app_include_check`. Mac: no Metal or GUI files changed; the new and changed sources were compiled
(syntax only) with Apple clang 21; no Mac run.

**G5** (`plo_query_bench --reps 7`, under `~/gpusolver/.measure.lock`, one run each): a synthetic PLO4 flop
node (board Kh7d2c, full range 211,876 hands of which 190,668 present after the board, 4 actions, random
strategy / EV / equity), all fields asked. Times are the median of 7 warm runs; "first" is the first call on an
empty or partly filled cache. Run 1: the implementation, load average 7.65 / 8.13 / 6.92 from other jobs. Run 2:
after the review fixes (no change to the aggregation; the "category + PL2" filter now selects hands, see below),
load average 3.96 / 5.54 / 4.37.

| Query | Run 1 first | Run 1 warm | Run 2 first | Run 2 warm | Rows |
|---|---:|---:|---:|---:|---:|
| `made` (cold: classifies the board) | 17.25 | 3.84 | 18.63 | 2.37 | 11 |
| `draw` | 3.57 | 2.40 | 2.47 | 2.47 | 2 |
| `draw` within the largest made row | 2.44 | 1.10 | 1.06 | 1.04 | 2 |
| `pair` (cold: preflop facts) | 11.60 | 3.09 | 12.77 | 2.48 | 5 |
| `top2` within pair / double-suited | 1.52 | 1.21 | 0.95 | 0.92 | 55 |
| `iso`, top 200 by reach | 4.71 | 4.02 | 3.65 | 2.86 | 16,420 |
| `hand`, top 200 by EV | 7.17 | 5.14 | 2.97 | 2.28 | 190,668 |
| `hand` by EV, page at offset 10,000 | 6.64 | 4.90 | 3.71 | 3.60 | 190,668 |
| `iso_board` (cold: board classes) | 28.98 | 12.76 | 23.44 | 5.35 | 190,668 |
| `made`, heavy PL2 filter (cold: evaluates it) | 20.87 | 0.40 | 19.36 | 0.30 | 11 |
| `made`, category + PL2 filter | 6.72 | 0.28 | 6.26 | 0.29 | 0 / 1 |
| `made`, equity + PL2 filter (re-evaluated) | 7.82 | 2.11 | 6.95 | 1.92 | 5 |
| tiles: 24 hands within made / draw | 1.12 | 0.63 | 0.77 | 0.61 | 13,754 |

Times in ms. Cache after each run: 8 entries, 5.0 MB (bound 128 MiB). The gate covers warm queries; first
queries on a new board cost 12-24 ms (`made`, `pair`, `iso_board`, a heavy PL2 filter). The "category + PL2"
row of run 1 was `made:top_pair && (flush_draw || wrap) && {$ds}`, which selects nothing on a rainbow flop; run 2
uses `made:top_pair && (backdoor_flush_draw || gutshot) && {$ds}` (one made row). The first version (one
heap-allocated accumulator per row, a full sort, `iso_board` grouped by sorting) failed G5 (`hand` by EV
26.8 ms, offset 10,000 55.1 ms, `iso_board` 58.9 ms, load 3.4-3.9); §3.2 describes the columnar rows and
`nth_element` selection that replaced it. `iso_board` is the slowest warm query and the most load-sensitive
(5-18 ms across runs at load 4-17).

**Review fixes** (2026-12-11, after an independent review; each finding checked against the code first, all
confirmed):

1. HandTableModel applied a page asked before a values stamp change and never asked for it again (and a frozen
   refresh could be overwritten by a late page). Requests now carry their stamp (§3.6 refresh details):
   `app_pl6_hand_table_stamp_in_flight` (a 30,000-hand node, pages 10-11 answered with old values after the
   stamp, frozen and not; a refresh answered after a newer one).
2. A non-frozen reload left out-of-view pages in the old order, so a key could show twice and an expanded key
   was walked twice. Rows of other pages with a reloaded page's keys become placeholders:
   `app_pl6_hand_table_reload_no_duplicates` (`{iso, hand}` by EV, pages 15-16 loaded, three expanded keys, a
   new EV order).
3. Expand-all probed only loaded rows and stopped short without a status. It now works breadth first over every
   row (§3.6): `app_pl6_hand_table_expand_all_large` (`{iso, hand}` with about 11,000 iso rows: 87 queries,
   exactly 20,000 rows; `{suits, iso, hand}`: 93 queries, 19,999 rows; both stop at the first row that does not
   fit).
4. `eq` / `ev` filter terms on a view without those values are `kUnsupported` (§3.4), not silently false.
5. Deep links carry `hand_expr` (`"hand"` in the `f=` JSON, only when set): `app_pl6_filter_deep_link_hand_expr`.
6. The pairwise oracle in `plo_query_omaha_river_invariant` evaluates each opponent hand once (11.7 s under
   ASan in the review).
7. This document: §3.1 (the first insert is kept), the G1 row (no PLO6 test), G4 (the pointer and first-insert
   checks are now in `plo_query_cache_bound`); the header's first-query cost (15-30 ms).
8. The bench's "category + PL2" filter now selects hands (G5 above).

## 8. Decisions taken by default (for the user)

1. `Solution::query_hands` is not added by PL6; it is wired after PL4b merges (§9).
2. `HandTablePage` gains `totals`, `available`, and `HandTableRow` gains `order` (additive to plo.md §6.3).
3. `within` keys are self-describing chains (`pair:one_pair/suits:double_suited`).
4. `sort_key = "label"` sorts by the natural order (category strength, rank, class id), not alphabetically.
5. Present hands need reach > 0 (nodeview.md §3), so zero-reach hands never form rows.
6. `FilterSet::hand_expr` also works for hold'em (range text), rather than being PLO-only.
7. PLO ignores the hold'em per-card suit rows; PLO suit chips wait for PL7c.
8. The per-board cache bound defaults to 128 MiB per worker.

## 9. Remainder (after PL4b merges; not in PL6)

1. `Solution::query_hands(const HandTableQuery&)` in engine.hpp, a `SolveBackend::query_hands` virtual
   returning `kUnsupported` by default, and `OmahaBackend::query_hands`: resolve the path and seat
   (`seat = -1` = the actor), fill `HandQueryView` from its `PathState` (or `omaha_query_data`), call
   `query_hands` with a worker-owned `HandQueryCache`; C7 fixtures `query_hands_plo4_{flop,turn,river}.json`.
2. Node values below the root (EV, turn / flop equity) for the view, from PL4b's value pass.
3. PL6x additions (plo_ui.md §7.2) and the `hu_postflop_omaha_stub` engine, when scheduled.

## 10. PL6w: the wiring slice (`Solution::query_hands`, node values below the root)

Package pl6w (plo_scope.md row PL6, remainder items 1 and 2 of §9). Branch `pl/pl6w` from main 7853eb31,
2026-12-11, after PL4b, PL5 and PL8b merged. PL6x and every GUI view (PL7) stay out of scope.

### 10.1 Scope

| Item | This slice | Where |
|---|---|---|
| `Solution::query_hands(const HandTableQuery&) const noexcept` (plo.md §6.3) | **yes**, a query like `node()`: cancellation by epoch, served by the worker at a batch boundary on a live job, inline on an opened file | `include/gpusolver/api/engine.hpp`, `src/api/facade.cpp` |
| `SolveBackend::query_hands` virtual | **yes**, default `kUnsupported` ("this solution has no hand tables"): every hold'em engine, the stubs and PL8b's `VariantBackend` | `src/session/solve_backend.hpp` |
| `OmahaBackend::query_hands` | **yes**: path and seat resolution, the node's per-seat data from its `PathState` (re-solved rivers of a No rivers file included), a per-backend `HandQueryCache` (128 MiB) and a small per-node data cache | `src/session/omaha_backend.*` |
| Node values below the root (§9 item 2) | **yes, live solvers**: per-hand EV and action EV at every decision, chance and terminal node (one average-profile traversal of the node's subtree per seat, `OmahaSolver::node_values`); equity at river and turn nodes (`OmahaSolver::node_equity`, the solver's rank tables). **Opened files**: EV, action EV and equity at river nodes (a transient river solver); none at turn and flop nodes. **Flop-node equity**: not served (§10.6) | `include/gpusolver/solver_omaha.hpp`, `src/core/solver_omaha.cpp`, `src/session/omaha_resolve.*` |
| C7 fixtures `query_hands_plo4_{flop,turn,river}.json` | **yes**, plus a drill-down page; written by `dump_fixtures --plo`, checked by a test within a tolerance (real-engine floats are not byte-stable across compilers) | `tests/fixtures/plo/api/`, `tools/dump_fixtures/plo_fixtures.*` |
| PLO preflop rows (PL8b `variant_class_rows` through the `iso` key) | **no**, follow-up (§10.6): `query_hands` needs a 3-5 card board today, and a preflop view needs a 270,725-hand (PLO4) to 20,358,520-hand (PLO6) list spread from 16,432-962,988 class rows | |
| NodeView range-level values below the root (`seat_ev` / `seat_equity` of PLO inner nodes) | **no**: NodeView output stays as on main; the same `node_values` can fill it later | |

Hold'em paths, saves and goldens are untouched: the new virtual has a default, `HuBackend` and the other
backends do not override it, the C7 dumper's existing files are unchanged (the new `Capabilities` field is not
printed, §10.2), and no hold'em source file changes behaviour.

### 10.2 Contracts (C1 additive)

```cpp
// engine.hpp (includes api/hand_query.hpp)
HandTablePage Solution::query_hands(const HandTableQuery& q) const noexcept;
// api/hand_query.hpp
struct HandTableQuery { ...; uint64_t epoch = 0; };        // (+) cancellation, as NodeQuery::epoch
struct HandTablePage  { ...; uint32_t values_iteration = 0; };  // (+) the iteration of ev / action_ev (0: none, else >= 1)
// types.hpp
struct Capabilities { ...; bool hand_tables = false; };   // (+) query_hands is served (OmahaBackend: true)
// session/solve_backend.hpp
virtual api::HandTablePage query_hands(const api::HandTableQuery& q);   // default kUnsupported at ""
```

Statuses: an unknown path is the navigator's (`kNotFound` / `kInvalidArgument`, location the token); `seat`
outside -1..1 is `kInvalidArgument` at `seat`; `seat = -1` at a chance or terminal node (no actor) is
`kInvalidArgument` at `seat` ("name a seat"); a stale or closed live job `kStale`; a cancelled query
`kCancelled`; every other status comes from `gs::query_hands` (pl6.md §2). `available` (PL6) says which value
columns carry data at the node, so a column without data is greyed, never shown as zeros; an `eq` / `ev` filter
term on such a node is `kUnsupported` at `filter` (PL6's rule).

**Nodes.** Decision nodes (the actor's strategy, `actions`), chance nodes (the board before the deal, no
actions; a seat must be named) and terminal nodes (a seat must be named). The board of the view is the node's
board instance: under a No rivers file a river node is the re-solved subgame's, exactly as `node()` shows it.

**Values** (nodeview.md §5's units: engine chips, the pot share at the node, after rake):

| Source | Reach, strategy, freq | Matchups | EV, action EV | Equity |
|---|---|---|---|---|
| live job, any node | current iteration | yes | current iteration, on demand | river and turn nodes |
| opened Standard file | stored strategies | yes | river nodes | river nodes |
| opened No rivers file | stored + re-solved rivers | yes | river nodes (re-solved strategies) | river nodes |

"River nodes" includes the showdowns of an all-in before the river (no river decision on the line).

`values_iteration` is the live job's iteration when EVs were computed (the page's values are always current:
there is no stale read, since they are computed for the node on demand), the file's iteration for an opened
file, 0 when the page carries no EV. It is at least 1 when the page carries EVs: a job built but not yet run
serves the uniform starting profile's EVs stamped 1, NodeView's convention (navigator.hpp; the preflop and MCCFR
backends do the same), so "0 = no EV" holds for every page.

### 10.3 Algorithms

**Routing.** `Solution::query_hands` runs `backend.query_hands(q)` through `Impl::run(q.epoch, ...)`, as
`node()`; exceptions become `kInternal` / `kOutOfMemory` with the path as location.

**Node data.** `OmahaBackend::query_hands` walks `q.path` (the navigator), builds the `PathState` with
re-solves (a No rivers file re-solves the river the path reaches, as `node(kStrategy)` does), and keeps one
`NodeData` per node instance: both seats' reach, the actor's strategy and action tokens, the board and the pot.
Matchups, equity and EVs are filled lazily, only when the query asks for them (fields, sort key, or an
`eq` / `ev` filter term). The last 4 `NodeData` are kept (LRU, keyed by the walk's node ids and board
instances, plus the iteration on a live job), so paging and drilling down at one node computes its values once.
`HandQueryCache` (PL6's per-board facts, 128 MiB) lives with the backend (one per worker or opened solution).

**Matchups.** `k_fold` with payoff 1 over the solver's own `SubsetIndex` (now exposed read-only:
`OmahaSolver::subsets()`; a browse-only solver has one too): m_s[i] = Σ_j compatible r_{1-s}[j].

**EV (live): `OmahaSolver::node_values(NodeRef at, reach)`.** For each seat t, one average-profile walk from
`at` (the walk the value pass runs from the root; `Mode::kAverage` on worker 0 as the top-level walk, so the
first chance node below `at` fans its boards out over the pool into `slots_` and sums them in board order, the
value pass's thread-independent scheme; the workspace rows are indexed by tree depth, so a walk can start at any
node) with the opponent's reach at the node gives cfv_t (chips / N per unit of opponent reach). Then

  ev_t[i] = cfv_t[i] · N / m_t[i] + starting_pot / 2 + commit_t(at)        (0 where m_t[i] = 0)

(nodeview.md §5's formula; payoffs are net of the hand's start, so the node's own commitment converts them to
the pot share at the node; with rake the payoffs are the raked ones). At the actor's node each child is walked
separately for the actor: action_ev_a[i] = cfv_a[i] · N / m[i] + starting_pot / 2 + commit_actor(at), so
Σ_a σ_a · action_ev_a = ev per hand (the walk combines the children the same way) and a fold is 0. At the root
this is `root_values()` (same walk, same reach). The walk runs on the worker thread between batches (queries
are served there), so it never races an iteration. Cost: at most one average-profile iteration of the node's
subtree per seat; a river node's subtree is small.

**EV (opened files): a transient river solver.** A browse-only solver cannot traverse. For a river node X
below river root R (the first river decision of the line, or node 0 of a river-root spot), `river_eval`
(omaha_resolve) builds R's subtree (`river_subtree`; the whole tree for a river root), a training-capable
`OmahaSolver` over the hands with reach > 0 at R (weights = that reach), sets every decision's average strategy
from the file (Standard) or the re-solved subgame (No rivers), and runs `node_values` at X with the reach at X.
The shifted tree keeps the pot, the commitments relative to the river root and the rake, so the EVs are in the
same units (`starting_pot' / 2 + commit'` = `starting_pot / 2 + commit`). Cached through `NodeData`. A river
showdown with no river decision on its line (both seats all-in before the river: the runout deals lead straight
to it) has no river subtree to root a solver at; `showdown_values` (omaha_resolve) evaluates it directly with the
board's rank table and `k_showdown`, paying the solver's (raked) showdown payoffs in chips:
ev_t[i] = (pay · (win − lose)[i] + tie · m_t[i]) / m_t[i] + starting_pot / 2 + commit_t, which equals
`node_values` there within 1.0e-7 of the pot.

**Equity: `std::vector<float> OmahaSolver::node_equity(NodeRef at, trav, opp_reach)`.** Every distinct river board below
`at` (1 at a river node, 48 at a turn node), all equally likely: per board b, `k_fold` (payoff 1) gives the
compatible opponent reach a_b[i] and `k_showdown` (payoff 1) the win − lose w_b[i]; then
equity[i] = Σ_b (w_b[i] + a_b[i]) / (2 Σ_b a_b[i]) in f64 (0 where the sum is 0). Each hand pair (i, j) without a
common card meets on the same number of rivers (52 − 4 − 2K at a turn), so this is nodeview.md §5's "all runouts
equally likely". Boards run in batches of 16 on the solver's pool, each into its own slot, and the slots are
summed in board order: the same bits for any thread count. Needs the solver's rank tables, so live solvers
only. At a river node it equals PL6's `omaha_query_data` equity. Opened files compute river equity the
`omaha_query_data` way, with no solver: one rank table of the node's board over the full hand lists
(`river_ranks`; the backend keeps the last board's) and `k_fold` / `k_showdown`
(`river_equity`), the same bits as the live job's `node_equity`. An equity-only query (an `eq` filter, an equity
sort) therefore never builds the transient river solver.

### 10.4 Gates

| Gate | Threshold | How |
|---|---|---|
| W1 routing | `Solution::query_hands` on a live PLO job equals `gs::query_hands(omaha_query_data(...))` on the same solver state at the river root and a river node (rows bit for bit for keys, reach, freq and equity; EVs within 1e-3 chips per row, which differ only in the summation of node_values against root_values; totals EV within 1e-5 relative); hold'em and PLO preflop solutions answer `kUnsupported`; bad seat / path / chance without seat give the §10.2 statuses; a cancelled epoch `kCancelled` | `api_pl6w_*` |
| W2 node EVs | `node_values` equals an independent brute-force evaluation of the average profile (pairwise, naive ranks) per hand within 1e-5 relative at river, turn and flop-root nodes (decision, chance, terminal), raked and unraked; Σ_a σ_a action_ev_a = ev; Σ_s seat EV = pot at the node (unraked) within 1e-5 relative; at the root equal to `root_values()` | `plo_node_values_*` |
| W3 equity | `node_equity` equals a brute-force pairwise equity over every river at a turn node and the river node equity of `omaha_query_data`, within 1e-6; the same bits at 1 and 4 threads | `plo_node_values_river`, `plo_node_values_turn` (the equity checks), `api_pl6w_river_kernels` |
| W4 opened files | on an opened Standard and an opened No rivers file: reach / strategy rows equal the live solver's (Standard: within the file's u16 quantization); river-node EVs of the transient solver equal the live solver's `node_values` within the quantization (Standard) and are present; turn / flop EV and equity absent (`available`), `ev` filters `kUnsupported`; river showdowns after an all-in before the river carry EV and equity as on the live job (raked and unraked; seat EVs sum to the pot less the rake); an equity-only query builds no transient solver | `api_pl6w_opened`, `api_pl6w_allin_showdown_on_open`, `api_pl6w_equity_without_river_solver` |
| W5 fixtures | `query_hands_plo4_{river,turn,flop}.json` and the drill-down page regenerate within 1e-5 relative (strings and integers exact) | `api_pl6w_fixtures` |
| W6 latency | PL6's G5 bench rerun once under the measure lock (load recorded): every warm query ≤ 16 ms; `Solution::query_hands` end to end on a full-range PLO4 river solution (178,365 hands per seat): first query (node data, matchups, equity, EVs) reported, warm query ≤ 16 ms | `bench/plo_query_bench`, `bench/plo_query_e2e` (box) |
| W7 unchanged | full ctest on the box (linux-clang); C7 and MC0 fixtures reproduce byte for byte | ctest |

### 10.5 Test plan

- `tests/test_plo_node_values.cpp` (`plo_node_values_*`): W2 and W3 on small spots (narrow random PLO4 lists),
  a raked river, a turn root with a random profile, a flop root; the threads check.
- `tests/api/test_api_pl6w.cpp` (`api_pl6w_*`): W1 and W4 through `gs::api` (live jobs, saves, opened files,
  routing refusals) and W5; after review, `api_pl6w_river_kernels` (`showdown_values` and `river_equity` against
  the solver's `node_values` / `node_equity`, raked and unraked), `api_pl6w_allin_showdown_on_open` (opened
  files at an all-in showdown; `values_iteration` of a job not yet run) and `api_pl6w_equity_without_river_solver`.
- Bench: `plo_query_bench` (unchanged, G5) and a new end-to-end mode on a solved full-range river.

### 10.6 Risks and follow-ups

- **Values cost on a running job.** EVs are computed at the current iteration whenever a query asks for them, so
  an EV-sorted table refreshed every batch costs one subtree traversal per seat per refresh; the node data
  cache makes paging free within one iteration. A flop node of a full-range flop root costs about one iteration.
- **Flop-node equity** is not served: 1,176 distinct rivers per flop at about 20 ms each (fold + showdown, full
  range, both seats) is ≈ 45 s on one thread. A sampled or per-turn cached evaluator is a follow-up.
- **Opened files below the river**: turn / flop EVs need the whole subtree in a training-capable solver (the
  full arena); turn equity needs 48 rank tables (≈ 2-9 s at full range). Both are follow-ups; `available`
  says so.
- **PLO preflop rows** (PL8b): needs a board-free `query_hands` (preflop keys only; category keys and terms
  `kUnsupported`) and a per-hand view spread from `variant_class_rows` (reach = hand weight × class strategy
  product; EVs from the sampled root values only). Small in code, but the per-hand list is 270,725 (PLO4) to
  20.4 M (PLO6) hands; a class-level path (`iso` rows straight from class rows) is the better design. Follow-up.

### 10.7 Results

2026-12-11, branch pl/pl6w. Box (Zen 5, linux-clang, Release), one run per configuration.

| Gate | Result |
|---|---|
| W1 routing | pass: `api_pl6w_live_river` (a live river job's root page equals PL6's `query_hands` over `omaha_query_data` of the same solve: keys, hands, combos, reach, frequencies and equity bit for bit, EVs within 1e-3 chips, totals EV within 1e-5 relative; `totals` equal NodeView's `seat_combos`, `action_freq` and root `seat_ev`; at a deeper node rows bit for bit; the seats' EVs sum to the pot at the root, a deeper node and a showdown terminal within 1e-5), `api_pl6w_refusals` (seat 2, unknown path, unknown group key, cancellation by epoch, hold'em stub and PL8b variant backend `kUnsupported`, `hand_tables` in the capabilities and `engines()`) |
| W2 node EVs | pass: `plo_node_values_{river,river_raked,turn,flop}`: every present hand's EV and action EV against the brute force, worst 3.3e-7 of the pot (gate 1e-5) at river, turn and flop-root decisions, chance nodes and fold / showdown terminals, raked and unraked; Σ_a σ_a action_ev = ev; seat EVs sum to the pot; the root equals `root_values()` |
| W3 equity | pass: river equity bit for bit `omaha_query_data`'s; turn equity over 48 rivers against the pairwise oracle, worst 3.0e-8 (gate 1e-6); `node_values` and `node_equity` bit for bit at 1 and 4 threads |
| W4 opened files | pass: `api_pl6w_opened`: an opened Standard river file's root rows equal the live job's within the u16 quantization (EV within 0.05 chips, totals within 0.05), values at `X` from the transient solver, seat EVs summing to the pot; Standard and No rivers turn files: no EV or equity on the turn (`available` = freq, `eq` filter `kUnsupported` at `filter`), river node `X/X/D2c` with every column (totals EV live 84.520145, Standard 84.520172, No rivers re-solved 84.512785) |
| W5 fixtures | pass: `api_pl6w_fixtures` (4 files, 10.4 KB) |
| W6 latency | pass, below |
| W7 unchanged | pass: full ctest on the box (linux-clang, -j4), 141 tests, 0 failed (121 passed, 20 skipped by their own guards as on main); `dump_fixtures` writes `tests/fixtures/api` byte for byte as committed, `gpusolver_mccfr_fixtures_reproduce` passes; after the formatting commit the `api_pl6w_`, `plo_node_values_`, `plo_query`, `api_pl5` suites and the header / noexcept / fixture CTests pass again |

**W6** (under `~/gpusolver/.measure.lock`, one run each, load average 4.8 / 5.1 / 4.1 before and 4.6 / 5.0 / 4.1
after). PL6's G5 rerun (`plo_query_bench --reps 7`, synthetic PLO4 flop node, 211,876 hands): every warm query ≤
5.85 ms (`iso_board`; gate 16 ms), the others 0.3-3.7 ms, first queries on a new board 10-24 ms, as in §7.
End to end (`plo_query_e2e --iterations 50 --threads 8`: the full-range PLO4 river Th8h4s3c2h, 178,365 hands per
seat, solved in 1.6 s; times in ms, first call then the median of 5 warm calls):

| Query (all fields) | Live first | Live warm | Opened first | Opened warm | Rows |
|---|---:|---:|---:|---:|---:|
| root, `made` (cold: node data, matchups, equity, EVs, board facts) | 145.8 | 1.50 | 198.5 | 1.48 | 15 |
| root, `iso` top 200 by reach | 8.8 | 2.11 | 8.7 | 2.10 | 16,415 |
| root, `hand` top 200 by EV | 2.2 | 2.06 | 2.1 | 2.07 | 178,365 |
| root, `draw` within the largest made row | 0.5 | 0.52 | 0.5 | 0.52 | 1 |
| root, `iso_board` by EV | 18.9 | 3.53 | 18.9 | 3.50 | 178,365 |
| child `X`, `made` (cold node) | 83.4 | 1.55 | 81.9 | 1.54 | 15 |

Every warm query through `Solution::query_hands` is ≤ 3.6 ms (gate 16 ms). A node's first query pays its values:
146 ms at the full-range root of the live job (two average-profile traversals, the 1-board equity, the board
classification), 83 ms at a child; on the opened file the first river query also builds the transient river
solver (199 ms). The opened solution then holds 267 MB (the browse-only solver, the transient solver of the full
river with its rank tables, PL6's caches); the transient solver stays cached for the next node of the same river.

**Load dependence.** The pass above was measured at load about 5. The review's single run at load 11-12 (other
packages on the box) measured opened-file warm queries up to 20.8 ms (`iso_board` by EV; `hand` top 200 9.6 ms)
and first queries 2-3x slower (opened root 668 ms). The live and opened warm paths run the same code, so this is
contention, not the opened path: the ≤ 3.6 ms figure holds on an otherwise idle 16-thread machine, and a heavily
loaded one can miss the 16 ms gate.

**Review fixes** (2026-12-11, same branch). (1) Opened files now give EV and equity at a river showdown with no
river decision on its line (an all-in before the river), which had no river subtree for the transient solver:
`showdown_values` (§10.3). (2) River equity on opened files comes from one rank table of the board (`river_ranks`,
`river_equity`), so an equity-only query (an `eq` filter, an equity sort) no longer builds and caches the
transient training solver; the arena grew by 0.2 MB for an equity query on the test spot against 16.7 MB for
the EV query that then builds the solver. (3) `values_iteration` is at least 1 on a page with EVs (a job built
but not run had 0 with EVs present; §10.8 item 8). (4) `plo_query_e2e` saves to a per-run temp name. (5) The
slow PL6w cases are in the ASan fast-subset skip list (tools/sanitizers/fast_skip.txt). (6) §10.3 / §10.4 text
corrected (node_values fans out over the pool below the first chance node; `node_equity` returns its vector; the
gate table names the real tests and the thresholds they apply).

| Check | Result |
|---|---|
| `api_pl6w_river_kernels` | `showdown_values` against the solver's `node_values` at an all-in river showdown, 3 river boards, a non-uniform reach: worst 1.0e-7 of the pot, unraked and raked; matchups identical; `river_equity` against `node_equity`: identical bits (worst 0) |
| `api_pl6w_allin_showdown_on_open` | opened Standard and No rivers turn files at `A100/C/D2c`: available = EV, equity, EQR as on the live job; totals EV live 134.336855 / 165.663146 vs opened 134.336894 / 165.663106 (unraked), 135.433272 / 161.566728 vs 135.433292 / 161.566708 (raked, 5 % capped at 3); seat EVs sum to 300 less the rake; an `eq` filter is served; a Ready job's page has EVs stamped `values_iteration` 1 |
| `api_pl6w_equity_without_river_solver` | opened river file, equity-only query at `X`: equity as live's within 1e-3, `values_iteration` 0, arena +0.2 MB vs +16.7 MB for the following EV query |
| suites | `api_pl6w_` (7), `plo_node_values_`, `plo_query`, `api_pl5`: 35 / 35 pass (box, linux-clang Release) |
| W7 | full ctest on the box (linux-clang, -j4): 141 tests, 0 failed (121 passed, 20 skipped by their own guards, as on main) |
| W6 rerun | `plo_query_e2e --iterations 50 --threads 8` once under the measure lock, load 2.4 before / 2.3 after: live warm 0.56-3.52 ms, opened warm 0.54-3.55 ms (gate 16 ms), opened first root query 202 ms, child 76 ms, opened memory 267.3 MB: as in the table above |
| Mac | changed sources compile (`-fsyntax-only`, Apple clang, the macOS flags); no Metal or GUI source changed |

**Tests added**: `plo_node_values_*` 5, `api_pl6w_*` 7 (3 after review), CTest `plo_query_e2e_smoke`. New files pass
`clang-format`; the added lines in existing files were formatted with `--lines` (those files were not clean on
main). Mac: no Metal or GUI source changed; the changed and new sources compile (`-fsyntax-only`) with Apple clang.

### 10.8 Decisions taken by default (for the user)

1. `Solution::query_hands` is `const noexcept` as plo.md §6.3 wrote it; `HandTableQuery` gains `epoch` (cancellation
   like NodeQuery), `HandTablePage` `values_iteration`, `Capabilities` `hand_tables` (the GUI enables hand tables by
   capability; not printed in the existing C7 `engines.json`, so that file is unchanged).
2. `seat = -1` at a chance or terminal node is `kInvalidArgument` at `seat` (no actor to default to) rather than
   seat 0.
3. Values are computed for the node on demand at the current iteration (no stale reads and no `allow_stale_values`
   for hand tables); a running job's EV columns cost one subtree traversal per seat per refresh.
4. Flop-node equity is not served (≈ 45 s per flop node at full range); opened files get values at river nodes
   only (turn / flop EVs would need the full training arena). `available` says so; `eq` / `ev` filters there are
   `kUnsupported`.
5. The opened file's transient river solver is cached (one river at a time) to make the next node of that river
   fast; it costs the river subtree's training arena (123 MB for a full-range river root). It is built for EVs
   only: river equity on opened files comes from one rank table of the board (review fix).
6. `gs::query_hands` moved from `gpusolver_api` to `gpusolver_hu` (same source file) because `OmahaBackend` now calls
   it; `gpusolver_api` links `gpusolver_hu`, so every user still links it.
7. PLO preflop rows (PL8b's `variant_class_rows` through the `iso` key) and NodeView values below the root for PLO
   are follow-ups (§10.6).
8. `values_iteration` is at least 1 on a page with EVs (a job built but not run: 1, its EVs being the uniform
   starting profile's), NodeView's convention, rather than widening the field's "0 = no EV" contract (review fix).

### 10.9 Remainder (follow-ups)

1. PLO preflop hand tables: a board-free `query_hands` with class-level `iso` rows from `variant_class_rows`
   (§10.6).
2. Flop-node equity (sampled or cached per turn), turn equity and turn / flop EVs on opened files.
3. NodeView `seat_ev` / `seat_equity` / `action_ev_avg` below the root for PLO, from `node_values` / `node_equity`.
4. PL6x and the GUI (PL7), when scheduled.
