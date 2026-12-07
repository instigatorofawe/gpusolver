# MC0 results: MCCFR contracts, gs.spot/2, the stub (2026-12-07)

Package MC0 of docs/design/preflop_scope.md §8 (branch `mc/mc0-contracts`, from main `b5833c6`). Contracts
and test data only: no engine code, no migration of existing code from gs.spot/1 (that is MC0b, after the GUI
package U7 merges). Ran in parallel with MC1 (`mc/mc1-core-split`) and U7.

## 1. What was done

| Scope item (§8 row MC0, §7.3, §7.4) | Result | Files |
|---|---|---|
| MCCFR contract | docs/design/mccfr.md: engines, game model (true card removal), ES-MCCFR spec, rounds vs MCCFR iterations, Hogwild and deterministic modes, storage and checkpoint state, engine options, C1 and C8 addenda, the stub | `docs/design/mccfr.md` |
| gs.spot/2 (replaces gs.spot/1) | Contract with normative rule semantics; JSON Schemas for spots and spot documents; four goldens (HU postflop S3, 6-max 100bb, push/fold 6-max with antes, HU blueprint with role-keyed postflop trees); a validator that also rejects 34 broken variants | `docs/design/spot_v2.md`, `schemas/gs.spot.v2.json`, `schemas/gs.spotdoc.v2.json`, `schemas/examples/v2/`, `tools/schemas/validate_v2.py` |
| Rule semantics, executable | Reference interpreter (tree walk, counts, path vectors) | `tools/mccfr/rules_tree.py` |
| Tree-count goldens (§2.3) | 22 cases over four rule profiles: every number of §2.3 and of the second scoping enumerator, from gs.spot/2 rule lists, plus four semantics cases | `tests/fixtures/mccfr/tree_counts.json` |
| C4 addendum | Preflop paths, `gs.pathvectors/2`, five vector files | `docs/design/node_paths.md` §8, `tests/fixtures/path/preflop/` |
| C1 addendum | Code: `Capabilities::card_abstraction`, `Capabilities::sampled`, `ChanceView::cards_per_deal` (additive). Semantics for N seats in mccfr.md §7 | `include/gpusolver/api/types.hpp`, `tools/dump_fixtures/api_json.cpp` |
| C8 addendum | Rounds, statistical vs bitwise determinism, the autosave hook (MC6) | `docs/design/jobcore.md` §9, mccfr.md §8 |
| C9 addendum | gs.sol/2 header, `tree/v2` record layout, sections, save modes, reading rules; recommendation on HU | `docs/design/gsol_format.md` §8 |
| `nlhe_mccfr_stub` + C7 fixtures | Synthetic N-seat engine behind JobCore that builds the real public tree; internal ids `nlhe_mccfr_stub` and `nlhe_mccfr_fixtures`; ten seed files | `src/api/stub/mccfr_stub*.{hpp,cpp}`, `src/api/registry.cpp`, `tools/dump_fixtures/main.cpp` (`--mccfr`), `tests/fixtures/mccfr/api/`, `tests/fixtures/mccfr/README.md` |
| User decisions of 2026-12-07 | Recorded in preflop_scope.md §9.1, marked Decided; §1.3, §2.1, §5.3, §7.3, §7.4, §8 updated | `docs/design/preflop_scope.md` |
| MC0b | Migration package written into §8 (files, size, order, approach, risks) | `docs/design/preflop_scope.md` §8 |
| Pointers | gui_contracts.md §4.14 (summary for the GUI side), schemas/README.md §5 | |

Tests added: CTests `gpusolver_schema_validate_v2` (skips without `jsonschema`), `gpusolver_mccfr_tree_counts`,
`gpusolver_mccfr_path_vectors`, `gpusolver_mccfr_fixtures_reproduce`; C++ `api_mccfr_stub_position_names`,
`_tree_counts`, `_path_vectors`, `_rejects_other_spots`, `_facade` (`tests/api/test_mccfr_stub.cpp`).

## 2. Decisions and why

- **Seat order = postflop action order, button last (HU `[BB, SB]`).** One rule covers HU postflop (seat 0 =
  OOP, as today), preflop and full ring; blinds, the first preflop actor, `ip_vs_aggressor` and side-pot odd
  chips all follow from the index. Positions are derived names, so seat ids stay free labels.
- **Two spot shapes in one schema** (`start.street` preflop vs postflop) rather than two schemas: the HU
  engine's spots keep their sizes tree untouched (§6 of spot_v2.md is a field-by-field mapping), and
  `rules.postflop` reuses the same sizes tree with role-keyed entries.
- **Executable semantics.** The interpreter is the arbiter until the prose is fixed; MC3's compiler and the
  stub are tested against its goldens. Two independent scratch enumerators' numbers (§2.3: 522 / 1,125 / 49
  for 6-max, the 2-size and alt profiles, 2-10 seats) are reproduced from gs.spot/2 rule lists by both the
  interpreter and the C++ stub, which is the evidence that the rule layer can express the planned games.
- **Rounds.** JobCore's iteration counts rounds of `traversals_per_iteration` MCCFR iterations, so batch
  sizing, progress and targets work unchanged; `samples` counts traversals.
