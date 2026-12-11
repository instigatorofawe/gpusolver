# PL3r: pot-limit rule compiler (MC3 extension)

Package PL3r of the PLO roadmap (plo_scope.md §8.2; contracts plo.md §2.1, §5.1-§5.3, §7; plo_scope.md §2.1,
§2.3, §2.6). Branch `pl/pl3r` from main `4f6b00e4`. PL3 made every postflop builder pot-limit aware and left
the preflop rule compiler (MC3, `gs_mccfr_rules`) no-limit only, refusing `game.limit: "pl"` in
`parse_rules_spot` (pl3.md §3, §6 deviation 7). PL3r makes the rule layer pot-limit aware: the interpreter
(`tools/mccfr/rules_tree.py`, the arbiter of the rule semantics, spot_v2.md §5), the C++ compiler, the fuzz
and the goldens. PL8 (MCCFR variant plumbing) builds its PLO preflop game on the trees this package compiles.

Status: **done on branch `pl/pl3r`, not merged** (2026-12-10). Design §1-§8, results §9.

## 1. Scope

| In | Out (who) |
|---|---|
| `game.limit` and `game.variant` read by the rule layer (`RulesSpot.limit`, `RulesSpot.variant`); the limit's default by variant (plo.md §2.1) | the engines that solve pot-limit preflop trees (PL8); until then `check_preflop` (nlhe_mccfr, pushfold_exact) refuses them (§5) |
| the pot-limit raise maximum in the interpreter and the compiler (§2) | the schema's `game.variant` enum (`plo4` …: the variant packages; the rule layer accepts the names already) |
| the cap vocabulary: `allow` gains `"max"`; the built-in cap (rule 1) and rule 7 offer the maximum, which is an all-in only where pot-limit allows it (§3) | a new cap setting ("third entrant folds"; §3.2, decision for the user) |
| clamping of rule sizes above the maximum, with the plo.md §5.3 warning `/tree/preflop/<r>/raise/<j>` (§4) | normalization of pot-limit preflop spots (written by PL8 with its engine; §5) |
| `max_postflop_players` 2 and 3 under pot-limit, goldens for both (the compiler keeps accepting 2-10; the schema keeps 3) | multiway postflop under pot-limit beyond MC14's three seats |
| PLO preflop goldens (plo_scope.md §2.6, plo.md §7 ladder), path vectors, fuzz and the node-for-node compiler-interpreter diff under pot-limit | |
| no-limit trees bit for bit unchanged (every golden, path vector, fingerprint) | |

## 2. The raise maximum

plo.md §5.1: call, then raise by the pot after the call. With `cur` the current bet (spot_v2.md §5.1: at least
the big blind), `pot` every commitment plus the antes, and `commit[p]` the actor's street commitment:

    pl_max(p) = cur + pot + (cur − commit[p])                     (street bet-to)
    cap_to(p) = min(pl_max(p), eff_allin(p))

Under no-limit `pl_max` is unbounded, so `cap_to` is the effective all-in and every no-limit code path computes
what it did before. The formula reproduces the pinned ladder (plo_scope.md §2.1, plo.md §7): with 10 chips per
big blind, 6-max, no ante, an unopened pot of 15: open `R35`; against a 35 open the BB (10 in) 3-bets to
`35 + 50 + 25 = 110`, a seat with nothing in to `35 + 50 + 35 = 120`; the 4-bet over 110 (opener 35 in, SB
folded) is `110 + 150 + 75 = 335`; the 5-bet is `335 + 450 + 225 = 1,010 > 1,000`, so the all-in `A1000`.

Antes are dead money in the pot (spot_v2.md §4), so they raise the maximum. A short big blind keeps the bet to
call at the full big blind (spot_v2.md §5.1); the maximum uses the chips actually in the pot plus that call.

## 3. The cap vocabulary

### 3.1 `max` and `allin`

`allow` gains `"max"`: the largest legal raise. It is the same action kind as `"allin"` (one `AllowBit`,
`kAllowAllIn`): under no-limit both are the all-in; under pot-limit both are `cap_to`. The action it produces:

* `eff_allin ≤ pl_max`: the all-in, token `A<to>` (amount = the effective all-in), as under no-limit. Facing it
  is `facing: "allin"`.
* otherwise a raise to the pot-limit maximum, token `R<pl_max>`, ordered with the sized raises (it is the
  largest) and merged with a sized raise of the same amount. Facing it is `facing: "raise"`.

The degraded forms are unchanged: an allowed `max` / `allin` that does not exceed the current bet, or one by a
seat for which betting is not reopened, is the call.

**Decided (PL3r):** both spellings are kept and mean the same in both limits (as `a` / `max` in the size grammar,
plo.md §5.2). A rule that writes `"allin"` under pot-limit gets an info at `/tree/preflop/<r>/allow/<i>` ("plays
as the pot-limit maximum; an all-in only where the stack is at most it"), the preflop twin of PL3's `a` info.
Normalization (no-limit) writes the bit as `"allin"`, so no existing spot key changes; a pot-limit spot will
write `"max"` (PL8, §5).

### 3.2 The cap (rule 1) and rule 7

Rule 1 (`in_pot_after > max_postflop_players`) offers fold, check and **the maximum** (plo.md §5.2: "the rules'
cap uses max"); rule 7 (rules 4-6 removed the check) offers the maximum too. Under no-limit that is the all-in,
so nothing changes. Under pot-limit a capped seat may fold or pot-raise (squeeze); the seats it passes are then
capped themselves (they may fold or re-pot, and call only as the degraded all-in call of rules 5-6), so flop
roots still have at most `max_postflop_players` live seats: the fuzz (§7) checks this on every node.

The other reading, "fold, check, and the all-in only where legal" (in effect: a third entrant folds), is what
plo_scope.md §2.6 calls the cap-2 bring-up profile. It is not the contract, and it would delete every squeeze
at 100bb. **Decision for the user:** keep "max" (the contract, implemented), or add a cap setting later
(e.g. `tree.cap_action: "max" | "fold"`). Measured on the `plo_pot` profile (§6): cap 2 gives 945 decision
nodes with "max" against 112 with "fold"; cap 3 gives 2,919 against 1,253.

## 4. Rule sizes under pot-limit

spot_v2.md §5.4 computes a raise-to `t = max(round(size), min_to)` and drops it when `t ≥ eff_allin` ("the
all-in, if allowed, covers it"). Under pot-limit:

* if `pl_max < eff_allin`: `t = min(t, pl_max)`, a raise to the maximum (merged with an equal size or the
  `max` action); a size above the maximum is never dropped, because the all-in is not legal there.
* else (the all-in is legal): as no-limit, `t ≥ eff_allin` is dropped.

`min_to > pl_max` cannot happen with real blinds (the pot holds at least the bet faced), but if it did the cap
wins, as PL3's deviation 4.

**Diagnostic** (plo.md §5.3): a size whose own amount (`round(size)`, before the min-raise) is above `pl_max`
at some decision gets one warning at `/tree/preflop/<r>/raise/<j>`: "above the pot-limit maximum at N decisions
(first at <path>); it plays as the maximum there". The compiler emits it (the condition depends on the node);
the interpreter does not report diagnostics other than its two tree errors and is not changed for it.

## 5. Spot layer and engines

* `parse_rules_spot` (rules.cpp): `game.variant` is read (`nlhe`, `plo4`, `plo5`, `plo6`; absent = `nlhe`; any
  other value is an error at `/game/variant`, where it was ignored before); `game.limit` `nl` | `pl`, absent =
  the variant's default (`nlhe` → `nl`, `plo*` → `pl`), `fl` reserved and refused, other values refused, at
  `/game/limit`. `validate()` adds the deck's seat limit at `/seats` (plo.md §2.3: PLO5 ≤ 9, PLO6 ≤ 7 seats;
  the rule layer's 10 covers hold'em and PLO4). The PL3 refusal goes.
* `RulesSpot` gains `variant` (canonical name) and `limit` (`rules::Limit`, a std-only enum: the rule layer's
  headers may include the standard library only, so it does not use `gs::BetLimit`; the names match).
* `check_preflop` (src/spot/spot.cpp; the check of nlhe_mccfr and pushfold_exact) keeps the compile
  diagnostics (so a rules editor sees the pot-limit warnings) and then refuses, before ranges and
  normalization: `game.variant` other than `nlhe` at `/game/variant` ("the preflop engines support \"nlhe\"
  only"), `game.limit` `pl` at `/game/limit` ("pot-limit preflop spots compile, but no preflop engine solves
  them yet"). **Decided (PL3r), conservative:** the engines' postflop projection (`postflop_root_spot`), the
  MC10 / MC11c / MC14 postflop trees and tree/v2 (169 classes) are PL8's plumbing; accepting the spot before
  they carry the limit would solve a pot-limit preflop over no-limit postflop trees. PL8 lifts the refusal and
  writes the pot-limit normalization (`game.limit`, `allow` `"max"`).
* Schema (`schemas/gs.spot.v2.json`): `allow` items gain `"max"`; the descriptions of `allow` and
  `max_postflop_players` name the pot-limit meaning. `game.variant` is unchanged (§1).
* spot_v2.md §5.3 (rule 1, rule 7), §5.4 (actions, sizes) and §8 (the two new rows) describe the pot-limit
  meaning; plo.md §5.2, §5.3 and §7 point here.

## 6. Goldens

`tests/fixtures/mccfr/tree_counts.json` gains a case-level `game` object merged over the file's game (so a case
can set `limit: "pl"`) and a case-level `max_postflop_players` overriding the profile's; `case_spot` in
`rules_tree.py`, `rules_testing.cpp` and `tests/api/test_mccfr_stub.cpp` honour both. Existing cases have
neither, so their spots are byte-identical. New profiles (bb = 100 chips, blinds 0.5 / 1):

* `plo_pot` (plo_scope.md §2.6, "pot raises only, SB may complete"): one rule, `allow [fold, check, call,
  max]`. With open limps off the non-blind seats can only fold or pot-raise unopened, the SB completes when
  folded to, the BB checks or pot-raises.
* `plo_menu`: a sized menu that exercises the clamp: open 2.5bb or max, SB 3bb / complete / max, BB over a limp
  3x or max, 3-bet 3x or max, 4-bet 4x (above the pot: clamped, merged with max), then fold / call / max.

Cases (game `limit: "pl"`, variant `nlhe`: the rule layer has no cards, so their node counts (decisions,
actions, terminals, flop roots) are the PLO4 trees' too; a unit test checks that `variant: "plo4"` without a
limit compiles the same tree). Their `infosets` / `infoset_actions` are not: like every case in the file they
are decision nodes / actions × 169 hold'em classes (the fixture's description); a PLO4 table has × 16,432
(plo_scope.md §5.5), which is PL8's to count:

| Case | Check | Unit |
|---|---|---|
| `plo_pot_2_100bb` | hand-counted (plo_scope.md §2.6, §5.5 "HU PLO"): 12 decision nodes, 33 actions, 9 flop roots, 2 all-in terminals, 11 fold terminals; ladder 3 / 9 / 27 / 81 / all-in | nodes |
| `plo_pot_2_30bb` | hand-counted: the ladder stops at 27, then all-in at 30 | nodes |
| `plo_pot_6_100bb`, `plo_pot_6_100bb_cap3` | interpreter = compiler (two implementations) | nodes |
| `plo_pot_6_10bb` | short stacks: the all-in is legal from the first re-raise | nodes |
| `plo_menu_2_100bb`, `plo_menu_6_100bb`, `plo_menu_6_100bb_cap3` | interpreter = compiler | nodes |
| `plo_pot_6_100bb_ante` | antes raise the maximum (each 0.1bb) | nodes |

The scout's 6-max counts in plo_scope.md §2.6 (126 / 1,400 / 26,396 decision nodes for caps 2 / 3 / none) came
from a scratch script (`preflop_pl.py`) that is not in the repository and are **not** goldens: its cap rule was
"third entrant folds" (§3.2), and even without a cap its count (26,396) differs from ours (24,661) for reasons
the script would have to show. The HU tree, which needs no cap, matches exactly.

Path vectors: `tests/fixtures/path/preflop/plo_pot_2_100bb.json` (every node: path, pot, commitments, stacks,
actions), generated by `rules_tree.py --case-paths`, checked by the interpreter, the compiler and the stub.

Unit tests (C++, `gpusolver_tests pl3r`):

| Test | Checks |
|---|---|
| `pl3r_pot_limit_max` | the formula on hand-made states: open, 3-bet BB / IP, 4-bet, 5-bet all-in; antes; a short big blind |
| `pl3r_ladder_6max` | plo.md §7 ladder by `walk()`: `F/F/F/R35`… with bb 10: `R35`, BB `R110`, IP `R120`, `R335`, `A1000` |
| `pl3r_hu_pot_tree` | every path of the HU pot tree against the hand list |
| `pl3r_max_and_allin_alias` | `max` = `allin` in both limits (identical trees); NL `max` = NL `allin` = the NL golden |
| `pl3r_size_clamp_and_warning` | a 4x 4-bet plays as the maximum and merges with `max`; the warning's pointer and count; no warning under no-limit; a size at or above the all-in where the all-in is legal is dropped as under no-limit |
| `pl3r_cap_offers_the_max` | rule 1 and rule 7 offer `R<pl_max>` (not the all-in) at 100bb, the all-in at 10bb |
| `pl3r_limit_and_variant_parse` | default by variant, `fl` / unknown refused, unknown variant refused, PLO5 / PLO6 seat limits, the `allin` info under `pl` and none under `nl` |
| `pl3r_nl_equivalence` | PV1 for the preflop: every no-limit golden case and 2,000 fuzz spots compiled under `pl`; whenever no edge of the no-limit tree exceeds the pot-limit maximum, the pot-limit tree is the same tree node for node (and otherwise it differs) |
| `pl3r_fuzz_properties` | the property fuzz in-process: 1,000 pot-limit spots (2-6 seats, caps 2-3) pass `check_properties`; `pot_limit_pct` 0 leaves the no-limit stream unchanged |

The engine refusal is in `spot_pl3_refusals` (`tests/api/test_spot_pl3.cpp`, extended): `check_preflop`
refuses `pl` at `/game/limit` and `plo4` at `/game/variant`, after the compile diagnostics; `nl` still checks.

## 7. Fuzz and diff

* C++ property fuzz (`mccfr_rules --fuzz SEED N SEATS CAP [PL_PCT]`): `FuzzOptions::pot_limit_pct` draws the
  limit and the `max` spelling after every existing draw and only when it is above 0, so the existing seeds give
  the same spots. `check_properties` adds: a raise is at most `pl_max`, an all-in appears only when
  `eff_allin ≤ pl_max`, and under pot-limit `max` never yields an all-in above the maximum. New CTest
  `gpusolver_mccfr_rules_fuzz_cpp_pl` (5,000 spots, all pot-limit, 2-10 seats, caps 2-5).
* Compiler vs interpreter (`compiler_diff.py --pl-pct P`): a separate random stream turns P % of the spots
  pot-limit (and spells half their `allin` as `max`), so the existing CTests' spots do not change. New CTest
  `gpusolver_mccfr_compiler_diff_pl` (1,500 spots, 100 % pot-limit, a third from the wide generator, at most
  4,000 nodes each).
* Interpreter fuzz (`rules_tree.py --fuzz SEED N [--pl]`): new CTest `gpusolver_mccfr_rules_fuzz_pl`.

## 8. Gates

| Gate | Threshold |
|---|---|
| No-limit unchanged | all 39 existing golden cases and 8 path vectors pass unchanged in the interpreter, the compiler and the stub; the 6-max v1 tree/v2 fingerprint stays `e915a633469c2ef3`; `mccfr_rules --batch` on 20,000 no-limit fuzz spots (both generators) gives byte-identical output to the base commit's binary |
| Pot-limit goldens | every new case equal in interpreter, compiler and stub; the hand-counted cases equal the hand counts |
| Properties | C++ fuzz 0 failures on 5,000 pot-limit spots (CTest) and on 200,000 in one longer run (≤ 15 min) |
| Compiler = interpreter | 0 mismatches on 1,500 pot-limit spots (CTest) and on 3 × 10,000 in one longer run |
| PV1 (preflop) | `pl3r_nl_equivalence`: 0 differences where the no-limit tree stays within the maximum |
| Suite | full ctest on the box (linux-clang) passes; no GUI or Metal source changes, so the Mac runs the rule tests only |

## 9. Results

### 9.1 What was built

| Item | Files |
|---|---|
| `Limit`, `RulesSpot.variant` / `.limit`, `variant_hole_cards`, `deck_seat_limit`, `pot_limit_max` | `include/gpusolver/mccfr/rules.hpp` |
| Parser: `game.variant`, `game.limit` (default by variant, `fl` reserved), `allow` `"max"`, the `allin` info; `validate()`: unknown variant, the deck's seat limit; the PL3 refusal removed | `src/mccfr/rules.cpp` |
| Compiler: `pl_max`, the clamp, the maximum as `R<pl_max>` below the effective all-in, the clamp warning | `src/mccfr/rule_compiler.cpp` |
| Interpreter (the arbiter): the same three changes; `--fuzz … --pl` with the pot-limit property | `tools/mccfr/rules_tree.py` |
| Fuzz and diff: `FuzzOptions::pot_limit_pct`, pot-limit properties in `check_properties`, `mccfr_rules --fuzz/--emit … PL`, `compiler_diff.py --pl-pct`; case-level `game` and `max_postflop_players` in the three `case_spot` copies | `src/mccfr/rules_testing.{hpp,cpp}`, `tools/mccfr/rules_compile.cpp`, `tools/mccfr/compiler_diff.py`, `tests/api/test_mccfr_stub.cpp` |
| Engine refusal (variant, limit) after the compile diagnostics | `src/spot/spot.cpp` (`check_preflop`) |
| Goldens: profiles `plo_pot`, `plo_menu`, 9 cases; path vectors `plo_pot_2_100bb` | `tests/fixtures/mccfr/tree_counts.json`, `tests/fixtures/path/preflop/plo_pot_2_100bb.json` |
| Tests: 9 `pl3r_*`, `spot_pl3_refusals` extended (variant refusal, compile infos reach check_spot, `max` normalizes and keys as `allin`); CTests `gpusolver_mccfr_rules_fuzz_cpp_pl`, `gpusolver_mccfr_compiler_diff_pl`, `gpusolver_mccfr_rules_fuzz_pl` | `tests/mccfr_rules/test_pl3r.cpp`, `tests/api/test_spot_pl3.cpp`, `tests/mccfr_rules/CMakeLists.txt` |
| Schema and docs | `schemas/gs.spot.v2.json` (`allow` `"max"`), spot_v2.md §5.3, §5.4, §8; plo.md §5.2, §5.3, §7; pl3.md §6; the fixtures README; plo_scope.md PL3r row |

### 9.2 Goldens (counts by the interpreter, equal in the compiler and the stub)

| Case | Decisions | Actions | Flop roots | All-in terminals | Fold terminals |
|---|---:|---:|---:|---:|---:|
| `plo_pot_2_100bb` (hand-counted) | 12 | 33 | 9 | 2 | 11 |
| `plo_pot_2_30bb` (hand-counted) | 10 | 27 | 7 | 2 | 9 |
| `plo_pot_6_100bb` (cap 2) | 945 | 2,036 | 146 | 628 | 318 |
| `plo_pot_6_100bb_cap3` | 2,919 | 6,572 | 734 | 2,029 | 891 |
| `plo_pot_6_10bb` | 292 | 603 | 19 | 248 | 45 |
| `plo_pot_6_100bb_ante` | 943 | 2,030 | 144 | 628 | 316 |
| `plo_menu_2_100bb` | 17 | 48 | 13 | 3 | 16 |
| `plo_menu_6_100bb` | 2,922 | 6,381 | 504 | 1,905 | 1,051 |
| `plo_menu_6_100bb_cap3` | 12,775 | 29,310 | 3,529 | 8,721 | 4,286 |

For comparison (pl3r.md §3.2, §6): with no cap (`max_postflop_players` 6) `plo_pot` 6-max has 24,661 decision
nodes, 53,092 actions and 3,770 flop roots; with the "third entrant folds" cap 112 (cap 2) and 1,253 (cap 3)
decision nodes. The cap-3 product tree with "max" has 6,572 actions, so plo_scope.md §5.5's lossless PLO4
6-max preflop estimate (3,305 actions, 0.65 GB) becomes 6,572 × 16,432 × 12 B = 1.3 GB.

The ladder (`pl3r_ladder_6max`, 10 chips per bb): UTG `R35`; the SB folded to `R30`; BB 3-bet `R110`, BTN
3-bet in position `R120`; 4-bets `R335` (over the BB) and `R375` (over the BTN); the 5-bet `A1000`.

### 9.3 Gates

| Gate | Result |
|---|---|
| No-limit unchanged | the 39 no-limit cases and 8 path vectors pass in the interpreter, the compiler (`mccfr_rules --check` 48/48) and the stub; 6-max v1 tree/v2 fingerprint `e915a633469c2ef3`; `mccfr_rules --emit 9 10000 10 5` byte-identical between the base commit `4f6b00e4` and this branch; `--batch` on 20,000 no-limit spots (10,000 from `--emit`, 5,000 `random_spot`, 5,000 `wide_spot`, at most 20,000 nodes; 392 too large, 201 with an error) gives a byte-identical 1.32 GB output (md5 `81ff8bd0…`) from both binaries (Linux box) |
| Pot-limit goldens | 9/9 equal in interpreter, compiler and stub; hand counts met |
| Properties | `mccfr_rules --fuzz 41 200000 10 5 100`: 0 failures, 168.6M nodes, 1,187 spots past 200k nodes skipped, 251 s (box, load 12-57 from other packages); CTest 5,000 spots 0 failures; interpreter `--fuzz 2 3000 --pl` 0 failures |
| Compiler = interpreter | pot-limit, 3 × 10,000 spots (seeds 51-53, a third wide, ≤ 5,000 nodes): 0 mismatches, 5.18M nodes compared; CTest 1,500 spots 0 mismatches; the existing no-limit diffs (3,000 and 600 spots) 0 mismatches; the Mac (arm64) gives the same fuzz node count as the box (4,763,476 on `--fuzz 3 5000 10 5 100`) |
| PV1 (preflop) | `pl3r_nl_equivalence` over 2,039 spots: 1,603 equal where the no-limit tree stays within the maximum and no size is clamped, 393 differ where it does not, 3 too large, 0 violations |
| Schema | `tools/schemas/validate.py` (jsonschema with `referencing`, a venv on the box): all ok, the 9 new cases and the new path vector included |
| Suite | box (linux-clang, Release): full ctest 125/125 passed, 20 skipped by their own guards (long runs, missing tables, `gpusolver_schema_validate` without a new enough jsonschema in the system Python; run separately above), 947 s at load up to 57; after the last test change `gpusolver_tests spot_pl3` 12/12, `pl3r` 9/9, `mccfr_rules` 13/13, `api_mccfr_stub` 7/7 and the 34 rule / API CTests passed. Mac: `mccfr_rules` built, goldens 48/48, the pot-limit diff and fuzz CTests' commands pass; no GUI or Metal source changed, so no Mac GUI run |

### 9.4 Decisions for the user

1. **The cap under pot-limit** (§3.2): the contract's "max" is implemented (a capped seat may pot-raise). The
   alternative "third entrant folds" would be a new setting (`tree.cap_action`), not built. It matters for
   size: cap 3 has 2,919 decision nodes with "max", 1,253 with "fold".
2. **`allin` under pot-limit** (§3.1): accepted as the maximum with an info, not refused.
3. **The preflop engines refuse pot-limit and Omaha spots** (§5) until PL8; the GUI's preflop tab has no limit
   control, so nothing in the app changes.
4. **plo_scope.md §2.6's scout counts are not reproduced** (§6): only the HU tree matches; the 6-max numbers
   are replaced by this package's goldens.

### 9.5 For PL8

* Lift the two refusals in `check_preflop`; write `game.limit` (and `game.variant`) in the normalized spot
  (plo.md §2.1: written for every spot except nlhe + nl) and the `allow` bit as `"max"` under pot-limit.
* `postflop_root_spot` / `postflop_root_spot_n` must carry `game.limit` (and the variant) into the projected
  postflop spots; MC10 / MC14 postflop trees then get the limit through the spot layer (PL3).
* `tree_v2_bytes` hard-codes 169 classes; the PLO preflop table needs the variant's class count.
* An `R<to>` edge can now be the largest action of a decision (the maximum below the all-in); code that treats
  the last action as "the all-in" must look at the kind, not the position.
* The golden cases' `infosets` / `infoset_actions` count 169 classes (§6); a variant-aware count belongs with
  the variant's class count, not in these node goldens.
* The GUI's preflop setup (`preflop_spot_json`, src/app/preflop.cpp) writes `game` as `nlhe` without a limit;
  a pot-limit or Omaha preflop tab needs it to keep `game.variant` and `game.limit`.

### 9.6 Review fixes

An independent review found no blocking issue; its five findings were all confirmed and fixed, and the fix
pass's own ASan run found a sixth:

| Finding | Fix |
|---|---|
| Use-after-free in `pl3r_nl_equivalence` (found by the fix pass under ASan+UBSan on the Mac): `golden()` returned the fixture by value, so `for (… : golden()["cases"])` walked a destroyed temporary (C++20 does not extend its lifetime); Release passed by luck | `golden()` returns `const json&` to its static |
| The new CTest and case were slow for the sanitizer fast subset and not in `tools/sanitizers/fast_skip.txt`; the CMake comment said "about 4 s each" | measured under ASan+UBSan on the Mac (M4 Pro): `gpusolver_mccfr_rules_fuzz_cpp_pl` 38 s, `pl3r_nl_equivalence` 16 s, `gpusolver_mccfr_compiler_diff_pl` 13 s, the other `pl3r_*` cases ≤ 1 s; the first two are in `fast_skip.txt` (they run nightly), the comment gives the Release times |
| §6's test table listed a `pl3r_check_preflop_refuses` that does not exist and missed `pl3r_fuzz_properties`; §8 said 2,000 diff spots for the CTest's 1,500 | tables corrected |
| The plo goldens' `infosets` are × 169, while §6 called them "the PLO4 trees too" | §6 and the fixtures README say which counts are variant-free and that `infosets` count 169 classes; the fixture is unchanged |
| The interpreter took any `plo*` variant (and crashed on a non-string one) and had no seat limit | `rules_tree.py` refuses what the compiler's `validate()` refuses (unknown or non-string variant, more seats than one deck deals); `--fuzz … --pl` (CTest `gpusolver_mccfr_rules_fuzz_pl`) checks 11 variant / seat / limit cases first; a mutation without the seat limit fails 2 of them |
| The GUI preflop tab showed `max` raw but `allin` as "all-in" | `max` reads as "all-in" (the tab writes no-limit spots only); `app_preflop_tab_model` checks that respelling every `allin` as `max` gives the same rule lines |
