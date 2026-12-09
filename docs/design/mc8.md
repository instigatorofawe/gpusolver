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
  Provenance records the spot's leaf model. Opening a saved EQR solution reads the tables from the solve's
  `tables_dir` (provenance options), else the cache, and generates nothing; without them the preflop still
  browses, without values (§9).
* **pushfold_exact** (src/pushfold/pushfold.cpp): `terminal_infos(tree, flop_roots=true)` admits flop roots;
  the class game values heads-up leaves (both models: the equity leaf's class value is the expectation of the
  dealt-board showdown) through per-terminal K×K share tables built with the same split. Three-way flop roots
  are refused (ClassGame stays heads-up for leaves). So the heads-up preflop game with leaves is solved exactly
  at class level: `exact_game` is `(no flop roots || (2 seats && no blueprint)) && seats <= 3 && full ranges &&
  no rake`. A heads-up spot whose `tree.postflop` entries match its flop roots is refused by pushfold_exact (its
  roots would be leaves, another game; §9).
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

The value error is not monotone in the iterations: a profile's value lies within its NashConv of v* and
wanders inside that band (signed, 4 threads, deterministic: −0.49, −0.51, −0.31, −0.03, +0.02, +0.06, +0.13,
+0.21 mbb at 4.8e7 … 1.6e8 in steps of 1.6e7), so a single report point passes or fails by where it lands.
The CTest `gpusolver_mccfr_mc8_hu_eqr_gate` therefore evaluates five points, 6.4e7 to 1.28e8 in steps of 1.6e7
(`--gate-window 5`), and requires the mean signed error within 0.5 mbb (measured −0.155 mbb, spread SD 0.25
mbb over the window), plus NashConv ≤ 3.5 mbb at 1.28e8 (measured 2.49) as a regression bound. A shifted
trajectory moves single points by up to about ±0.5 mbb but the five-point mean by much less; to exceed the bound
the whole window must sit beyond 0.5 mbb, i.e. a bias, not a wobble. 37 s on 4 threads (shared box). How to read "within 0.5 mbb" is an open question (§7): the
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
* **"Within 0.5 mbb".** Read as the game value (the mean over 6.4e7-1.28e8, §4) and gated so; the gate does not
  show exploitability within 0.5 mbb (NashConv is about 2.5 mbb there). If it means exploitability, it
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

## 9. Review fixes

After the independent review (2026-12-09), rebased onto main:

* **Opening an EQR solution (major).** `load()` looked up the leaf equities only in the default gs_equity cache,
  generated the heads-up class table synchronously if missing, and failed the whole open (kIo) without the
  three-way table. Now it tries the `tables_dir` the solve was given (provenance `options`), then the cache, with
  generation off (`load_leaf_equity(..., generate)`); if neither has the tables the file opens browse-only:
  preflop strategies as stored, `values_iteration` 0 and no values (the same treatment as a blueprint whose
  abstraction is missing; both now set `no_values_`, which `value_pass()` respects). The game builds its tree
  without the equities under `GameSettings::leaf_unvalued`; a payoff at an EQR leaf then throws instead of
  dereferencing null. Test: `mc8_eqr_open_without_cached_tables` (empty cache: values from the provenance
  `tables_dir`; that directory removed: browses without values; nothing is generated into the cache).
* **pushfold_exact and postflop trees (minor).** MC8's `exact_game` let pushfold_exact solve a heads-up spot whose
  `tree.postflop` entries match its flop roots, silently valuing those roots as leaves. The build now refuses it
  (naming nlhe_mccfr with a card abstraction) and estimate() warns. Test:
  `mc8_pushfold_exact_refuses_postflop_trees` (the HU blueprint example: warned and refused; without its
  postflop entries it solves).
* **The M2 gate (minor).** The value check was a single report point of a quantity that wanders with the
  iterations; it is now the mean over five points with the measured spread documented (§4), and `mc8_eqr hu`
  prints signed errors and the window's mean and SD (`--gate-window K`). The NashConv bound is 3.5 mbb.
* **Nits.** The build log for postflop roots without an abstraction names the spot's leaf kind (`eqr leaves`,
  not always `equity leaves`); spot_v2.md §5.6 says the three-way `postflop` refusal applies under every leaf
  model (it does: the check in spot.cpp is not specific to `eqr`).

## 10. Results of the deferred runs (2026-12-09)

Box, built from main 0c3195d, `~/gpusolver/mc8run` (the §8 commands; 6 threads on a shared box, load 20-35).

**Heads-up gate read as exploitability: passes.** `mc8_eqr hu` (EQR leaves, 100bb): full width 14,500 iterations
to NashConv 0.001 mbb, v* = 92.644 mbb for the SB. ES NashConv 1.37 / 0.82 / 0.63 / **0.35 mbb** at 2.56e8 /
5.12e8 / 1.02e9 / 2.05e9 iterations (54 s to 451 s); value error +0.096 / +0.066 / +0.008 / +0.027 mbb. So M2's
"HU leaf preflop within 0.5 mbb of full width" holds in the exploitability sense at about 2e9 iterations.

**Cap ablation (2 seeds x 2e9 iterations per cap, EQR leaves, 6-max 100bb).** Cap 2: 522 decisions, 49 flop
roots, 30 min per seed. Cap 3: 2,346 decisions, 429 flop roots (140 three-way), 55-58 min per seed. Share of the
actor's range whose action changes, cap 2 -> cap 3 (seed noise in brackets):

| Category | Nodes | Reach-weighted mean | Examples |
|---|---:|---:|---|
| Opens | 5 | 1.3 % (0.3) | UTG 17.4 -> 17.8 % raise, BTN 38.3 -> 38.9 %, CO 28.4 -> 27.9 % |
| BB / SB facing one open | 6 | 0.3-3.6 % | BB vs BTN 12.7 / 75.7 / 11.6 unchanged |
| Cold callers facing one open (SB, BTN, CO, HJ) | 10 | 6-14 % | BTN vs CO: call 27.3 -> 15.0 %, 3-bet 6.6 -> 8.2 %; CO vs HJ: call 22.0 -> 9.9 % |
| Facing an open and a cold call | 20 | 43 % | BB vs BTN open + call: fold 90.6 -> 4.5 %, call 0 -> 83.6 % (cap 2 allows only fold or all-in) |
| Facing a 3-bet | 36 | 4.5 % (1.4) | |
| All decisions | 522 | 6.7 % | |

Reading: the strict cap leaves opens and the blinds' defence against a single open almost unchanged (1-4 %). It
distorts two things: (1) the nodes it removes options from, by construction (a player facing an open and a call
can only fold or jam; with cap 3 the BB overcalls 50-84 %); (2) cold-calling: with 3-way pots possible, the
players between the opener and the blinds flat about half as often (squeezes and multiway pots make flatting
worse) and 3-bet slightly more. With EQR leaves these 3-way values are a model, not a solve; MC14 (3-way
postflop, now a goal in itself) replaces them with played-out 3-way pots.

**6-max gain_s <= 5 mbb: still not measurable** (§7): the gain estimates at 2e6 deals are -430 +- 13 mbb (lower
estimate) and 433 mbb (plug-in) NashConv for cap 2, -626 / 663 mbb for cap 3, so the best response overfits the
deals by hundreds of mbb. Needs the exact per-seat best response on the class abstraction (a new tool) or about
1e8 deals with a faster leaf evaluation.

Outputs: `~/gpusolver/mc8run/runs/ablation_full.{txt,json}`, `hu_gate.txt`.
