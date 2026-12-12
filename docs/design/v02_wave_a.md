# v0.2 engine wave A: integration (results, 2026-12-06)

Branch `v02/integrate` from main 9c9acce (after the Gemini S2-leftovers merge 070aa06 and the GPU
best-response package eng/gpu-br), with main merged again at 6fecbb9 (E14 canonicalizer and spot_key v2, the
Metal fallback fix) and at 60396b2 (S3a: error paths, About box, packages, license notices). It merges the
four reviewed and fixed packages of wave A:

| Package | Branch (head) | Results | What |
|---|---|---|---|
| W1 | `v02/w1` (ba49d5f) | [v02_w1.md](v02_w1.md) | v0.2 contracts: categories, runouts / outline, browse-only and continuing, Store (C11), tree edits (gui_contracts.md §4) |
| E6 | `v02/e6` (58e07f6) | [v02_e6.md](v02_e6.md) | hand categories: `hand_rank`, classifier, `classify_board`, `kCategories`, blocker masks |
| E9 | `v02/e9` (0eae399) | [v02_e9.md](v02_e9.md) | runout reports, `kLineFreq` / `line_freq`, `outline` / `spot_outline` |
| E7b | `v02/e7b` (d5311cd) | [v02_e7b.md](v02_e7b.md) | Full saves and continuing, optional sections, browse-only open, SQLite Store |

E6, E9 and E7b branched from W1. Merged to main 2026-12-06 (6bfcb097).

## 1. Commits

| Commit | What |
|---|---|
| bd2a51c | Merge v02/w1 (no conflict) |
| 3141ed0 | Merge v02/e6 (no conflict) |
| 849eac0 | Merge v02/e9 (2 conflicts, §2) |
| ff9cf2f | Merge v02/e7b (3 conflicts, §2) |
| 96eb258 | Store examples: the S3 example spot at bb 10 (§3.1) |
| 6114d2f | JobCore: Ready progress shows the backend's iteration (§3.2) |
| a445d0d | tests: wave A cross-package checks, `tests/api/test_api_wave_a.cpp` (§3.3) |
| 10dd5c8 | Merge main 6fecbb9 (E14, Metal fallback fix; 1 conflict, §2) |
| 9ff5f60 | docs: this file (first version) |
| b50cf26 | Merge main 60396b2 (S3a; no conflict) |
| f6e0097 | Notices: SQLite in THIRD_PARTY_NOTICES.txt and the About box (§3.6) |
| (last) | docs: this file, final numbers |

## 2. Textual conflicts

