# MC12a: local best response against heads-up blueprints

Package MC12a of the preflop roadmap (preflop_scope.md §8; validation stage V7, §6). Built 2026-12-09 on branch
`wf/mc12a`. Local best response (LBR; Lisý & Bowling 2017, "Equilibrium Approximation Quality of Current No-Limit
Poker Bots", AAAI-17 Workshop on Computer Poker and Imperfect Information Games) gives a lower bound on a heads-up
blueprint's exploitability in the full game, cheaply. It plays real hands against the blueprint and needs no
traversal of the blueprint's tree. MC11's T1 measures a single flop subgame exactly; LBR measures the whole game,
preflop included, with sampling error.

## 1. What was built

| Part | What | Where |
|---|---|---|
| Library | `nlhe::local_best_response(game, policy, LbrOptions, pool)` → `LbrResult` (§2) on any heads-up `PreflopGame` and `Policy`: a live engine's, an opened file's, or a test's hand-built profile. `post_terminal_utility`: the game's postflop payoff at the terminals of a template or a richer tree | `src/mccfr_engine/lbr.{hpp,cpp}` (in `gpusolver_mccfr`) |
| Shared translation | MC11's T2 helpers (`richer_spot`, `pseudo_harmonic_low`, `RichMap`, `map_rich`) move from `src/api/flop_eval.cpp` to `gpusolver_spot`, so the engine layer can use them. Their behaviour is unchanged, and flop_eval keeps its `detail::` names for MC11's tests | `src/spot/rich_tree.{hpp,cpp}` |
| API | `Solution::lbr(LbrQuery)` → `LbrReport {status, report_json, lbr_mbb, se_mbb, deals, seconds}` on a live job or an opened file. The backend copies a snapshot under its lock (preflop profile, postflop rows as f32, tree, settings, buckets) and the measurement runs outside the lock, on its own thread pool. The report is `gs.lbr/1` (§2.4) | `include/gpusolver/api/{types,engine}.hpp`, `src/session/solve_backend.hpp` (`lbr_runner`, default kUnsupported), `src/api/facade.cpp`, `src/mccfr_engine/preflop_backend.cpp` (`PreflopBackend::lbr_runner`, `run_lbr`) |
| Tool | `mc12a_lbr train` trains a heads-up blueprint in process (like `mc10_blueprint train`) and runs LBR at chosen report points. `mc12a_lbr file SOLUTION [--path P]` runs it on a saved solution through `Solution::lbr`. It is multi-threaded, and the seeds are deterministic. Its default is V7's headline variant (preflop `lbr`, `calling_range`, §5); `--paper` adds the paper's variant on the same strategy | `tools/mccfr/mc12a_lbr.cpp` |

## 2. The algorithm

### 2.1 The responder

At each of its decisions the responder:

* **Keeps a belief** over the blueprint's 1,326 combos: the initial weight times the blueprint's probability of
  every action it has been seen to take, with the responder's cards and the board removed. Preflop uses the
  class row; postflop uses the row of the combo's bucket on the actual board.
* **Values each action** assuming that from the next action on both players check or call to the end. This is
  the paper's rollout: the check/call walk (check, else call, else the first non-fold child) reaches the terminal
  whose chips decide the win/lose amounts.
  * A fold is worth 0 relative to now.
  * A check or call is worth its showdown equity against the belief.
  * A bet or raise is worth `fp · pot + (1 − fp) · (showdown at the bet's size)`. Here `fp` is the
    belief-weighted probability of the blueprint's own fold row at the child.
  * Equity is exact: each hero hand against each opponent combo over every runout of the remaining board cards.
    It is computed lazily, once per street per hand.
  * The called branch's equity is either against the whole belief (`range`, the paper's Algorithm 1) or against
    the part of the belief that does not fold (`calling_range`).
* **Plays the best action.** Ties go to the first action in tree order.

**Preflop** has two modes:

* `call` (the paper's default): check or call.
* `lbr`: the same local rule with all-in equities from the heads-up class table (`hu_class.gseq`, per class pair).
  This is exact for class-based beliefs. Real flops are still dealt and played.

**Extra sizes**: `--extra 25,150` gives the responder extra bet sizes, as pot percentages, on every postflop
street. It then plays in MC11's T2 richer tree (`richer_spot` of the root's template spot, the responder's
position only). The blueprint answers an off-template bet through `map_rich`: pseudo-harmonic translation,
rounded to the likelier size, so the blueprint plays one fixed strategy. Only bets get extra sizes; raises keep
the blueprint's.

**Unmapped blueprint decisions.** The translation cannot place some blueprint decisions of the richer tree: the
template has no decision left there. Typically the responder's bet maps to the template's all-in, the blueprint
calls, and the richer tree goes on with chips behind, while the template's node is the all-in's runout and
showdown. There the blueprint plays the template's own continuation, passively: check, else call (never a fold,
never a bet). The responder values a bet into such a node with the same rule (fold probability 0, the calling
range is the whole belief).

* **Why passive.** The blueprint's plan at that point is to see a showdown with all its chips in. Checking and
  calling to the end is that plan in the richer tree, and it never commits more than the template's all-in.
  Before the review fix the blueprint played such nodes uniformly at random, folds included: the responder bet
  into them with any hand and the blueprint folded a third of the time with the nuts. That leak was built into
  the measurement, not the blueprint's.
* **Still a lower bound.** The blueprint as played is one fixed strategy in the richer game: its rows, the
  deterministic translation, and the passive continuation. The responder's policy is a strategy in the same game,
  so its mean value (no rake) is at most that strategy's exploitability, up to the error. What is bounded is the
  blueprint as deployed with this translation, which is what playing a real opponent with extra sizes would
  meet. The leak that remains is the translation's own: calling a smaller bet as if it were all-in, then facing
  further bets.
* **Reported apart.** `unmapped_decisions` counts the visits and `unmapped_actions` what the blueprint played
  there (by construction only checks and calls). `unmapped_runs` counts the runs that reached one, and
  `unmapped_value_mbb` gives their share of `lbr_mbb`, so `lbr_mbb − unmapped_value_mbb` is the value from runs
  that stayed on mapped lines. The API test reaches 12 such decisions in 11 of 2,000 runs, worth −10 mbb of
  1,387.
* **Ignored extras.** Without a postflop blueprint (push/fold, preflop only) extra sizes do nothing. The result
  then has a warning (`warnings`), as it has for size lists the richer tree leaves as they are (a donk street set
  to "none", one size after a raise).

### 2.2 Evaluation

* **Duplicate pairs.** Deal `i` is played twice: the responder as seat 0, then as seat 1, with the same cards per
  seat and the same board. Each pair's value is `(v0 + v1) / 2`, so the card luck largely cancels. The
  standard error is over pairs.
* **Payoffs** are the game's own: `PreflopGame::utility` at preflop terminals, and `post_terminal_utility`
  (§1) at postflop ones, with rake.
* **Bias.** Nothing is chosen from the evaluation's own samples. The responder's policy depends only on its
  information, so the mean is an unbiased estimate of the LBR policy's value. Without rake,
  `(value[0] + value[1]) / 2 ≤ NashConv / 2` (the exploitability) up to its error.
* **Rake.** With rake the game is not zero-sum. The report then says that `lbr_mbb` is the responder's mean
  winnings, not a bound on the exploitability.
* **Determinism.** Each deal uses Philox counter streams keyed by `(seed, i)`: one stream for the deal and one
  per run for the blueprint's action draws. The per-deal values are reduced in deal order, so the result is the
  same bits for any thread count. Work items are chunks of 32 deals. `max_seconds` stops at a chunk boundary;
  the result is then flagged `timed_out` and is not reproducible.
