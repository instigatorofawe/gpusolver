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
| Tool | `mc12a_lbr train` trains a heads-up blueprint in process (like `mc10_blueprint train`) and runs LBR at chosen report points. `mc12a_lbr file SOLUTION [--path P]` runs it on a saved solution through `Solution::lbr`. It is multi-threaded, and the seeds are deterministic | `tools/mccfr/mc12a_lbr.cpp` |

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
the blueprint's. A blueprint decision that the translation cannot place (for example, the template's all-in
called where the richer tree's smaller bet leaves chips behind) is played uniformly and counted
(`unmapped_decisions`).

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

### 2.3 Subgames

`LbrOptions::root` / `LbrQuery::path` (`<flop root>/D<flop>`) measures one flop subgame:

* Each seat's hand is drawn from its reach at the root: initial weight times its own preflop actions on the
  line, with true card removal.
* The turn and river are uniform from the remaining cards.
* Values are relative to half the root's pot, which is the exact engine's convention, so they compare with
  MC11's T1 best response (`br` per seat).

### 2.4 `gs.lbr/1`

The report has these fields:

* `source`: engine, iteration, spot key, path.
* `query`.
* `units` ("mbb/hand").
* `seats[{seat, value_mbb, se_mbb}]`.
* `lbr_mbb`, `se_mbb`.
* `deals`, `seconds`, `deals_per_s`, `timed_out`.
* `raked` and `note`.
* `responder_actions`: folds, checks or calls, bets or raises, per street.
* `unmapped_decisions`, `rich_nodes`.

## 3. Tests

`tests/mccfr_engine/test_lbr.cpp` (in `gpusolver_mccfr_tests`), plus the ctest smoke entry
`gpusolver_mccfr_mc12a_lbr_smoke`:

| Test | What | Measured |
|---|---|---|
| `mc12a_lbr_pushfold_matches_exact_best_response` | Heads-up push/fold at 10 bb with the committed class tables, preflop `lbr`, 200,000 deals. Four profiles: uniform, always fold, always shove and call, and a mixed one. With `calling_range`, each seat's LBR is within 4 SE of `pushfold::evaluate_exact`'s best response; here the local rule *is* the best response, since the blueprint's only answer to a shove is to fold or call. With `range`, LBR ≤ BR + 3 SE. The mean is ≤ NashConv/2 + 4 SE. Always fold gives exactly +0.5 / +1 bb with SE 0. Uniform gives LBR > 20 SE. Preflop `call` against always fold also gives +0.5 / +1 bb (no limp to fall back on, so the passive fallback shoves). Errors: `lbr` without the table, a wrong profile size, 0 deals | uniform: BR 0.4389 / 0.5590 bb, LBR 0.4433 ± 0.0127 / 0.5725 ± 0.0141; always shove: BR 0.3777 / 0.5682, LBR 0.3772 / 0.5755; mixed: BR 0.2533 / 0.3463, LBR 0.2529 / 0.3556 (`range`: 0.3537) |
| `mc12a_lbr_deterministic` | The same bits at 1, 3 and 4 threads (values, errors, action counts). Another seed gives another value. A 0.2 s cap stops early, flagged | |
| `mc12a_lbr_always_fold_blueprint` | The heads-up 100 bb example over synthetic 8/8/8 buckets. A blueprint that folds whenever it can and checks otherwise, preflop and postflop: LBR is exactly 750 mbb (the BB responder +0.5 bb, the SB responder +1 bb) for both preflop modes, with and without extra sizes `40,150`. The responder never folds postflop, nothing is unmapped, and richer trees exist only with extras | exact; rich trees 11,637 nodes |
| `mc12a_lbr_post_terminal_utility_equals_game` | At every template terminal of every root, for both seats and 60 random deals, with and without 5 % rake (cap 300): `post_terminal_utility` equals `PreflopGame::utility` within 1e-9 | > 10,000 terminals each |
| `mc12a_lbr_api_and_exact_subgame` | MC11's tiny 20 bb blueprint (4 deterministic rounds, synthetic 8/8/8): `Solution::lbr` live and on the saved file (`gs.lbr/1` shape, seats BB/SB, the same bits twice). Extra sizes `25,150` with preflop `lbr` and `calling_range`. The subgame `C/X/DQsJh2h` against `evaluate_flop`'s T1: each seat's LBR ≤ T1 `br` + 3 SE, the mean ≤ T1 exploitability + 3 SE, and LBR > 3 SE. Errors: bad preflop / equity, 0 deals, a path that is not a flop decision or is below one, bad extra sizes, `lbr` without tables (kUnsupported) | live / file 956 ± 390 mbb (300 deals); subgame LBR 164 ± 23 / 261 ± 24 chips vs T1 BR 304 / 335; mean 213 ± 12 vs exploitability 320 |
| `mc12a_lbr_refuses_three_seats` | A 3-way push/fold job: kUnsupported | |
| `gpusolver_mccfr_mc12a_lbr_smoke` (ctest) | `mc12a_lbr train` on the heads-up 100 bb example, synthetic 8/8/8, report points 1 and 4, preflop `lbr`, extras `25,150`, `--json` | |

## 4. Measurement

