# MC9: postflop card abstraction and gs.abs/1 (results, 2026-12-07)

Spec: docs/design/preflop_scope.md §8 row MC9, §5 (5.1 indexer, 5.2 card buckets, 5.4 offline pipeline, 5.5
settings, 5.6 precondition), §2.4 (sizes), §6 (V0, the §5.6 precondition); mccfr.md §6 (`buckets`,
`abstraction`); gsol_format.md §8 (header `abstraction`). Branch `mc/mc9-abstraction`, on `main` at e51c74e
(MC0-MC5 merged). The format contract is docs/design/gsabs_format.md.

## 1. What was done

| Scope item | Result | Where |
|---|---|---|
| Features per street over canonical hands | river OCHS-8, turn and flop 48-bin hand-strength histograms (as CDFs), exactly the §5.2 table; integers only (§2) | `include/gpusolver/abs/features.hpp`, `src/abs/features.cpp` |
| Canonical hands and boards | the MC2 Waugh indexers: [2,3] / [2,4] / [2,5] for hands, {5} for the river board pass; every class reached exactly once per orbit (self-check) | same |
| Clustering into the plan's bucket counts | deterministic weighted k-means: k-means++ (seeded), Lloyd with Hamerly bounds, EMD (L1 between CDFs) for flop / turn, L2 for the river; presets `bringup` (200 per street), `default` (1,000), `b500` / `b2000` / `b5000` (the §5.2 ladder) (§3) | `include/gpusolver/abs/kmeans.hpp`, `src/abs/kmeans.cpp`, `include/gpusolver/abs/build.hpp`, `src/abs/build.cpp` |
| Lookup tables and a clean API for MC10 | `gs::cardabs::Abstraction`: `bucket(hole, board)`, `street_buckets(hole, board5)`, `bucket_of_index`, `board_buckets(board, out[1326])`, `mean_equity`; const and thread-safe after loading (§4) | `include/gpusolver/abs/abstraction.hpp`, `src/abs/abstraction.cpp` |
| Content-addressed gs.abs/1 | gs.sol framing, canonical JSON header, zstd-chunked u16 tables, centroids, per-bucket stats, the OCHS clusters; fingerprint = sha256 of the identity (indexer, class and bucket counts, table sha256s), independent of seed, threads, machine and provenance | docs/design/gsabs_format.md, `src/abs/abstraction.cpp` |
| Deterministic, hashed outputs | integer features, integer distances and sums, counter-based random numbers: the bring-up abstraction is bitwise identical with 2 and 4 threads (§6.2), and expected identical on x86-64 (pending, §6.4) | §3 |
| Flop canonicalization (1,755) | `canonical_flops()` (representatives, orbit sizes summing to 22,100), `canonical_flop(flop)` (id and suit permutation) through the same indexer (`flop_indexer()`); exhaustively tested | `abstraction.hpp` |
| Tool | `gsabs build / info / verify / golden / check-golden / lookup / cache-dir` | `tools/gsabs/main.cpp` |
| Tests | `gs_abs_tests` (11 cases), `gs_core_header_check_gs_abs`, `gs_abs_golden_cached`, opt-in `gs_abs_full_build` + `gs_abs_full_golden` (§6.1) | `tests/abs/`, `tests/fixtures/abs/bringup.golden` |
| Measurements | bring-up generation on the Mac, twice (§6.2); the full default generation is pending for the box (§6.4) | below |

## 2. Features

Hand strength is the integer **hs2 = 2·wins + ties** of a hand (own two cards + 5 board cards) against the
990 opponent hole pairs that share no card: a uniformly random opponent, at showdown, in [0, 1980]. Its bin is
`min(47, hs2·48/1980)`.

| Street | Index | Feature (u16) | Dim | Metric | Weights |
|---|---|---|---|---|---|
| Flop | [2,3], 1,286,792 | CDF of the 48-bin hs2 histogram over the 1,081 turn-river runouts, × 60 (max 64,860) | 48 | EMD = L1 between CDFs | orbit size |
| Turn | [2,4], 13,960,050 | the same over the 46 rivers, × 1,424 (max 65,504) | 48 | EMD | orbit size |
| River | [2,5], 123,156,254 | OCHS-8: equity against each of 8 opponent clusters, `(num·65535 + den) / (2·den)`; 32,768 when every combo of a cluster is blocked | 8 | L2 | orbit size |
| OCHS clusters | 169 grid classes | CDF of the class's hs2 histogram over all C(52,5) boards (u16, 65535 = 1) | 48 | EMD, k = 8 | combos (4/6/12) |

How they are computed (`src/abs/features.cpp`):

