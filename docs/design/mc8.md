# MC8: EQR leaves and the three-way cap ablation

Package MC8 of the preflop roadmap (preflop_scope.md §8; scheduled by the user 2026-12-08, built 2026-12-09).
Four parts: an equity-realization (EQR) leaf model for flop roots, `max_postflop_players = 3` with EQR leaves,
M2's heads-up gate ("HU leaf preflop within 0.5 mbb of full width"), and the 2-vs-3 cap ablation that decides
MC14 (preflop_scope.md §2.5).

## 1. The leaf model

A flop root without a `tree.postflop` match is a leaf (spot_v2.md §5.6). `tree.leaf_model` now has two kinds:

* `{"kind": "equity"}` (the default, unchanged): the pot shared by all-in equity, a showdown on a dealt board.
* `{"kind": "eqr", "params": {"heads_up": {...}, "three_way": {...}}}`: each pot is split between its eligible
  seats `s` in proportion to `f_s × e_s`, where `e_s` is the seat's class-level all-in equity in that pot and
  `f_s` the seat's realization factor at the root: `share_s = f_s e_s / Σ f e` (`rules::eqr_split`; an equal
  split if the sum is 0). Normalizing keeps the leaf zero-sum before rake. Rake (where the spot has it) is
  `min(rate × pot, cap)`, taken from the pot chips in proportion to what each seat wins, as at a showdown.

Factors depend on the pot type of the root (`limped`, `srp`, `3bp`, `4bp`, `5bp+`: the rule layer's
`PotType`), the number of players who see the flop with chips behind (2 or 3), and the position postflop (seat
order is postflop order: HU BB is out of position; 3+ seats SB, BB, UTG, …, BTN). A live seat that is all-in at
the root cannot act postflop, so it realizes its equity exactly (factor 1), and the remaining seats take the
factors for their own count (`rules::eqr_factors_at`). Folded seats get 0.

The default table (src/mccfr/leaf_model.cpp; `rules::default_eqr_factors`):

| pot type | heads-up OOP | heads-up IP | 3-way OOP | 3-way MID | 3-way IP |
|---|---|---|---|---|---|
| limped | 0.90 | 1.08 | 0.85 | 0.95 | 1.10 |
| srp | 0.88 | 1.10 | 0.84 | 0.95 | 1.12 |
| 3bp | 0.94 | 1.05 | 0.90 | 0.98 | 1.07 |
| 4bp | 0.98 | 1.02 | 0.96 | 1.00 | 1.03 |
| 5bp+ | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 |

These are round numbers in the range reported publicly for 100bb cash play (IP realizes more than its equity,
OOP less; the gap shrinks as the SPR falls with the pot type; a third player widens it for the out-of-position
seat). They are a documented starting point, not a calibration (§7).

Spot grammar: `params` may list any subset; omitted entries take the defaults, and check_spot's normalized spot
writes the whole table, so the defaults written out key alike and a changed factor changes the key. Errors at
`/tree/leaf_model/...`: unknown keys, unknown pot types, a list of the wrong length, a factor outside (0, 10],
params on the equity model, and `eqr` with a cap above 3 (`/tree/leaf_model`). The JSON schema
(schemas/gs.spot.v2.json) has the same grammar; tools/schemas/validate.py has good and bad variants.

## 2. The relaxed cap

The rule compiler already took any cap; MC8 lets a spot use 3 with EQR leaves (and the equity model, whose
showdowns need no table). With cap 3 a third player may call an open behind a cold caller (6-max v1: at
`R250/C` the menu is `F C R750 A10000` instead of `F A10000`); a fourth player still only folds or shoves.
6-max 100bb v1: 522 decisions and 49 flop roots with cap 2, 2,346 decisions and 429 flop roots (289 heads-up,
140 three-way) with cap 3.

A `tree.postflop` entry that matches a three-way root is refused at `/tree/postflop/<r>` (the postflop engine is
heads-up; the message asks for `"players": 2`). With cap 3, three-way roots are always leaves.

