# MC5: exact push/fold references (results, 2026-12-07)

Spec: docs/design/preflop_scope.md §8 row MC5 and milestone M1a, §6 V1 / V5 (and V6, which uses the sampled
evaluator), §9.1 #2. True card removal is the reference. The independent-classes mode exists only to validate
against chart conventions. Contract: mccfr.md §1, §3 (`pushfold_exact`). Branch `mc/mc5-exact-refs`, on
`mc/mc2t-equity-tables`; both merged together into main. Not in scope: the `isolver chart` command and the engine
registration (MC6).

## 1. What was done

| Scope item | Result | Where |
|---|---|---|
| `pushfold_exact`, 2 and 3 seats | full-width vector CFR over the 169 classes on MC3's compiled `PreflopTree`; DCFR(1.5, 0, 2) by default, CFR+ as an option; exact class-level chance model (§2) | `include/gpusolver/pushfold/pushfold.hpp`, `src/pushfold/pushfold.cpp` |
| True card removal (reference) | a folded or non-eligible hand's cards are dead: a two-seat pot uses E2[i, j \| k]; deal weights are the exact three-way counts | `TerminalModel::kTrueGame` |
| Chart-convention mode | a two-seat pot uses the heads-up equity and ignores the third hand; the weights are still the three-way counts (the portfolio's model) | `TerminalModel::kIndependentClasses` |
| Exact N-seat NashConv, 2 and 3 seats | per seat: terminal counterfactual values, then a bottom-up pass gives the value, the best response and each action's value per class; NashConv = Σ gains | `evaluate_exact` |
| Monte Carlo NashConv, any N ≤ 10 | two phases over uniform deals (true game): response selection, then an unbiased evaluation of the response's gain with standard errors, every action value per (decision, class) with its standard error, and a joint 95 % upper confidence bound on each seat's gain; bitwise identical for any thread count (§3, §12) | `include/gpusolver/pushfold/sampled.hpp`, `src/pushfold/sampled.cpp` |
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
* **Action values (fix round, §12).** Phase B also walks each deal's tree bottom-up and records, for every
  decision and the actor's class, each action's counterfactual value (the seat continuing with the profile
  below it). Their means per dealt hand of the class are the exact evaluator's `action_value_bb`; they come
  with standard errors. The sums are 128-bit fixed point, so they do not depend on the order of the deals.
* **Upper confidence bound (fix round, §12).** When a seat acts at most once on every path, which holds for
  every push/fold tree, its gain is Σ_c P(c) Σ_d max_a E[q(d, a) − q(d, profile) | c]. Replacing each
  conditional mean by mean + z·SE, with z Bonferroni-corrected over all cells of all seats, gives a joint
  95 % upper bound on every seat's gain. It is NaN for a seat that acts twice on some path.
* **Random numbers.** Each deal uses xoshiro256**, seeded by splitmix64 from (seed, phase, deal index).
  Phase-B partial sums are reduced in chunk order. Results are bitwise identical for any thread count.
* **Reduction test.** `pushfold_ref sampled --pad K` adds K seats in the earliest positions that always
  fold, with no antes (an extra seat's ante would change the pot, so ante spots cannot be padded). The
  folders' cards are uniformly random dead cards, so the original seats' values, gains and action values
  equal the exact reference's. The tool compares the values within z = 4 standard errors. It checks that
  each gain's lower estimate is at most 4 standard errors above the exact gain and that the exact gain is
  under the upper bound. It compares every action value with the file's `ev` rows (mean z² ≤ 1.1, §12).
* **How this reads V6.** V6 asks for "BR exact for 2/3-way terminals, Monte Carlo with CI for 4+-way and
  folded-card removal". Under true card removal a folded hand's cards stay dead. With four or more seats,
  even a terminal with two or three live hands depends on every dealt hand, and no 2- or 3-way class table
  prices it. We therefore read V6 by seat count: exact for games of 2 and 3 seats (`evaluate_exact`), Monte
  Carlo for 4+ seats (`evaluate_sampled`), whatever the number of live hands at a terminal.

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
| `portfolio_3max_independent_classes_{5bb_ante, 10bb_ante, 8_5_3_ante, 3_5_8_ante, 10bb}` | same (re-imported in the fix round, §12) | 2.3e-8 / 2.0e-7 / 1.1e-7 / 7.5e-8 / 6.9e-8 | 6fdc16be / e7d6f03d / 541d980c / 7142fe91 / 3a3b522a |

"_ante" is 0.125 bb per seat. Mixed stacks are named BTN_SB_BB in bb (8_5_3 = BTN 8, SB 5, BB 3). The
`3max_*` files were made on the box. The `hu_*` and `portfolio_*` files were made on the Mac. The box's
heads-up files differ from the Mac's in the last digits only: values and range % are equal as printed.

**Charts** (`docs/charts/pushfold/`, 648 KB on disk, README there; made on the box). The sha256 of each file:

| File | sha256 |
|---|---|
| `hu.csv` | 415ec8d9493a961b… |
| `hu.txt` | 66c1c0cc2967151093… |
| `hu_summary.csv` | 0e71f82b3499d798… |
| `3max_true_game.csv` | d62a6d6edc547b16… (fix round; was 7417a697…) |
| `3max_true_game.txt` | 7fd338e693b56034… (fix round) |
| `3max_true_game_summary.csv` | 7956696552b76507… (fix round) |
| `3max_independent_classes.csv` | 96761311d900dce5… |
| `3max_independent_classes.txt` | a836823c0cf3b44f… |
| `3max_independent_classes_summary.csv` | c69df0dd1dc693aa… |
| `compare_portfolio.csv` | e6b879b4a8ef0b4f… (fix round) |
| `compare_models.csv` | 9adf9e1a28a11de1… (fix round) |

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
  * all 42 depths reached ≤ 1e-7 except true game 23 bb, at 1.38e-7 after 10,000 iterations (the cap).
    The fix round re-solved it with a 30,000 cap: 9.83e-8 after 12,500 iterations (§12).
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

At 2^24 deals the plug-in gain is at most 0.4 mbb per seat; at 2^26 it is at most 0.08 mbb. Phase B's
lower estimates are consistent with zero. The plug-in is not an upper confidence bound. The fix round added
one (§12): at most 2.0 mbb per seat at 2^26 deals and 0.52 mbb at 2^28.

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

* on the portfolio's own tables (`--portfolio-tables`), expanded as the portfolio expands them (since the
  fix round, §12), which is its game;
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

These are differences of **range %** between two equilibria. The plan's figures in preflop_scope.md §4.1
measure something else: **equity** shifts of single matchups. Its 1.9 pp is the heads-up shift after
folders. Its 3.66 pp is A5o against KQo with K7o dead: a heads-up pot with a third hand folded (the review
reproduced 3.662 pp on our E2 table), not a three-way pot. That figure therefore belongs with the "heads-up
after a fold" and "BB facing BTN with SB folded" rows above, where the ranges move by up to 2.7 pp. The two
metrics cannot be compared number for number: an equity shift moves a range only where a class is near
indifference. Our NashConv is ≤ 1e-7, so the range differences are real, not noise. Whole classes switch action between the models. For example, at 10 bb SB
folds 43s after a BTN fold under true card removal and pushes it under the chart convention.

## 8. Tests

| Test | What |
|---|---|
| `gs_pushfold_tests` (10 cases since the fix round, about 8 s on the loaded Mac; the two new cases are in §12) | pots and fixed terms of a 3-seat side-pot terminal, zero-sum; **the class algebra against gs_mccfr's exact deal-walk evaluator** on a toy deck (4 ranks x 2 suits, 1 hole card, 1 board card; enumerated class tables): values, best-response values and NashConv of a random profile to 1e-11, heads-up and 3 seats (stacks 4/4/4, 5/8/3, 3/5/8, 6/2/6, with and without ante, both models); solver convergence on the toy deck; V1 (the table above, 1e-5 bb, 0.05 pp, NashConv ≤ 1e-7, AA pure, push monotone over the four depths); sampled = exact on heads-up; `.pfref` round trip; refusals (4 seats exact, 3 seats without three-way tables, a flop root) |
| `pushfold_ref_check_hu` | the heads-up fixtures re-evaluated and re-solved (NashConv ≤ 1e-7, values within 1e-6, range % within 0.05 pp) |
| `pushfold_ref_check_threeway` | the 10 three-handed fixtures re-evaluated (skips without the cache tables) |
| `pushfold_ref_resolve_threeway` | re-solves two of them (opt-in: `GPUSOLVER_PUSHFOLD_FULL_TESTS=1`; 7 min on the loaded Mac, 109 s on the box) |
| `pushfold_ref_sampled_threeway`, `pushfold_ref_sampled_reduction`, `pushfold_ref_sampled_rejects_independent_classes` | since the fix round (§12), the sampled evaluator at 2^24 deals: 8/5/3 + ante as is and 10/10/10 padded to 4 seats, values, gains and every action value against the true-game fixtures; the independent-classes 8/5/3 + ante file must be rejected |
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
* **V5 tolerances.** "Reference NashConv ≤ 1e-5" is met with two orders of magnitude to spare: every
  reference is ≤ 1e-7 (≤ 1.4e-7 before the fix round). V5's "ES at 1e7 ≤ 4e-4" belongs to MC6 (the ES
  engine).
