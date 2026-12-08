# MC0b: gs.spot/2 everywhere, gs.spot/1 deleted, HU solutions in gs.sol/2

Status: **done 2026-12-07** on `mc/mc0b-format-v2` (from main 95b2564). Plan: preflop_scope.md §8 (MC0b row
and file list), user decision §9.1 #8 (gs.spot/1 deleted outright, no converter) and gsol_format.md §8.6
option B (one gs.sol/2 for every engine). Contract: docs/design/spot_v2.md.

## 1. What changed

- **Spot layer** (`src/spot/`). `check()` parses gs.spot/2 and gs.spotdoc/2 only: `seats[]` in postflop
  action order (`seats[0]` OOP, `seats[1]` IP) with `id`, `stack`, `range` and optional `committed` (default:
  half the pot each); `game.sb` (default floor(bb / 2 / chip_unit) × chip_unit, must not exceed bb),
  `game.ante {mode, amount}`, `game.rake {pct, cap, no_flop_no_drop}` (`cap_tiers` is an error: reserved);
  size entries name a seat by `seat` (id) or `role` (OOP / IP), not both. A `gs.spot/1` or `gs.spotdoc/1` is
  one `/schema` error, "gs.spot/1 is no longer supported: this spot was made by an older version of iSolver;
  create it again", with `CheckResult::legacy` set so every caller answers `kFormat`. A preflop-rooted spot
  (`start.street` preflop, or a `rules` tree) gets the MCCFR rule layer's diagnostics
  (`gs::mccfr::rules::compile_json`) and then a `/start/street` error ("needs an MCCFR engine"); a `rules` tree
  on a postflop street is a `/tree/kind` error. The internal structs (`HuSpot`, `TreeConfig`, the size
  grammar) did not change, so the compiled tree is the same as before for the same game.
- **Normalization and the key.** `normalized_json` is gs.spot/2 (defaults spelled out: `sb`, `ante {mode:
  none}`, `rake.no_flop_no_drop`, every seat's `committed`; sizes in engine syntax keyed by `seat`).
  `spot_key` is version 3 (spot_v2.md §7): E14's suit canonicalization (board canonicalized, dead combos
  stripped, ranges permuted with the stabilizer tie-break) applied to the normalized spot, then `"3:"` + 32 hex
  of SHA-256. `src/spot/spot_key.{hpp,cpp}` (renamed from `spot_key_v2.*`, now in `gpusolver_spot`) computes it
  and `check_spot` returns it; `gs::api::spot_key_v3` / `SpotKeyV3` / `kSpotKeyV3` replace `spot_key_v2` /
  `SpotKeyV2` (C1 facade change). Keys 1 and 2 are deleted. S3 QsJh2h: `3:286e481d05ad6994041b450747c1558f`.
- **Pio importer / exporter** (`src/spot/pio_config.cpp`): reads and writes `seats[]` (`Range0` → `seats[0]`,
  the OOP seat; `#Pot#a b pot` → `seats[].committed`); a gs.spot/1 base is `kFormat`.
- **Solutions** (`src/gsol/`). The writer emits `version` 2 and a header with `schema` `"gs.sol/2"`, `game`
  `"hu_postflop"`, `seats` 2 and the gs.spot/2 spot; every section is byte-for-byte what it was. The reader
  refuses `version` 1 with `kFormat` "this solution was made by an older version of iSolver (gs.sol/1) and can no
  longer be opened; solve the spot again", and any other schema, game or seat count. `probe_solution`
  (`src/api/registry.cpp`) gives the same message; the stub's header-only files are gs.sol/2 too.
- **Store** (`src/store/library.cpp`): the index rebuilds when its `meta.spot_key_v` is not 3; seats, roles and
  the effective stack come from `seats[]`; old `.isol` files are scan errors (they no longer open).
- **Session, engines, queries**: `HuSpot` (session) carries the check's key, so saves no longer re-hash;
  legacy spots fail the build with `kFormat`; the stub engine reads `seats[]`.