* **Pass A** (river hand strength): over the 134,459 canonical 5-card boards with their orbit sizes as
  weights. Per board, the 1,081 live hole pairs are ranked once (`BoardEval`), sorted by rank, and every
  pair's wins and ties against every opponent cluster come from running counts with an inclusion-exclusion
  over shared cards (opponents holding either of the hero's cards are subtracted, the hero itself added back:
  `lower_c = cum_c − cum_c[a] − cum_c[b]`, `ties_c = grp_c − grp_c[a] − grp_c[b] + [hero in c]`,
  `opponents_c = tot_c − tot_c[a] − tot_c[b] + [hero in c]`). The pass writes hs2 and the orbit size of every
  [2,5] class and the 169 preflop histograms. All members of a class come from the same canonical board, so
  the threads never share a class. Self-checks (the run throws otherwise): every class reached, every member
  of an orbit gives the same hs2, the weights sum to C(52,5)·C(47,2) = 2,809,475,760.
* **OCHS clusters**: k-means (EMD) of the 169 class CDFs into 8. The bring-up run's clusters are sensible:
  one cluster is exactly the pairs 88-AA, the others group by strength (centre mean equities 0.36-0.76).
* **Pass B**: the same board loop with the 8 clusters gives the OCHS feature of every river class.
* **Turn**: per [2,4] class, the 46 river lookups (`river_hand_indexer().index` → hs2 table).
* **Flop**: from the turn table rather than 1,081 river lookups: the flop histogram is half the sum of the 47
  turn histograms (each unordered runout is reached twice; every count is even, so the half is exact), 47
  lookups instead of 1,081.
* **Self-checks against brute force** in every generation (`checks` in the header; a failing check throws and
  no file is written): 4,096 river classes (hs2, the eight OCHS values, orbit size against
  `evaluate_hand` enumeration of all opponents), 256 turn and 64 flop classes (all 48 bins, hs2 sum, orbit
  size against enumeration of every runout and every opponent).

## 3. Clustering

`gs::cardabs::kmeans` (kmeans.hpp has the full contract):

* **Integers only.** Points and centres are u16; distances are exact integers (L1, or squared L2); centre
  sums are u64, k-means++ sampling weights u128; a centre is the weighted mean rounded half up. Integer sums
  do not depend on order, so the result is the same for every thread count and on every machine. Ties go to
  the lowest centre id. Random numbers are `counter_random(seed, stream, counter)` (splitmix64 of the three),
  never a shared sequential state. Street seeds derive from the base seed (`seed_derivation` in the header).
* **k-means++** (seeded) on a sample of at most 2^20 points; **Lloyd** until no assignment changes or
  `max_iters` (100) updates. **Hamerly bounds** (one upper and one lower bound per point, half the distance to
  the nearest other centre) in f32 rounded outwards: a point is skipped only when its centre is provably the
  strict nearest, so the result equals plain Lloyd's (tested; `hamerly = false` gives the same bits).
* **Sampled Lloyd** (`lloyd_sample`, default 2^22 = 4,194,304): for the turn and river the iterations run on
  a seeded sample (with replacement, weights kept) and one final pass assigns every class to its nearest final
  centre (§7 deviation 1). The flop (1,286,792 classes) runs on all points.
* **Empty clusters** are reseeded at the point farthest from its centre (ties to the lowest index; several
  empties take distinct points). The header reports `empty` and `reseeds`; both were 0 in the bring-up runs,
  and every bucket of every street is non-empty.

## 4. gs.abs/1 and the API for MC10

The file is specified in docs/design/gsabs_format.md. In short: magic `GSABS\0`, version 1, canonical JSON
header (`fingerprint`, `identity`, `features`, `clustering`, `checks`, `streets`, optional `provenance`,
`sections` with per-section sha256), sections `buckets/{flop,turn,river}` (u16, zstd level 3 in 1 MiB chunks),
`centroids/*`, `stats/*` (exact integer mass and hand-strength sums per bucket), `ochs` (JSON). Without
`provenance` the bytes are reproducible.

For MC10's traversal:

```cpp
#include "gpusolver/abs/abstraction.hpp"
namespace ca = gs::cardabs;
const ca::Abstraction ab = ca::Abstraction::load(fingerprint);   // 1.1-2.3 s with every sha256 check
ab.fingerprint();                                  // "sha256:<hex>" -> gs.sol/2 header `abstraction`
ab.num_buckets(ca::Street::kRiver);                // B per street (layout of the bucket sections)
std::array<uint16_t, 3> b = ab.street_buckets(hole, board5);   // flop, turn, river of one dealt board
uint16_t r = ab.bucket(hole, board);               // 3-5 board cards
uint16_t x = ab.bucket_of_index(street, index);    // when the hand index is already known
ab.board_buckets(board, out1326);                  // per combo, kNoBucket on board cards (bridge, browser)
ab.mean_equity(street, bucket);                    // display (ComboDetail's "≈ abstracted" bucket line)
```