* **Three-handed convergence on the toy deck.** It stalls at about 2e-5 bb. The test therefore asks for a
  1e4 reduction from uniform, not a fixed bound. On 169 classes every run reached 1.4e-7 or better.
* **The sampled evaluator's upper confidence bound** (added in the fix round) is conservative: each class and
  decision adds its own z·SE. On the 10/10/10 fixture it is at most 2.0 mbb per seat at 2^26 deals and
  0.52 mbb at 2^28 (§12). So V6's "gain_s ≤ 1 mbb per seat (95 % CI)" needs about 2^28 deals per check at
  3 seats. The bound needs every seat to act at most once on each path, as in push/fold; deeper trees get
  NaN (§10, question 3).
* **V6 by seat count.** Exact for 2 and 3 seats, Monte Carlo for 4+ (§3: under true card removal no 2- or
  3-way class table prices a 4+-seat game, whatever the live hands at a terminal).
* **The 4+-seat paths** are tested against a brute-force simulation on a 5-seat spot and an exact pot check
  on 5- and 6-seat terminals (§12). There is no exact 4+-seat reference to test against.
* **Ties split fractionally.** The odd-chip rule is not modeled (at most one chip unit per tie; §2).
* **Seats.** Exact solving is limited to 3 seats by the class tables (4-way tables are not planned,
  mc2t.md §4.2). The tree handling, the terminal model, `.pfref` and the sampled evaluator take any N. The
  exact code refuses 4+ seats explicitly.