* **Memory.** Deals run in blocks of 2,048 chunks (65,536 deals). The per-deal values are kept for one block only
  (about 1.2 MB) and reduced in deal order before the next block starts, so memory does not grow with `deals`.
  `deals = 1e9` with a time cap is "as many as fit". The reduction order is the same as one pass over all deals, so
  uncapped results are the same bits as before the blocks.

### 2.3 Subgames

`LbrOptions::root` / `LbrQuery::path` (`<flop root>/D<flop>`) measures one flop subgame:

* Each seat's hand is drawn from its reach at the root: initial weight times its own preflop actions on the
  line, with true card removal.
* The turn and river are uniform from the remaining cards.
* Values are relative to half the root's pot, which is the exact engine's convention, so they compare with
  MC11's T1 best response (`br` per seat).
* The preflop rule does not apply. A subgame query with preflop `lbr` gives the same bits as with `call` and
  needs no class table. Before the review fix it was refused, so one LBR configuration could not serve both the
  whole game and its subgames.

### 2.4 `gs.lbr/1`

The contract (fields, codes, threading) is gui_contracts.md §4.19. The report has these fields:

* `source`: engine, iteration, spot key, solution id, abstraction, seat ids, bb.
* `query`.
* `units` ("mbb/hand").
* `seats[{seat, value_mbb, se_mbb}]`.
* `lbr_mbb`, `se_mbb`.
* `deals`, `seconds`, `deals_per_s`, `timed_out`.
* `raked` and `note`.
* `responder_actions`: folds, checks or calls, bets or raises, per street.
* `rich_nodes`.
* `unmapped_decisions`, `unmapped_fallback` ("check_call"), `unmapped_actions`, `unmapped_runs`,
  `unmapped_value_mbb` (§2.1).
* `warnings`.

## 3. Tests

`tests/mccfr_engine/test_lbr.cpp` (in `gpusolver_mccfr_tests`), plus the ctest smoke entry
`gpusolver_mccfr_mc12a_lbr_smoke`:

| Test | What | Measured |
|---|---|---|
| `mc12a_lbr_pushfold_matches_exact_best_response` | Heads-up push/fold at 10 bb with the committed class tables, preflop `lbr`, 200,000 deals. Four profiles: uniform, always fold, always shove and call, and a mixed one. With `calling_range`, each seat's LBR is within 4 SE of `pushfold::evaluate_exact`'s best response; here the local rule *is* the best response, since the blueprint's only answer to a shove is to fold or call. With `range`, LBR ≤ BR + 3 SE. The mean is ≤ NashConv/2 + 4 SE. Always fold gives exactly +0.5 / +1 bb with SE 0. Uniform gives LBR > 20 SE. Preflop `call` against always fold also gives +0.5 / +1 bb (no limp to fall back on, so the passive fallback shoves). Extra sizes without a blueprint: the same bits and one warning. Errors: `lbr` without the table, a wrong profile size, 0 deals | uniform: BR 0.4389 / 0.5590 bb, LBR 0.4433 ± 0.0127 / 0.5725 ± 0.0141; always shove: BR 0.3777 / 0.5682, LBR 0.3772 / 0.5755; mixed: BR 0.2533 / 0.3463, LBR 0.2529 / 0.3556 (`range`: 0.3537) |
| `mc12a_lbr_deterministic` | The same bits at 1, 3 and 4 threads (values, errors, action counts) over 70,000 deals (two blocks). Another seed gives another value. A 0.2 s cap on 2^40 deals stops early, flagged, without allocating per deal (before the blocks: `std::bad_alloc`) | |
| `mc12a_lbr_always_fold_blueprint` | The heads-up 100 bb example over synthetic 8/8/8 buckets. A blueprint that folds whenever it can and checks otherwise, preflop and postflop: LBR is exactly 750 mbb (the BB responder +0.5 bb, the SB responder +1 bb) for both preflop modes, with and without extra sizes `40,150`. The responder never folds postflop, nothing is unmapped (no runs, no value), no warnings, and richer trees exist only with extras | exact; rich trees 11,637 nodes |
| `mc12a_lbr_post_terminal_utility_equals_game` | At every template terminal of every root, for both seats and 60 random deals, with and without 5 % rake (cap 300): `post_terminal_utility` equals `PreflopGame::utility` within 1e-9 | > 10,000 terminals each |
| `mc12a_lbr_api_and_exact_subgame` | MC11's tiny 20 bb blueprint (4 deterministic rounds, synthetic 8/8/8): `Solution::lbr` live and on the saved file (`gs.lbr/1` shape, seats BB/SB, the same bits twice). Extra sizes `25,150` with preflop `lbr` and `calling_range` on 1,000 deals: unmapped decisions occur but are few (0 < n < deals / 10), the blueprint only checks or calls there, the runs that reach one are at most the visits, no warnings. The subgame `C/X/DQsJh2h` against `evaluate_flop`'s T1: each seat's LBR ≤ T1 `br` + 3 SE, the mean ≤ T1 exploitability + 3 SE, and LBR > 3 SE; with preflop `lbr` and no class table the same bits. Errors: bad preflop / equity, 0 deals, a path that is not a flop decision or is below one, bad extra sizes, `lbr` without tables on the whole game (kUnsupported) | live / file 956 ± 390 mbb (300 deals); extras 1,387 ± 204 mbb, 12 unmapped visits in 11 runs (−10 mbb); subgame LBR 164 ± 23 / 261 ± 24 chips vs T1 BR 304 / 335; mean 213 ± 12 vs exploitability 320 |
| `mc12a_lbr_pushfold_exact_solution` | Heads-up push/fold 10 bb on `pushfold_exact` (200 iterations), live and opened: preflop `lbr`, `calling_range` (the exact best response here), 20,000 deals: ok, `source.engine` pushfold_exact, the same bits twice, LBR ≤ the solve's `nashconv_mbb` + 4 SE, live and opened within 3 SE. Extra sizes: the same value and one warning | live and opened 0.6 ± 0.9 mbb; NashConv 0.00 mbb |
| `mc12a_lbr_raked_report` | An `nlhe_mccfr` push/fold job with 5 % rake: `raked` true, the note says it is not a bound | |
| `mc12a_lbr_refuses_three_seats` | A 3-way push/fold job: kUnsupported | |
| `gpusolver_mccfr_mc12a_lbr_smoke` (ctest) | `mc12a_lbr train` on the heads-up 100 bb example, synthetic 8/8/8, report points 1 and 4, the default (headline) variant and `--paper`, extras `25,150`, `--json` | |

## 4. Measurement

The heads-up 100 bb example (`hu_100bb_blueprint.ispot`) on the default abstraction (`83302f47…`, 1,000 buckets
a street, store 0.13 GB) was trained in process (`mc12a_lbr train`, hogwild, 6 threads, T = 16,384 iterations a
round). LBR ran at 10, 100 and 500 rounds with 10,000 deals (20,000 hands) and 6 threads each. The box was shared:
load average 55-80 from our own parallel agents' builds and tests, so the seconds are only indicative. These
runs predate the review fix of §2.1 (unmapped decisions were played uniformly; they used no extra sizes, so they
had none). The two runs train the same way
but are separate trainings: hogwild is not bitwise reproducible.
Outputs: `~/gpusolver/wf/mc12a/runs/hu100_curve{,_lbr}.{txt,json}`.

| Rounds | Iterations | Train s | Paper's LBR (preflop `call`, `range`) mbb/hand | Seats BB / SB | LBR s | Preflop `lbr`, `calling_range` mbb/hand | Seats BB / SB | LBR s |
|---|---|---|---|---|---|---|---|---|
| 10 | 163,840 | 1.5 | 1,695 ± 226 | 1,203 / 2,186 | 27 | 2,307 ± 194 | 2,326 / 2,287 | 13 |
| 100 | 1,638,400 | 14 | −767 ± 181 | −901 / −633 | 31 | 989 ± 139 | 697 / 1,281 | 11 |
| 500 | 8,192,000 | 105 | −2,144 ± 177 | −2,701 / −1,587 | 35 | 839 ± 142 | 451 / 1,226 | 17 |