Everything is const after loading and safe to share between threads. Cost per lookup: one hand index (about
40 ns, mc2.md §5.2) and one table read (the river table is 246 MB, so a cache miss). `ReadOptions{.verify =
false}` skips the sha256 recomputation (0.26 s for the bring-up file; structure, bucket-id bounds and the
fingerprint are still checked). A hand index is suit-isomorphism invariant, so the
bucket map is too (the §5.6 precondition), tested on random hands and permutations.

## 5. Tool, cache and goldens

`gsabs build --preset bringup|default|b500|b2000|b5000 [--threads N] [--buckets F,T,R] [--iters ...]
[--seed S] [--lloyd-sample N] [--no-provenance] [--git HASH]` writes `<cache>/<fingerprint hex>.gsabs` and
prints a JSON summary. The cache follows the equity tables' convention (mc2t.md §5): `$GPUSOLVER_ABS_DIR`, else
`~/Library/Caches/gpusolver/abstractions` (macOS) or `${XDG_CACHE_HOME:-~/.cache}/gpusolver/abstractions`.
**Generated tables are never committed.** The repository holds `tests/fixtures/abs/bringup.golden` (14 KB): the
fingerprint, the three table sha256s and bucket counts, and 600 sampled (street, class, bucket) entries.
`gsabs check-golden` checks the cached file it names (skipped when absent); `gsabs verify` reads with every
hash check, then checks bucket ids, non-empty buckets, lookups against the tables, suit-permutation invariance
and `board_buckets` on random hands.

On this Mac the bring-up file is cached at `~/Library/Caches/gpusolver/abstractions/1a81b40e….gsabs` (49 MB).

## 6. Tests and measurements

### 6.1 Tests

| Test | Checks | Mac time |
|---|---|---:|
| `abs_kmeans_thread_count_independent` | dim 48 / EMD and dim 8 / L2, 30,000 weighted points, k = 37: 1 / 2 / 3 / 8 threads identical (centres, assignment, mass, inertia, iterations); Hamerly = plain Lloyd with fewer distance evaluations; sampled k-means++ and sampled Lloyd deterministic; the sampled table is a nearest-centre map; another seed differs | |
| `abs_kmeans_fixed_point_properties` | at convergence every point is at its nearest centre (ties lowest), every centre is the rounded weighted mean of its points, exact inertia and mass | |
| `abs_kmeans_degenerate_inputs` | 5 distinct points with k = 8 (3 empty clusters reported, no crash), k = 1, k > n refused | |
| `abs_hs_bin_and_ochs_value` | bin edges, OCHS rounding and the blocked value, CDF ↔ histogram | |
| `abs_board_kernel_vs_brute_force` | 12 random boards, all 1,081 hole pairs: hs2 and 990 opponents against enumeration; OCHS num / den with a random 8-cluster map | |
| `abs_turn_and_flop_histograms_vs_brute_force` | 6 turn and 2 flop hands: the pipeline's histogram builders (kernel-based hs2, the flop's half sum of turn histograms) against direct enumeration of every runout and opponent | |
| `abs_ochs_clusters_from_histograms` | OCHS clustering deterministic across threads, all 8 clusters used, combo map = class map | |
| `abs_format_round_trip_and_identity` | write / read round trip (tables, centroids, stats, OCHS, hashes), reproducible bytes, provenance changes bytes but not the fingerprint, another table changes it, the features text does not, a full-size reader refuses small tables | |
| `abs_format_rejects_damage` | wrong magic, version 2, truncation, a flipped payload byte, a flipped byte inside a zstd chunk: all `FormatError` | |
| `abs_full_size_lookups` | full-size tables: `street_buckets` = table[index] for 3,000 random hands, hole order, suit permutations and flop card order do not change a bucket; `board_buckets` on a turn board (198 blocked combos) | |
| `abs_canonical_flops` | 1,755 classes, multiplicities sum to 22,100, all 22,100 flops map to a class whose count equals its multiplicity, the suit permutation maps each flop onto its representative | |
| `gs_core_header_check_gs_abs` | gs_abs headers compile alone and include only gs_platform / gs_poker / gs_equity headers and their own; its sources are scanned (no HU engine, no gs_mccfr) | |
| `gs_abs_golden_cached` | the cached bring-up file against `bringup.golden` (skipped without it) | |
| `gs_abs_full_build`, `gs_abs_full_golden` | opt-in (`GPUSOLVER_ABS_FULL_TESTS=1`): generate the bring-up preset with 4 threads into the build tree and check it against the golden | |