## 10. Open questions for the user

The user answered all four on 2026-12-07 (recorded by MC6):

1. **Charts in the repo.** Commit the M1a charts as text/CSV under `docs/charts/pushfold/` (648 KB on disk, as done),
   or keep them out of the repo and regenerate them on demand? **Decided: the charts stay committed.**
2. **Grid.** 5-25 bb in 1 bb steps, no ante, equal stacks. Do you also want ante charts (0.125 bb, or a BB
   ante) or unequal three-handed stacks for M1a? **Decided: equal stacks only for now** (no ante charts,
   no unequal three-handed stacks).
3. **Sampled NashConv for 4+ seats.** The fix round added a joint 95 % upper confidence bound (§12). It
   reaches V6's 1 mbb per seat at about 2^28 deals on a 3-seat profile (55 s on 4 cores of the loaded Mac);
   6 seats cost about 7 times as much per deal. Is that cost acceptable for V6 in MC6? Or should a tighter
   bound (variance reduction, or a bound for trees where a seat acts twice) be planned for MC6 or MC12b?
   **Decided: accepted** (the 1 mbb V6 bound at about 2^28 deals per 3-seat check). Also decided: the three-way
   and E2 tables are generated only by an explicit command (mc2t.md §9 question 2; done in MC6).
4. **preflop_scope.md §9.1 #10** leaves open whether `tools/pushfold_ref` may build the portfolio at e5e558b in
   a scratch clone. This package's instructions did so (§7). Should that be recorded as decided? **Decided:
   yes** (the portfolio is built and run in a scratch clone and never modified); preflop_scope.md §9.1 #10
   records it.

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
    no tables. Since the fix round they check the true game's action values cell by cell. They are the only
    CI tests that tell the true game from the independent-classes model on the real deck. Each takes 2-7 s
    on 4 threads.
  * `GPUSOLVER_PUSHFOLD_FULL_TESTS=1` enables the slow re-solve.

## 12. Fix round (adversarial review of 198c2fa)

The review found no blockers and no majors, and six minor findings and four nits. Each was first checked
against the code; all ten were confirmed. All were fixed, except two sub-items of MINOR 3 (below).

