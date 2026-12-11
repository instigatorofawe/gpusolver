# MC12b: AIVAT head-to-head evaluation and multiway local best response

Package MC12b of the preflop roadmap (preflop_scope.md §8; validation stages V8 and V9, §6). Built 2026-12-10 on
branch `mc/mc12b`. It extends MC12a (mc12a.md: `nlhe::local_best_response`, heads-up only) with two measures that
MC17's 6-max report needs:

1. **AIVAT head-to-head** (Burch, Schmid, Moravčík, Morrill & Bowling 2018, "AIVAT: A New Variance Reduction
   Technique for Agent Evaluation in Imperfect Information Games", AAAI): the mean winnings of one policy against
   another (two ES runs, ES against full width, two abstractions, a blueprint against an earlier one), with a
   standard error, and with most of the card and action luck removed by control variates.
2. **Multiway LBR**: a local best response for blueprints of 3 to 10 seats (MC14's three-way postflop, preflop
   multiway with equity or EQR leaves, 6-max blueprints with heads-up postflop), with MC12a's conventions.

Status and results: §9 (filled in after the measurements).

## 1. Scope

In scope:

* Library functions in `gpusolver_mccfr` (next to `lbr.cpp`, new files; `lbr.cpp` itself is not edited, so the
  chip-unit fix on `fix/chip-unit` merges cleanly):
  * `nlhe::head_to_head(A, B, H2hOptions, pool)` in `src/mccfr_engine/aivat.{hpp,cpp}`;
  * `nlhe::multiway_local_best_response(game, policy, MwLbrOptions, pool)` in
    `src/mccfr_engine/lbr_multiway.{hpp,cpp}`;
  * shared walking code (passive lines, rows, board completions) in `src/mccfr_engine/play_common.{hpp,cpp}`.
* API (C1, additive; gui_contracts.md §4.19b): `Solution::lbr` measures solutions of 3+ seats with the multiway
  LBR (the heads-up path and its report are unchanged, bit for bit); `Solution::head_to_head(other, H2hQuery)`
  returns a `gs.h2h/1` report; `LbrQuery::samples` and `boards` are added at the end.
* Tool `mc12a_lbr` (the MC12a tool, extended): `train` takes spots of any seat count and `--h2h-prev` (each report
  point against the previous one, with AIVAT); `file` prints the multiway report; `h2h A B` compares two saved
  solutions.
* Tests (`tests/mccfr_engine/test_mc12b.cpp`) and ctest smoke entries.

Out of scope (decisions in §8): extra bet sizes and subgames for the multiway LBR; head-to-head between trees with
different bet sizes (action translation); a GUI panel; long runs (§10).

## 2. AIVAT head-to-head

### 2.1 The match

Two *sides* A and B, each a `PreflopGame` and a `Policy` over it. The two games must have the same public tree
(node kinds, actors, children, folded seats) and the same chips at every node and seat (`paid_at`), the same rake
and the same ranges: the same spot and tree. Their card abstractions may differ (each side reads its own buckets);
so may their trainers (ES, full width) and their strategies. Payoffs are side A's game's (they are the same game).

A deal is played once per *hero seat* k (default: every seat): A plays seat k, B plays every other seat, with the
same cards in every rotation. Heads-up that is the duplicate pair of MC12a; at 6 seats it is "one A against a
table of B", rotated, which is the question MC17 asks of a new blueprint against an earlier one. A deal's value is
the mean over its rotations of A's winnings in seat k.

The reported number is A's mean winnings per hand in mbb (`value_mbb`), with per-seat values. Without rake and with
A = B it is 0 in expectation (the game is zero-sum and the rotations cover every seat): a built-in check. With rake
the value is net of rake (both sides pay it).

### 2.2 The estimator

On a played hand (a terminal history z of the whole public tree, both sides' actions sampled from their rows), the
plain estimate of A's value in seat k is u_k(z). AIVAT subtracts a sum of zero-mean terms:

    aivat_k = u_k(z) − Σ_t [ f_t(h_t, x_t) − E_{x ~ P_t}[ f_t(h_t, x) ] ]

over the steps t of the hand: the decisions (x = the action, P_t = the actor's row: both policies are known, so
every decision is corrected, not only the known player's as in the paper), the board cards (x = the card(s),
P_t = uniform over the cards left), and the final runout at a terminal reached before the river. Each term has
conditional mean 0 given the history, so `aivat_k` is unbiased for **any** choice of the functions f_t; they only
decide how much variance is removed. The evaluator knows every hand, so the f_t may use all of them.

**f at a chance step and at the final runout: the check-down value v0.** v0_k(h) is seat k's expected payoff if
from h on every live seat checks or calls to the end (the passive line: check, else call, else the first action
that is not a fold), averaged over the completions of the board from the cards known at h, given every seat's
hole cards. It is computed with the game's own payoff (`PreflopGame::utility`: side pots, odd chips, rake, EQR and
equity leaves, three-way terminals) on each completion. Because the passive line through a chance node is the
same before and after the card, E_c[v0(h·c)] = v0(h) exactly (the tower property), so a chance step's term is
v0(h·c) − v0(h). At a terminal the term is u_k(z) − v0(z): the estimator pays a terminal's expectation over the
unseen board, which removes all-in luck exactly.

**f at a decision step: the one-step look-ahead v1.** f(h, a) = v1(h·a): if h·a is a decision of seat q,
Σ_b σ_q(b | q's hand) · v0(h·a·b) (q's own row: its fold, call and raise frequencies with its actual hand);
otherwise v0(h·a). In heads-up push/fold this is the exact expectation of the rest of the hand, so every term
telescopes and only the deal's luck remains (§5's test measures it). In deeper trees it is an approximation; it is
still unbiased.