* **Both variants fall with training.** The stronger variant (preflop local rule, calling-range equity) still
  finds 0.84 bb/hand at 8.2M iterations. That is a valid lower bound on this young blueprint's exploitability,
  about 13 SE from 0.
* **The paper's variant goes negative.** Against a blueprint that has learned to value-raise preflop, calling
  every preflop raise and shove loses heavily. Its `range` equity also makes it bet into the whole range and get
  called by the stronger part: 22,230 postflop bets against 1,611 checks or calls at 500 rounds. A negative
  value bounds nothing (the bound is max(0, LBR)). The paper's bots were measured with this variant; for our
  blueprints, the local rule preflop with calling-range equity is the useful number: V7's headline (§5).
* **Cost.** 10,000 deals take 11-35 s at 6 threads on the loaded box, about 600-1,800 hands/s. The richer
  variant is faster: it folds weak hands preflop, so fewer flops are played. 100,000 deals (SE about 45-55 mbb)
  take a few minutes at 16 threads.

## 5. Deviations and choices

* **V7's headline number (decided 2026-12-09)** is preflop `lbr` with `calling_range` equity. The paper's variant
  (preflop `call`, `range`) goes negative against our blueprints (§4: −2,144 mbb at 500 rounds) and then bounds
  nothing. V7 reports keep both numbers. The library's default (`LbrOptions`, `LbrQuery`) stays the paper's, so
  the API means what the paper means unless asked otherwise. The tool's default is the headline variant, and
  `--paper` adds the paper's on the same strategy (one training, both numbers; §7).
* **The library is `gpusolver_mccfr`** (the nlhe engine layer, next to `node_values`), not `gs_mccfr`, which
  holds only the generic MCCFR core and does not know the nlhe game. Decided: this placement stays.
* **The entry point is the tool `tools/mccfr/mc12a_lbr`**, not `isolver lbr`. It trains in process and reads saved
  files through the C1 API. Decided: the standalone tool stays; no `isolver` subcommand for now.
* **"Wager" variants** (the responder's rollout assumes later bets) are not built: the paper's check/call rollout
  only.
* **Extra sizes are on bets only**, as MC11's T2. The translation is deterministic (rounded to the likelier
  size), not randomized. Unmapped blueprint decisions check or call (§2.1).
* **Preflop `lbr` uses class equities** (all-in equity of class pairs from `hu_class.gseq`, the belief per class
  as the profile is). The preflop rollout is all-in equity to the river at the current pot. The postflop then
  plays out as usual on the dealt cards.
* **The blueprint's actions are sampled** along the played line (one line per run), not enumerated. This keeps a
  deal's cost at a few equity vectors.
* **Responder hands are dealt, not enumerated.** Each deal samples both hands; the duplicate pair cancels most
  of the card luck.

## 6. Open questions

1. **Extra sizes for the headline.** The paper's strongest LBR used extra sizes. Which sizes V7 uses (for example
   `25,150`, or an all-in) is not decided. With extras, read `unmapped_value_mbb` next to `lbr_mbb` (§2.1).
2. **Rake.** Under rake, `lbr_mbb` is reported as winnings. A raked bound would need the raked NashConv's
   decomposition (rake.md); not done.
3. **V7's number itself.** The long training curve (§7 #1) has not run; §4's 3-point curve on a loaded box is
   the only measurement.

## 6a. Review fixes (2026-12-09)

An independent review found five minor issues and a nit; all were real and are fixed, each with a test (§3):