| Finding | Done |
|---|---|
| **MINOR 1**: the sampled CTests could not tell the true game from the independent-classes model (seat values differ by at most 7 mbb, about 4 SE at 2^20 deals), and CI never ran the real-table E2 path | Phase B now estimates every action value per (decision, class) with its standard error (§3). `pushfold_ref sampled` compares them with the file's `ev` rows cell by cell: z = (sampled − exact) / SE, gate mean z² ≤ 1.1. The CTests run at 2^24 deals. 8/5/3 + ante as is covers the side pot with a short, live, non-eligible BB. 10/10/10 is padded to 4 seats. A negative control must reject the independent-classes 8/5/3 + ante file (`--expect-mismatch`). |
| **MINOR 2**: true game 23 bb at 1.38e-7, above the plan's 1e-7 reference gate; three-handed gates at 1e-6 | Re-solved on the box with a 30,000-iteration cap and the same stopping rule: 9.83e-8 after 12,500 iterations (266 s on 8 threads at nice 10, box load 13-21). Values move by at most 1e-6 bb, range % by at most 0.0006 pp. Only the 23 bb rows of the three `3max_true_game` chart files and of `compare_models.csv` change. The three-handed CTests (check and opt-in re-solve) and `check_pfref.py` now gate our references at 1e-7. `make_refs.sh` uses the 30,000 cap; every other run stops where it did. |
| **MINOR 3**: no upper confidence bound for 4+ seats; 4+-seat paths untested; `--pad` refuses antes | A joint 95 % upper bound on each seat's gain (§3), checked against the exact gain in `sampled`. Two new unit tests. `pushfold_terminal_utility_multiway_matches_layered_pots`: every terminal of 5- and 6-seat spots (unequal and equal stacks, with and without ante), with random ranks with many ties, against a pot layering written independently of `build_pots`; this covers all 6 and 22 terminals with 4+ hands all-in and their side pots. `pushfold_sampled_multiway_matches_brute_force`: a 5-seat spot with unequal stacks, antes and a random profile that never folds or pushes for sure. Its sampled values must match a brute-force simulation (its own deals, sampled actions, the independent layering) within the standard errors, and must be zero-sum. A mutation (antes paid to the top layer instead of the main pot) makes both tests fail. **Not done:** padding ante spots, because an extra seat's ante changes the pot, so the padded game is not the original; and a seat-permutation test, because positions break the seats' symmetry in push/fold and the brute-force test covers the same paths. |
| **MINOR 4**: §7 set the plan's equity shifts against range % differences, and filed the 3.66 pp under three-way pots | §7 now says these are different metrics and maps the 3.66 pp (A5o vs KQo with K7o dead) to the heads-up-after-a-fold rows. |
| **MINOR 5**: the portfolio's three-way shares were not expanded as the portfolio expands them when a slot repeats a class | `portfolio_tables` now writes in the portfolio's order (`equities()`, constants.rs), the last write winning. Repeated classes get the quantized share of the lower position: mid == hi gives both q_mid, and lo == mid gives both q_low. The old expansion was not zero-sum at those slots either: it gave both repeated seats q1 or the remainder. The portfolio's game is zero-sum only to its quantization, so `check` allows 1e-7 bb for the sum of values on `--portfolio-tables` (1e-9 otherwise). The five `portfolio_3max_*` fixtures were re-imported: strategies unchanged, values within 3.5e-9 bb, NashConv within 1.9e-10. All five now pass `check --portfolio-tables` (sums of values −0.9e-9 to −4.9e-9). `compare_portfolio.csv` was regenerated: only the last printed digit of some values changes. The V5 compat maximum is still 0.0439 pp. |
| **MINOR 6**: the 4+-seat reading of V6 was not stated | §3 and §9 state it: exact by seat count (2 and 3), Monte Carlo for 4+. |
| NIT 1: chart README said `.` = never | "under 0.5 %", in the README and in `grid_text`'s comment. |
| NIT 2: the drivers' comments named `examples/gs_dump.rs` | They name `gs_dump_headsup.rs` / `gs_dump_threeway.rs`, as `portfolio_run.sh` writes them. |
| NIT 3: three CSV columns all named `at` | `at_range`, `at_p`, `at_p_gap` (`compare_refs.py`; both CSVs regenerated). |
| NIT 4: "exceeded by two orders of magnitude" | "met with two orders of magnitude to spare" (§9). |

Also fixed: the sha256 of `hu_summary.csv` in §5 was mistyped (0e71f82b3499d798…, unchanged file).