## 3. Engines

* **nlhe_mccfr** (src/mccfr_engine/nlhe_game.cpp): `Terminal::eqr` and `Terminal::factor` for every flop-root
  leaf when the spot's model is `eqr`; `seat_net_eqr` splits each pot over its eligible seats in seat order,
  heads-up from the class table (`eq2[c0 × 169 + c1]`), three-way from the three-way class table
  (`ThreewayTable::shares`, one colex lookup). The game refuses EQR leaves without their equities
  (`GameSettings::leaf`, `make_leaf_equity`). The backend (preflop_backend.cpp `load_leaf_equity`) loads the
  heads-up class table (generated into the cache if missing, as for showdowns) and the three-way table only if a
  three-way leaf exists (`eqr_needs`); it never generates the three-way table (hours of CPU). A missing table
  fails the build with kUnsupported naming `gs_equity_tables generate --tables threeway --dir <dir>`.
  Provenance records the spot's leaf model.
* **pushfold_exact** (src/pushfold/pushfold.cpp): `terminal_infos(tree, flop_roots=true)` admits flop roots;
  the class game values heads-up leaves (both models: the equity leaf's class value is the expectation of the
  dealt-board showdown) through per-terminal K×K share tables built with the same split. Three-way flop roots
  are refused (ClassGame stays heads-up for leaves). So the heads-up preflop game with leaves is solved exactly
  at class level: `exact_game` is `(no flop roots || (2 seats && no blueprint)) && seats <= 3 && full ranges &&
  no rake`.
* **Sampled N-seat evaluator** (src/pushfold/sampled.cpp): flop-root leaves too (equity: a dealt-board showdown;
  EQR: `pushfold::leaf_utility` with `SampledOptions::leaf`), so M2's 6-max gain_s can be measured on EQR trees
  (rake-free, as everywhere in that evaluator).

## 4. M2's heads-up gate