The whole `gs_abs_tests` takes about 3 s.

### 6.2 Generation, bring-up preset (B = 200 per street), Mac

One run per configuration (the thread count is the configuration). M4 Pro (12 cores), macOS 26, Release
(`macos` preset). The Mac was loaded by other packages' work (during runs A and B a `pcs_es_ab` measurement at
700-840 % CPU, builds, test runs; during run C a 600 % validation run), so the wall times are indicative only.
Run C ran after the header-metadata fix (§10) and replaced the cached file.

| | Run A: 4 threads | Run B: 2 threads, `--no-provenance` | Run C: 3 threads |
|---|---:|---:|---:|
| Load average (start / end) | 24 / 22 | 21 / 10 | 12 / 11 |
| River hand strength (pass A) | 17.5 s | | 4.7 s |
| River OCHS features (pass B) | 12.5 s | | 5.0 s |
| Turn features | 22.5 s | | 9.9 s |
| Flop features | 2.4 s | | 1.1 s |
| Brute-force checks | 0.7 s | | 0.4 s |
| River k-means (A: init 4.5 s, final assignment of all 123M 32.7 s; C: 1.6 s, 15.0 s) | 83.7 s | | 36.1 s |
| Turn k-means (A: init 4.1 s, final assignment 4.1 s; C: 2.0 s, 1.5 s) | 54.0 s | | 22.2 s |
| Flop k-means (A: init 4.4 s; C: 1.4 s; all points) | 21.1 s | | 8.1 s |
| Total (write about 1.4 s more) | 216 s | 195 s | 88 s |
| Peak RSS | 3.29 GB | 3.37 GB | 3.29 GB |
| Fingerprint | `sha256:1a81b40e…945f` | identical | identical |
| Table sha256, flop / turn / river | `775a17bd…` / `6a1cd128…` / `75d9c971…` | identical | identical |
| File | 49,162,389 bytes (tables 277 MB raw) | | 49,162,389 |

Further: no street converged within 100 updates (the last passes still moved 0.03-0.3 % of the sample);
every bucket of every street is non-empty (flop: 1,010-20,953 classes per bucket, turn 5,508-251,836, river
103,203-4,681,670); reading with all sha256 checks took 2.3 s under that load (1.1 s later, at load 10) and 313 MiB, 0.26 s without
the hash checks; inertia per street is in the header.
Before the sampled Lloyd (first attempt, killed): plain Lloyd on all 123M river classes at k = 200 took 30-40 s
per pass with 6 threads, and Hamerly's bounds pruned only about 20 % of the distance evaluations (the 8-D OCHS
points are dense), i.e. about an hour for 100 passes at k = 200 and five hours at k = 1,000 on the loaded Mac.

