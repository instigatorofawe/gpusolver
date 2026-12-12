# MC20a: capped raises in preflop rules trees

Package MC20a (preflop_scope.md §8). Branch `mc/mc20a-capped-raises` from main `d46b6cd4`. A setting of the
rules tree (gs.spot/2, `tree.kind: "rules"`) that lets a seat held by the cap raise its rule's sizes, so cold
4-bets and squeezes are no longer fold-or-jam. The rule layer only: the reference interpreter
(`tools/mccfr/rules_tree.py`, the arbiter of spot_v2.md §5), the C++ compiler, the schema, the fuzzes and the
goldens. The app's builder and presets (which will write the new value) are MC20b.

Status: **done on the branch, not merged** (2026-12-12). Design §1-§4, results §5-§6, open issues §7.

## 1. Problem

Rule 1 of spot_v2.md §5.3 (the cap, checked before the rule list): if `in_pot_after > max_postflop_players`
(default 2) the actor may only fold, check or go all-in. Raises are covered by it as well as calls, so in the
6-max blueprint profile (`schemas/examples/v2/6max_100bb_blueprint.ispot`, = golden profile `v1`):

* a **cold 4-bet** (a seat not yet in the pot facing an open and a 3-bet, e.g. BB facing a BTN open and an SB
  3-bet, `F/F/F/R250/R1000`) can only fold or jam: 20 nodes with (fold, all-in);
* a **squeeze** (a 3-bet facing an open and a caller, `F/F/F/R250/C`) can only fold or jam: 20 nodes.

User report 2026-12-12, verified with the interpreter: 522 decisions, 49 flop roots.

## 2. The rule (user-approved design)

`tree.capped_raises`: `"allin"` | `"rules"`.

* **`"allin"`**: rule 1 as before. A capped actor folds (facing a bet), checks (not facing one) or goes all-in
  (under `game.limit: "pl"`: the pot-limit maximum, an all-in only where the stack is at most it; pl3r.md §3.2).