| Finding | Fix | Test |
|---|---|---|
| A subgame with preflop `lbr` was always refused (the library wanted the class table, which the backend loads only for the whole game) | The table is needed only for the whole game; a subgame ignores the preflop rule | `api_and_exact_subgame`: the subgame with preflop `lbr` and no table gives the same bits as with `call` |
| Unmapped blueprint decisions were played uniformly, folds included, so the responder bet into them on purpose | Passive continuation, reported apart (§2.1) | `api_and_exact_subgame`: unmapped visits occur, few, only checks or calls; `always_fold`: none |
| The extra-sizes test checked `unmapped_decisions >= 0`, which is always true | Real checks (above) | |
| Memory grew with `deals` even under a time cap (16 GB for 1e9 deals) | Blocks of 65,536 deals (§2.2) | `deterministic`: 2^40 deals under a 0.2 s cap; 70,000 deals across two blocks, the same bits at 1, 3, 4 threads |
| `LbrQuery`, `LbrReport`, `Solution::lbr` and `gs.lbr/1` were missing from gui_contracts.md; types.hpp pointed at the wrong section | gui_contracts.md §4.19 and its summary row; the pointers fixed | |
| (nit) Extra sizes without a blueprint were ignored silently | `warnings` in the result and the report, printed by the tool | `pushfold_matches_exact_best_response`, `pushfold_exact_solution` |

Scope gaps: `Solution::lbr` on `pushfold_exact` (live and opened) and the raked report are now tested. V7's long
run is still pending (§6 #3).

## 7. Deferred long runs (exact commands)

On the box under `~/gpusolver/wf/mc12a` (built tree), with the default abstraction (`83302f47…`, B = 1,000 a street)
in `~/gpusolver/mc9/abs`. Timing runs take `~/gpusolver/.measure.lock`.

```sh
cd ~/gpusolver/wf/mc12a
FP=sha256:83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3
# 1. V7: the training curve of the heads-up 100 bb blueprint (hours). LBR at 6 points, 100,000 deals each, the
#    headline variant (the tool's default: preflop lbr, calling_range) and --paper's on the same strategy.
flock ~/gpusolver/.measure.lock build/mc12a_lbr train --spot src/schemas/examples/v2/hu_100bb_blueprint.ispot \
  --abstraction $FP --abs-dir ~/gpusolver/mc9/abs --threads 16 --T 65536 \
  --report 100,1000,3000,10000,30000,100000 --deals 100000 --lbr-threads 16 --paper \
  --tables-dir src/tests/data/equity --json runs/hu100_v7.json > runs/hu100_v7.txt
#    The same with extra sizes (a separate training: hogwild is not bitwise reproducible).
flock ~/gpusolver/.measure.lock build/mc12a_lbr train --spot src/schemas/examples/v2/hu_100bb_blueprint.ispot \
  --abstraction $FP --abs-dir ~/gpusolver/mc9/abs --threads 16 --T 65536 \
  --report 100,1000,3000,10000,30000,100000 --deals 100000 --lbr-threads 16 --extra 25,150 \
  --tables-dir src/tests/data/equity --json runs/hu100_v7_extra.json > runs/hu100_v7_extra.txt
# 2. A saved blueprint (MC11 §7 step 1's hu_bp.isol): the whole game, then the two flop subgames of MC11's panel
#    next to their T1 numbers.
GPUSOLVER_ABS_DIR=~/gpusolver/mc9/abs build/mc12a_lbr file ../mc11/hu_bp.isol --deals 200000 --lbr-threads 16 \
  --paper --tables-dir src/tests/data/equity --json runs/hu_bp_lbr.json
GPUSOLVER_ABS_DIR=~/gpusolver/mc9/abs build/mc12a_lbr file ../mc11/hu_bp.isol --path C/X/DQsJh2h \
  --deals 100000 --lbr-threads 16 --json runs/hu_bp_lbr_limp.json
```

`--tables-dir` must hold `hu_class.gseq` (the committed test table; without it the gs_equity cache is used). A
subgame needs no table. `--max-seconds` caps a run; capped results are flagged and are not reproducible.