**Completions.** Postflop (3 or 4 board cards known) v0 enumerates every runout of the cards not in any seat's hand
(folded seats included: the game deals one deck) and not on the board: C(45, 2) = 990 runouts heads-up on the
flop, 666 at 6 seats. Preflop the five cards are not enumerable, so v0 averages over `preflop_boards` (default 64)
boards drawn per deal from the same deck from a stream of their own. This keeps every term zero-mean: the sampled
boards are independent of the actions and of the dealt board given the hole cards, so E over them of the sampled
v0 is the exact one (§2.4). The flop's term is v0(flop) (exact) − v0(preflop) (sampled).

**Speed.** A terminal's payoff depends on the board only through the order of the live seats' hand ranks (who
beats whom, ties): pots, side pots, odd chips and rake do not depend on the cards otherwise. Completions are
grouped once per street and live set by that order (at most 3 groups heads-up, 13 three-way), and v0 settles one
representative board per group. Ranks are computed once per completion and seat.

### 2.3 Outputs (`H2hResult`, `gs.h2h/1`)

Per hero seat and overall (overall = the mean over the rotations of a deal, then over deals):

* `value` ± `se`: the AIVAT estimate (chips per hand; mbb in the report);
* `plain` ± `plain_se`: the plain Monte Carlo estimate on the same hands (u_k(z));
* `diff` ± `diff_se`: the mean of plain − AIVAT per deal (the sum of the correction terms) and its standard error,
  `diff_z` = diff / diff_se. In expectation 0: **the unbiasedness check** (§5: |diff_z| ≤ 4);
* `variance_factor` = var(plain) / var(AIVAT) per deal: **the variance reduction**, and the deals plain Monte Carlo
  would need for the same error (`plain_equivalent_deals` = deals × factor);
* `deals`, `seconds`, `timed_out`, `raked`, `bb`.

`gs.h2h/1` (the API's and the tool's report; gui_contracts.md §4.19b):

| Key | Content |
|---|---|
| `schema` | `"gs.h2h/1"` |
| `a`, `b` | each side's `source` as in `gs.lbr/1` (engine, iteration, spot key, solution id, abstraction, seats, bb) |
| `query` | deals, seed, threads, max_seconds, preflop_boards, hero_seats |
| `units` | mbb per hand: A's winnings, B in every other seat |
| `value_mbb`, `se_mbb` | AIVAT, over every hero seat |
| `plain_mbb`, `plain_se_mbb` | plain Monte Carlo on the same hands |
| `diff_mbb`, `diff_se_mbb`, `diff_z` | the unbiasedness check |
| `variance_factor`, `plain_equivalent_deals` | |
| `seats` | per hero seat `{seat, value_mbb, se_mbb, plain_mbb, plain_se_mbb, variance_factor}` |
| `deals`, `seconds`, `deals_per_s`, `timed_out`, `raked`, `note` | |

MC17's report uses `value_mbb ± se_mbb` per pair of blueprints, the seat breakdown, and `variance_factor` (how
many hands the comparison saved). A ladder of training points (`mc12a_lbr train --h2h-prev`) gives the
"improvement against the previous point" curve.