Distance kernels (scratch microbenchmark, one thread, loaded Mac): 1.9 ns per (point, centre) pair for the 8-D
L2 and 2.1 ns for the 48-D L1 (the scope's 1.55 ns for 48-D L1 was measured unloaded).

### 6.3 Full test runs

| Platform | Build | Result |
|---|---|---|
| macOS 26, M4 Pro, `macos` preset (Metal), `-j4` | full build; the only warning is the existing `ld: warning: ignoring duplicate libraries` | ctest 71 tests: 62 passed, 9 skipped (as on `main`: `gpusolver_schema_validate` without jsonschema in CTest's Python, the opt-in equity and push/fold three-way tests; and MC9's opt-in `gs_abs_full_build` / `gs_abs_full_golden`); `gs_abs_golden_cached` ran against the cached bring-up file and passed; `gpusolver_tests` 105 s at load about 20. `tools/schemas/validate.py` with a jsonschema venv: ok |
| Linux box | – | pending: the box ran MC15a's measurements whenever checked (§6.4) |

### 6.4 Pending: full default generation (B = 1,000) on the box

The Linux box was busy with MC15a's measurements (`pcs_es_ab`, `run_ab.sh`) whenever checked (23:06-23:50, polled every minute for the last 28 minutes), so neither the CUDA build + ctest nor the full
default preset was not generated there. Estimate: features as above (about 21 s in run C), k-means about 5× the bring-up's
(k-means++ and every distance pass scale with k): about 6 min on the Mac with 3 threads at run C's load, an
estimated 2-4 min on the box with 16 threads; peak memory unchanged (about
3.4 GB); file about 60-70 MB. Commands, when the box is free:

```
gsabs build --preset default --threads 16 --git <hash>        # then: gsabs verify <file>
gsabs build --preset bringup --threads 16 --no-provenance      # cross-platform check: same fingerprint as the Mac
gsabs golden <default file> --out tests/fixtures/abs/default.golden
```

## 7. Deviations from the plan

1. **Sampled Lloyd for the turn and river.** §5.4 planned Lloyd over all points (and estimated "under one hour
   for the whole pipeline"); measured, the river's 123M points make each pass cost minutes at k = 1,000 and
   Hamerly's bounds barely prune. The iterations now run on a seeded 4.2M-point sample (about 21,000 points per
   bucket at B = 200, 4,200 at B = 1,000) and one pass assigns every class to its nearest final centre. Still
   deterministic and still a nearest-centre map; `--lloyd-sample 0` restores full Lloyd. The centres are
   therefore not exactly the means of the final buckets (stats are computed from the final buckets).
2. **Not converged at 100 updates.** The Lloyd tail is long (0.03-0.3 % of points still move). The buckets
   are usable; whether more iterations matter is for the T0 ladder (MC11b) to say.
3. **Git hash in `provenance`, not in the identity.** §5.4 lists the git hash among the header fields; it is
   there (optional `provenance`), but the fingerprint covers only what defines the tables, so the same tables
   from another commit or machine are the same abstraction.
4. **sha256** comes from gs_equity (`gs::equity::sha256_bytes`, MC2t) rather than a third copy (src/spot has
   another); gs_abs links gs_equity for it.
5. **Cache location**: the per-user cache of mc2t.md §5 rather than the app's `Library/abstractions/` named in
   §5.4; the content-addressed file name is the same, and pointing the app library at it is MC10's.
6. **Flop features from the turn table** (47 lookups per class instead of 1,081): exact, and checked against
   enumeration.
7. **Header check**: gs_abs's sources are scanned, not compiled, by the layering check (they need zstd from
   the build tree); its headers are compiled.

## 8. Open questions for the user

1. **Iterations and sample.** Bring-up used 100 Lloyd updates on a 4.2M sample. Keep these for the default
   preset, or spend more (the box makes 300 updates or a 16M sample cheap) before the T0 ladder?
2. **Default B** stays to be chosen by the ladder (§5.2): the presets b500 / default / b2000 / b5000 are ready;
   generating them all on the box takes an estimated 30-60 min. Run them as soon as the box is free?
3. **River feature quantization.** OCHS values are u16 fixed point (65535 = 1); a blocked cluster counts as
   0.5. Fine as is?

## 9. Merge notes

* **Shared files touched:** `CMakeLists.txt` (one `include(GsAbs)` line after `include(GsEquity)`),
  `tests/CMakeLists.txt` (`add_subdirectory(abs)` appended at the end), `docs/design/mccfr.md` (the
  `abstraction` option row), `docs/design/gsol_format.md` (the header `abstraction` row),
  `docs/design/preflop_scope.md` (§8 MC9 row). MC6 edits mccfr.md / gsol_format.md / preflop_scope.md and the
  CMake lists too: conflicts there are line-level (keep both).
* **New files only otherwise:** `cmake/GsAbs.cmake`, `include/gpusolver/abs/`, `src/abs/`, `tools/gsabs/`,
  `tests/abs/`, `tests/fixtures/abs/bringup.golden`, docs/design/{mc9,gsabs_format}.md. No MC6 / MC7 file
  (backend, registry, CLI `isolver`, GUI) is touched.
* **Names** in namespace `gs::cardabs` (`Street` is `gs::cardabs::Street`, C1 numbering 1-3: distinct from the HU
  engine's `gs::Street`; write it qualified where both are visible). The namespace was `gs::abs` before the
  fix round (§11): that name hid the unqualified C `abs()` in every function of namespace `gs` that included
  these headers.
* **For MC10:** link `gs_abs`; options `buckets` must equal `ab.num_buckets(...)`; write `ab.fingerprint()`
  into the gs.sol/2 header `abstraction.fingerprint`; deal → `street_buckets(hole, board5)` per seat that
  reaches the flop. For MC11b (T0) and the browser: `board_buckets`.

## 10. Fix after the first runs

The header's `clustering.<street>.lloyd_sample` was written as 0 in runs A and B (it was computed from the
assignment vector after that had been moved into the table). Metadata only: the tables and the fingerprint
are unaffected (run C, after the fix, has the same fingerprint). The header now also records `points` per
street. Run C's file (correct header) replaced the cached one.