`mc8_eqr hu` (tools/mccfr/mc8_eqr.cpp) puts the 6-max example's rules on two seats (BB, SB, 100bb, cap 2, EQR
leaves, postflop removed), solves the class game with DCFR to a NashConv target (full width, v*), runs ES-MCCFR
(nlhe_mccfr's engine, deterministic) and evaluates its average strategy exactly in the class game at report
points: NashConv and |v_ES − v*| for the SB, in mbb per hand.

Measured on the box (6 threads, default table; v* SB = +92.644 mbb):

| ES iterations | seconds | NashConv (mbb) | abs(v_ES − v*) (mbb) |
|---|---|---|---|
| 1.6e7 | 4.6 | 11.4 | 0.145 |
| 3.2e7 | | 5.95 | 0.24 |
| 6.4e7 | | 3.2 | 0.51 |
| 1.28e8 | 27.5 | 2.49 | 0.058 |
| 2.56e8 | 56.5 | 1.37 | 0.096 |

Equity leaves (v* SB = −60.64 mbb): at 1.28e8 NashConv 1.05 mbb, error 0.10 mbb.

The CTest `gpusolver_mccfr_mc8_hu_eqr_gate` runs 1.28e8 iterations on 4 threads and requires the value within
0.5 mbb and NashConv ≤ 4 mbb (a regression bound). How to read "within 0.5 mbb" is an open question (§7): the
value error passes from about 1e8 iterations; NashConv falls as about 1/√T and reaches 0.5 mbb only around 2e9
(deferred, §8).

## 5. The cap ablation

`mc8_eqr ablation` trains the spot with cap 2 and cap 3 (EQR leaves, default table) for K seeds each, then
compares every decision on a line both trees have: the actor's action frequencies over its range (combos ×
own reach) and the share of that range whose action distribution changes (total variation between the cap-2
and cap-3 seed averages). Two seeds of one cap give the noise floor. Categories: opens, defences against a
single open (fold / call / 3-bet), spots facing an open and a cold call (where the caps differ by rule), 3-bet
pots, other. `--json` writes every node; `--gain-deals N` adds each seat's sampled best-response gain for both
caps (M2's 6-max gain_s; reported, not gated; §7 on why it is not yet informative).

Smoke on the box (6-max 100bb v1, 5e7 iterations per run, 2 seeds, 6 threads, hogwild, about 7 minutes; full
report in `~/gpusolver/wf/mc8/runs/ablation_5e7.txt` and `.json`). Share of the range that changes, cap 2 → cap 3:

| category | nodes | mean | reach-weighted | noise (seed vs seed) |
|---|---|---|---|---|
| open | 5 | 2.1% | 2.2% | 1.7% |
| defend | 16 | 6.8% | 7.8% | 2.4% |
| vs open and call | 20 | 39.9% | 40.0% | 4.7% |
| vs 3-bet | 36 | 5.5% | 5.6% | 4.3% |

Opens barely move (UTG 17.6 → 18.6%, BTN 38.9 → 39.0%). Cold calls shrink in favour of folds and a few more
3-bets: BTN vs CO open call 24.1 → 11.9%, CO vs HJ 15.7 → 7.3%, SB vs BTN 20.8 → 8.9%; the big blind's defence
against a single open does not change (BB vs BTN 75.8 → 75.6% call). Facing an open and a cold call the trees
differ by rule (cap 2 allows only fold or shove), so that 40% is by construction. An earlier 1e7-iteration smoke
gave the same picture with noise as large as the signal; at 5e7 the defence changes are 3-5× the noise.

These are smoke numbers: the regrets at 5e7 are still large on the cap-3 tree (max average positive regret
263 mbb against 41 for cap 2). The full run (§8) decides MC14.

## 6. Tests

* tests/mccfr_rules/test_rule_compiler.cpp: `mc8_leaf_model_parse` (defaults, partial params, every error
  pointer, cap 4 with EQR), `mc8_eqr_split` (normalization, the all-zero case), `mc8_cap3_third_caller` (cap 2 vs
  3 menus at `R250/C`, a three-way srp root with OOP / MID / IP factors, a heads-up root's factors).
* tests/mccfr_engine/test_nlhe_game.cpp: `mc8_eqr_leaf_heads_up` (every leaf's utility equals the formula by
  hand on 32 deals, payoffs sum to minus the rake at 5% capped at 3bb, the game refuses missing equities, all
  factors 1 give the class equity), `mc8_eqr_leaf_three_way` (6-max cap 3 with a synthetic three-way table:
  every leaf by hand and zero-sum minus rake; a missing three-way table refused; a short all-in called by two
  deep stacks: the all-in seat at factor 1, the others on heads-up factors), `mc8_class_game_leaves_match_es_game`
  (a fixed profile's exact class-game value equals the ES game's sampled root values within 5 SE, both leaf
  models; the sampled N-seat evaluator agrees and its gain stays under the exact gain).
* tests/mccfr_engine/test_preflop_api.cpp: `mc8_check_spot_leaf_model` (normalized table, keys, pointers, cap 3,
  postflop entries on three-way roots, estimate's warning), `mc8_hu_eqr_engines` (pushfold_exact equals MC5's
  solve on the leaf game, nlhe_mccfr reports nashconv_mbb, the save records `leaf_model: eqr` and reopens),
  `mc8_cap3_nlhe_mccfr` (cap 3 with equity leaves trains and offers `C` at `R250/C`; cap 3 with EQR and no
  three-way table fails kUnsupported naming the command).
* CTests: `gpusolver_mccfr_mc8_hu_eqr_gate` (§4) and `gpusolver_mccfr_mc8_ablation_smoke` (a tiny ablation; skipped
  with 77 when the three-way table is not in the cache).

Full `ctest -j4` on the box (shared, load average about 60 on 16 cores): 94 of 96 pass or skip; the gate passed
in 143 s. The two failures are not MC8's: `api_e2b_job_core_fix_round_fake_clock` (a timing check; passes when
run alone) and `app_error_corrupt_and_unsupported_isol` (the status message of a corrupt `.isol`; fails the same
way on the base commit 172889b, built separately).

## 7. Deviations and open questions

Deviations (conservative choices):

* Class-level equities (169 × 169 heads-up, 169³ three-way) rather than combo-level: the leaf depends on the
  hand classes only, which keeps it exact in the class game and matches the abstraction of preflop strategies.
  Card removal between the classes is in the tables; removal by folded hands is not.
* Factors by pot type rather than SPR: pot type is what the rule layer knows at the root and keeps the table
  small. Within one stack depth the two track each other.
* An all-in live seat realizes exactly (factor 1); the others use the factors for their own count.
* A `tree.postflop` entry matching a three-way root is refused rather than ignored.
* pushfold_exact solves heads-up leaves only; three-way leaves stay with nlhe_mccfr.
* The three-way table is never generated implicitly (it takes hours); the build fails with the command.

Open questions:

* **Calibration.** The default factors are round numbers, not fitted. A projection from solved postflop trees
  (MC11's heads-up results: realized value / (pot × equity) by pot type and position) would calibrate the
  heads-up table; nothing like it exists for three-way pots. Range-dependent EQR is a fixed point without
  guarantees (preflop_scope.md §5) and was not attempted.
* **"Within 0.5 mbb".** Read as the game value (passes at 1.28e8) and gated so. If it means exploitability, it
  needs about 2e9 iterations (§8).
* **6-max gain_s ≤ 5 mbb: not met, not measurable yet.** The evaluator and `--gain-deals` exist and run (smoke:
  2e6 iterations, 2e5 deals per phase, `runs/gain_smoke.txt`), but at feasible deal counts the estimate is far
  too loose for a 5 mbb gate on 6-max 100bb trees: the phase-B gains (a lower estimate) come out between -228
  and +394 mbb with standard errors near 20 mbb, the plug-in gains (biased up) between 0.5 and 1.7 bb. The
  best response is picked from 169 classes at thousands of decisions on phase-A sums, so it overfits the
  phase-A deals unless there are many more of them; the joint upper bound needs every seat to act at most once
  on a path, which 100bb trees violate. Cost: 2e5 deals took 11 s (cap 2) and 175 s (cap 3, three-way leaf
  lookups per seat; the box was heavily shared) on 6 threads. A real gain_s gate needs either about 1e8 deals
  with a faster leaf evaluation or an exact best response per seat on the class abstraction (a new tool).
* **Seed-averaged profiles.** The ablation compares the mean of K seeds' average strategies; a single long run
  per cap would be cleaner but gives no noise floor.

## 8. Deferred runs

On the box, from `~/gpusolver/wf/mc8` (build in `build/`, sources in `src/`, the three-way table in `equity/`):

```
# The full ablation (decides MC14): 2 caps x 2 seeds x 2e9 iterations; at the smoke's rates on 6 threads
# (cap 2 about 0.6M/s, cap 3 about 0.3-0.45M/s on a shared box) about 4-5 hours
build/mc8_eqr ablation --spot src/schemas/examples/v2/6max_100bb.ispot --tables-dir equity --threads 6 \
  --iterations 2e9 --seeds 2 --gain-deals 2e6 --json runs/ablation_full.json > runs/ablation_full.txt
# (--gain-deals 2e6 adds about half an hour for cap 3; drop it to get the range comparison alone)
# The heads-up gate read as exploitability (NashConv <= 0.5 mbb), about 8 minutes on 6 threads
build/mc8_eqr hu --spot src/schemas/examples/v2/6max_100bb.ispot --tables-dir src/tests/data/equity \
  --report 2.56e8,5.12e8,1.024e9,2.048e9 --threads 6 --max-nashconv-mbb 0.5
# The three-way class table, where it is missing (hours of CPU)
build/gs_equity_tables generate --tables threeway --dir equity
```