### 2.4 Correctness argument (bias)

Fix the hole cards. Steps: decisions (actor's row), the flop (three cards), turn, river, in tree order; the
sampled preflop boards S are drawn once per deal, independently of everything else given the hole cards. For a
decision step with f = v1 or v0 computed on S: E[f(h, x) − Σ_x' P(x') f(h, x') | h, S] = 0 because x is drawn from
P independently of S. For the flop step: E[v0(h·flop) | h] = v0_exact(h) (tower property) and E[v0_S(h) | h] =
v0_exact(h) (S is uniform given the holes). For turn, river and the final runout the subtracted value is exact. So
every term has mean 0 and E[aivat_k] = E[u_k]. Unbiasedness does not depend on how good v0 and v1 are.
Restrictions that keep it true: the deal must be the game's own (MC11c's restricted flop sets are refused: their
flop is not uniform given the holes), and both sides' rows must be what the hand is played with (the same arrays).

## 3. Multiway LBR

### 3.1 The responder

MC12a's responder, generalized to N seats on the whole public tree (preflop, heads-up and three-way postflop):

* **Beliefs**: one per opponent, over 1,326 combos: the initial weight times the blueprint's probability of every
  action that opponent was seen to take (preflop: its class row; postflop: the row of the combo's bucket on the
  board), the responder's cards and the board removed. Opponents' beliefs are independent (card removal between
  opponents is applied when sampling, below, not in the beliefs).
* **Values by sampling**: at each of its decisions the responder draws `samples` (K, default 256) tuples, one hand
  per opponent from the beliefs (conflicting tuples redrawn) and `boards` (R, default 16) completions of the board
  for each tuple (added after the first measurement: with one completion per tuple the showdown noise put the
  heads-up push/fold LBR up to 0.06 bb below the best response; completions are grouped by the live seats' rank
  order, so R costs little at the rollout's terminals). For each action a and
  each tuple it plays the paper's rollout: after a, every opponent who faces a bet folds with its own row's fold
  probability for its sampled hand (one uniform per tuple and opponent decision, shared across the actions: common
  random numbers) and otherwise checks or calls; the responder checks or calls from its next decision on. The
  tuple's payoff is the game's own utility on the sampled hands, averaged over its R boards. The action's value is
  the mean over the K tuples; the responder plays the best (ties: the first in tree order). Nobody bets or raises
  on a rollout, so only the bet in front of its first node is ever faced, by each opponent at most once: a tuple
  needs at most N − 1 fold uniforms (16 are drawn).
* Folds by the sampled hands are correlated with their strength, so the called branch is valued against the hands
  that do not fold: MC12a's `calling_range` (V7's headline). There is no `range` variant.
* **Preflop**: `lbr` (the local rule, sampled as above; the default) or `call` (check or call, the paper's). No
  class table is needed.

The responder's sampling uses its own streams keyed by (seed, deal, run); it never reads the opponents' cards. So
its policy is a (randomized) strategy of its seat, and its mean value is at most the best response's.

### 3.2 Evaluation and the bound

* Each deal is played once per responder seat k (default all), the blueprint in every other seat, and once in
  **self-play** (the blueprint in every seat), with the same cards.
* `value[k]` = the responder's winnings in seat k; `self[k]` = the blueprint's own winnings in seat k on the same
  deals; `gain[k]` = value[k] − self[k], with its standard error paired by deal.
* **The bound**: gain[k] ≤ BR_k − v_k = seat k's best-response gain, up to the error; so `gain_sum` = Σ_k gain[k] ≤
  NashConv (each seat's gain summed, MC14's measure). This holds **with rake too** (the self-play baseline pays
  the same rake), unlike MC12a's heads-up `lbr_mbb`, which is the responder's winnings.
* `lbr` = the mean of value[k] over the seats (MC12a's `lbr_mbb` generalized). Without rake Σ_k self[k] = 0 on every
  deal (zero-sum), so `lbr` = gain_sum / N exactly.
* Determinism, chunks of 32 deals, blocks of 2,048 work items, time cap: as MC12a (§2.2 there). The blueprint's
  actions in each rotation and the responder's sampling use streams keyed by the responder's seat, so a subset of
  seats gives the same numbers for those seats.

### 3.3 Report (`gs.lbr/1`, multiway)

`Solution::lbr` on a solution of 3+ seats returns `gs.lbr/1` with `multiway: true` and, per seat, `self_mbb`,
`self_se_mbb`, `gain_mbb`, `gain_se_mbb` next to `value_mbb`, `se_mbb`; at the top `gain_sum_mbb`,
`gain_sum_se_mbb` (the lower bound on NashConv), `tuples_dropped`, and `samples` and `boards` in `query`. `unmapped_*` and `rich_nodes` are 0. `equity`
`"range"` (the API's default) is reported in `warnings` as not applicable; `extra_sizes` and `path` are refused
for 3+ seats (kUnsupported).

## 4. API and tool

* `LbrQuery::samples` (256) and `boards` (16), new, at the end: multiway only. The multiway preflop rule is the
  query's `preflop` (the API's default stays `"call"`, the paper's; the tool's default is `lbr`).
* `H2hQuery {deals = 100000, seed = 1, threads = 0, max_seconds = 0, preflop_boards = 64, hero_seats = ""}`,
  `H2hReport {status, report_json, value_mbb, se_mbb, plain_mbb, plain_se_mbb, variance_factor, deals, seconds}`,
  `Solution::head_to_head(const Solution& opponent, const H2hQuery&) noexcept`: this solution is A, `opponent` is
  B. Both must be `nlhe_mccfr` or `pushfold_exact` preflop-rooted solutions of the same spot and tree (live or
  opened); otherwise kUnsupported, with the first difference named. Each backend is held only to copy its
  strategy (as `lbr`).
* Session layer: `SolveBackend::policy_snapshot(Status&)` returns an opaque `PolicySnapshot` whose
  `head_to_head(other, query)` runs the match (the preflop backend's snapshot is MC12a's `LbrSnapshot`).
* **Caps** (review fix): `samples` x `boards` ≤ 65,536 (each worker keeps that many sampled deals, about 12 MB) and
  `preflop_boards` ≤ 4,096, else kInvalidArgument (std::invalid_argument in the library). Two games that differ
  throw `nlhe::DifferentGame` (a std::invalid_argument), which the API maps to kUnsupported.
* `nlhe::multiway_lbr_action` (library only): the responder's action at the end of a line for given cards, with
  the same beliefs and sampling as the evaluation. The tests evaluate its realized push/fold policy exactly (§5).
* Tool `mc12a_lbr`:
  * `train --spot F ...`: any seat count. Heads-up runs MC12a's LBR as before (its output and JSON entries are
    unchanged with `--h2h-prev`); 3+ seats run the multiway LBR (`--samples K`, `--boards R`; `--paper` adds
    preflop `call`; `--extra` and `--equity range` are refused). `--h2h-prev` adds, from the second report point
    on, AIVAT of the current blueprint (A) against the previous point's (B), one more JSON entry per point
    (`"measure": "h2h_prev"`), with `--h2h-deals n`, `--preflop-boards m`.
  * `file SOLUTION`: prints the multiway report too.
  * `h2h A.gsol B.gsol [--abstraction-file-a F] [--abstraction-file-b F] --deals n --json OUT`.

## 5. Gates and tests

Unit tests in `gpusolver_mccfr_tests` (`tests/mccfr_engine/test_mc12b.cpp`; thresholds fixed before measuring,
recorded results in §9):

| Test | What | Threshold |
|---|---|---|
| `mc12b_aivat_pushfold_exact` | Heads-up push/fold 10 bb, A a mixed profile, B uniform and another mixed one. The exact head-to-head per hero seat from `pushfold::evaluate_exact` on the merged profile (A's rows at seat k's decisions, B's elsewhere) | AIVAT and plain per seat within 4 SE of exact; \|diff_z\| ≤ 4; variance factor ≥ 5 |
| `mc12b_aivat_three_way` | 3-way push/fold 10 bb (true game, dealt boards): per hero seat against `root_values` of the merged profile on 2^21 independent deals | per seat within 4 combined SE; \|diff_z\| ≤ 4; variance factor > 1 |
| `mc12b_aivat_blueprints` | The tiny heads-up blueprint (synthetic 8/8/8) after 4 rounds against 1 round, against a blueprint over other buckets (4/4/4, same tree), and against itself (A = B: AIVAT within 4 SE of 0; this replaced a separate self-play test) | \|diff_z\| ≤ 4; variance factor > 1 (measured values recorded); 1 and 4 threads the same bits |
| `mc12b_aivat_three_way_blueprint` | the MC14-style three-way blueprint (30 bb, 3 seats, three-way flops) after 3 rounds against 1 | \|diff_z\| ≤ 4; variance factor > 1 |
| `mc12b_aivat_refuses` | different stacks (a `DifferentGame`), 2 against 3 seats, a profile of the wrong size, a bad hero seat, deals = 0, `preflop_boards` above the cap; the multiway LBR's `samples` x `boards` above the cap (no overflow at 2^30 x 4,096) | std::invalid_argument |
| `mc12b_aivat_refuses_restricted_flops` | a blueprint game over a restricted flop set (MC11c) | std::invalid_argument naming it |
| `mc12b_mwlbr_hu_pushfold_br` | the multiway LBR on heads-up push/fold (four profiles of MC12a's test). The responder's **realized policy** (`multiway_lbr_action` for every combo at both decisions, each class's row the share of its combos per action) evaluated exactly against the exact best response; the sampled evaluation (8,000 deals) against that exact value; self-play against the profile's exact values | realized ≤ BR and BR − realized ≤ 0.01 bb; sampled within 4 SE + 0.01 bb of the realized value and ≤ BR + 4 SE; self within 4 SE; gain_sum ≤ NashConv + 4 SE |
| `mc12b_mwlbr_seat_reduction` | 3-way push/fold 10 bb where the button always folds and SB / BB play a heads-up profile (V8's seat-reduction identity: the folder's cards are uniform dead cards). The realized policy at the 3-way SB and BB decisions (the button's hand in the beliefs), as a heads-up profile, evaluated exactly in the heads-up game; sampled values (10,000 deals) and self-play | realized within 0.01 bb of the heads-up BR; sampled within 4 SE + 0.01 bb of it; self within 4 SE of the heads-up exact values |
| `mc12b_mwlbr_always_fold` | 3-way push/fold, a profile that always folds: values exactly 1.5 / 1 / 0.5 bb (button, SB, BB), self 0 / −0.5 / +0.5, gains 1.5 / 1.5 / 0, SE 0 | exact |
| `mc12b_mwlbr_three_way_blueprint` | the MC14 three-way blueprint trained 3 rounds: the responder reaches three-way postflop decisions, gain_sum > 0, no rake: lbr = gain_sum / 3 to 1e-9 (the zero-sum identity, true for any responder); no pool and 3 threads the same bits | |
| `mc12b_mwlbr_hu_blueprint_vs_mc12a` | the tiny heads-up blueprint (8/8/8, 2 rounds), preflop check / call: the multiway LBR against MC12a's `calling_range` LBR (the same rule with exact equities over every runout), 3,000 deals each. The postflop check: beliefs from board buckets and observed actions gone wrong would cost far more than sampling does | multiway ≥ 0.7 x MC12a − 4 combined SE and ≤ 1.3 x MC12a + 4 SE; postflop bets made |
| `mc12b_raked` | the tiny heads-up blueprint with 5% rake (cap 3 bb): AIVAT 3 rounds vs 1 and A = B; the multiway LBR | \|diff_z\| ≤ 4 for both; A = B within 4 SE of the multiway LBR's self-play mean (both minus half the rake per hand); self-play sum < 0; lbr − gain_sum / 2 = half the self-play sum (1e-9); gain_sum > 0 |
| `mc12b_api_head_to_head`, `mc12b_api_head_to_head_pushfold`, `mc12a_lbr_three_seats_multiway` | `Solution::lbr` on a 3-seat job (MC12a's refusal test now expects a multiway report; extra sizes refused; `samples` < 1 and `samples` x `boards` above the cap kInvalidArgument); `Solution::head_to_head` live and on saved files (the same bits twice; live and opened within 3 combined SE), hero seats by id, A = B gives \|value\| ≤ 4 SE, `pushfold_exact` against `nlhe_mccfr`, 3 seats, refusals (other stacks, 2 against 3 seats, bad queries, `preflop_boards` above the cap) | |

ctest entries (tests/mccfr_engine/CMakeLists.txt): `gpusolver_mccfr_mc12b_multiway_smoke` (`mc12a_lbr train` on
the 6-max blueprint example over synthetic buckets, 2 report points, multiway LBR and `--h2h-prev`, JSON written)
(no separate `h2h` smoke: the API test covers saved pairs; the `h2h` command is a thin wrapper over it). TSAN
skips the three slow multiway LBR tests (`mc12b_mwlbr_hu_pushfold_br`, `mc12b_mwlbr_seat_reduction`,
`mc12b_mwlbr_hu_blueprint_vs_mc12a`), and the ASan fast subset (tools/sanitizers/fast_skip.txt) leaves them to the
nightly run.

## 6. Risks

* **Weak control variates deep in the tree.** v1 looks one action ahead with check-down after it; long postflop
  lines (bet, raise, re-raise) keep variance. AIVAT cannot be biased by this, only less effective; the measured
  factor is reported, never assumed.
* **Preflop sampled boards** add their own noise to the flop step (about √(eq(1−eq)/64) of the pot). The default
  64 is a speed / noise trade measured in §9; the query can raise it.
* **Cost.** v1 at a decision settles (actions × their children) passive lines on every completion group: fast
  heads-up, more at 6 seats (pattern groups grow with the live seats; 64 preflop boards bound them preflop).
* **Multiway LBR noise.** K sampled tuples make the responder's choices noisy near indifference: the bound stays
  valid (a randomized strategy) but is a little weaker. K is a query option.
* **Independent opponent beliefs.** Card removal between opponents enters only through the rejected tuples, which
  is exact for sampling given the beliefs; the beliefs themselves ignore the other opponents' actions' card
  information. A weaker responder, never an invalid bound.

## 7. Contracts touched

`include/gpusolver/api/types.hpp` (LbrQuery::samples and boards, H2hQuery, H2hReport, at the end), `engine.hpp`
(`Solution::head_to_head`), `src/session/solve_backend.hpp` (`PolicySnapshot`, `policy_snapshot`),
`src/api/facade.cpp`, `src/mccfr_engine/preflop_backend_bridge.cpp` (snapshot shared by `lbr` and `head_to_head`;
3+ seats routed to the multiway LBR), gui_contracts.md §4.19b, the roadmap row.

## 8. Decisions taken by default (for the user to revisit)

1. **Value function** of the control variates: the check-down value with every hand known (v0) and a one-step
   look-ahead with the actor's own row (v1), not the blueprint's per-class node values of MC19. MC19's values are
   per (preflop node, class) for one profile, cost up to 0.75 s per node and do not exist per combo on a board; the
   check-down values use the same rollout as MC12a's LBR, cost microseconds and work at every node of every tree.
   A precomputed MC19 table for preflop decisions could be added as another f_t (any f keeps the estimate
   unbiased) if the measured factor at 6 seats is too small.
2. **Match format**: one A against B in every other seat, rotated over every seat with the same cards. Not "A in
   half the seats".
3. **Same tree only**: head-to-head needs the same spot and tree (bet sizes); card abstractions may differ. Trees
   with different sizes would need action translation (MC12a's richer-tree mapping), not built.
4. **Multiway LBR**: whole game only (no subgame path), no extra sizes, calling-range semantics only, sampled
   equities (K = 256 tuples, R = 16 boards each), preflop local rule by default in the tool (the API keeps its
   default `"call"` for every seat count).
5. **Self-play baseline** in the multiway LBR (one extra run per deal) so per-seat gains are bounds even with
   rake; the heads-up MC12a path is unchanged (no baseline).
6. **API**: `Solution::head_to_head` added (MC17 compares saved blueprints); no GUI panel.

## 9. Results

All on the Linux box (linux-clang, Zen 5, 16 threads), 2026-12-10, after the review fixes (§9a). Unit tests: 14 in
`test_mc12b*.cpp` plus the updated `mc12a_lbr_three_seats_multiway`, all passing; full ctest passing, including the
new `gpusolver_mccfr_mc12b_multiway_smoke`. The mc12b unit tests take about 18 s together (the slowest: the MC12a
comparison 5.5 s, the heads-up push/fold LBR 4.7 s, the seat reduction 2.8 s). Every number below is printed by the
committed tests (deterministic) unless marked as a tool run. Timing is under the measure lock but on a shared box
(load average 20-30 from other packages' builds): read the speeds as lower bounds.

**AIVAT unbiasedness and variance factor** (every row: AIVAT within error of the reference or of plain Monte Carlo;
\|diff_z\| is the plain - AIVAT z-score):

| Match | AIVAT (mbb/hand) | Plain | \|diff_z\| | Factor |
|---|---|---|---|---|
| HU push/fold 10 bb, mixed vs uniform (exact reference per seat) | within 4 SE of exact | within 4 SE | 1.29 | 152 (per seat about 21) |
| HU push/fold, tight vs loose | within 4 SE of exact | within 4 SE | < 4 | 12.6 |
| 3-way push/fold 10 bb (reference: `root_values`, 2^21 deals) | every seat within 4 combined SE | | 0.40 | 33.8 |
| Tiny HU 20 bb blueprint, 4 rounds vs 1 (6,000 deals) | +404 ± 38 | +358 ± 82 | < 4 | 4.67 |
| Same, 8/8/8 buckets vs 4/4/4 (both 4 rounds) | +0.8 ± 41 | | < 4 | 4.14 |
| Same, A = B | −55 ± 36 (1.5 SE) | | < 4 | 4.08 |
| 3-way 30 bb blueprint with three-way flops, 3 rounds vs 1 | +598 ± 65 | +568 ± 174 | < 4 | 7.25 |
| API: tiny HU blueprints, 4 rounds 8/8/8 vs 1 round 4/4/4 (3,000 deals; opened files: the same bits) | +361 ± 58 | +445 ± 122 | 0.73 | 4.40 |
| API: `pushfold_exact` vs 2 ES iterations, 10 bb (20,000 deals) | +347.0 ± 4.7 | +387.2 ± 21.0 | < 4 | 19.6 |
| API: 3-way push/fold, 3 iterations vs 1 (3,000 deals) | +31.5 ± 8.3 | | (not gated) | 55.4 |
| Tiny HU blueprint with 5% rake (cap 3 bb), 3 rounds vs 1 (6,000 deals) | −82.5 ± 31.0 | −144.4 ± 73.8 | 0.87 | 5.67 |
| Same, A = B (both pay the rake: the multiway LBR's self-play gives −311 mbb per seat) | −339.1 ± 27.8 | −323.9 ± 67.1 | 0.23 | 5.83 |
| **6-max 100 bb blueprint example** (tool run; synthetic 8/8/8, 8 rounds of T 4,096 vs 2 rounds, Hogwild training; 20,000 deals x 6 rotations) | **+1,355 ± 51** | +1,191 ± 190 | 0.84 | **14.2** |

The tool's `h2h` command on the API test's saved pair gives the API's numbers bit for bit (+361.2 ± 58.4,
factor 4.4). The 6-max match costs 0.3 s for 20,000 deals x 6 rotations (8 threads; about 400k hands a second), so a
100,000-deal match between two production blueprints is seconds, with the error of about 1.4 million plain deals.

**Multiway LBR against exact best responses** (heads-up push/fold through the multiway code, K = 256, R = 16). The
realized policy is every combo's decision at both decisions (`multiway_lbr_action`), each class's row the share of
its combos per action, evaluated exactly; the sampled value is the evaluation's own (8,000 deals, so ± 0.06-0.09 bb):

| Profile | BR SB / BB (bb) | Realized policy SB / BB | Gap | Sampled SB / BB |
|---|---|---|---|---|
| uniform | 0.4389 / 0.5590 | 0.4363 / 0.5543 | 0.0025 / 0.0047 | 0.517 ± 0.062 / 0.471 ± 0.071 |
| always fold | 0.5 / 1.0 | 0.5 / 1.0 | 0 / 0 | exact |
| always shove and call | 0.3777 / 0.5682 | 0.3727 / 0.5648 | 0.0050 / 0.0034 | 0.496 ± 0.089 / 0.630 ± 0.082 |
| mixed | 0.2533 / 0.3463 | 0.2497 / 0.3420 | 0.0035 / 0.0043 | 0.302 ± 0.064 / 0.345 ± 0.071 |

Sampling costs the responder 0.003-0.005 bb against the best response on these profiles. gain_sum (mixed) 0.647 ±
0.071 against NashConv 0.600: within error, a bound up to its error. Seat reduction (3-way, the button always
folds, the blinds playing the mixed profile): the realized policy in SB gives 0.3404 against the heads-up BR 0.3463
(gap 0.0058), in BB 0.2508 against 0.2533 (gap 0.0025); sampled 0.288 ± 0.063 and 0.273 ± 0.058. Always-fold:
exact. (The first version, R = 1, sampled one board per tuple and its sampled LBR came out up to 0.06 bb below the
BR on the uniform profile; with R = 16 the realized policy is within 0.006 bb everywhere above.)

**Multiway against MC12a on a heads-up blueprint** (the tiny blueprint, 2 rounds, preflop check / call, 3,000 deals
each): multiway 1,583 ± 121 mbb, MC12a `calling_range` 1,947 ± 122: the multiway responder keeps 0.81 of MC12a's
value (about 2 combined SE lower; both are valid bounds, the multiway one samples its equities). Its cost: 0.6 s
against MC12a's 5.5 s for the same deals.

**6-max multiway LBR** (tool run, the same blueprint example, 2,000 deals x 6 seats plus self-play, K = 256, R = 16,
preflop `lbr`, 8 threads; `mc12a_lbr train --spot schemas/examples/v2/6max_100bb_blueprint.ispot --abstraction
synthetic:mod:8,8,8 --threads 8 --T 4096 --report 2,8 --deals 2000 --lbr-threads 8 --h2h-prev --h2h-deals 20000`):
1.5-2.1 s per report point (about 1,000-1,300 deals a second, 7,000-9,000 responder and self-play runs a second);
gain_sum 40,931 ± 4,076 mbb after 2 rounds, 32,619 ± 3,534 after 8 (per-seat gains 2.5-9.6 bb, each about ± 2 bb).
These blueprints are a few seconds of training over synthetic buckets, so the numbers only show the measurement
working and falling with training. Peak RSS 48 MB, 4.1 s for the whole run.

## 9a. Review fixes (2026-12-10)

An independent review found the multiway LBR's gates too loose and some loose ends; all fixed on the branch:

* **Gates.** The push/fold gates took plain winnings with ± 0.04 bb errors and accepted a responder up to about
  0.18 bb below the best response. Now the responder's realized policy is evaluated exactly (§5): it must be within
  0.01 bb of the best response (measured 0.002-0.006). The sampled evaluations stay as play-path checks. The
  postflop path (board-bucket beliefs, observed actions, folds in the rollout) gained a reference: the heads-up
  blueprint against MC12a's LBR (`mc12b_mwlbr_hu_blueprint_vs_mc12a`). Its resolving power is limited by the two
  runs' errors (about ± 170 mbb combined at 3,000 deals each): it catches gross failures, not a 10% weaker
  responder.
* **§9's multiway numbers** were from an earlier build and did not reproduce from the committed tests; the tables
  above are the committed tests' output, with their errors.
* **Caps** on `samples` x `boards` (65,536) and `preflop_boards` (4,096), library and API (§4).
* **Sanitizers.** The three slow multiway LBR cases are in the ASan fast-skip list and skipped under TSAN.
* **Tool.** `train --h2h-prev` on heads-up keeps MC12a's loop and JSON entries (it had switched to a reduced
  loop); 3+ seats refuse `--extra` and `--equity range` instead of ignoring them.
* **Tests** for the restricted-flop refusal and for rake (AIVAT and the multiway LBR); the §5 table matches the
  tests.
* **Code.** `DifferentGame` replaces matching the error text; the AIVAT decision expectation clamps negative row
  entries as the sampling does; the bridge's copy of the postflop rows is `copy_postflop_policy` (one
  implementation); the multiway LBR's stream ids moved below 256 (RngStream keeps the id in one byte: 300 and up
  spilled into the purpose byte; the draws changed, not their distribution); the fold uniforms' wrap at 16 could
  not happen (at most N − 1 per rollout, §3.1) and is now a static bound.

## 10. Deferred long runs

* **MC17 (V8)**: a production 6-max blueprint over the real abstraction, multiway LBR at each report point and AIVAT
  against the previous point:
  `mc12a_lbr train --spot schemas/examples/v2/6max_100bb_blueprint.ispot --abstraction <production fingerprint>
  --abstraction-dir <dir> --threads 16 --report <points> --deals 20000 --samples 256 --boards 16 --paper --h2h-prev
  --h2h-deals 100000 --json v8_6max.json` (the LBR's deals a second fall with the blueprint's postflop depth: one
  20,000-deal point should be measured first).
* **Saved blueprints**: `mc12a_lbr h2h A.gsol B.gsol --abstraction-file-a F --abstraction-file-b F --deals 100000
  --json h2h.json` (e.g. MC14's three-way blueprint at two training lengths, or two abstractions of the same tree).
* **K and R sensitivity at 6-max** (K = 64 / 256 / 1,024, R = 4 / 16 / 64): the bound's tightness against cost.
* A stronger AIVAT value function (MC19's per-class preflop values as an extra f_t) if production factors are small.