- **App core and GUI** (`src/app/`, `apps/isolver/`): `SpotDocument` reads and writes gs.spotdoc/2 (a bare
  gs.spot/2 `.json` still loads); a gs.spot/1 / gs.spotdoc/1 file fails to open with "This spot file was made
  by an older version of iSolver (gs.spot/1) and can no longer be opened. Create the spot again."; a gs.sol/1
  `.isol` opens a browse window whose failure panel shows the gsol message. Templates, the fallback spot,
  `SpotSetup` (Tab 1 fields ↔ `seats[]`, pointer → field for `/seats/<i>/{range,stack,committed}`), paste /
  Copy JSON, the solution sheet and the range views use `seats[]`. The gate and e2e scenarios build v2 spots;
  the gate has a new `legacy-open` check (both refusals and their messages).
- **CLI** (`tools/isolver`): v2 everywhere (`check`, `solve`, `info` prints seats with their derived roles,
  `pio import` writes v2); the CLI test checks the version-3 key, `gs.sol/2` and the gs.spot/1 refusal.
- **Schemas, tools, fixtures**: `schemas/gs.spot.v1.json` and `gs.spotdoc.v1.json` deleted;
  `tools/schemas/validate_v2.py` folded into `validate.py` (CTest `gpusolver_schema_validate`; the
  `gpusolver_schema_validate_v2` test is gone); `canonicalize.py`, `schemas/README.md`, `diagnostics.md`,
  `gs.store.v1.json`, `gs.index.v1.sql` (comments only; the DDL is unchanged) updated. Fixtures regenerated:
  `tests/fixtures/spot/*.canonical.json`, `pio_options.normalized.json`, `tests/fixtures/store/*` (keys),
  `tests/fixtures/gsol/golden_river.{isol,spot.json}`, `golden_turn.isol`; `tools/gsol_golden/gsol_v1.hpp` →
  `gsol_v2.hpp`. The C7 fixtures (`tests/fixtures/api`) hold no spot and did not change.
- **Docs**: gsol_format.md (status, §2, §3, §5 rule 1, §7, §8.6 done), spot_v2.md (status, §7, §10),
  spot_adapter.md (§2 seats, §4 key), gui_contracts.md, gui.md (current-state lines; the W0 gs.spot/1 example
  is kept as the record of D26 with a note), schemas/README.md, schemas/diagnostics.md, README.md,
  preflop_scope.md (MC0b marked done), PLAN.md. Earlier package records (gui_s*.md, v02_*.md, e14_canon.md,
  ...) still say gs.spot/1: they describe what was true then.

## 2. Files: planned vs done

preflop_scope.md §8's list, re-derived at the start (`git grep -l 'gs\.spot/1\|gs\.spotdoc/1'` and `'"players"'`).

| Area | Planned | Done |
|---|---|---|
| Spot layer | `src/spot/{spot,canonical,pio_config,engine,spot_key_v2}`, README, `spot_api.cpp`, `canon_api.cpp`, `include/gpusolver/api/{types,canon,poker}.hpp`, `tree_config.hpp` | all; `engine.cpp` needed no change (it only forwards the key) |
| Engines, files | stub game / backend, `v02_queries`, `src/session/*`, `src/gsol/{gsol,hu_spot,hu_solution}`, `src/store/{library,search}` | all but `search.cpp` (keys are opaque strings there) and `hu_solution.cpp` (takes the key it is given); plus `registry.cpp` (probe), `facade.cpp`, `internal.hpp`, `navigator.hpp` and the gsol comment headers |
| App core and app | `src/app/{format,solution_loader,solution_sheet,spot_document,spot_setup,spot_templates,tree_tab_model,views,workspace}`, `apps/isolver/{main,gate,gate_e2e,gate_perf,gate_tree,tree_tab}`, `tree_tab.slint` | all (plus `gate_e2e.hpp`, `gate_perf.hpp`) |
| CLI, tools, bench | `tools/isolver/*`, `tools/schemas/{validate,canonicalize}.py` (fold v2 in), `tools/gsol_golden/*`, `bench/solve.cpp` | all |
| Schemas, fixtures | delete v1 schemas; `schemas/examples/*.ispot` replaced by `examples/v2/`; README, diagnostics, store and index schemas; spot / store / gsol fixtures | all but the examples: see deviation 1 |
| Tests | about 20 in `tests/api`, 8 in `tests/app`, the CLI test, `GpusolverAPI.cmake` | 23 in `tests/api`, 8 in `tests/app`, `tests/hybrid_suite.hpp` (comment), the CLI test, `GpusolverAPI.cmake`, `GpusolverCanon.cmake` |
| Docs | gui.md, gui_contracts.md, spot_adapter.md, gsol_format.md, README.md | those plus spot_v2.md, preflop_scope.md, PLAN.md, schemas docs |

