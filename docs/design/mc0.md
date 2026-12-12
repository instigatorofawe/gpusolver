# MC0 results: MCCFR contracts, gs.spot/2, the stub (2026-12-07)

Package MC0 of docs/design/preflop_scope.md §8 (branch `mc/mc0-contracts`, from main `b5833c6`). Contracts
and test data only: no engine code, no migration of existing code from gs.spot/1 (that is MC0b, after the GUI
package U7 merges). Ran in parallel with MC1 (`mc/mc1-core-split`) and U7.

## 1. What was done

| Scope item (§8 row MC0, §7.3, §7.4) | Result | Files |
|---|---|---|
| MCCFR contract | docs/design/mccfr.md: engines, game model (true card removal), ES-MCCFR spec, rounds vs MCCFR iterations, Hogwild and deterministic modes, storage and checkpoint state, engine options, C1 and C8 addenda, the stub | `docs/design/mccfr.md` |
| gs.spot/2 (replaces gs.spot/1) | Contract with normative rule semantics; JSON Schemas for spots and spot documents; four goldens (HU postflop S3, 6-max 100bb, push/fold 6-max with antes, HU blueprint with role-keyed postflop trees); a validator that also rejects 34 broken variants | `docs/design/spot_v2.md`, `schemas/gs.spot.v2.json`, `schemas/gs.spotdoc.v2.json`, `schemas/examples/v2/`, `tools/schemas/validate_v2.py` (42 broken variants after §7) |
| Rule semantics, executable | Reference interpreter (tree walk, counts, path vectors) | `tools/mccfr/rules_tree.py` |
| Tree-count goldens (§2.3) | 22 cases over four rule profiles: every number of §2.3 and of the second scoping enumerator, from gs.spot/2 rule lists, plus four semantics cases (31 cases over five profiles after the fix round, §7) | `tests/fixtures/mccfr/tree_counts.json` |
| C4 addendum | Preflop paths, `gs.pathvectors/2`, five vector files (seven after §7) | `docs/design/node_paths.md` §8, `tests/fixtures/path/preflop/` |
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
- **gs.sol: one gs.sol/2 for every engine** (gsol_format.md §8.6 option B, about 0.25 cycle, inside MC0b;
  recommended here, decided by the user on 2026-12-07, §8): gs.sol/1 headers embed a gs.spot/1 spot, so deleting v1 spots leaves gs.sol/1 files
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
   (recommended, inside MC0b)? **Decided: option B (§8).** Either way existing `.isol` files stop opening once gs.spot/1 is gone, unless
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

- Five commits on `mc/mc0-contracts`; nothing outside the files of §1 changed. Not pushed, not merged at the time (merged to main 2026-12-07 as 67f172fb).
- **Shared files:** `include/gpusolver/api/types.hpp` (three fields, additive), `tools/dump_fixtures/{main,api_json}.cpp`,
  `src/api/registry.cpp` (two internal factory ids), `cmake/GpusolverAPI.cmake` (stub sources, a private
  include of `third_party/json`, four CTests), `tests/api/CMakeLists.txt`. MC1 (core split) also edits CMake:
  whichever merges second moves the stub sources and the include into the new layout.
- **Fixtures:** if U7 or another package regenerates `tests/fixtures/api/` before this merges, rerun
  `dump_fixtures` after the merge (the two new keys appear in `engines.json` and every `chance_*.json`); if
  U7 adds C1 fields, rerun `dump_fixtures --mccfr tests/fixtures/mccfr/api` too.
- **Order afterwards:** MC0b after U7 (and MC1); MC3 can start at once against the goldens; MC7 can start on
  the stub when S2 constraints allow.

## 7. Fix round (review of `25160ea`, 2026-12-07)

The review found no blockers and four major findings, three of them in the rule semantics MC3 must match.
Each finding was first reproduced against the code. While fixing findings 1 and 2 a third hole of the same
kind turned up: in the plain v1 profile with a 2bb CO (UTG opens, HJ calls), the CO could call all-in and
UTG and HJ reached a 3-way flop with a side pot (`R250/C/C/F/F/F`). Three commits: `09af1a2` (rule layer),
`38fa1ec` (schemas, stub), `8f581dc` (contract text).

### 7.1 Per finding

