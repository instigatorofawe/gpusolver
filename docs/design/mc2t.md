# MC2t: exact equity tables (results, 2026-12-07)

Spec: docs/design/preflop_scope.md §4.2 (equity tables), §6 V0 (the table parts), §8 row MC2t, §9.1 #2 (true
card removal is the reference; these class tables serve the `independent_classes` validation mode and the
exact references of MC5). Branch `mc/mc2t-equity-tables`, on `main` at 4450fc5 (MC0-MC4 merged).

## 1. What was done

| Scope item | Result | Where |
|---|---|---|
| ColexIndex addressing (port) | `colex_index` / `colex_tuple` for class multisets of any size k (k = 3: the portfolio's 818,805 slots, same order), `num_orderings`, the heads-up triangles (`pair_index`, `pair_index_strict`) and the combo triangle | `include/gpusolver/equity/colex.hpp`, `tables.hpp` |
| Deal counts | exact, combinatorial: heads-up 169 x 169 (sum 1,624,350), three-way per seating over every ordered triple (sum over seatings 1,832,266,800) | `src/equity/tables.cpp` |
| HU class equity + deal counts, f64 | exact integers (seat-i half-points = 2 x wins + ties over every deal and board) from the board-major sweep; f64 = one correctly rounded division; 14,365 class pairs, **committed** (115 KB) | `tests/data/equity/hu_class.gseq` |
| HU combo equity | the same sweep: all 812,175 disjoint combo pairs over the 134,459 canonical river boards, then a symmetrization over the 24 suit permutations (§3.1); 3.5 MB, generated on demand | cache (§5) |
| 3-way class shares + counts | new board-major generator (§3.2): per board and per live combo, class counts below / at its rank with an inclusion-exclusion over shared cards; exact integer sums; shares in colex order, 818,805 slots | cache (§5) |
| E2[i,j\|k] | the same pass (heads-up points of i against j with a third hand of class k dead); 14,196 x 169 f64 | cache (§5) |
| Law of total expectation | exact in integers (sum_k 2 n(i,j,k) C(46,5) E2 = C(43,2) x HU half-points(i,j)) and in f64: max deviation 1.1e-15 (§4) | `check_threeway_tables` |
| Cross-check vs portfolio | heads-up: all 14,196 pairs within 7.647e-6 of the u16 table, deal counts identical; three-way: stored shares within 7.658e-6, remainder within 1.528e-5, all 818,805 deal counts identical (§4) | `gs_equity_tables portfolio` |
| Generator vs OMPEval brute force | exact integer win / tie counts equal on **all** 14,365 heads-up class pairs, 20,308 three-way slots, 2,104 E2 entries (§4) | `gs_equity_tables ompeval` |
| Tool, tests | `gs_equity_tables` (generate / check / portfolio / ompeval / golden subset); CTest `gs_equity_tests`, `gs_equity_hu_regenerate`, `gs_core_header_check_gs_equity` | `tools/equity_tables/`, `tests/equity/` |

Library `gs_equity` (cmake/GsEquity.cmake) links `gs_poker` (BoardEval, the Waugh board indexer) and
`gs_platform` (threads) only: no OMPEval, no heads-up engine (guarded by `gs_core_header_check_gs_equity`).
OMPEval's EquityCalculator is used only by the tool and the tests, as the brute-force reference.

## 2. Tables and conventions

| Table | Entries | Stored | Bytes | Access |
|---|---:|---|---:|---|
| `HuClassTable` | 14,365 (i <= j) | u32 deals, u32 seat-i half-points | 114,952 | `equity(i, j)` any order, exact quotient |
| `HuComboTable` | 878,475 (x < y, combo order of combos.hpp) | u32 half-points; the 66,300 overlapping pairs are 0 | 3,513,932 | `equity(x, y)` any order |
| `ThreewayTable` | 818,805 (colex) | u16 deals per seating, f64 shares x 3 in colex_triple order | 21,288,962 | `share(a, b, c)`: seat a against b, c |
| `DeadClassTable` | 14,196 x 169 | f64 E2[i,j\|k] for i < j | 19,193,024 | `equity(i, j, k)` any i, j |

* **Classes:** gpusolver's 13 x 13 grid (`hand_class_of`), which is the portfolio's infoset grid: AA = 0,
  AKs = 1, AKo = 13, 32o = 167, 22 = 168. Only class-level data was compared with the portfolio.
* **Deals are uniform:** every disjoint assignment of combos to the seats, then every board of the remaining
  cards (C(48,5) heads-up, C(46,5) three-way). That is OMPEval's enumeration and the portfolio's convention.
* **Deal counts are per seating:** `deals(i, j)` = ordered deals with seat 0 in i and seat 1 in j; the full
  169 x 169 matrix sums to 1,624,350 (the stored triangle, diagonal once, sums to 815,958, as the
  portfolio's u8 table does); three-way `deals(a, b, c)` is the count of one seating, and the sum of
  deals x orderings over the 818,805 slots is 1,832,266,800.
* **Three-way shares** are shares of one pot with ties split (2-way 1/2, 3-way 1/3), summing to 1; no side pots,
  no two-player showdowns (the `independent_classes` convention, mccfr.md §2.3). Equal classes in a slot have
  bit-equal shares. The 325 impossible slots (two identical pairs and a third hand of that rank) hold 0, as in
  the portfolio; `class_triple_possible` says which.
* **E2[i,j|k]** is the heads-up equity of i against j when a third player holds class k (its cards are dead):
  uniform over the (i, j, k) deals and the boards of the other 46 cards. Impossible triples hold 0.
* **Exactness:** every stored f64 is one IEEE division of two integers below 2^53, so the files are
  bit-identical on every machine and thread count (the hashes in §5 were produced on both machines for the
  heads-up tables and are compiled into the library for all four). The integer numerators are recoverable
  from the f64 values (`check_threeway_tables` does that).
* **Files:** little-endian binary, a 32-byte header (magic `GSEQTBL\0`, version 1, kind, entry count, payload
  bytes) and the payload (tables.hpp). `sha256_file` hashes them (own FIPS 180-4 code; gs_equity must not
  depend on the spot library's).

## 3. Generators

Both enumerate the 134,459 canonical river boards (`river_unordered_indexer`, Waugh) with their orbit sizes
as weights (sum 2,598,960 = C(52,5), checked), and rank the 1,081 live combos of a board once with
`BoardEval`.

### 3.1 Heads-up sweep

Per canonical board B (orbit size w) and live combo x, every combo y at once:
U[x][y] += w (2 [r_x > r_y] + [r_x = r_y]) (dead combos get a sentinel rank and score 0; pairs that share a
card get junk that is never read). Then T(x, y) = (1/24) sum over the 24 suit permutations s of U(s x, s y)
is the sum over all 2,598,960 boards (exact division, checked). Class half-points are sums of T over the
classes' disjoint combo pairs. Integer arithmetic throughout (u32: at most 2 x C(52,5) per entry).

### 3.2 Three-way generator (board-major inclusion-exclusion)

For a board, sort the live combos by rank into levels; keep, per level, the count of each class below the
level and at the level. For a live combo i = {u, v} of class a at rank r, the class vectors over b

    L_b = #(class-b combos below r, disjoint from i),  Q_b = # at r (excluding i),  N_b = # all,

are the level's counts minus the combos holding u or v. With g'(beta) = 2 [r_beta < r] + [r_beta = r] and
e(beta) = [r_beta = r], twelve times seat i's pot share against (beta, gamma) is

    12 s = 3 g'(beta) g'(gamma) + e(beta) e(gamma)

(both below: 12; one tie: 6; both tie: 4), and the number of (beta in b, gamma in c) pairs disjoint from each
other is, for any weights f, h,

    P_fh(b, c) = F_b H_c - sum_x F_{b,x} H_{c,x} + [b = c] sum_{beta in b} f h,

where F_{b,x} sums f over the class-b combos holding card x (the plan's N_b N_c - sum_x N_{b,x} N_{c,x} +
[b = c] N_b, with tie-aware weights). Per (board, i) the kernel adds w (3 P_g'g' + P_ee) to
S12[a][b][c] (b <= c, symmetric) and w P_g'n to H2[a][b][c] (b >= a): a dense 169 x 169 outer product plus
the per-card correction. The 4 cards x of one rank map their partners to the same 26 class slots (partner
rank x suited), whatever the combo i, so the correction of every combo of a class is accumulated in 13 local
26 x 26 int16 matrices (one per rank of x; exact, entries at most 5,616) and scattered into the class slab once
per class and board.

Then share(a | b, c) = S12[a][b][c] / (12 n(a,b,c) C(46,5)), E2[i,j|k] = H2[i][j][k] / (2 n(i,j,k) C(46,5)).

### 3.3 Exact arithmetic

All counts are integers. Per-thread totals are f64 (below 2^53: at most 12 x 1,728 x C(46,5) = 2.8e10), and
the kernel's working sums are **f32 between flushes**: one unit of board weight adds at most 12 x (3 x 24^2 +
2 x 12^2) = 24,192 to an entry, so a pending weight of 384 (16 boards of orbit size 24) stays at most
9,289,728 < 2^24, where f32 holds every integer exactly. `add_board` flushes (adds the f32 slabs into f64 and
clears them) before the pending weight would pass 384, and refuses weights that are not integers in [1, 384]
(fix round, §11: the first version flushed every 16 calls, whatever their weights). The reduction over threads adds exact integers, so the
order does not matter: the tables are independent of thread count and scheduling (the same hashes from 4
threads on the Mac and 16 on the box). The first version used f64 throughout and produced the same hashes.

### 3.4 Self-checks built in

The generator checks, on the raw integers: board weights sum to C(52,5); for every slot the three share
numerators sum to 12 n C(46,5) exactly; E2[i,i|k] numerators are half the deals; impossible slots are 0.
`check_hu_tables` / `check_threeway_tables` run on finished or loaded tables: deal counts equal the
combinatorial ones; class half-points equal the sums of combo half-points; diagonal 1/2; the integer share
numerators (recovered from the f64 values) sum exactly; equal classes have bit-equal shares; the law of total
expectation for E2 exactly in integers and in f64 (§4).

## 4. Cross-checks

All on the box (Ryzen 7 9700X), the portfolio pinned at **e5e558b** (cloned into the scratchpad, copied to the
box as `git archive`; nothing built or modified in the user's checkout). The portfolio's tables compared are
its committed generator output at that commit (`pushfold/shared/src/generated/{headsup,threeway}/*.rs`), which
its solvers read; the portfolio generators were not re-run (the three-way one takes 40+ minutes, §7 question 4).

| Check | Tolerance (§6 V0) | Result |
|---|---|---|
| HU equity vs portfolio u16 (/ 65535), all 14,196 pairs i < j | 7.7e-6 | max 7.647e-6 (87o vs 62o); 0 above |
| HU deal counts vs portfolio u8, 14,365 | equal | 0 differ; full-matrix sum 1,624,350 |
| 3-way stored shares (first two) vs portfolio u16, 818,480 possible slots | 7.7e-6 | max 7.658e-6 (KK 64s 84o); 0 above |
| 3-way remainder (third share vs 1 - q0 - q1) | 1.6e-5 | max 1.528e-5 (J4s J4s 54s); 0 above |
| 3-way deal counts vs portfolio u16, 818,805 | equal | 0 differ; sum over seatings 1,832,266,800 |
| E2 law of total expectation, 14,196 pairs | 1e-12 | exact in integers; f64 max deviation 1.110e-15 |
| HU vs OMPEval brute force (exact integer counts) | equal | all 14,365 class pairs (diagonal included) equal |
| 3-way vs OMPEval brute force | equal | 20,308 slots (8 fixed edge cases + 300 + 20,000 random; 10 impossible) equal |
| E2 vs OMPEval brute force (third combo as dead cards, summed over the class) | equal | 2,104 entries equal |
| Kernel vs combo-triple brute force on single boards (CTest) | equal | 8 boards (royal flush, quads, full house, straight on board, four to a straight flush, dry, 2 random) x 400 class triples |

The E2 table reproduces the scout measurements of preflop_scope.md §4.1 to the digit: A5o vs KQo with K7o
dead +3.66 pp (0.6174 vs 0.5808 heads-up), 22 vs AKo with A9o dead +3.54 pp (0.5619 vs 0.5265). The largest
effect of a dead third class anywhere is AA vs KK with KK dead, +15.73 pp (the remaining kings are gone).

The OMPEval comparison is exact, not a tolerance: `winsByPlayerMask` gives integer counts per winner set, so
12 x share = sum over winner sets containing the seat of 12 / |set| x count, compared with the generator's
integer numerator; `hands` equals deals x boards in every case. This is what "check against OMPEval brute
force on a sample of triples before trusting it" became: the generator was trusted only after 20,000 random
triples matched to the last integer.

## 5. Where the tables live, hashes

| File | Size | sha256 | Location |
|---|---:|---|---|
| `hu_class.gseq` | 114,952 | `e3ed895af24f9d45882e090709ee27a160cb141dca177d40ab74b2c2e3cf4a50` | committed: `tests/data/equity/hu_class.gseq`; also in the cache |
| `hu_combo.gseq` | 3,513,932 | `4e699a4ea6040ea60cae5394065402f05adc7d053eb087cddc06d9fbed315446` | cache, generated on demand (seconds) |
| `threeway.gseq` | 21,288,962 | `524b6dd0cba6bb4432516699b5ba06886f287e31026c25db7cbb32c4cb94dfd8` | cache, generated on demand (minutes) |
| `dead_class.gseq` | 19,193,024 | `fe282eea843d2ce06444618899a79aa04ec004526ddce7c044888fde51c52e0f` | cache, generated with the three-way table |

* **Cache directory:** `$GPUSOLVER_EQUITY_DIR` if set, else `~/Library/Caches/gpusolver/equity` (macOS) or
  `${XDG_CACHE_HOME:-~/.cache}/gpusolver/equity` (Linux). `gs::equity::ensure_table(kind)` returns the path of
  a verified file, generating it (and its sibling: the heads-up sweep writes both heads-up tables, the
  three-way generator both large ones) when it is missing or its hash differs; `EnsureOptions::generate =
  false` makes it throw instead. `gs_equity_tables generate [--dir D]` does the same by hand.
* **Hashes** are compiled into the library (`src/equity/manifest.cpp`, `expected_sha256`). The tables are exact,
  so a hash changes only with the file format (bump the version in tables.cpp then).
* **Golden subset** (`tests/data/equity/golden.txt`, 138 KB): 1,000 random entries each of the three-way
  table (slot, deals, three shares at 17 digits), E2 and the combo table (seed 20261207, `golden-write`).
  CTest checks it against OMPEval on a few entries of each kind and, when the cache holds verified full tables,
  against them in full (and runs both table checks).
* The full tables of this run stay on the box, in the package's work directory there (`mc2t/tables/`, logs in
  `mc2t/logs/`). Nothing larger than 140 KB is committed.

## 6. Tests

| Test | Checks | Mac time |
|---|---|---:|
| `gs_equity_tests` `equity_colex_addressing` | the portfolio's first slots; dense, order-independent, inverse; generic k (k = 2, 4); orderings; triangles | < 0.1 s |
| `equity_deal_counts` | sums 1,624,350 and 1,832,266,800; known counts (AA/AA 6, AKo/AKo 84, AKs x 3 = 24 as in the portfolio's test, AA AA KQo 72); symmetry; possible iff deals > 0; 40 seatings by brute force | 0.5 s |
| `equity_threeway_kernel_vs_brute_force` | §4 last row | 0.3 s |
| `equity_threeway_reduction_and_flush` | `accumulate_threeway` on 256 boards and 2 threads (flushes and a merge) equals one serial accumulator bit for bit and a weighted brute force on 12 class triples; bad weights refused; weights 384 + 384 + 7 on one board exact (§11) | 5.2 s |
| `equity_hu_class_committed` | committed file's hash; deal counts; E(i,j) + E(j,i) = 1; AA vs KK 0.8195, AKo vs 22 0.4735; 4 pairs against OMPEval | 0.1 s |
| `equity_golden_subset` | golden entries consistent with deal counts and summing to 1; 4 three-way, 2 E2 and 20 combo entries against OMPEval; the full tables when cached | 0.5 s (subset only) |
| `equity_ensure_table_cache` | a verified file is used as is; a corrupted one is refused (`generate = false`) or regenerated with its sibling, by two threads at once that generate once (§11); readers refuse another kind; `GPUSOLVER_EQUITY_DIR` | 5.6 s (one heads-up sweep, 4 threads) |
| `gs_equity_hu_regenerate` | the heads-up sweep reproduces the committed class table and the combo table's hash bit for bit (4 threads) | about 6-8 s |
| `gs_equity_portfolio_crosscheck` (opt-in) | `gs_equity_tables portfolio` with `GPUSOLVER_PORTFOLIO_DIR` naming a clone at e5e558b (skipped otherwise; warns on another commit): the committed heads-up table, and the three-way table when the full-table tests generated it | < 0.1 s heads-up only, 0.4 s with three-way (Mac) |
| `gs_equity_full_generate`, `_check`, `_ompeval` (opt-in, label `equity_full`) | with `GPUSOLVER_EQUITY_FULL_TESTS=1` (skipped otherwise): all four tables generated into the build tree (self-checks, manifest hashes), `check` (deal counts, half-point sums, LoTE exact and in f64, ...), OMPEval brute force on 200 heads-up pairs, 208 three-way slots and 50 E2 entries | generation 320 s on the Mac (4 threads; about 3 min on the box at 16, §7), checks 0.5 s, OMPEval sample 3.3 s |
| `gs_core_header_check_gs_equity` | gs_equity headers and sources include only gs_platform / gs_poker headers and their own | – |

**Where the §6 V0 checks run** (fix round, §11): in every CI run, the golden subset against OMPEval (4
three-way, 2 E2, 20 combo entries), the kernel and flush tests, the committed heads-up table and its
regeneration. Opt-in CTest: the portfolio tolerances (`GPUSOLVER_PORTFOLIO_DIR`; heads-up from the committed
table) and, with `GPUSOLVER_EQUITY_FULL_TESTS=1`, the full tables (generation, LoTE and the other `check`
identities, an OMPEval sample, the three-way portfolio comparison). The large samples of §4 (all 14,365
heads-up pairs, 20,308 slots, 2,104 E2 entries against OMPEval) were runs of the tool by hand.

Full ctest (first round): Mac (build `macos` preset, load about 3) 54 of 54 passed or skipped as on main (the two schema
validations skip without the validator), 149 s, at commit 7475602 (the later commits add the cache test, which
passed alone, the private temporary file name and the per-class correction, with the equity tests rerun); box
(CUDA build, load about 16 from other packages' benchmarks) 55 of 55 including `gpusolver_cuda_tests` (35 s),
342 s, at the final source, with `GPUSOLVER_EQUITY_DIR` on the generated tables so `equity_golden_subset` also
checked the full tables.

## 7. Measurements

One run per configuration (measure-once rule). Mac: M4 Pro, macOS 26, shared with other packages. Box: Ryzen 7
9700X (8 cores / 16 threads), Linux, Clang 18.

| Table | Machine, threads | Load at start | Wall time | Notes |
|---|---|---|---:|---|
| HU class + combo (sweep) | Mac, 4 | 1.1-3.1 | 5.57 s | board loop 5.56 s; memory-bound (a 7 MB u32 matrix per thread, swept once per board) |
| HU class + combo (sweep) | box, 16 | 0.44 | 8.38 s | first version (serial symmetrization); the final version was not re-timed alone on the box (another package's benchmarks held it); under ctest at load about 16 its regeneration test took 8.7 s |
| 3-way + E2, first version (f64 working sums) | box, 16 | 1.43 | 371 s | 15.0 cores busy, 914 MB peak RSS; same hashes as the final |
| 3-way + E2, final (f32 working sums, E2 rows i < j, per-class correction) | box, 16 | 8.5 (falling from another package's run that had just ended) | 182.6 s | board loop 180.5 s, 14.7 cores busy, 1.37 GB peak RSS; same hashes. An upper bound: another package's 16-thread benchmark started about 65 s before the end |
| 3-way + E2, final (review's run) | Mac, 4 | 2-6 | 311.5 s | board loop 311.1 s, 393 MB peak RSS, 1,265 CPU-s; same hashes (the first round's single-thread extrapolation from a `--board-limit` sample, 1,711 s, was about 35% high) |

Other timings (indicative; the box had other packages' builds running, load about 14): OMPEval brute force of
all 14,365 heads-up class pairs 12.6 s on the Mac (4 threads) and 8.6 s on the box (16); 20,008 three-way
slots 107.5 s and 2,004 E2 entries 53.7 s on the box; `check` of all four tables 0.7 s. The portfolio's
README gives "40+ minutes" for its three-way generator (OMPEval per slot).

## 8. Deviations from the plan

* **Storage.** §6 put the three-way and E2 tables in a gitignored `bench/data` and committed "HU tables (about
  140 KB)". Here the large tables go to a per-user cache outside the checkout (several worktrees share it, a
  `git clean` cannot delete it, and no path inside the repository is needed at run time), with the sha256 in
  the library and a 1,000-entry golden subset per table committed. The committed heads-up class table stores
  exact integers (deals and half-points, 115 KB) instead of f64.
* **The combo table** uses the full 878,475-entry upper triangle of the combo matrix (overlapping pairs 0)
  instead of a compact 812,175-entry index: simpler addressing, 0.25 MB more, not committed.
* **HU class equity** comes from the board-major sweep (exact integers), not from OMPEval per pair; OMPEval
  became the brute-force check of all 14,365 pairs instead (exactly equal).
* **Generator speed.** The plan estimated "tens of seconds on 12 cores" for the three-way generator; the
  measured time is about 3 minutes on the box (§7), down from 6.2 minutes for the first version. The per-combo dense outer products (about 1,081 x 169^2 / 2 per board) and the
  shared-card correction are both of that order; a rank-level incremental form of the correction (§9) would
  cut the second. Generation runs once per machine into the cache, so it was left there.
* **E2 for impossible triples** is 0 (like the portfolio's impossible three-way slots); `equity()` returns 0
  for them in either order.

## 9. Open questions for the user

1. **Cache location.** Large tables in `~/Library/Caches/gpusolver/equity` / `~/.cache/gpusolver/equity`
   (override `GPUSOLVER_EQUITY_DIR`) rather than `bench/data` as §6 planned. Keep?
2. **Generation on first use.** `ensure_table` generates the three-way tables (minutes, all cores) when a
   consumer asks for them and the cache is empty (since the fix round once per cache: concurrent callers
   wait on a mutex and a lock file). Should MC5's reference tools do that silently, ask, or require an
   explicit `gs_equity_tables generate`? The review recommends `generate = false` by default for the
   three-way and E2 tables in library calls, with an explicit `gs_equity_tables generate`; the default was
   left as it is until the user decides (a one-line change in `EnsureOptions`).
   **Decided (user, 2026-12-07): explicit generation.** Library calls never generate the three-way and E2
   tables silently: `EnsureOptions::generate_threeway` (default false) must be set as well, otherwise
   `ensure_table` throws a message that names `gs_equity_tables generate --tables threeway` (done in MC6,
   test `equity_ensure_table_cache`). `gs_equity_tables generate` and `pushfold_ref --generate` opt in; the
   heads-up tables (seconds) may still be generated on first use.
3. **Commit the combo table?** It is 3.5 MB (under the 5 MB limit) and CI regenerates it in seconds
   (`gs_equity_hu_regenerate`), so it is not committed. Commit it if a consumer needs it without generating.
4. **Re-run the portfolio's generators?** The comparison used the portfolio's committed generator output at
   e5e558b. Rebuilding and re-running its generators in the scratch clone (heads-up: about a minute; three-way:
   40+ minutes on the box) would also show that its committed tables match its code; not done, since only the
   class data crosses and the tables agree within quantization everywhere.

## 10. Merge notes

* **Files:** new `cmake/GsEquity.cmake` (included from `CMakeLists.txt` after `GsMccfr`), `include/gpusolver/
  equity/`, `src/equity/`, `tools/equity_tables/`, `tests/equity/`, `tests/data/equity/`; `tests/CMakeLists.txt`
  appends `add_subdirectory(equity)` and the gs_equity header check at its end. No existing source changed,
  apart from one comment in `include/gpusolver/hand_classes.hpp` (class 168 is "22", not "32o"; fix round).
* **For MC5** (`pushfold_exact`, V1 / V5 compat): heads-up references read `tests/data/equity/hu_class.gseq`
  or `ensure_table(kHuClass)`; three-way terminals read `ensure_table(kThreeway)`, `ThreewayTable::share(a,
  b, c)` and the per-seating deals as weights (`deals(a, b, c)` = `deals[colex_index(a, b, c)]`); exact
  3-handed with the folder's cards uses `DeadClassTable::equity(i, j, k)` with weights deals(i, j, k).
  `.pfref` headers name the table by its sha256 (§5).
* **Seat counts.** `colex_index` / `colex_tuple` / `num_orderings` / `num_class_multisets` take any k; only the
  generators are fixed at 2 and 3 seats (4-way class tables are not planned, §4.2: about 1e15 evaluations).
* On merge, flip "on branch `mc/mc2t-equity-tables`, pending merge" to "done" in preflop_scope.md (status
  line, §4.2, the §8 MC2t row).

## 11. Fix round (adversarial review of 6c7cd0a)

The review found no blockers or majors, 3 minor findings and 4 nits; each was checked against the code first.

| Finding | Done |
|---|---|
| Minor 1: the f32 exactness bound depends on the caller (`add_board` flushed every 16 calls whatever the weights); no test crosses a flush or the reduction | `add_board` flushes on accumulated weight (at most 384 pending, `kMaxPendingWeight`, with a `static_assert` of the 2^24 bound) and throws on weights that are not integers in [1, 384]; the board loop is `accumulate_threeway` (generate_threeway divides its sums); new test `equity_threeway_reduction_and_flush` (§6). A mutation that drops the pending f32 sums in `merge` fails it. |
| Minor 2: §6 V0 table checks marked CI run only by hand | opt-in CTest `gs_equity_portfolio_crosscheck` (`GPUSOLVER_PORTFOLIO_DIR`, exits 77 = skipped otherwise; prints the clone's commit and warns if it is not e5e558b) and the box-oriented `gs_equity_full_*` tests (`GPUSOLVER_EQUITY_FULL_TESTS=1`, label `equity_full`); §6 says which check runs where |
| Minor 3: `ensure_table` concurrency and the temporary name | generation serialized per table pair by a process-wide mutex and an advisory `flock` on `<dir>/.lock.hu` / `.lock.threeway`, with the hash re-checked under the lock (a second caller, thread or process, waits and returns the verified file); temporary names carry the pid and a per-process counter; the heads-up branch refuses self-check failures. The cache test now asks for both heads-up tables from two threads at once and expects one generation and no temporary file left. Generate-by-default stays an open question (§9 #2). |
| Nit 1: "32o = 168" | 168 is 22, 32o is 167 (verified with `hand_class_name`, now a test): fixed in colex.hpp, tables.hpp, this doc and main's hand_classes.hpp |
| Nit 2: the single-thread extrapolation | replaced by the review's measured Mac run (§7) |
| Nit 3: colex "ported, not copied" | reworded: "the same algorithm as the portfolio lookups' Threeway ColexIndex / ColexTuple (the combinatorial number system)" |
| Nit 4: write on failed self-checks; clang-format broke the header table; all-core pools under `ctest -j` | `generate` writes no table when its self-checks fail; the header table is in `// clang-format off`; `gs_equity_hu_regenerate` passes `--threads 4` and the cache test uses a 4-thread pool; the full-table generation test is `RUN_SERIAL` |

Hashes: the flush schedule changed, the arithmetic did not (exact integers), so the tables must not change.
Re-verification at f01462c (one run per configuration):

* **Tables:** all four regenerated on the Mac (4 threads, load 3-6) with the new flush schedule: the same four
  sha256 as the manifest (§5). Heads-up sweep 5.56 s; three-way + E2 314.1 s (board loop 313.7 s; the review
  measured 311.1 s before the change, so no slowdown), 393 MB peak RSS, 1,274 CPU-s.
* **Reference checks on those tables (Mac):** `check` passes (LoTE f64 max 1.110e-15); portfolio at e5e558b:
  heads-up max 7.647e-6, three-way stored shares 7.658e-6 and remainder 1.528e-5, every deal count equal (as
  in §4); OMPEval sample 200 heads-up pairs, 208 slots, 54 E2 entries, all exactly equal;
  `equity_golden_subset` against the full tables passes. The three opt-in CTests (`gs_equity_full_check`,
  `_ompeval`, `gs_equity_portfolio_crosscheck`) pass through CTest with these tables in the build tree.
* **Full ctest, Mac** (`macos` preset, `ctest -j4`, load about 4, `GPUSOLVER_PORTFOLIO_DIR` set): 58 of 58
  passed or skipped (the two schema validations without the validator, the three `equity_full` tests without
  `GPUSOLVER_EQUITY_FULL_TESTS`), 86.5 s; `gs_equity_tests` 12.5 s.
* **Full ctest, box** (CUDA build, `nice -n 19 ctest -j4`, built at nice 19 with -j8: another package's
  16-thread benchmark series held the box, load 15-20): 59 of 59 passed or skipped as on the Mac (the
  portfolio test skipped too), including `gpusolver_cuda_tests` (35.7 s), 135 s. The full-table tests were
  not run on the box in this round: generating there would have taken the cores from that benchmark series,
  and the Mac run above covers the same commands.