## 3. Deviations

1. **`schemas/examples/*.ispot` stay, converted to gs.spotdoc/2**, instead of being replaced by
   `examples/v2/`. They are the GUI's Tree ▸ Templates (globbed by the app and the package) and the S3 / S4 /
   S3-rainbow bench goldens of the spot tests; `examples/v2/` stays the contract set (it has no S4 or rainbow
   S3). `S3_QsJh2h.ispot`'s spot equals `examples/v2/S3_QsJh2h.ispot`'s. `validate.py` validates both sets.
2. **Seat order is semantic.** gs.spot/1 found the OOP seat through `to_act` / `role`; gs.spot/2 has neither
   (spot_v2.md §3), so swapping the two seats makes a different spot (the tests now check that the key
   changes). Listing size entries in another order, or naming them by role, keeps the key.
3. **Preflop-rooted spots and the key.** `check_spot` reports the rule layer's diagnostics and refuses the
   spot for the HU engine, so it returns no key for them; spot_v2.md §7's preflop-rooted key (the normalized
   spot hashed as is) is left to MC6, which routes those spots to the MCCFR engines.
4. **`nlhe_mccfr_stub` still answers a gs.spot/1 build with `kInvalidArgument`** (its rule layer's `/schema`
   error), not `kFormat`: the stub belongs to the MC lanes and its test was kept.
5. **The API rename** `spot_key_v2` → `spot_key_v3` is a C1 change (no caller outside the repo); the plan only
   said "SpotKeyV2 → version 3".

## 4. Tests

| Platform | What | Result |
|---|---|---|
| macOS (M-series, `build/mc0b`, jsonschema venv) | full ctest | 54 / 54 passed (`gpusolver_schema_validate` ran, not skipped); `gpusolver_tests` 441 / 441, `gpusolver_app_tests` 181 / 181 |
| macOS | GUI: smoke (stub and real), stub gate, e2e stub, e2e real | all exit 0; gate 168 PASS, 0 failures (incl. `legacy-open`, `json-save`); e2e 0 failures |
| Linux arm64 (Docker gpusolver-gui:24.04, xvfb) | `ctest -R "gpusolver_app\|isolver"`, smoke, stub gate, e2e real, e2e stub | build clean (no warnings of ours); ctest 17 / 17 passed; smoke PASS; gate exit 0, 167 PASS, 0 failures (incl. `legacy-open`, `json-save`); e2e real and stub exit 0, 0 failures |
| Linux x86-64 + RTX 5070 (CUDA 13) | CUDA build, full ctest | build clean; ctest 50 passed, 1 skipped (`gpusolver_schema_validate`: no `jsonschema` on the box; it runs on macOS), 0 failed |

New tests: `spot_check_pointers` (v2 pointers, gs.spot/1 members rejected, `sb`, `ante`, `cap_tiers`, seat
/ role entries), `spot_key_v3_stable_and_format_independent` (pinned keys), `api_canon_spot_key_v3_isomorphism`
(seat order, role entries, gs.spot/1 → kFormat), `spot_pio_import_review_fixes` (v1 base → kFormat),
`api_gsol_e7a_gsol1_refused` (version 1, a gs.sol/1 header schema, another game), `app_document_*` (v1
spot / spotdoc refused with the message), `app_tree_setup_*` (seat order, `/seats` pointers), CLI
`isolver_check_invalid` (gs.spot/1 refused), GUI gate `legacy-open`.

## 5. HU numerics: bench comparison (main vs this branch)

Same five solves on the Linux box with main (95b2564, gs.spot/1 spots) and this branch (the same spots
written as gs.spot/2), one run per configuration, `isolver solve --threads 8 --target 0.00001`:

| Run | Backend, iterations, save | Sections identical | Iterations, metrics | Exploitability (% pot) | Root EVs (OOP / IP) | Key: main → branch |
|---|---|---|---|---|---|---|
| S1 river QsJh2h8d3c, pot 200, stacks 900 | cpu, 300, Full | 7 / 7 | equal | 0.04772085935110226 | 93.6219 / 106.3781 | `1:9a97c3…` → `3:87eb0e…` |
| S2 turn QsJh2h8d, pot 120, stacks 940 | cpu, 200, Full | 11 / 11 | equal | 0.07027892686892301 | 55.9552 / 64.0448 | `1:7c3335…` → `3:c16643…` |
| S2 | hybrid (RTX 5070), 200, Full | 11 / 11 | equal | 0.070193360443227 | 55.9552 / 64.0448 | same as above |
| S3 flop QsJh2d (rainbow), pot 55, stacks 975 | cpu, 60, Standard | 12 / 12 | equal | 1.3691946119070053 | 21.3899 / 33.6101 | `1:a3a091…` → `3:f40e1d…` |
| S3 flop QsJh2h | hybrid, 60, Standard | 12 / 12 | equal | 1.490307937968861 | 22.3609 / 32.6391 | `1:394a6d…` → `3:286e48…` |

Every section of every file (tree, hands, boards, strategies, summaries, values, and the Full saves'
regret / cumulative state) is byte-identical (SHA-256 per section), with the same section table; the
provenance iteration counts and metrics (exploitability, EVs, MES) are equal to the last bit. Only the
preamble version, the header's `schema` / `game` / `seats` / `spot` / `spot_key` and the run-specific fields
(`solution_id`, `created`, `git`, wall time, trace times) differ; files grew by 64 bytes or not at all (header
padding). The HU numerics did not move. Script: `compare.py` over `<run>-<backend>.isol` of both runs
(scratch, not committed).

## 6. Open questions

1. ~~A preflop-rooted spot's key (deviation 3): computed by `check_spot` once MC6 routes such spots, or by a
   separate MCCFR check?~~ **Decided in MC6: `check_spot` computes it** (`spot::check_preflop`, one
   normalizer that `spot_key`, the library index and the gs.sol/2 writer share; mc6.md §4).
2. ~~Should `nlhe_mccfr_stub` map gs.spot/1 to `kFormat` like the HU path (deviation 4)?~~ Yes: done in the
   fix round (§8).
3. Old `.isol` files, and since the fix round old `.ispot` files under Trees, are scan issues with the
   "older version" message; the Library could list them as such instead of hiding them (a U-package question).

## 7. Merge notes

- Parallel M1a (`mc/mc2t-equity-tables`, `mc/mc5-exact-refs`): no file in common except
  `docs/design/preflop_scope.md` (MC0b adds one "Done" sentence to its MC0b paragraph; mc2t edits other
  sections). MC0b does not touch `src/poker` tables, `tools/pushfold_ref`, `CMakeLists.txt` or
  `tests/CMakeLists.txt`.
- Anything merged after 95b2564 that writes a spot literal must use gs.spot/2 (`seats[]` with `range`,
  `committed`; no `players`, `ranges`, `in_hand`, `to_act`, numeric `ante`), and anything reading a solution
  header must expect `gs.sol/2`. `git grep -n 'gs\.spot/1\|"players"\|"ranges"'` finds leftovers.
- `gs::api::spot_key_v2` / `SpotKeyV2` / `kSpotKeyV2` are gone (now `_v3`), as are
  `src/spot/spot_key_v2.hpp`, `tools/schemas/validate_v2.py` and the CTest `gpusolver_schema_validate_v2`.
- Existing user files: `.ispot` (gs.spotdoc/1) and `.isol` (gs.sol/1) stop opening, with a message; the
  library index rebuilds on first open.

## 8. Fix round (review of ab5329e / 8bc7e95)