**The action-value check** (Mac, 4 threads, 1,859 cells per three-handed file; phase B at 2^24 deals, seed 1):

| File, as the reference | mean z² | max \|z\| | \|z\| > 4 | Verdict |
|---|---:|---:|---:|---|
| `3max_true_game_8_5_3_ante` | 1.034 | 3.89 | 0 | consistent |
| `3max_true_game_10bb` | 1.036 | 3.75 | 0 | consistent |
| `3max_true_game_10bb`, padded to 4 / 6 seats | 0.978 / 0.988 | 4.17 / 3.80 | 1 / 0 | consistent |
| `hu_10bb`, padded to 6 seats (507 cells) | 0.933 | 3.47 | 0 | consistent |
| `3max_independent_classes_10bb` | 1.285 | 5.19 | 2 | rejected |
| `3max_independent_classes_8_5_3_ante` | 1.701 | 6.36 | 14 | rejected |
| `3max_independent_classes_3_5_8_ante` | 1.980 | 7.61 | 31 | rejected |

The excess of the wrong model (0.29-0.98) is what the review predicted from its 4e8-deal probe (0.3-1 at
2^24). The deals are seeded, so the CTests are deterministic. The gate leaves 0.06 above the true game's
1.036 and 0.19 below the weakest wrong-model file.

**The sampled evaluator, re-measured** (Mac, 4 threads, load 15-17; the 10/10/10 true-game fixture; deals
per phase; upper bounds in mbb per seat, SB / BB / BTN, then the folders):

| Seats | Deals | Time | Upper bound per seat (mbb) | NashConv bound (mbb) |
|---|---:|---:|---|---:|
| 3 | 2^22 | 0.9 s | 33.5 / 32.6 / 19.2 | 85 |
| 3 | 2^24 | 3.6 s | 8.3 / 7.1 / 4.6 | 20 |
| 3 | 2^26 | 15.2 s | 2.0 / 1.4 / 0.94 | 4.4 |
| 3 | 2^28 | 54.9 s | 0.52 / 0.42 / 0.14 | 1.07 |
| 4 (CO folds) | 2^24 | 9.3 s | 9.2 / 7.7 / 5.2; CO 1,130 (true gain 1,060) | — |
| 6 (UTG, HJ, CO fold) | 2^24 | 65.7 s | 9.8 / 9.7 / 6.4; folders 1,130-1,140 | — |
| 6, heads-up 10 bb padded with 4 folders | 2^24 | 45.9 s | SB 9.0, BB 3.0 | — |

The values, lower gain estimates and plug-ins are, as printed, those of the §6 table: the same seeds give the
same per-seat results. The bound shrinks faster than 1/√deals, because a class whose best action is clearly
ahead stops contributing once its other actions' mean + z·SE falls below zero. Each deal now also walks the
tree once more for the action values. On this loaded Mac, 3 seats run at about 9 M deals per second
counting both phases, and 6 seats at about 0.5 M.

**Tests after the fix round:**

* **Mac** (`build/mc5`, 4 threads): full ctest, 67 tests, 60 pass and 7 skip (the two schema validations,
  the four opt-in gs_equity full-table tests and the opt-in three-handed re-solve). The run used the cache
  tables, so `pushfold_ref_check_threeway` ran at the 1e-7 gate. `gs_pushfold_tests` has 10 cases and takes
  about 6 s; the three sampled CTests take 1.7-4.0 s.
* **Box** (CUDA build, -j8 at load 13-21): full ctest with `GPUSOLVER_PUSHFOLD_FULL_TESTS=1`, 67 tests, 61
  pass and 6 skip (the schema validations and the gs_equity full-table tests); the three-handed re-solve passed
  at the 1e-7 gate in 336 s. `gpusolver_cuda_tests` ran on its own on the idle GPU and passed (16 s).
* **Reference checks:** `check_pfref.py` on all 25 fixtures passes with the tightened 1e-7 three-handed gate;
  `check --portfolio-tables` passes on all five `portfolio_3max_*` files.

**Where things are:** the re-solved 23 bb `.pfref` replaces the old one in `mc5/chart_pfrefs/` on the box and
in the package's scratch directory on the Mac. The old one is kept next to it as `3max_true_game_23bb.old.pfref`
(on the box in `mc5/fix23/`). The portfolio JSON outputs used for the re-imports are the original runs (same
clone at e5e558b; the strategies did not change).