| File | Merge | Resolution |
|---|---|---|
| `tests/api/CMakeLists.txt` | E9 into W1+E6 | both: `test_api_e6.cpp`, then `test_api_e9.cpp` and `tools/dump_fixtures/compose_v02.cpp` (E9's oracle) |
| `tests/api/test_api_v02.cpp` (header comment) | E9 into W1+E6 | one comment naming both: E6's classifier and E9's queries answer, stubs until E7b. The test bodies merged by themselves (E6's `classify_board` expectation and E9's `line_freq` expectations both kept) |
| `src/api/facade.cpp` (includes) | E7b into W1+E6+E9 | both `api/v02_queries.hpp` (E9) and `gsol/json.hpp` (E7b). In `solution_open` E7b's `resumable` rule (only a Full file continues) and E9's `spot_tree_outline = !is_stub_file(h)` merged side by side and are independent |
| `tests/api/CMakeLists.txt` | E7b | E9's include directory (`tools/dump_fixtures`) and E7b's `gpusolver_store` link both kept; E7b's `test_gsol_e7b.cpp`, `test_store.cpp` added |
| `tests/api/test_api_v02.cpp` (comment before `api_v02_stubs`) | E7b | one comment: E6 and E9 answer; `build_from_file` is E7b's (a missing file is `kIo`) |
| `tests/api/CMakeLists.txt` (source list) | main 6fecbb9 into wave A | both: E7b's two files, `test_api_wave_a.cpp`, and E14's `test_canon_api.cpp` |

Auto-merged files checked by hand: `src/nav/navigator.cpp` (E6's `classify_into` before the `!solver_` return,
E9's `line_freqs` after it: categories need no solver, line frequency does), `tools/dump_fixtures/main.cpp`
(E6's categories query and E9's `--composed` switch), `tests/fixtures/api/README.md`,
`src/api/stub/stub_backend.cpp`, `tests/api/test_api_facade.cpp`.

Nothing in the four branches touched main's GPU best-response files (`src/hybrid`, `src/cuda`,
`src/session/check_schedule.hpp`, `bench/solve`); `src/session/job_core.cpp` is touched only by the fix in §3.2.

## 3. Semantic checks and fixes

### 3.1 The S3 example's spot_key after bb 10 (fixed)

Main's S2-leftovers merge set `game.bb` to 10 in the 100bb example spots, which moved the S3 QsJh2h key to
`1:394a6d0198e185f18cfc5174502304f8` (`test_spot.cpp` pins it and keeps the old key for a bb 2 copy). W1's
hand-written Store examples still described the bb 2 spot: `tests/fixtures/store/list_example.json` (key,
`"bb": 2`, title `… · 487.5bb`), `query_examples.json` (key), `tools/schemas/check_index.py` (bb 2 in its
`spots` row), and gui_contracts.md §4.6's title example. They now say key `1:394a6d01…`, bb 10, title
`BB vs BTN · QsJh2h · 97.5bb` (the Store's title rule: effective stack / bb). No test compared these examples
with a computed key, so nothing failed; `validate.py` (jsonschema) and `check_index.py` pass after the edit.

### 3.2 JobCore after a continue (fixed: iteration; checked: check schedule)

E7b's open issue 2(b): after `Job::build_from_file`, `Progress::iteration` stayed 0 at Ready although the
backend was at the saved iteration. `JobCore::do_build` now publishes `backend->iteration()` with the Ready
progress (0 for a new tree, so nothing else changes; the C7 fixtures are byte-identical).

The GPU BR package's predicted check schedule after a continue was checked by reading
`job_core.cpp` / `check_schedule.hpp` against E7b's restore:

* The schedule works on the absolute iteration counter, and E7b's continuation keeps that counter
  (`CpuSolver::set_iterations`; `max_iterations` stays absolute). DCFR's average restarts at 4^k of the same
  absolute counter, so `CheckSchedule::step`'s restart cap and its "checks after the last restart" window stay
  correct after a continue.
* `do_build` clears `checks_`, `last_metric_`, `next_fine_it_` and `last_measured_it_` (= 0). So the first batch
  of a continuation always measures (`it - 0 >= check_every`) and the schedule starts from that check. This is
  wanted: the user sees where the file stands at once, and a file already at the target stops after one batch.
* `warming` is `it0 == 0 && needs_warmup()`: a continuation runs on cpu (E7b rule 3), so it never warms. If a
  hybrid continuation is added (E7b open issue 1) the warm-up test must use "first batch of this build", not
  iteration 0 (open issue 3 below).
* A continuation whose `max_iterations` is at or below the saved iteration runs one batch of 1 iteration and
  stops ("max iterations"); pre-existing behaviour of the batch clamp, noted only.
* Full saves from a hybrid job: `HybridSolver::arena()` calls `ensure_host_current()` with every shard half on
  main as before (the GPU BR package only added per-half syncs for evaluations), so a CUDA Full save still
  copies regrets and cumulative strategies back.

### 3.3 Cross-package tests (new)

`tests/api/test_api_wave_a.cpp` (2 tests, about 1 s):

* `api_wave_a_continued_v02_queries`: E9's flop spot, Full save at 6, continued in a new job (2 threads instead
  of 3) to 13. Ready progress shows iteration 6 (§3.2). Every v0.2 query of the continued solution equals the
  job that never stopped, **exactly** (double `==`): `runouts` of `X/X/D*`, `B20/C/D*/X`, `X/X/D8c/X/X/D*`
  with strategy, values, equity (every row field, the average row); `line_freq` on two lines; `kCategories` at
  four nodes; the outline.
* `api_wave_a_opened_v02_queries`: a Standard save opened with `kLoadDefault` and `kLoadBrowseOnly`. E9 wrote
  that opened files answer no EV below the root (E9 open issue 3); E7b's per-node values for opened files fix
  that: every available runout row now has `seat_ev` and `seat_equity`, the report's values are fresh, and the
  average row equals the chance node (E9 identity §2.4: EV within 2·10⁻³ relative, equity within 10⁻⁵) on
  an opened file too. The browse-only open answers every v0.2 query above exactly like the default open, with
  less accounted memory.

### 3.4 Fixtures (E6 x E9 x dump_fixtures)

`dump_fixtures` on the integrated branch reproduces `tests/fixtures/api` byte for byte (twice), and
`dump_fixtures --composed` (W1's compositions) gives the same files: E6's
`v02_nav_categories_X_B18_C_D8d.json` and E9's three `v02_*` seeds agree, and no fixture was regenerated.

### 3.5 E14 (merged from main at the end)

E14 changed no file of the four packages (`src/canon`, `include/gpusolver/api/canon.hpp`,
`src/spot/spot_key_v2.*`, new tests; the Metal fix touches `cmake/GpusolverMetal.cmake` and two shaders), and
`spot_key` v1 is byte-identical, so the Store (which indexes v1 keys, `meta.spot_key_v = 1`) and the W1
examples are unaffected. E14's own open issue, "Store rescan should index `spot_key` v2 and board textures",
can now be done, but it changes C11 (the key the GUI queries by, `spots` columns, `gs.store.v1.json`), so it is
open issue 2, not an integration fix. E14's board textures and E6's per-combo categories do not overlap in
code (E14 classifies boards, E6 hands on a board).

### 3.6 S3a (merged from main at the end; fixed: SQLite notices)

S3a merged without conflict. Its stub change (`_test_fail_oom`) leaves the C7 fixtures byte-identical. Its
license notices did not know E7b's dependency: SQLite 3.54.1 is linked statically into `gpusolver_store`, so
into `isolver` and iSolver, but `packaging/THIRD_PARTY_NOTICES.txt` and the About box (`about_info.cpp`) listed
only OMPEval, libdivide, Eigen, zstd, nlohmann/json and Slint. Added: SQLite as item 7 of the summary and a
section with the public-domain dedication quoted verbatim from `sqlite3.c` (the Rust-crates section is now 8),
an About-box row, and both strings in `shell_about_info`'s checks.

### 3.7 summary/categories (left open)

E7b left a `summary/categories` hook (`src/gsol/summaries.cpp`) for E6's classifier. Not wired: the section's
content is only sketched (`[[id, freq, share]…]` per seat at the summary nodes, gui.md §3.8) and "freq" is
undefined (the category's share of the seat's range? its action frequencies?), gsol_format.md §4.6 has no
encoding, and no reader exists yet (the Store index has no category column; U7's Range Explorer computes
categories live through `kCategories`). Defining it is a contract decision, so it is open issue 1.

## 4. Verification

### 4.1 macOS (M4 Pro, shared; `-j6`)

| Run | Result |
|---|---|
| `cmake --preset macos -G Ninja -B build/int && cmake --build build/int -j6` | builds; no new warnings. The only ones are pre-existing: OMPEval's `cmake_minimum_required` deprecation at configure, and `ld: ignoring duplicate libraries` when linking `gpusolver_tests` (the same list on main's build; E14 added `libgpusolver_canon.a` to it on main) |
| `ctest --test-dir build/int` | before the main merges: 23 / 23; after them: 24 / 24 pass (E14 added a test), `gpusolver_schema_validate` skipped (no jsonschema in the system Python) |
| `build/int/tests/gpusolver_tests` | 302 / 302 before, 316 / 316 after the main merges (Metal and hybrid tests included; the offline Metal toolchain was present) |
| `tools/schemas/validate.py` in a venv with jsonschema; `check_index.py` | schema checks: ok; index schema: ok |
| `dump_fixtures` ×2, `--composed` | identical to `tests/fixtures/api` and to each other |
| E7b continuation bitwise: `api_e7b_continue_bitwise_s1` (7 → 16), `_s2` (5 → 11), `_r2` (5 → 11), `api_e7b_cpu_state_restore_bitwise` | pass |
| E9 runouts equal per-card queries: `api_e9_runouts_flop_live`, `api_e9_turn_s2_sized`, `api_e9_river_s1_sized`, `api_e9_opened_isol`, `api_e9_stub` (and `api_e9_line_freq_flop`) | pass (`api_e9` 10 / 10, `api_e7b` 10 / 10) |
| `api_wave_a_*` | 2 / 2 |
| GUI: `cmake --preset macos -G Ninja -B build/int-gui -DGPUSOLVER_BUILD_GUI=ON`, build `-j6` | builds; warnings only `ld: ignoring duplicate libraries: '-lSystem'` on `isolver-components` and `iSolver` (Slint's Rust static library; no GUI or GUI link change in wave A) and the `gpusolver_tests` one above |
| `ctest --test-dir build/int-gui` | 26 / 26 before, 27 / 27 after the main merges; `gpusolver_schema_validate` skipped; `shell_about_info` checks the SQLite strings (§3.6) |
| `iSolver --engine hu_postflop_stub --gate DIR --auto-quit 60` | exit 0, 96 PASS, 0 failures (run three times: before the main merges, after E14, after S3a) |
| `iSolver --e2e DIR` | exit 0, 14 PASS, 0 failures; Go finished after 439 iterations at 0.100% pot on hybrid (all three runs) |

The GUI runs used scratch directories; no iSolver process was left and `~/Documents/iSolver` was not created.
The "after" numbers, the fixture check, the named E7b / E9 tests and both GUI runs are from the final tree
(f6e0097; only this file follows). The schema checks ran after the E14 merge; S3a changed no schema or fixture.

### 4.2 Linux arm64 (Docker `gpusolver-dev:24.04`)

On the final tree (f6e0097): worktree mounted read-only, container-local build dir (`/tmp/b`), clang, Release,
`-j4` (the Docker VM has 4 CPUs), container removed after the run (`--rm`).

| Run | Result |
|---|---|
| configure and build | ok; no compiler or linker warnings |
| `ctest` | 24 / 24 pass, `gpusolver_schema_validate` skipped (no jsonschema in the image) |
| `gpusolver_tests` | 292 / 292 (no Metal tests on Linux) |
| `api_e7b_continue_bitwise_*` | 3 / 3 |
| `api_e9_*` | 10 / 10 |
| `api_wave_a_*` | 2 / 2 |
| `dump_fixtures`, `--composed` | identical to `tests/fixtures/api` and to each other (so equal to macOS) |

Not run: the CUDA compile job and the Linux GUI job (no CUDA or GUI file changed; the Linux box was busy with a
benchmark and was not used).

## 5. Open issues (consolidated)

From the packages (numbers are the results files'), plus the integration's own (marked *new*):

1. **summary/categories** (E7b 7, *new* §3.7): define the section (meaning of freq / share, nodes, encoding in
   gsol_format.md §4.6), then wire E6's `classify_all` into the hook with a test.
2. **Store and spot_key v2** (E14 §8, *new* §3.5): `Store::rescan` could index `spot_key_v2` (`spot_key_v = 2`),
   the canonical board, `board_index` and texture tags (transition tags from the street-ordered board only).
   A C11 change: index schema, `gs.store.v1.json`, the Library's queries.
3. **Hybrid continuation** (E7b 1): continuations run on cpu; restoring into `HybridSolver` needs a state import
   and an iteration setter in `src/hybrid`.
4. *new*: when (3) lands, `JobCore::run_batch`'s warm-up test (`it0 == 0`) must become "first batch of this
   build", or a hybrid continuation's first batch is counted as a normal one and skews `ms_per_iteration`.
5. **JobCore build errors** (E7b 2a): every build exception becomes `kInvalidArgument`; `build_from_file`
   reports refusals synchronously instead of through `Progress::error`. (E7b 2b is fixed, §3.2.)
6. **No public re-save of an opened file** (E7b 3): C1 needs `Solution::save` (W-level) for the GUI's Save As.
7. **Full saves are large and built in memory** (E7b 4): f16 state (`state.dtype` is reserved), a streaming
   writer.
8. **Browse-only saves accounted, not resident, memory** (E7b 5: −48% accounted, 0% RSS on macOS / Linux): the
   orchestrator decides whether that meets gui.md §6.3.
9. **Metal runtime-compile fallback** (E6, E9, E7b 6): closed. The fix (`fix/metal-fallback`) reached main and
   this branch with the second main merge; the offline toolchain worked during this integration, so the
   fallback path itself was not exercised here.
10. **Store search scale** (E7b 8): in-memory filtering; SQL / FTS if libraries grow.
11. **Native runout query** (E9): a `SolveBackend::runouts` hook would avoid re-walking the path per card; only
    if U10 measures S3 / S4 latency as a problem. A report holds the worker for its round trip; U10 must keep
    using epochs.
12. **`compose_v02.cpp` asks `kValues` without `kActionValues`** (E9): one-line fix in the tool.
13. **`spot_outline` has no cache** (E9): U9 may want one keyed by the spot text if it calls per keystroke.
14. **`kOutlineMaxNodes` (200,000) below `check_spot`'s 1,000,000** (W1, E9): U9 decides.
15. **Category definitions applied literally** (E6 §4: trips-board pocket pairs as `top_fullhouse`, board quads
    plus a kicker, counterfeits, nut flush draw on paired boards, made straight with `flush_draw`): if U7 or a
    Pio comparison finds them unhelpful, vector, table and test change together (W1 rule).
16. **`tree.edits`** are normalized away by `check_spot` until E8 (W1); E8 must keep them canonical.
17. **`Capabilities.tree_editing`** stays false until E8; the UI gates by capability (W1).
18. *new*: `tests/fixtures/store/unsupported_list.json` is no longer any engine's answer (the Store is real);
    it stays only as a schema example for an error status. Rename or drop it in the next contract pass.
19. *new*: `test_api_v02.cpp`'s `api_v02_browse_only_open` comment still says browse-only opens "as kLoadDefault
    until E7b"; true for the stub only. Comment-only.

## 6. Document changes needed elsewhere

Collected from the four results files; not made here (README.md, PLAN.md, gui.md, multiplatform.md are not
this branch's to edit, and gui_contracts.md's §4 status pass belongs to the next contract owner).

* **gui_contracts.md** (§4; only the §4.6 title example was changed here, §3.1):
  * §4.1 status table: `classify_board` / `kCategories` implemented (E6); runouts, `kLineFreq`, outline,
    `spot_outline` implemented (E9), `Capabilities.runouts` true; browse-only, `build_from_file`, Store
    implemented (E7b).
  * §4.2: the classifier is `include/gpusolver/hand_categories.hpp`; a chance node's categories use the board
    before its deal.
  * §4.3 (E9): each card's numbers are its own `navigate()` (an isomorphic card equals its representative's only
    within float drift); add the identities of v02_e9.md §2.4, §2.5, §2.7; `kValues` includes the action values
    for `action_ev_avg`; `node()` fills `line_freq` too. §4.4: the first node's `index_in_parent` is -1.
  * §4.5 (E7b): `build_from_file` refuses synchronously (`kIo`, `kFormat`, `kUnsupported`); a continuation runs
    on cpu; `browse_bytes` differs from `open_bytes`; `Progress::iteration` shows the saved iteration at Ready
    (§3.2, replaces E7b's "only after the first batch").
  * §4.6: list answers with an error status omit `offset`; node rows root first, then by source and path.
  * §4.8: `v02_nav_categories_X_B18_C_D8d.json` (E6, real); `dump_fixtures` calls E9's queries (seeds unchanged).
* **gui.md**: §3.1 classifier in `src/core` (not `src/poker/`); §3.1 / §3.9 SQLite amalgamation via FetchContent;
  §3.7 browse-only saves accounted / committed memory, not resident; §3.8 the Store is real; §5.1 SolutionID
  per save, lineage via `parent_solution_id`; §6 contract table rows C1, C2, C7, C11 (W1); §6.3 W1, E6, E9,
  E7b done, E9's acceptance is `test_api_e9.cpp`, U9 / U10 unblocked by E9 (U9 still needs E8); item 13
  (category names) is W1's table, unchanged.
* **README.md** (and gui_s3a.md's component list, if it repeats it): SQLite is now a bundled component
  (packaging notices and About box, §3.6). Status (wave A: categories, runouts, line frequency, outline,
  Full saves and continuing, browse-only, the Store); third-party table: SQLite 3.54.1 amalgamation, public domain, `gpusolver_store`,
  FetchContent pinned by SHA-256 `0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9`
  (`cmake/GpusolverSqlite.cmake`); OMPEval row "hand evaluation and hand categories"; Layout: `src/core` holds
  `hand_categories`, `src/store`; CLI: `isolver solve --save full`, `--continue FULL.isol`,
  `isolver info --open --browse-only`.
* **docs/PLAN.md**: W1, E6, E9, E7b done (wave A integrated); the follow-ups of §5.
* **multiplatform.md**: SQLite builds from source everywhere; the Store's file times (`file_clock::to_sys`, or
  `clock_cast` under `_WIN32`); the gs.sol writer's `fsync` / `F_FULLFSYNC` needs a Windows wrapper.
* **gsol_format.md**: §4.6 `summary/categories` encoding when open issue 1 is decided.