| # | Finding | Done |
|---|---|---|
| 1 | BB check into a 3-way limped pot | Fixed. spot_v2.md §5.3 rule 4: a limp, or a check by a seat not yet counted, at level 0 counts every other live seat that has matched the bet and can still check (the BB; the SB too when sb = bb, which the fuzz found) as in. The second limp is not offered; an **iso-raise stays legal**, where the review proposed capping the whole decision to fold or all-in: §2.1 counts the BB only once it checks, and an iso-raise leads to a heads-up pot through the cap anyway. A rule-4 removal leaves fold available (rule 7). Golden profile `limps` (every position may limp), cases `limps_3_100bb`, `limps_6_100bb`. The interpreter's `--counts` / `--paths` print a `/tree` diagnostic instead of a traceback; spot_v2.md §8 says check_spot reports it, never throws |
| 2 | Seats all-in from a blind or ante not counted | Fixed. `in_pot` counts live all-in seats. The bet to call stays the full big blind when the BB is short (spot_v2.md §5.1), and a call never puts in more than another live seat can match (HU against a 0.6bb BB the SB calls 60). Cases `v1_3_bb_1bb`, `v1_3_bb_short`, `v1_2_bb_short`, `v1_3_ante_allin`, `v1_3_bb_ante_short` |
| – | Short all-in call behind an open and a call (found here) | Fixed. Rule 6: a capped all-in call is legal only if at most one other live seat that has matched the bet keeps chips behind. Rule 5 (the old rule 4) also covers checks and ignores seats that cannot keep chips after matching the bet. Case `v1_6_short_co` |
| 3 | Sequential conditional draws are not exact | Fixed in mccfr.md §2.2: rejection sampling is the reference; sequential dealing only for full equal-weight ranges (a partial shuffle) or with exact conditional marginals; the review's counter-example is quoted |
| 4 | MC0b missing from the dependency graph | Fixed in preflop_scope.md §8: MC0b in MC6's and MC7's Depends; M1 ≈ 3.25 critical path plus any wait for U7 (MC0 → MC0b → MC6); M3 ≈ 5.75; MC2, MC3 and MC4 need neither U7 nor MC0b, so the Monte Carlo lanes start now |
| 5 | `facing` for covering all-ins | Fixed: `facing = allin` is set by the all-in action (`A<to>`), also when the covering stack keeps chips. Case `limps_3_covering_jam` (its counts differ from the old reading: 112 vs 110 actions) |
| 6 | Rule 4 (now 5) restricts whoever acts first | Not changed: a user decision, recorded as preflop_scope.md §9.1 #15. The alternative (forbid the call only if another live seat with chips has already matched) also passes the random-profile check and changes only golden `v1_3_short_bb` of the 31 |
| 7 | Round / batch / epoch alignment | Fixed in mccfr.md §4 and §6: E and P multiples of T, T a multiple of b in deterministic mode, validated at build; defaults E = T without flop roots, 64 T otherwise; P = T |
| 8 | No formula for `avg_pos_regret_mbb` | Fixed in mccfr.md §7: per seat, Σ over infosets of max_a R⁺, divided by the discounted iteration weight W, × 1000 / bb |
| 9 | gs.sol/2 offset, sizes, MC0c | Fixed: u64 first-value offset in values (record 32 + 4N bytes); bucket section ≈ 0.20 GB (scope §7.4 too, Full ≈ 1.2 GB); the HU fold is part of MC0b |
| 10 | gs.spotdoc/2 not engine-aware | Fixed: `preflop_only` added; `engine_id` and `target_metric` defaults removed and described per spot shape and engine (spot_v2.md §9) |
| 11 | Schema vs stub gaps | Fixed: integer chips for preflop-rooted spots, no `committed` there, positive sizes in the schema and the interpreter (as the stub) |
| 12 | `cap_tiers` description | Fixed: ascending tiers, the last matching tier applies (schema and spot_v2.md §4) |
| 13 | Flop `D` step order | Fixed in node_paths.md §8: descending card order, readers accept any order, writers emit the sorted form |
| 14 | MC0b file list | Fixed: re-derived from both greps (104 files); `tools/isolver/cmd_info.cpp` and `tests/api/test_paths.cpp` added |
| 15 | Deterministic mode by string find | Fixed: the stub parses `engine_json` (invalid JSON or a non-object is `kInvalidArgument`) |
| 16 | `float s[64]` and unbounded `raise` | Fixed: vectors in the stub; `raise` maxItems 8 (gs.sol/2's u8 child count noted) |
| 17 | MC0 marked Done | Fixed: "written and reviewed; done when merged" |
| 18 | mccfr.md wording | Fixed: random numbers vs sampled actions under Hogwild; push/fold detected as a tree without flop roots; the Philox counter layout |
| 19 | spot_v2.md §4 ranges | Fixed: infosets are always the 169 classes; weights only change dealing |
| 20 | Merge risk | No change needed: already in §6. The MCCFR `engines.json` seed was regenerated in this round (options schema text) |

### 7.2 Tests

| Platform | Result |
|---|---|
| macOS (`build/mc0`, -j4) | full ctest 30/30 passed (2 schema validators skipped: no `jsonschema` in the system Python), new `gpusolver_mccfr_rules_fuzz` 1.4 s. Validators run with the jsonschema 4.26 venv: `validate_v2.py` all ok (4 examples, 31 golden cases, 7 path-vector spots, 6 good variants; 42 broken variants rejected), `validate.py` ok |
| Linux box (`linux-clang-cuda`, -j16, `~/gpusolver/mc0`) | HEAD `8f581dc` synced and rebuilt; full ctest 31/31 passed (validators skipped), `gpusolver_cuda_tests` 17.3 s; GPU idle before (0 %, 108 MiB) |

Other checks: the 22 original goldens and 5 path vectors are unchanged (the fix changes no tree the review
had pinned; the three example spots still give 522 / 1,125 / 49, 14 / 39 / 7 and 62 / 124). The interpreter's
`--fuzz` (random 2-6 seat profiles, stacks 0.1-200bb, sb up to bb, antes that put seats all-in, cap 2 or 3)
passed 50,000 spots with no multiway flop and no empty decision; the C++ stub reproduced the interpreter node
for node on 2,400 random spots (path vectors written to the fixture directory temporarily, then deleted).
`dump_fixtures --mccfr` regenerates the MCCFR seeds byte for byte except `engines.json` (committed). No solver,
bench or HU code changed, so no bench gate was run.

### 7.3 Open questions added for the user

1. **preflop_scope.md §9.1 #15:** after a short all-in, restrict the first deep stack to act (today) or the
   later one (the alternative)? **Decided: the later one (§8).**
2. **Iso-raises over a limper:** kept legal (rule 4 removes only the second limp). The review's reading would
   leave every later seat only fold or all-in once someone limps. Say if you prefer that. **Moot: no open
   limping (§8).**

### 7.4 Merge notes (additions to §6)

- Nine commits on `mc/mc0-contracts`; merged to main 2026-12-07 (67f172fb).
- MC3 builds against `tree_counts.json` (31 cases, profile `limps` included), the 7 path vectors and the
  CTest `gpusolver_mccfr_rules_fuzz`, which its compiler should also pass (rules 1-7 of spot_v2.md §5.3).
- If the user picks the §9.1 #15 alternative, `v1_3_short_bb` and its path vector are regenerated (the
  case's expected counts from `rules_tree.py --spot` and `--counts`, the vector with `--case-paths`), and the
  stub's `passive_ok` changes with the interpreter's.

## 8. User decisions (2026-12-07, after the fix round)

Applied on `mc/int-mc0-mc1` (main + MC1 + MC0). Verified as in §7.2: the interpreter reproduces all 34
tree-count goldens and the 7 path vectors, the 50,000-spot fuzz passes, and the C++ stub matches the
interpreter node for node on 3,000 random spots (906 with open limps on, 992 with cap 3); §8.4 has the tests.

| # | Decision | Done |
|---|---|---|
| §9.1 #15 | When a short all-in leaves two deep stacks, the **later** player is restricted: a capped call that keeps chips is forbidden only if another live seat with chips has already matched the current bet | spot_v2.md §5.3 rule 5, `rules_tree.py`, the stub. Golden `v1_3_short_bb` and its path vector regenerated: BTN may now call the 3.5bb jam; the SB may then only fold (its all-in would be a re-raise, which the incomplete raise does not reopen to it). 21 → 22 decision nodes, 48 → 50 actions, 11 → 12 all-in terminals. No other golden changed |
| §9.1 #16 | **No open limping.** The only limp is the SB completing when folded to; the BB may then check or raise; non-blind seats cannot open-limp and nobody over-limps. Later clarification: "We will want to support arbitrary trees later but for our test cases we will keep it simple" | A setting, not a structural change: `tree.open_limps` (boolean, default false) in the schema, the interpreter and the stub; spot_v2.md §5.3 rule 4a. A limp is a level-0 call or check by a non-BB seat after which it and another live seat keep chips; short all-in calls are not limps and stay available. The level-0 counting stays as rule 4b (general machinery for `open_limps: true`), as do `limpers_gte`, `facing: limp` and per-caller sizes: nothing was removed. The iso-raise question (§7.3 #2) is moot. Arbitrary trees (open limps, multiway postflop via `max_postflop_players`) are recorded as a later goal (spot_v2.md §5.8, preflop_scope.md §2.1) |
| gsol_format.md §8.6 | **Option B:** one gs.sol/2 for every engine; HU solutions move to gs.sol/2 in MC0b (+0.25 cycle); gs.sol/1 reading is deleted with gs.spot/1 | gsol_format.md §8 and §8.6, preflop_scope.md §7.4, §8 (MC0b row), §9.1 #8, gui_contracts.md §4.14 |

### 8.1 Goldens

| Change | Cases |
|---|---|
| Regenerated (decision #15) | `v1_3_short_bb` (counts and path vector) |
| Moved behind `open_limps: true`, counts unchanged | profile `limps`: `limps_3_100bb`, `limps_6_100bb`, `limps_3_covering_jam` (its path vector changes only in the embedded spot) |
| Added (default, open limps off) | profile `limps_off` (the `limps` rules without the flag): `limps_off_3_100bb` (36 decision nodes vs 52 with limps), `limps_off_6_100bb` (521 vs 773), `limps_off_4_short_co` (a 0.6bb CO calls all-in; BTN may not limp behind it, the SB may not complete) |
| Removed | none |

31 → 34 cases, six profiles; 7 path vectors. Every other golden is unchanged: the default profiles (`v1`,
`v1_2sizes`, `alt`, `pushfold`) never offered an open limp, so §2.3's numbers (522 / 1,125 / 49 for 6-max)
stand.

### 8.2 Rules kept and why

- **Rule 4b** (a level-0 limp or check counts the seats that can still check): kept as general machinery.
  With open limps off it never binds on the SB's completion, but it is not dead: in the fuzz it still
  removes level-0 all-in calls and calls nobody can follow when seats are all in from blinds or antes
  (cases that cannot reach a flop). Narrowing it to limps and checks would be more permissive and changes
  none of the 34 goldens (tried, fuzz clean); not done, since no decision asks for it (§8.3).
- **`limpers_gte`, `facing: limp`, `+Mbb/caller`:** kept. `facing: limp` is what the BB faces after the SB
  completes; the other two address open limps and squeezes (cap 3).
- **Rules 1, 5, 6** depend on `max_postflop_players`, which stays a setting (2 by default, 3 reserved for
  MC14; the fuzz checks both).

### 8.3 Left open

- Rule 4b's over-restriction of level-0 all-in calls with seats already all in (above): a candidate
  relaxation for MC3, not a user decision. **Done in MC3** (mc3.md §3): rule 4b now applies to limps and
  checks only; no golden changed, new case `pushfold_3_short_sb_btn`. With open limps on, this reading
  stays (the user's decision of 2026-12-07 on mc3.md open question 1: the hybrid, mc3.md §3).
- The remaining questions of §5 (2-5) and of preflop_scope.md §9.1 (#1, #4, #6, #9, #11, #14, parts of #10
  and #12).

### 8.4 Tests

| Platform | Result |
|---|---|
| macOS (M4 Pro, `macos` preset, Ninja, `build/mcint`, -j4, Python from a jsonschema 4.26 venv) | full ctest 42/42 passed, none skipped: `validate_v2.py` all ok (43 broken variants rejected, `open_limps: true` accepted), `validate.py` ok, `gpusolver_mccfr_tree_counts` 34/34, path vectors 7/7, fuzz, MCCFR seeds reproduce byte for byte (default spot unchanged), C++ stub tests (`api_mccfr_stub_profile_errors` now covers open limps off and on) |
| Interpreter | `--fuzz 1 50000`: 50,000 random spots (open limps on in about 30 %, caps 2 and 3), no multiway flop, no empty decision, and with open limps off no limp but the SB's completion and no limped flop beyond the blinds. With rule 4a disabled the same check fails on 496 of 2,000 spots |
| Stub vs interpreter | 3,000 random spots (seed 7, up to 1,500 nodes) written as path vectors to the fixture directory temporarily: `api_mccfr_stub_path_vectors` matched every node (kind, pot, commitments, stacks, actor, action tokens); a tampered vector fails it |
| Linux box | not run: the changes are a few lines of portable C++ in the stub and its test |
