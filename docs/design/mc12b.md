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
  returns a `gs.h2h/1` report; `LbrQuery::samples` is added at the end.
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
  per opponent from the beliefs (conflicting tuples redrawn) and a completion of the board. For each action a and
  each tuple it plays the paper's rollout: after a, every opponent who faces a bet folds with its own row's fold
  probability for its sampled hand (one uniform per tuple and opponent decision, shared across the actions: common
  random numbers) and otherwise checks or calls; the responder checks or calls from its next decision on. The
  tuple's payoff is the game's own utility on the sampled hands and board. The action's value is the mean over the
  K tuples; the responder plays the best (ties: the first in tree order).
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
* Determinism, chunks of 32 deals, blocks of 65,536 deals, time cap: as MC12a (§2.2 there).

### 3.3 Report (`gs.lbr/1`, multiway)

`Solution::lbr` on a solution of 3+ seats returns `gs.lbr/1` with `multiway: true` and, per seat, `self_mbb`,
`self_se_mbb`, `gain_mbb`, `gain_se_mbb` next to `value_mbb`, `se_mbb`; at the top `gain_sum_mbb`,
`gain_sum_se_mbb` (the lower bound on NashConv) and `samples`. `unmapped_*` and `rich_nodes` are 0. `equity`
`"range"` (the API's default) is reported in `warnings` as not applicable; `extra_sizes` and `path` are refused
for 3+ seats (kUnsupported).

## 4. API and tool

* `LbrQuery::samples` (new, at the end; 256): multiway only.
* `H2hQuery {deals = 100000, seed = 1, threads = 0, max_seconds = 0, preflop_boards = 64, hero_seats = ""}`,
  `H2hReport {status, report_json, value_mbb, se_mbb, plain_mbb, plain_se_mbb, variance_factor, deals, seconds}`,
  `Solution::head_to_head(const Solution& opponent, const H2hQuery&) noexcept`: this solution is A, `opponent` is
  B. Both must be `nlhe_mccfr` or `pushfold_exact` preflop-rooted solutions of the same spot and tree (live or
  opened); otherwise kUnsupported, with the first difference named. Each backend is held only to copy its
  strategy (as `lbr`).
* Session layer: `SolveBackend::policy_snapshot(Status&)` returns an opaque `PolicySnapshot` whose
  `head_to_head(other, query)` runs the match (the preflop backend's snapshot is MC12a's `LbrSnapshot`).
* Tool `mc12a_lbr`:
  * `train --spot F ...`: any seat count. Heads-up runs MC12a's LBR as before; 3+ seats run the multiway LBR
    (`--samples K`). `--h2h-prev` adds, from the second report point on, AIVAT of the current blueprint (A) against
    the previous point's (B), and `--h2h-deals n`, `--preflop-boards m`.
  * `file SOLUTION`: prints the multiway report too.
  * `h2h A.gsol B.gsol [--abstraction-file-a F] [--abstraction-file-b F] --deals n --json OUT`.

## 5. Gates and tests

Unit tests in `gpusolver_mccfr_tests` (`tests/mccfr_engine/test_mc12b.cpp`; thresholds fixed before measuring,
recorded results in §9):

| Test | What | Threshold |
|---|---|---|
| `mc12b_aivat_pushfold_exact` | Heads-up push/fold 10 bb, A a mixed profile, B uniform and another mixed one. The exact head-to-head per hero seat from `pushfold::evaluate_exact` on the merged profile (A's rows at seat k's decisions, B's elsewhere) | AIVAT and plain per seat within 4 SE of exact; \|diff_z\| ≤ 4; variance factor ≥ 5 |
| `mc12b_aivat_self_play_zero` | A = B (a trained tiny heads-up blueprint), no rake | AIVAT and plain within 4 SE of 0 |
| `mc12b_aivat_three_way` | 3-way push/fold 10 bb (true game, dealt boards): per hero seat against `root_values` of the merged profile on 2^21 independent deals | per seat within 4 combined SE; \|diff_z\| ≤ 4; variance factor > 1 |
| `mc12b_aivat_blueprints` | The tiny heads-up blueprint (synthetic 8/8/8) after 4 rounds against 1 round, and against a blueprint over other buckets (4/4/4, same tree); the MC14 three-way blueprint (30 bb, 3 seats) after 3 rounds against 1 | \|diff_z\| ≤ 4; variance factor > 1 (measured values recorded); 1 and 4 threads the same bits |
| `mc12b_aivat_refuses` | different stacks, a restricted flop set, a profile of the wrong size | std::invalid_argument |
| `mc12b_mwlbr_hu_pushfold_br` | the multiway LBR on heads-up push/fold (four profiles of MC12a's test) against the exact best response | value ≤ BR + 4 SE; value ≥ BR − 4 SE − 0.02 bb (decision noise of K samples) |
| `mc12b_mwlbr_seat_reduction` | 3-way push/fold 10 bb where the button always folds and SB / BB play a heads-up profile: the responder in SB and BB against the heads-up exact best response, and self-play against the heads-up exact values (V8's seat-reduction identity: the folder's cards are uniform dead cards) | within 4 SE + 0.02 bb |
| `mc12b_mwlbr_always_fold` | 3-way push/fold, a profile that always folds: values exactly 1.5 / 1 / 0.5 bb (button, SB, BB), self 0 / −0.5 / +0.5, gains 1.5 / 1.5 / 0, SE 0 | exact |
| `mc12b_mwlbr_three_way_blueprint` | the MC14 three-way blueprint trained 3 rounds: the responder reaches three-way postflop decisions, gains are finite, no rake: lbr = gain_sum / 3 to 1e-9, 1 and 4 threads the same bits | |
| `mc12b_api_*` | `Solution::lbr` on a 3-seat job (it was refused in MC12a; the refusal test now expects a multiway report); `Solution::head_to_head` live and on saved files (the same bits), A = B gives \|value\| ≤ 4 SE, refusals | |

ctest entries (tests/mccfr_engine/CMakeLists.txt): `gpusolver_mccfr_mc12b_multiway_smoke` (`mc12a_lbr train` on
the 6-max blueprint example over synthetic buckets, 2 report points, multiway LBR and `--h2h-prev`, JSON written)
and `gpusolver_mccfr_mc12b_h2h_smoke` if a saved pair is cheap to make in the test (else covered by the API test).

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

`include/gpusolver/api/types.hpp` (LbrQuery::samples, H2hQuery, H2hReport, at the end), `engine.hpp`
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
   equities (K = 256), preflop local rule by default (the tool's and the API's multiway default; the API's
   heads-up default stays the paper's).
5. **Self-play baseline** in the multiway LBR (one extra run per deal) so per-seat gains are bounds even with
   rake; the heads-up MC12a path is unchanged (no baseline).
6. **API**: `Solution::head_to_head` added (MC17 compares saved blueprints); no GUI panel.

## 9. Results

(Filled in after the measurements.)

## 10. Deferred long runs

(Filled in with the exact commands.)