| # | Finding | What was done |
|---|---|---|
| 1 (major) | The Store merged suit-isomorphic spots: `spots` had one row per `spot_key`, and key version 3 is suit-canonical, so `list_json` / `get_json` answered one solution with the other's board and spot | `spots` rows are keyed by `spot_id` (SHA-256 hex of the normalized spot, exact identity); `spot_key` is an indexed grouping column (`spots_by_key`), `solutions.spot_id` references `spots`. The DDL's `user_version` is 2, so existing indexes rebuild once on open. gs.index.v1.sql comments, gui_contracts.md §4.6 and `tools/schemas/check_index.py` (two rows sharing a key) updated. Test `api_store_isomorphic_spots_and_old_files`: QsJh2h8d3c and QhJs2s8d3c share the key and the `spot:` group, and each keeps its own board, title and spot; removing one keeps the other's row |
| 2 | No tests for the index rebuild on another `meta.spot_key_v` and for a gs.sol/1 file in the library | Same test: an old `.isol` (version word 1) is a kFormat issue with "older version"; an index with `meta.spot_key_v = '1'`, then one with `user_version = 1`, is rebuilt on open (empty until the scan, then the same rows; `spot_key_v` back to 3). `gpusolver_tests` links `gpusolver_sqlite` to edit the index |
| 3 | A gs.spot/1 `.ispot` under Trees was indexed silently with a NULL key | `index_document` throws kFormat with `spot::kLegacySpotMessage` when `check()` says `legacy` (gs.spot/1, gs.spotdoc/1, or a gs.spotdoc/2 holding a gs.spot/1): a scan issue like an old `.isol`. Covered by the same test |
| 4 | A gs.spotdoc/1 crash-recovery copy failed on every launch | `AppModel::restore_recovery` deletes the copy when the restore fails with kFormat and `kLegacySpotFileMessage` (the app shows the message once); other failures keep it. Test in `app_model_recovery_and_favorites` |
| 5 | `sb` and `ante.amount` off the chip unit, and an ante mode without an amount, were accepted silently | Warnings (not errors: blinds and antes are display only for postflop-rooted spots, and the pot holds them) at `/game/sb` and `/game/ante/amount`; diagnostics.md and spot_v2.md §4 say so. Test in `spot_chip_unit_and_committed` |
| 6 | `nlhe_mccfr_stub` answered gs.spot/1 with kInvalidArgument | The stub's build throws `BuildError(kFormat, kLegacySpotMessage)` for gs.spot/1, gs.spotdoc/1 and a gs.spotdoc/2 holding a gs.spot/1; other schemas stay kInvalidArgument (`parse_mc_spot` unchanged). `api_mccfr_stub_facade` checks both |
| 7 (nit) | Stale gs.sol/1 and `spot_key_v2` references | cmake comments say gs.sol/2; e14_canon.md (banner plus the file and API rows), gui_contracts.md §4.11, gui.md and PLAN.md point at key version 3 and mark v1 / v2 as history |
| 8 (nit) | Stub solution files had no `spot_key` | The stub writes the key (`spot::spot_key`) when its spot checks |

Re-verification after the fix round (one run per configuration):

| Platform | What | Result |
|---|---|---|
| macOS (`build/mc0b`) | full ctest; `tools/schemas/validate.py` (jsonschema venv); the Store's dumped answers (`GS_STORE_DUMP_DIR`) against gs.store.v1.json | 54 / 54 passed; schema checks ok; 6 / 6 answers valid |
| macOS | GUI smoke (stub, real), stub gate, e2e real | all exit 0; smoke PASS (both); gate 168 PASS, 0 failures (incl. `legacy-open`); e2e real 17 PASS, 0 failures (load 2.8–5.0) |
| Linux arm64 (Docker gpusolver-gui:24.04, xvfb) | `ctest -R "gpusolver_app\|isolver"`, smoke, stub gate, e2e real, e2e stub | build clean (no warnings of ours); ctest 17 / 17 passed; smoke PASS; gate exit 0, 167 PASS, 0 failures (incl. `legacy-open`, `json-save`); e2e real and stub exit 0, 17 PASS each, 0 failures; CLI `check` of a gs.spot/1 exits 1 with the older-version message |
| Linux x86-64 + RTX 5070 (CUDA 13) | CUDA build, full ctest | build clean (0 warnings); 50 passed, 1 skipped (`gpusolver_schema_validate`: no jsonschema on the box), 0 failed |

The HU numerics are untouched by the fix round (no solver, writer or reader change; the stub header gains a
member), so the §5 comparison stands.

Merge notes for the fix round: the M1a branches touch none of these files. Indexes built by any earlier
build (user_version 1) rebuild once on first open. If the MC lane changes the `nlhe_mccfr_stub` build path,
keep the legacy check before `parse_mc_spot`.
