# MC5: exact push/fold references (results, 2026-12-07)

Spec: docs/design/preflop_scope.md §8 row MC5 and milestone M1a, §6 V1 / V5 (and V6, which uses the sampled
evaluator), §9.1 #2. True card removal is the reference. The independent-classes mode exists only to validate
against chart conventions. Contract: mccfr.md §1, §3 (`pushfold_exact`). Branch `mc/mc5-exact-refs`, on
`mc/mc2t-equity-tables`, which is not yet merged. Not in scope: the `isolver chart` command and the engine
registration (MC6).

## 1. What was done

| Scope item | Result | Where |
|---|---|---|
| `pushfold_exact`, 2 and 3 seats | full-width vector CFR over the 169 classes on MC3's compiled `PreflopTree`; DCFR(1.5, 0, 2) by default, CFR+ as an option; exact class-level chance model (§2) | `include/gpusolver/pushfold/pushfold.hpp`, `src/pushfold/pushfold.cpp` |
| True card removal (reference) | a folded or non-eligible hand's cards are dead: a two-seat pot uses E2[i, j \| k]; deal weights are the exact three-way counts | `TerminalModel::kTrueGame` |
| Chart-convention mode | a two-seat pot uses the heads-up equity and ignores the third hand; the weights are still the three-way counts (the portfolio's model) | `TerminalModel::kIndependentClasses` |
| Exact N-seat NashConv, 2 and 3 seats | per seat: terminal counterfactual values, then a bottom-up pass gives the value, the best response and each action's value per class; NashConv = Σ gains | `evaluate_exact` |
| Monte Carlo NashConv, any N ≤ 10 | two phases over uniform deals (true game): response selection, then an unbiased evaluation of the response's gain with standard errors; bitwise identical for any thread count (§3) | `include/gpusolver/pushfold/sampled.hpp`, `src/pushfold/sampled.cpp` |
| `.pfref` fixtures | text `gs.pfref/1`: game, terminal model, table sha256, solver, source, unit, NashConv, gains, values, 169 probabilities and 169 action values per action; 25 files, 688 KB | `include/gpusolver/pushfold/pfref.hpp`, `tests/data/pushfold_ref/` |
| `tools/pushfold_ref` | `solve`, `chart`, `check` (with `--resolve`), `sampled` (with `--pad`), `import-portfolio`, `compare`; `make_refs.sh`, `check_pfref.py`, `compare_refs.py`, `portfolio_run.sh` with two Rust drivers | `tools/pushfold_ref/` (README there) |
| **M1a charts** | heads-up and 3-handed (both models), equal stacks 5-25 bb in 1 bb steps, no ante: CSV, 13 x 13 text grids, summaries with NashConv per depth | `docs/charts/pushfold/` |
| Portfolio cross-check | the portfolio's heads-up and three-way CFR+ solvers (e5e558b, in a scratch clone) on the whole grid and the V1 / V5 configurations, compared under matching conventions (§7) | `docs/charts/pushfold/compare_portfolio.csv`, `tests/data/pushfold_ref/portfolio_*.pfref` |

Library `gs_pushfold` (`cmake/GsPushfold.cmake`) links `gs_mccfr_rules` (the rule compiler and
`PreflopTree`), `gs_equity` (tables), `gs_poker` (cards, `build_pots`) and `gs_platform` (threads). It does not
link the heads-up engine or OMPEval; `gs_core_header_check_gs_pushfold` enforces this. The tests link
`gs_mccfr` as well, because its exact deal-walk evaluator is the reference for the class algebra.

## 2. The class model

The game is any compiled preflop tree that has no flop root. Every terminal is a fold-out or an all-in
showdown. Each seat has one infoset per (decision node, hand class). The profile layout is that of
mccfr.md §5: `profile[169 * action_offset(d) + c * k + a]`.

* **Chance is exact at class level.** The weights are the exact deal counts per seating from gs_equity:
  169² for heads-up, and three dense 169³ f64 tensors for three seats:
  * w3 = deals(a, b, c);
  * s3 = w3 x three-way share;
  * d3 = w3 x E2[a, b | c].

  Each tensor is about 39 MB, 116 MB for the three. Card removal between all dealt hands, folded ones
  included, is exact in the weights. Combos within a class are suit-isomorphic, so their values are equal and
  the class model is lossless.
* **Pots.** `gs::build_pots` (mc2.md) turns a terminal's commitments into a main pot and side pots, returns
  uncalled chips, and treats antes as dead money. A pot with one eligible seat, the returned chips, each
  seat's own commitment and its ante all go into a per-seat fixed term. A contested pot is split by
  class-level win shares, and ties split fractionally. The engine's odd-chip rule (mc2.md §4 rule 3), which
  moves at most one chip unit on a tie, is not modeled.
* **Two eligible seats with a third hand out:** E2[i, j | k] in the true game. In independent_classes the
  pot uses the heads-up eq2[i, j] instead. **Three eligible seats:** the three-way shares in both models.
* **Counterfactual values in three seats** are contractions M[o][i] = Σ_j T[o][i][j] r[j] of a tensor with an
  opponent's reach, done in parallel over o. They are cached per (tensor, reach key). The reach key of a seat
  is the last edge it took on the path, so terminals that share an opponent's last action share the
  contraction.
* **Solver.** Alternating updates in seat order. DCFR discounts regrets after adding them:
  `r += inst; r *= r > 0 ? t^α/(t^α+1) : t^β/(t^β+1)`. The average weight is t^γ. CFR+ clamps regrets at
  0 and weights the average by t. `SolveOptions::target_nash_conv_bb` stops at the first check at or below
  the target.
* **Units.** Big blinds per hand, rake-free, zero-sum. NashConv is the sum of every seat's best-response
  gain; heads-up exploitability is NashConv / 2 (mccfr.md §2.4). Action values are per dealt hand of the
  class.
* **Push/fold spots** (`pushfold_spot`):
  * gs.spot/2 seats: heads-up [BB, SB], three-handed [SB, BB, BTN].
  * Stacks in bb exclude the ante, so a seat starts with S + a. This is the portfolio's convention and that
    of the usual charts. HRC's convention differs (preflop_scope.md §6).
  * 100 chips per bb, or 1,000 when the ante needs it (0.125 bb).
  * Every decision is fold or all-in; facing an all-in, call or fold. Three seats: BTN acts first.

## 3. The Monte Carlo evaluator (4+ seats)

The game is the true game: one deck, every hand dealt, folded hands dead. Any compiled tree, and 2-10 seats.

* **Phase A (select).** On `select` deals, for each seat s, terminal t and class c, it sums (class of s =
  c) x (product of the other seats' reach) x s's utility. The sums are int64 fixed point (scale 2^16), so
  they are exact and order-free. A best-response pass over these sums picks a pure response for every
  (decision, class). The *plug-in gain* is that response's value minus the profile's value on the same
  deals. It is biased upward, because it is a maximum over noisy estimates.
* **Phase B (evaluate).** On fresh deals, it computes the profile's value per deal and the selected
  response's value against the others, and reports their means and standard errors. The difference is an
  unbiased estimate of what that response gains, and in expectation a **lower bound** on the seat's
  best-response gain. With enough phase-A deals the response is the best response and the two estimates
  meet.
* **Random numbers.** Each deal uses xoshiro256**, seeded by splitmix64 from (seed, phase, deal index).
  Phase-B partial sums are reduced in chunk order. Results are bitwise identical for any thread count.
* **Reduction test.** `pushfold_ref sampled --pad K` adds K seats in the earliest positions that always
  fold, with no antes. The folders' cards are uniformly random dead cards, so the original seats' values and
  gains equal the exact reference's. The tool compares the values within z = 4 standard errors, and checks
  that each gain is at most 4 standard errors above the exact gain.

## 4. `.pfref` and the tool

The format is in `pfref.hpp` and the commands in `tools/pushfold_ref/README.md`. Probabilities are written
with 9 significant digits. `check` re-evaluates the stored profile exactly and checks:

* NashConv as stored;
* values within 1e-7 bb and summing to zero;
* rows summing to 1 and range % as stored.

`--resolve` solves again and compares the result. `check_pfref.py` checks the format and the invariants without
the C++ reader. It also checks the V1 table, that heads-up push % is monotone over the fixtures, and each
`portfolio_*` file against ours at the V5 tolerances. `compare_refs.py` reports one CSV row per pair of files:

* NashConv of each file;
* max |value diff|;
* max |range % diff| and where;
* max |p diff|, over all classes and over the classes whose action-value gap is above 1e-3 bb.

## 5. Tables, fixtures, charts: where they live, hashes

**Equity tables (MC2t, unchanged):** `hu_class.gseq` e3ed895a…4a50 (committed, `tests/data/equity/`),
`threeway.gseq` 524b6dd0…dfd8 and `dead_class.gseq` fe282eea…2e0f (cache, `$GPUSOLVER_EQUITY_DIR` or the
per-user cache, mc2t.md §5; `pushfold_ref` never generates them unless `--generate`). Every `.pfref` names
the tables it used by full sha256. Heads-up needs only the committed table; three seats need the cache (the
three-way CTests skip with code 77 without it). For this run the four verified tables are in the package's
scratch directory on the Mac and in `mc5/tables/` of the package's work directory on the box.

**Fixtures** (`tests/data/pushfold_ref/`, 688 KB, all generated by `make_refs.sh`; sha256 prefixes):

| File | Source | NashConv (bb) | sha256 |
|---|---|---:|---|
| `hu_5bb` / `hu_10bb` / `hu_15bb` / `hu_20bb` / `hu_10bb_ante` | ours, 10,000 DCFR | 8.4e-9 / 2.7e-8 / 1.0e-8 / 8.2e-10 / 3.9e-9 | 8a061d42 / 79ce850d / 0066fd32 / ffeb5d44 / df9f2568 |
| `3max_true_game_{5bb_ante, 10bb_ante, 8_5_3_ante, 3_5_8_ante, 10bb}` | ours, DCFR to 1e-7 | 7.4e-8 / 7.1e-8 / 5.9e-8 / 2.4e-8 / 8.9e-8 | fcba8948 / ac8c66b7 / 5cd5da89 / e7ce3779 / da884783 |
| `3max_independent_classes_{same}` | ours, DCFR to 1e-7 | 9.9e-8 / 9.1e-8 / 4.4e-8 / 5.5e-8 / 9.2e-8 | 5d8952e0 / 647940f3 / e6e9e062 / 6bc3bf36 / 7fbec9ad |
| `portfolio_hu_{5, 10, 15, 20}bb`, `portfolio_hu_10bb_ante` | portfolio@e5e558b, 10,000 CFR+, on its tables, no ev rows | 8.8e-8 / 4.4e-8 / 6.9e-8 / 4.5e-8 / 3.1e-8 | 645181dc / aee6b30b / 0e48a9fc / 11eecff4 / 958e6d5e |
| `portfolio_3max_independent_classes_{5bb_ante, 10bb_ante, 8_5_3_ante, 3_5_8_ante, 10bb}` | same | 2.3e-8 / 2.0e-7 / 1.1e-7 / 7.5e-8 / 6.9e-8 | dfb75a4c / 13f3218c / a975ebf7 / 4734785a / c8508358 |

"_ante" is 0.125 bb per seat. Mixed stacks are named BTN_SB_BB in bb (8_5_3 = BTN 8, SB 5, BB 3). The
`3max_*` files were made on the box. The `hu_*` and `portfolio_*` files were made on the Mac. The box's
heads-up files differ from the Mac's in the last digits only: values and range % are equal as printed.

**Charts** (`docs/charts/pushfold/`, 632 KB, README there; made on the box). The sha256 of each file:

| File | sha256 |
|---|---|
| `hu.csv` | 415ec8d9493a961b… |
| `hu.txt` | 66c1c0cc2967151093… |
| `hu_summary.csv` | 0e71f82b3499d737… |
| `3max_true_game.csv` | 7417a69757518970… |
| `3max_true_game.txt` | 57874b2310cc4ac7… |
| `3max_true_game_summary.csv` | 0b1cffba999ed373… |
| `3max_independent_classes.csv` | 96761311d900dce5… |
| `3max_independent_classes.txt` | a836823c0cf3b44f… |
| `3max_independent_classes_summary.csv` | c69df0dd1dc693aa… |
| `compare_portfolio.csv` | 3bf601c92e96cb0c… |
| `compare_models.csv` | e7e9b8fe2f801836… |

The 63 per-depth `.pfref` files of the charts (about 3 MB) are not committed. They are in `mc5/chart_pfrefs/`
on the box and in the package's scratch directory on the Mac. `make_refs.sh --charts D --chart-pfrefs P`
regenerates both.

## 6. Measurements

Machines and load:

* **Mac:** M4 Pro, shared with other packages, load 1.5-9 during the runs, 2-4 threads.
* **Box:** Ryzen 7 9700X, 8 cores / 16 threads, 16 threads at nice 10. Another package's job kept the load at
  13-15 during the three-handed chart runs, so those times are pessimistic.

One run per configuration.

**V1, heads-up** (Mac, 10,000 DCFR iterations, 0.7-0.85 s each on 2 threads). The plan's table is reproduced
on our own exact tables to every printed digit:

| S (bb) | Ante | SB value | Push % | Call % | NashConv (bb) |
|---:|---:|---:|---:|---:|---:|
| 5 | 0 | +0.056201 | 71.48 | 62.07 | 8.4e-9 |
| 10 | 0 | −0.045371 | 58.28 | 37.38 | 2.7e-8 |
| 15 | 0 | −0.127227 | 45.65 | 28.55 | 1.0e-8 |
| 20 | 0 | −0.183190 | 40.24 | 21.73 | 8.2e-10 |
| 10 | 0.125 | −0.052571 | 61.61 | 41.92 | 3.9e-9 |

Across the grid (5-25 bb), heads-up NashConv is at most 8.2e-8. The SB value decreases monotonically from
+0.0562 to −0.2293. The push range is **not** monotone above 21 bb: 38.16, 38.23, 37.98, 38.04 and 36.35 %
at 21-25 bb, with NashConv at most 9e-9 there. That is a property of the equilibrium, not noise.

**Three-handed convergence** (DCFR(1.5, 0, 2)). Three seats have no guarantee, but every run converged.

* 10/10/10 true game, Mac, 4 threads, 7.7 ms per iteration:

  | Iterations | 500 | 1,000 | 2,000 | 4,000 |
  |---|---:|---:|---:|---:|
  | NashConv (bb) | 1.27e-6 | 3.4e-7 | 2.0e-7 | 8.9e-8 |

  CFR+ reached 1.0e-6 at 4,000 iterations. Other DCFR parameters were no better at 2,000 iterations:
  (1, 1, 1), (3, 0, 2), (1.5, 0, 3), (1.5, 0.5, 2) and (2, 0, 4).
* Chart runs on the box, stopping at 1e-7 with checks every 500 iterations:
  * true game: 500-10,000 iterations, 10.5 ms per iteration;
  * independent_classes: 1,000-6,500 iterations, 6.1 ms per iteration;
  * all 42 depths reached ≤ 1e-7 except true game 23 bb, at 1.38e-7 after 10,000 iterations.
* The whole M1a chart set took about 16 minutes on the box: heads-up 18 s, true game 10 min, independent
  classes 6 min.

**Sampled evaluator** (box, 16 threads). Profile: the 10/10/10 true-game fixture, whose exact gains are at
most 6.6e-8. Deals per phase are listed below. The value SE is per seat. The gains are a lower estimate ±
SE, then the plug-in estimate.

| Seats | Deals | Time | Value SE (bb) | Gains SB / BB / BTN (bb) |
|---|---:|---:|---:|---|
| 3 | 2^22 | 0.2 s | 2.2e-3 | −1.9e-3 / −1.1e-3 / −6.0e-4; plug-in 1.4e-3 / 1.4e-3 / 3.8e-4 |
| 3 | 2^24 | 0.9 s | 1.1e-3 | −6.3e-4 / −4.5e-4 / −2.8e-4; plug-in 3.1e-4 / 3.8e-4 / 2.1e-4 |
| 3 | 2^26 | 3.3 s | 5.5e-4 | +2.9e-5 ± 3.6e-5 / −2.4e-5 ± 6.0e-5 / −2.8e-5 ± 2.4e-5; plug-in 2.5e-5 / 8.0e-5 / 1.5e-5 |
| 4 (CO folds) | 2^24 | 1.8 s | 1.1e-3 | values within 1.3 SE of exact; gains as for 3 seats |
| 6 (UTG, HJ, CO fold) | 2^24 | 9.0 s | 1.1e-3 | values within 1.9 SE of exact; plug-in ≤ 4.0e-4 per seat |
| 6, heads-up 10 bb padded with 4 folders | 2^24 | 8.9 s | 1.1e-3 | values within 0.9 SE of exact |

All the values agree with the exact ones within 2 SE. The forced folders' gains, about 1 bb each, are real:
always folding is far from a best response.

The evaluator meets V6's per-seat budget, but only in a weak sense. At 2^24 deals the plug-in gain is at
most 0.4 mbb per seat; at 2^26 it is at most 0.08 mbb. Phase B's lower estimates are consistent with zero.
The plug-in is not an upper confidence bound (§9).

Throughput is about 37 M deals per second for 3 seats and 3.7 M per second for 6 seats, counting both
phases.

## 7. Portfolio cross-check (matching conventions)

The portfolio's push/fold solvers were run in a scratch clone at e5e558b:

* `pushfold/headsup`: CFR+, f32, its own u16 tables.
* `pushfold/threeway`: the independent_classes model: two-player pots priced with the heads-up equity, deal
  weights the three-way counts, the side pot with the heads-up equity.

Two drivers (`tools/pushfold_ref/portfolio/*.rs`, public API only) are copied into the clone's `examples/`
directories as untracked files. The clone's tracked files are untouched, and nothing of the portfolio is
in gpusolver. Only class-level strategies are compared.

Configurations: 10,000 iterations each, on the whole grid (5-25 bb, no ante, heads-up and 3-handed) and the
V1 / V5 configurations. On the Mac this took 11 minutes in all: 0.09 s per heads-up run, 22-26 s per
three-way run. The profiles were then imported into the matching game:

* on the portfolio's own tables (`--portfolio-tables`), which is its game;
* on our tables, under independent_classes.

**Their exploitability against our exact evaluation of their profile** (V1: within 1e-3 relative; "factor 2
explicit"). Both of their solvers report NashConv, the sum over seats: the ratio is 1, not 2.

* Low iteration counts (20, 100 and 300; HU 5/10/20 bb, HU 10 bb + ante, 3-way 10/10/10, 5/5/5 + ante,
  8/5/3 + ante):
  * three-way: within 4e-5 relative at every count (NashConv 2.2e-5 to 4.8e-3);
  * heads-up: within 2e-7 bb in absolute terms, which is the f32 floor. That is within 5e-5 relative at 20
    iterations (NashConv 2.0-4.2e-3), up to 1.7e-3 at 100 iterations (5 bb, NashConv 1.1e-4), and up to
    3.3e-3 at 300 iterations (1.8-2.8e-5).
* At 10,000 iterations their heads-up figure is f32 noise. It ranges from −2.5e-7 to +3.8e-7, and several are
  negative. Our evaluation of the same profiles is 1.4e-8 to 2.2e-7. Their three-way figure is within 1 % of
  ours at most depths, and within 18 % at 5/5/5 + ante (1.9e-8 against 2.3e-8). The 1e-3 criterion is
  therefore met whenever NashConv is above about 2e-4 bb heads-up, where the f32 floor is below 1e-3 of it.
  Three-way meets it at every level we tried.

**Their solutions against ours** (`docs/charts/pushfold/compare_portfolio.csv`; ours in independent_classes,
theirs on their tables):

| Set | max \|range % diff\| | max \|value diff\| | max \|p diff\| where the action-value gap > 1e-3 bb |
|---|---:|---:|---:|
| heads-up 5-25 bb | 0.0032 pp (20 bb) | 3.5e-7 bb | 0.0009 |
| 3-handed 5-25 bb | 0.034 pp (16 bb, BB vs BTN + SB) | 1.7e-5 bb (13 bb) | 0.0054 |
| V1 heads-up configs | 0.0032 pp | 3.7e-7 bb | — |
| V5 configs | 0.044 pp (3/5/8 + ante) | 1.1e-5 bb | — |

V5 compat (range % within 0.05 pp of the portfolio) holds at every configuration and depth. The remaining
differences come from three sources: table quantization (u16 against exact, up to 7.7e-6 in equity), f32,
and near-indifferent mixing.

**True card removal against the chart convention** (ours, `compare_models.csv`; max |range % diff|):

| Decision | 5-25 bb, no ante | V5 configs, ante 0.125 |
|---|---:|---:|
| BTN opening | 0.28 pp | 0.58 pp |
| heads-up after a fold (SB after BTN folds; BB facing SB) | 1.55 pp (SB, 14 bb) | 2.71 pp (BB vs SB, 8/5/3) |
| BB facing BTN with SB folded | 0.86 pp | 2.58 pp (5/5/5) |
| SB facing BTN all-in, BB still to act | 0.61 pp | 0.30 pp |
| three-way pots (BB facing BTN all-in and SB call) | 0.41 pp | 1.38 pp (8/5/3, side pot) |
| seat values | 3.2 mbb | 6.9 mbb |

The plan quoted 1.9 pp heads-up after folders and 3.7 pp three-way between conventions. Here the largest
differences are 2.7 pp after a fold and 1.4 pp in three-way pots. Our NashConv is ≤ 1e-7, so these
differences are real, not noise. Whole classes switch action between the models. For example, at 10 bb SB
folds 43s after a BTN fold under true card removal and pushes it under the chart convention.

## 8. Tests

| Test | What |
|---|---|
| `gs_pushfold_tests` (8 cases, about 5 s) | pots and fixed terms of a 3-seat side-pot terminal, zero-sum; **the class algebra against gs_mccfr's exact deal-walk evaluator** on a toy deck (4 ranks x 2 suits, 1 hole card, 1 board card; enumerated class tables): values, best-response values and NashConv of a random profile to 1e-11, heads-up and 3 seats (stacks 4/4/4, 5/8/3, 3/5/8, 6/2/6, with and without ante, both models); solver convergence on the toy deck; V1 (the table above, 1e-5 bb, 0.05 pp, NashConv ≤ 1e-7, AA pure, push monotone over the four depths); sampled = exact on heads-up; `.pfref` round trip; refusals (4 seats exact, 3 seats without three-way tables, a flop root) |
| `pushfold_ref_check_hu` | the heads-up fixtures re-evaluated and re-solved (NashConv ≤ 1e-7, values within 1e-6, range % within 0.05 pp) |
| `pushfold_ref_check_threeway` | the 10 three-handed fixtures re-evaluated (skips without the cache tables) |
| `pushfold_ref_resolve_threeway` | re-solves two of them (opt-in: `GPUSOLVER_PUSHFOLD_FULL_TESTS=1`; 7 min on the loaded Mac, 109 s on the box) |
| `pushfold_ref_sampled_threeway`, `pushfold_ref_sampled_reduction` | the sampled evaluator at 2^20 deals against the 10/10/10 true-game fixture, as is and padded to 4 seats |
| `pushfold_ref_check_pfref_py` | `check_pfref.py` on all 25 fixtures (V1 table, V5 portfolio tolerances) |
| `gs_core_header_check_gs_pushfold` | the library's headers include nothing outside gs_equity, the rules layer and its own |

* **Mac:** full ctest, 66 tests, all pass. 7 skip: the two schema validators, four MC2t opt-in tests and the
  opt-in re-solve. The opt-in re-solve then passed separately (408 s).
* **Box:** full ctest with CUDA (`linux-clang-cuda`), and with `GPUSOLVER_PUSHFOLD_FULL_TESTS=1` and the cache
  tables. 67 tests, all pass, including `gpusolver_cuda_tests` (29 s) and the re-solve (109 s). 6 skip: the
  schema validators and the MC2t opt-in tests.

## 9. Deviations from the plan

* **Fixture size.** The fixtures total 688 KB for 25 files; the plan estimated under 200 KB for about 20.
  Our files carry action values (`ev` rows), which the gap-gated comparisons use. The portfolio files carry
  none. Every file is under 60 KB, far below the 5 MB rule.
* **The portfolio's exploitability within 1e-3 relative** holds only above its f32 floor of about 2e-7 bb
  (§7). Heads-up, that means NashConv ≥ 2e-4. At 10,000 iterations their heads-up figure is noise, sometimes
  negative. The check is made at 20-300 iterations instead.
* **V1's other checks.**
  * The Sklansky-Chubukov bound is not checked.
  * "Class = combo value" holds by construction: combos of a class are suit-isomorphic.
  * The deal-walk test checks the class algebra against a combo-level enumeration on the toy deck.
  * "Monotone in S" is tested for the push range at the four V1 depths. It does not hold for the range above
    21 bb (§6), but the value is monotone everywhere.
* **V5 tolerances.** "Reference NashConv ≤ 1e-5" is exceeded by two orders of magnitude: every reference is
  ≤ 1.4e-7. V5's "ES at 1e7 ≤ 4e-4" belongs to MC6 (the ES engine).
* **Three-handed convergence on the toy deck.** It stalls at about 2e-5 bb. The test therefore asks for a
  1e4 reduction from uniform, not a fixed bound. On 169 classes every run reached 1.4e-7 or better.
* **The sampled evaluator gives a lower estimate (phase B) and an upward-biased plug-in (phase A), but no
  upper confidence bound.** V6's "gain_s ≤ 1 mbb per seat" is met by the plug-in at 2^24 deals or more, but
  that is not a guarantee. An upper bound needs a different design (§10, question 3).
* **Ties split fractionally.** The odd-chip rule is not modeled (at most one chip unit per tie; §2).
* **Seats.** Exact solving is limited to 3 seats by the class tables (4-way tables are not planned,
  mc2t.md §4.2). The tree handling, the terminal model, `.pfref` and the sampled evaluator take any N. The
  exact code refuses 4+ seats explicitly.

## 10. Open questions for the user

1. **Charts in the repo.** Commit the M1a charts as text/CSV under `docs/charts/pushfold/` (632 KB, as done),
   or keep them out of the repo and regenerate them on demand?
2. **Grid.** 5-25 bb in 1 bb steps, no ante, equal stacks. Do you also want ante charts (0.125 bb, or a BB
   ante) or unequal three-handed stacks for M1a?
3. **Sampled NashConv for 4+ seats.** Is the reported pair enough: an unbiased lower estimate with standard
   error, plus an upward-biased plug-in? The alternative is a certified upper bound, for example a
   held-out-deal confidence bound on each class's best action value with a union bound over infosets. That
   costs more deals and design work, and would belong to MC6 or MC12b.
4. **preflop_scope.md §9.1 #10** leaves open whether `tools/pushfold_ref` may build the portfolio at e5e558b in
   a scratch clone. This package's instructions did so (§7). Should that be recorded as decided?

## 11. Merge notes

* **New files:**
  * `cmake/GsPushfold.cmake`, included from `CMakeLists.txt` right after `GsMccfrRules`;
  * `include/gpusolver/pushfold/`, `src/pushfold/`;
  * `tools/pushfold_ref/`;
  * `tests/pushfold/`, `tests/data/pushfold_ref/`;
  * `docs/charts/pushfold/`, `docs/design/mc5.md`.

  `tests/CMakeLists.txt` adds `add_subdirectory(pushfold)` and the gs_pushfold header check at its end. No
  existing source file changed. In `docs/design/preflop_scope.md`, the status line and the M1a row now
  record MC5.
* **Depends on MC2t**, which is unmerged. Merge it first; this branch sits on top of it.
* **For MC6:**
  * `pushfold_exact` registration wraps `ClassGame` + `solve` + `evaluate_exact`.
  * Capabilities: `exact_values` and `exploitability` true, 2-3 seats.
  * `.pfref` can serve as the V5 ES fixture source.
  * `evaluate_sampled` is the 4+-seat NashConv for V6. Its padded reduction is the seat-reduction test.
  * The `isolver chart` command can reuse `pushfold_ref chart`'s writers (`tools/pushfold_ref/main.cpp`,
    `cmd_chart`).
  * gs.spot/2 seat order and the stack convention are those of §2.
* **CTest:**
  * The three-handed checks need the cache tables (`GPUSOLVER_EQUITY_DIR`) and skip without them.
  * CI without the cache runs only the heads-up and sampled tests and the Python check. The sampled tests need
    no tables.
  * `GPUSOLVER_PUSHFOLD_FULL_TESTS=1` enables the slow re-solve.