- **Spot key version 3.** Versions 1 and 2 already exist (2 is E14's canonical-board key), so gs.spot/2 keys
  are `3:<hex>`, with E14's board canonicalization kept for postflop-rooted spots.
- **The stub never reads gs.spot/1** (uses the vendored nlohmann json, `third_party/json`, as a private
  include of `gpusolver_api`), so MC0b can delete v1 without touching it. It is not listed by `engines()`,
  so the two tests that pin `engines().size() == 1` and `tests/fixtures/api/engines.json` stay; MC6 changes
  them with the registry table.
- **gs.sol: recommend one gs.sol/2 for every engine** (gsol_format.md §8.6 option B, about 0.25 cycle, best
  done inside MC0b): gs.sol/1 headers embed a gs.spot/1 spot, so deleting v1 spots leaves gs.sol/1 files
  unreadable or needing a hidden v1 parser.

## 3. Deviations from preflop_scope.md

| Plan | Now | Why |
|---|---|---|
| §7.3: extend the reserved `rules` kind in gs.spot/1, maxItems 10 | gs.spot/2, v1 deleted by MC0b | user decision #8 |
| §2.1 / §7.3 predicate names `seat_in`, `eff_stack_bb_*` | `seat`, `eff_bb_*`; added `position`, `level_lte`, `in_pot_after_lte` | shorter; positions are what profiles need |
| §7.4: HU keeps writing gs.sol/1 byte for byte | open, recommended to move to gs.sol/2 | follows from #8 |
| §7.4: header `game: "nlhe_full"` | `nlhe_preflop` / `nlhe_blueprint` (`hu_postflop` reserved) | a reader must know whether postflop sections exist |
| §7.4: push/fold path fixtures `pushfold_N{2,3,6}.json` | `tests/fixtures/path/preflop/` with 2-, 3- and 6-seat push/fold, HU 100bb and the short-BB case | own directory, so HU tests that glob `tests/fixtures/path/*.json` never see them; the extra cases cover limps, checks and incomplete all-ins |
| §7.4: `SaveMode::kPreflopOnly` | specified, added by MC6 | no engine saves yet; avoids an enum change in a contracts-only package |
| §8: MC0 0.75 cycle | as planned; MC0b added at 1.0 (+0.25 for the gs.sol fold) | the migration touches about 105 files |

## 4. Tests and results

| Platform | Build | Result |
|---|---|---|
| macOS (M4 Pro, `macos` preset, Ninja, `build/mc0`, -j4) | OK | full ctest: 29 tests, 100% passed (27 run, 2 schema validators skipped: no `jsonschema` in the system Python). Validators run directly with a scratch venv (jsonschema 4.26.0): `validate_v2.py` "all ok", `validate.py` ok |
| Linux box (Ryzen 7 9700X, RTX 5070, CUDA 13; `linux-clang-cuda`, -j16, `~/gpusolver/mc0`) | OK | full ctest: 30 tests, 100% passed, schema validators skipped (no `jsonschema`); `gpusolver_cuda_tests` 17.2 s. GPU idle before the run (0%, 108 MiB) |
| Linux arm64 Docker | not run | optional; the x86-64 Linux build covers the Linux code paths |

Other checks: `dump_fixtures` regenerates the HU seeds with exactly two one-line changes (`engines.json`:
`card_abstraction`, `sampled`; `chance_X_B18_C.json`: `cards_per_deal`), and the MCCFR seeds byte for byte
(the CTest). The stub's default spot logs "6 seats: 522 decision nodes, 1125 actions, 127 fold / 428 all-in
terminals, 49 flop roots", the §2.3 numbers; its memory estimate is 1,125 × 169 × 12 B = 2.28 MB.

## 5. Open questions for the user

1. **gs.sol for HU** (gsol_format.md §8.6): fold HU postflop solutions into gs.sol/2 and delete gs.sol/1
   (recommended, inside MC0b)? Either way existing `.isol` files stop opening once gs.spot/1 is gone, unless
   a hidden v1 reader is kept (option C, which contradicts #8).
2. **Rake structures:** `rake.cap_tiers` is reserved; its semantics (tiers by players dealt or by players
   who saw the flop, interaction with `cap`) are fixed when you supply the reference structures.
3. **Position names** for 7-10 seats: UTG, UTG+1, …, LJ, HJ, CO, BTN (spot_v2.md §3), and HU `BB`, `SB`
   (with `BTN` as an alias of the SB). Fine, or do you prefer another convention (e.g. MP, EP)?
4. **SB open size:** the first 6-max profile keeps §2.2's SB raise of 3bb (the others open 2.5bb), as "matches
   §2.2" implies. Confirm.
5. Still open from §9.1: #1 (strict cap vs 3-way, after M2), #4 (size variants), #6 (targets), #9 (postflop
   grammar), #11 (browser, after M2), #14 (database seam), and the remaining parts of #10 and #12.

## 6. Merge notes

- Five commits on `mc/mc0-contracts`; nothing outside the files of §1 changed. Not pushed, not merged.
- **Shared files:** `include/gpusolver/api/types.hpp` (three fields, additive), `tools/dump_fixtures/{main,api_json}.cpp`,
  `src/api/registry.cpp` (two internal factory ids), `cmake/GpusolverAPI.cmake` (stub sources, a private
  include of `third_party/json`, four CTests), `tests/api/CMakeLists.txt`. MC1 (core split) also edits CMake:
  whichever merges second moves the stub sources and the include into the new layout.
- **Fixtures:** if U7 or another package regenerates `tests/fixtures/api/` before this merges, rerun
  `dump_fixtures` after the merge (the two new keys appear in `engines.json` and every `chance_*.json`); if
  U7 adds C1 fields, rerun `dump_fixtures --mccfr tests/fixtures/mccfr/api` too.
- **Order afterwards:** MC0b after U7 (and MC1); MC3 can start at once against the goldens; MC7 can start on
  the stub when S2 constraints allow.