The heads-up 100 bb example (`hu_100bb_blueprint.ispot`) on the default abstraction (`83302f47…`, 1,000 buckets
a street, store 0.13 GB) was trained in process (`mc12a_lbr train`, hogwild, 6 threads, T = 16,384 iterations a
round). LBR ran at 10, 100 and 500 rounds with 10,000 deals (20,000 hands) and 6 threads each. The box was shared:
load average 55-80 from other users' work, so the seconds are only indicative. The two runs train the same way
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
  blueprints, the local rule preflop with calling-range equity is the useful number (§6 #1-2).
* **Cost.** 10,000 deals take 11-35 s at 6 threads on the loaded box, about 600-1,800 hands/s. The richer
  variant is faster: it folds weak hands preflop, so fewer flops are played. 100,000 deals (SE about 45-55 mbb)
  take a few minutes at 16 threads.

## 5. Deviations and choices

* **The library is `gpusolver_mccfr`** (the nlhe engine layer, next to `node_values`), not `gs_mccfr`, which
  holds only the generic MCCFR core and does not know the nlhe game.
* **The entry point is the tool `tools/mccfr/mc12a_lbr`**, not `isolver lbr`. It trains in process and reads saved
  files through the C1 API, so `isolver lbr` would be a thin wrapper and can be added with the CLI's next
  revision.
* **"Wager" variants** (the responder's rollout assumes later bets) are not built: the paper's check/call rollout
  only.
* **Extra sizes are on bets only**, as MC11's T2. The translation is deterministic (rounded to the likelier
  size), not randomized.
* **Preflop `lbr` uses class equities** (all-in equity of class pairs from `hu_class.gseq`, the belief per class
  as the profile is). The preflop rollout is all-in equity to the river at the current pot. The postflop then
  plays out as usual on the dealt cards. The default is the paper's `call`.
* **The blueprint's actions are sampled** along the played line (one line per run), not enumerated. This keeps a
  deal's cost at a few equity vectors.
* **Responder hands are dealt, not enumerated.** Each deal samples both hands; the duplicate pair cancels most
  of the card luck.

## 6. Open questions

1. **Default preflop mode for V7 reports.** `call` matches the paper and cannot exploit preflop mistakes; `lbr`
   finds preflop leaks too but its preflop rollout is all-in equity (an optimistic value for a raise, as the
   paper's flop rollout). Which one is the headline number? The tool and the report carry both.
2. **Default `equity`.** `range` (the paper's) or `calling_range`. `calling_range` is the exact best response in
   push/fold and is never weaker in the tests. Both remain lower bounds.
3. **Extra sizes for the headline.** The paper's strongest LBR used extra sizes. Which sizes V7 uses (for
   example `25,150`, or an all-in) is not decided. An unmapped blueprint decision is played uniformly; it is
   rare (2 in 300 deals in the API test) but not zero.
4. **Rake.** Under rake, `lbr_mbb` is reported as winnings. A raked bound would need the raked NashConv's
   decomposition (rake.md); not done.
5. **`isolver lbr`.** Add it as a subcommand of the CLI, or keep the tool?

## 7. Deferred long runs (exact commands)

On the box under `~/gpusolver/wf/mc12a` (built tree), with the default abstraction (`83302f47…`, B = 1,000 a street)
in `~/gpusolver/mc9/abs`. Timing runs take `~/gpusolver/.measure.lock`.

```sh
cd ~/gpusolver/wf/mc12a
FP=sha256:83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3
# 1. The training curve of the heads-up 100 bb blueprint (hours): LBR at 6 points, 100,000 deals each, both
#    preflop modes in two runs (the training is deterministic only in --mode deterministic; hogwild is faster).
flock ~/gpusolver/.measure.lock build/mc12a_lbr train --spot src/schemas/examples/v2/hu_100bb_blueprint.ispot \
  --abstraction $FP --abs-dir ~/gpusolver/mc9/abs --threads 16 --T 65536 \
  --report 100,1000,3000,10000,30000,100000 --deals 100000 --lbr-threads 16 --json runs/hu100_lbr_call.json \
  > runs/hu100_lbr_call.txt
flock ~/gpusolver/.measure.lock build/mc12a_lbr train --spot src/schemas/examples/v2/hu_100bb_blueprint.ispot \
  --abstraction $FP --abs-dir ~/gpusolver/mc9/abs --threads 16 --T 65536 \
  --report 100,1000,3000,10000,30000,100000 --deals 100000 --lbr-threads 16 --preflop lbr \
  --equity calling_range --extra 25,150 --tables-dir src/tests/data/equity --json runs/hu100_lbr_full.json \
  > runs/hu100_lbr_full.txt
# 2. A saved blueprint (MC11 §7 step 1's hu_bp.isol): the whole game, then the two flop subgames of MC11's panel
#    next to their T1 numbers.
GPUSOLVER_ABS_DIR=~/gpusolver/mc9/abs build/mc12a_lbr file ../mc11/hu_bp.isol --deals 200000 --lbr-threads 16 \
  --extra 25,150 --json runs/hu_bp_lbr.json
GPUSOLVER_ABS_DIR=~/gpusolver/mc9/abs build/mc12a_lbr file ../mc11/hu_bp.isol --path C/X/DQsJh2h \
  --deals 100000 --lbr-threads 16 --json runs/hu_bp_lbr_limp.json
```

`--tables-dir` must hold `hu_class.gseq` (the committed test table). `--max-seconds`
caps a run; capped results are flagged and are not reproducible.