* **`"rules"`**: as `"allin"`, plus, when the actor's **matching rule** (the first rule whose `when` matches,
  rule 2) allows `raise`, the **raise sizes of that rule**, with every size rule of §5.4 (minimum raise,
  rounding, dropped at or above the effective all-in, merged; under pot-limit above the maximum played as it).
  Nothing else of the matching rule applies: a capped actor never gets a call from rule 1, and rules 4-7 (limps,
  capped calls and all-in calls, the cap's options when a passive action is removed) are unchanged.

Why it keeps the cap's guarantee (spot_v2.md §5.5: no flop root above `max_postflop_players`): only a call or
a check closes a betting round, and those stay exactly as restricted as before. A raise reopens the action;
every seat that answers it with too many seats live is capped again (rule 1), and rules 5-6 still stop a
second deep stack from calling into a side-pot multiway flop. If the opener folds to a cold 4-bet, the pot is
heads-up again (`in_pot_after` = 2), and the 3-bettor may call or 5-bet by its rule.

Examples (6-max blueprint profile, 100bb; tokens as node_paths.md §8):

| Line | Actor | `"allin"` | `"rules"` |
|---|---|---|---|
| `F/F/F/R250/C` (BTN opens, SB calls) | BB, squeeze | F, A10000 | F, R1000 (4x, blinds' level-1 rule), A10000 |
| `F/F/F/R250/C/R1000` | BTN, facing the squeeze, SB live | F, A10000 | F, R2200, A10000 (no call: capped) |
| `F/F/F/R250/C/R1000/F` | SB, heads-up with the BB | F, C, R2200, A10000 | the same |
| `F/F/F/R250/R1000` (SB 3-bets) | BB, cold 4-bet | F, A10000 | F, R2200 (2.2x, level-2 rule), A10000 |
| `F/F/F/R250/R1000/R2200` | BTN, capped; level-3 rule has no raise | F, A10000 | F, A10000 |
| `F/F/F/R250/R1000/R2200/F` | SB, heads-up | – | F, C, A10000 → `…/F/C` a heads-up 4-bet flop |

`Node::rule` of a capped decision is the matching rule's index when that rule gave the sizes, else `kRuleCap`
as before; such a rule counts as used for the "no decision of this spot uses the rule" info.

## 3. Default, compatibility, spot key

* **Absent means `"allin"`** (decided). Every existing spot, saved `.isol`, fixture and golden keeps its tree.
  New documents and presets will write `"rules"` explicitly (MC20b; this package does not touch `src/app`).
* **Spot keys do not change.** The key is SHA-256 of the canonical normalized spot (spot_v2.md §7), and
  normalization fills defaults explicitly. `check_preflop` therefore writes `tree.capped_raises` **only when it
  is `"rules"`**: a spot without the member and one with `"allin"` normalize to the same text as on main (test
  `spot_mc20a_capped_raises_key` pins the 6-max example's key `3:0e45e6fe…`, the value an isolver built from
  main gives). Writing `"allin"` explicitly would have re-keyed every preflop spot in every library and orphaned
  the saved solutions' cache entries. The schema documents the omission.
* Parsing: the member is optional; any value other than the strings `"allin"` and `"rules"` is an error at
  `/tree/capped_raises` (spotdoc: `/spot/tree/capped_raises`), as for the other tree members.
* `pushfold_spot_json` (src/pushfold) writes no member: push/fold trees have no sized raises, so both values give
  the same tree. The stub (`nlhe_mccfr_stub`) and the engines take the setting through `RulesSpot` and the
  compiled tree; nothing in `src/mccfr_engine` inspects the cap (MC8 / MC14 read flop roots and their live
  seats only).

## 4. Implementation

| Area | Change | Files |
|---|---|---|
| Rule layer | `CappedRaises { kAllIn, kRules }`, `RulesSpot::capped_raises`, `capped_raises_name`; parser and diagnostic; the compiler finds the matching rule first, then applies rule 1 (with `"rules"` and a rule allowing `raise`: its sizes) | `include/gpusolver/mccfr/rules.hpp`, `src/mccfr/rules.cpp`, `src/mccfr/rule_compiler.cpp` |
| Interpreter | the same in `legal_actions`; `Spot.capped_raises` (refuses other values); `case_spot` reads a case-level `capped_raises`; `--fuzz` draws the member (a stream of its own, so the earlier spots are unchanged) and checks the "allin" property | `tools/mccfr/rules_tree.py` |
| Fuzz and diff | `FuzzOptions::capped_rules_pct` (drawn last, only when asked: the existing streams are unchanged), `mccfr_rules --fuzz/--emit … [CR]`; `check_properties`: with `"allin"` no sized raise by a capped seat (the PL maximum excepted), with both values no flop root above the cap (already checked); `compiler_diff.py --capped-rules-pct` (default 50: "rules" in half the spots, the others `"allin"` or absent) | `src/mccfr/rules_testing.{hpp,cpp}`, `tools/mccfr/rules_compile.cpp`, `tools/mccfr/compiler_diff.py`, `tests/mccfr_rules/CMakeLists.txt` |
| Spot layer | normalization writes the member only when `"rules"` | `src/spot/spot.cpp` |
| Schema | `capped_raises` enum, default `"allin"` | `schemas/gs.spot.v2.json`, `tools/schemas/validate.py` (2 rejected, 2 accepted variants) |
| Goldens | 18 cases (§5), path vectors `v1_3_100bb_capped_rules`; `case_spot` copies read the member | `tests/fixtures/mccfr/tree_counts.json`, `tests/fixtures/path/preflop/`, `tests/api/test_mccfr_stub.cpp`, `tests/mccfr_engine/pl8_testing.hpp` |
| Tests | `mc20a_*` (parse, squeeze and cold 4-bet lines, pot-limit, caps and short stacks, fuzz), `spot_mc20a_capped_raises_key`; PL8's G7 table gains the two pot-limit cases; the PL8 pin to main skips MC20a's cases | `tests/mccfr_rules/test_mc20a.cpp`, `tests/api/test_spot.cpp`, `tests/mccfr_engine/test_pl8_{game,spot_golden}.cpp` |
| Docs | spot_v2.md §5.3 rule 1, §5.8, §7; preflop_scope.md §8 rows MC20a, MC20b, MC21 | |

## 5. Results

### 5.1 The 6-max blueprint profile (`v1`, 100bb; = `6max_100bb_blueprint.ispot` without postflop)

| | `"allin"` | `"rules"` |
|---|---:|---:|
| Decisions | 522 | 1,596 |
| Actions | 1,125 | 3,463 |
| Fold terminals | 127 | 443 |
| All-in terminals (2 / 3 / 4 / 5 / 6 players) | 428 (178 / 147 / 77 / 23 / 3) | 1,281 (595 / 435 / 194 / 51 / 6) |
| Flop roots (limped / srp / 3bp / 4bp) | 49 (1 / 16 / 16 / 16) | 144 (1 / 16 / 36 / 91) |
| Max actions per decision | 4 | 4 |
| Cold seat facing a 3-bet: (fold, all-in) / (fold, raise, all-in) | 20 / 0 | 0 / 35 |
| Squeeze spots: (fold, all-in) / (fold, raise, all-in) | 20 / 0 | 0 / 20 |
| Multiway flop roots | 0 | 0 |

The user's prototype (1,596 decisions, 144 flop roots, 35 cold-facing-3-bet nodes with fold / raise / all-in,
no multiway flop) is reproduced exactly by the interpreter and the compiler. Cold seats facing a 3-bet *all-in*
(64 nodes) are fold / call in both: nothing to raise. The HU 100bb blueprint is unchanged (14 decisions, 7 flop
roots): heads-up nobody is ever capped.

### 5.2 Goldens (interpreter = compiler = stub)

| Case | Decisions `"allin"` → `"rules"` | Flop roots |
|---|---:|---:|
| `v1_2_100bb` → `_capped_rules` | 14 → 14 | 7 → 7 |
| `v1_3_100bb` → `_capped_rules` (path vectors) | 37 → 57 | 13 → 17 |
| `v1_6_100bb` → `_capped_rules` | 522 → 1,596 | 49 → 144 |
| `v1_10_100bb` → `_capped_rules` | 9,966 → 39,082 | 139 → 829 |
| `v1_2sizes_6_100bb` → `_capped_rules` | 1,630 → 9,038 | 225 → 905 |
| `alt_6_100bb` → `_capped_rules` | 580 → 1,654 | 49 → 144 |
| `v1_3_100bb_cap3` (new) → `_capped_rules` | 93 → 93 | 32 → 32 |
| `v1_6_100bb_cap3` (new) → `_capped_rules` | 2,346 → 4,328 | 429 → 732 |
| `v1_3_short_bb` → `_capped_rules` | 22 → 24 | 6 → 6 |
| `v1_6_short_co` → `_capped_rules` | 310 → 852 | 34 → 79 |
| `v1_6_short_utg` → `_capped_rules` | 512 → 1,506 | 44 → 129 |
| `v1_6_20bb` (new) → `_capped_rules` | 502 → 1,340 | 39 → 92 |
| `limps_6_100bb` (open limps) → `_capped_rules` | 773 → 5,674 | 35 → 35 |
| `plo_pot_6_100bb` (pot-limit) → `_capped_rules` | 945 → 945 | 146 → 146 |
| `plo_menu_6_100bb` (pot-limit) → `_capped_rules` | 2,922 → 4,321 | 504 → 763 |

Edge cases these cover: with 3 seats and cap 3 nobody is ever capped (same tree); `plo_pot` has no sized
raises (same tree); at 20bb a cold 4-bet of 2.2x over a blind's 3-bet to 10bb is above the all-in and dropped
(fold / all-in, `F/F/F/R250/R1000`), over an in-position 3-bet to 7.5bb it stays (`R1650`); a 3.5bb BB's all-in
over an open and a call is an incomplete raise that reopens nothing (the opener still only folds or calls, both
values), and when it calls all-in behind an open and a 3-bet, the capped opener may now 4-bet, after which the
3-bettor has fold / all-in only (a call would be a three-way flop with the all-in BB, rule 5); with open limps
capped iso-raises take their `+1bb/caller` sizes and limped flops stay heads-up (35 flop roots either way).

### 5.3 Gates

| Gate | Result |
|---|---|
| `"allin"` bit-identical to main | `mccfr_rules --batch` on 4,000 spots from main's `--emit 11 2000 10 5` and `--emit 12 2000 10 5 100` (pot-limit), ≤ 20,000 nodes: byte-identical output from main's binary and this branch's, with the member absent and with `"allin"` written into every spot; the 48 existing goldens and 9 path vectors unchanged; PL8's check_preflop pin to main (`pl8_spot_check_preflop_pinned_to_main`) unchanged |
| Spot key | absent / `"allin"`: same normalized text and key (pinned); `"rules"`: kept, a fixed point, a new key |
| Compiler = interpreter | `compiler_diff.py`: CTest seeds 1, 2, 3 (3,000 / 600 / 1,500 spots, about half `"rules"`): 0 mismatches; seed 9, 3,000 spots all `"rules"` (a fifth wide, ≤ 10,000 nodes): 599,198 nodes, 0 mismatches |
| Suite (Mac M4 Pro, `macos` preset, Release) | `gpusolver_tests` 668/668 (3 min 41 s); the 15 rule-layer CTests (goldens, path vectors, both fuzzes and all three diffs, pl variants, fixtures, header checks) pass, `gpusolver_schema_validate` skipped by the system Python (no jsonschema) and run by hand in a venv: ok; `gpusolver_app_tests` preflop 17/17, ua3 7/7, ua4 6/6; `gpusolver_mccfr_tests` 189/189 (4 min 34 s; the pl8 infoset table gained the two pot-limit cases) |
| Properties | `mccfr_rules --fuzz 1 5000 10 5 0 50`: 2,448 `"rules"` spots, 4.36M nodes, 0 failures; `--fuzz 3 5000 10 5 100 50` (pot-limit): 0 failures; interpreter `--fuzz 1 5000`, `--fuzz 2 3000 --pl`: 0 failures. The new `"allin"` property detects capped sized raises (checked by applying it to `"rules"` trees: 37 of 300 spots flagged) |

## 6. Decisions

1. Absent = `"allin"`, and normalization omits `"allin"` (spot keys of existing spots unchanged; §3).
2. A capped actor's raise sizes come from its first matching rule, the rule it would have used uncapped; the cap
   adds fold / check / all-in to them. A rule that does not allow `raise` gives a capped actor nothing beyond the
   cap's options (its `call` is never offered by rule 1).
3. `Node::rule` names the rule that gave the sizes (needed for the pot-limit clamp warning's pointer); a capped
   node without sizes keeps `kRuleCap`.
4. The golden counts are new cases; every existing case is unchanged. `infosets` stay decisions × 169.

## 7. Open issues

* **MC20b**: the builder and presets write `capped_raises: "rules"` (and the sizes of §1: SB / BB / IP 3-bets,
  squeeze, cold 4-bet). Today `preflop_spot_json` writes no member, so new app documents keep `"allin"`; a file
  with `"rules"` keeps it through the setup tab's edits (they change the tree in place).
* **Tree size and solve cost.** `"rules"` roughly triples the 6-max tree (522 → 1,596 decisions, 49 → 144 flop
  roots; 10-max 9,966 → 39,082) and the blueprint's postflop subtrees with it (one per flop root). MC17's
  production run and the memory estimates must be re-measured on the tree it uses.
* The extra flop roots are mostly 4-bet pots reached through cold 4-bets and squeezes (91 vs 16 at 6-max); with
  `tree.postflop` matching `4bp` they all become postflop subtrees.
