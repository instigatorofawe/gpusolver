# MC11c: preflop convergence measures and the ES vs full-width harness

Package MC11c of the preflop roadmap (preflop_scope.md §8). Its purpose, as the user restated it on 2026-12-09:
**speed up preflop convergence compared with ES-MCCFR**, at the same card abstraction. The real-game
exploitability is floored by the abstraction (MC11b: 6.8-13.8 % pot on S3), so it cannot rank two trainers that
share one. Step 1 (this note, built 2026-12-09) builds the measures and the harness that can; the full-width trainer
is a later step and plugs into the same harness (§4.2).

Code: `src/mccfr_engine/hu_flops_eval.{hpp,cpp}` (the exact flop-set evaluator), `src/mccfr_engine/converge.{hpp,cpp}`
(distances, values, the trainer interface), `GameSettings::flops` (nlhe_game.hpp), `tools/mccfr/mc11c_converge.cpp`
(the harness), `tests/mccfr_engine/test_mc11c.cpp`.

## 1. Test games

| | Game | Size | Exact reference |
|---|---|---|---|
| (a) | HU push/fold at S bb (`--game pushfold --stack S`) | 2 decisions | pushfold_exact (DCFR, NashConv to 1e-6 bb) |
| (b) | HU preflop, flop roots as EQR or equity leaves: mc8_eqr hu's game (`--game hu-leaf --leaf eqr\|equity`) | 14 decisions, 7 flop roots (100bb example tree) | pushfold_exact, as mc8_eqr hu |
| (c) | **Reduced HU blueprint** (`--game reduced`): the HU blueprint (preflop tree plus postflop over the card abstraction), the flop drawn from K fixed flops | K = 1, 4, 16 | none cheap; §3 |
| (d) | The full HU 100bb blueprint (`--game full`) | 7 roots, 11,183 postflop nodes | none; §3 |

**(c), the flop set.** `GameSettings::flops` (a list of flops with weights) makes `PreflopGame::deal` draw the flop
by weight and then the hole cards, turn and river from the 49 cards left (`deal_fixed`). The harness takes the first
K entries of bench/canonical_flops.hpp's canonical (suit-isomorphism) list, each weighted by its class size, and
renormalizes; `--boards` gives explicit flops at equal weights. Hole cards are dealt around the flop, so the game is
"the real game conditioned on the flop being in the set": a different preflop game than (d) (preflop ranges see
only K flops), but the same rules, tree and abstraction, which is what ranking trainers needs. Refused with
`hu_combo` (expected showdowns over every board) and with independent classes; a measurement game only, never set
by the backend; MC19's sampled value estimators do not apply it (they are not used on (c)).

Optional `--lean` (one bet size a street, raise cap 1) and `--stack` shrink (c) when the evaluator is too slow for a
quick curve (§5).

## 2. Measures

Each with a unit; noise where the measure is sampled.

### 2.1 Exploitability in the abstract game

On (a) and (b): pushfold_exact's `evaluate_exact`, NashConv and each seat's gain in mbb/hand (exact; the class
game has perfect recall, so it is the true best response).

On (c): `HuFlopsEvaluator` walks the whole game in vector form, exactly (no sampling):

* vectors over (flop, hand), (flop, turn, hand) and (flop, turn, river, hand), 1326 hands, the opponent's reach
  times chance going down (root: P(flop) / Z_flop x weight; x 1/45 at the turn, x 1/44 at the river), the
  responder's counterfactual values coming up;
* true card removal at every terminal: showdowns by the sorted-rank sweep with per-card blocker sums (1081 live
  hands per river board), folds by blocker sums; a preflop all-in at the flop level sums the 49 x 48 ordered
  (turn, river) showdowns x 1/(45 x 44); EQR leaves through a 169 x 169 class payoff matrix;
* payoffs read from the game itself (`utility()` on deals with forced ranks or classes), so rake, odd chips and dead
  money match what ES trains on.

The blueprint's postflop infosets are (public node, the actor's bucket on this street): **imperfect recall** (the
earlier buckets, the class and the board are forgotten; buckets are shared across flops). An exact best response
over imperfect-recall infosets is not a backward walk (and NP-hard in general), so the evaluator reports two
bounds:

* **PR (upper bound)**: the best response with perfect recall of the responder's own bucket sequence, (node, class,
  flop bucket, ..., this street's bucket). A refinement of the abstract infosets with perfect recall, so the
  backward walk is exact for it, and every abstract strategy is one of its strategies: its gain bounds the abstract
  exploitability from above. With fine buckets the sequence nearly identifies the hand and the board, so PR
  approaches the real-game best response and inherits its abstraction floor. This is the documented choice for the
  measure (as the package asked) and why it is not the only one.
* **IR (lower bound)**: a pure strategy over the abstract infosets themselves ((node, class) preflop, (node,
  bucket) postflop), by coordinate ascent. Sweep 0 starts from the profile's own play and walks bottom-up: each
  abstract infoset takes the action maximizing the sum over its members of (own reach under the strategy above,
  as it stands) x (opponent reach x chance) x (value under the picks below). No change lowers the responder's
  value, so the result is at least the profile's value (gain >= 0), and later sweeps (from the previous picks)
  never lose value. Groups the strategy above never reaches take the unweighted argmax. A valid abstract
  deviation, so its gain is a lower bound on the abstract exploitability; it is exact when recall is perfect (no
  postflop: IR sweep 0 = PR, tested). Note: `mccfr::evaluate_exact`'s header calls its imperfect-recall best
  response an upper bound; it too is a valid pure abstract strategy, so it is a lower bound (left unchanged; noted
  for MC11c step 2).

Both reported as NashConv and per-seat gain in mbb/hand (`nashconv_mbb`, `gain0/1_mbb`: PR; `nashconv_ir_mbb`,
`gain_ir0/1_mbb`: IR). What ranks two trainers on (c) is the pair of curves: a trainer that lowers both converges in
the abstract game; PR alone can be dominated by the floor.

On (d): none (the abstract BR is out of reach); distances only.

### 2.2 Preflop strategy distance

`converge::strategy_distance` against a reference profile, per preflop decision: the L1 distance between the two
action distributions of each class (0 = equal, 2 = disjoint), weighted by P(actor holds the class and the node is
reached) in the reference (both seats' reach, heads-up card removal by class-pair deal counts), summed over the
decisions and divided by their total reach: the reach-weighted share of the range that plays differently, x 2.
Reported: `l1` (all), `l1_edge` (the edge infosets only), `edge_share` (their share of the weight), `worst_l1` and
`worst` (the worst (decision, class) among those the reference reaches with P >= `--min-reach`, default 1e-3), and
per node in the JSON. Edge infosets: where the reference's conditional action values are exact, classes whose two
best actions are within `--edge-gap-bb` (default 0.05 bb); else classes the reference mixes (no action above 0.9).
Symmetric, 0 against itself (tested).

### 2.3 Preflop class EV distance

`converge::ev_distance`: each seat's value given its class (chips; mbb/hand of the class in the output),
P(class)-weighted mean |a - b| over both seats (`ev_mean_mbb`), the worst class (`ev_max_mbb`, `worst`), and the
combined standard error (`ev_se_mbb`) where values are sampled (MC19 on (d); 0 where exact). Where both sides'
action values are exact ((a), (b), (c)), also `node_ev_mbb`: the classes' conditional values at every decision,
weighted like 2.2. Values come from pushfold_exact on (a)/(b), from the flop-set evaluator on (c) (its preflop
counterfactual action values and the opponent's reach mass per class), and from MC19's root values with SEs on
(d).

### 2.4 Seed stability

`--seeds n` runs n seeds one after the other at the same budget and snapshot schedule and writes `pair` rows: the
distances of 2.2 and 2.3 between each seed and the first at equal snapshot index (equal wall time on a time
schedule). On (d) and on (c) without a reference this is the only convergence signal besides the bounds of 2.1.

### 2.5 The trainer's own proxy

`proxy_mbb`: ES's average positive regret (mccfr.md §7) per seat, averaged, mbb/hand, as the backend reports it.
Not a bound on anything for an imperfect-recall game; logged alongside so its relation to the exact measures can be
read off the curves.

## 3. References

* (a), (b): exact (pushfold_exact DCFR to `--fw-target`, default 1e-6 bb NashConv).
* (c): no cheap full-width solution exists yet (that is MC11c's later step). The reference is the best long run
  (`--save-ref FILE` writes the last snapshot of the first seed: preflop profile and postflop bucket rows, keyed
  by the game; `--ref FILE` loads it and refuses another game), with its seed spread (`pair` rows of the long runs)
  as the floor below which a distance to it means nothing. Once the full-width trainer exists, its long run
  replaces it (it can also be checked by the bounds of 2.1).
* (d): a long ES run (`--save-ref`), same floor rule. Sampled class values (MC19) add their SE.

## 4. The harness: mc11c_converge

### 4.1 Use

```
mc11c_converge --game pushfold|hu-leaf|reduced|full [game options] [trainer] --seconds S | --iterations I
               [--snapshots N --first X --schedule time|iterations] [--seeds n --seed s]
               [--ref FILE | --save-ref FILE] [--ir-sweeps n --no-pr --eval-threads t]
               [--csv FILE --json FILE --label L]
```

Snapshots are log-spaced from `--first` (default budget / 1000) to the budget, in training seconds or iterations.
Only `step()` is timed: measurement time is excluded from `train_s` and reported as `eval_s`. Output rows
`csv,...` (label, game, trainer, seed, snap, train_s, iterations, proxy_mbb, nashconv_mbb, gain0/1_mbb,
nashconv_ir_mbb, gain_ir0/1_mbb, value0/1_mbb, l1, l1_edge, edge_share, worst_l1, ev_mean_mbb, ev_max_mbb,
ev_se_mbb, node_ev_mbb, eval_s, worst) and `pair,...` to stdout and `--csv`; `--json` adds the setup, the
reference and the per-node distances. NaN (null in JSON) where a measure does not apply.

ES options: `--mode hogwild|deterministic`, `--T`, `--batch`, `--epoch-rounds e` (discount epoch in rounds; 0 =
no discounting), `--discount-until it`, `--pass-every P`, `--average per-node|swa|pass`, `--threads`. Defaults are
the backend's (`default_options`).

### 4.2 The trainer interface

`converge::ConvergeTrainer`: `step()` (one unit of work), `iterations()`, `preflop_profile()` (the average,
normalized), `postflop()` (the average's bucket rows as a `PostflopPolicy`), `proxy_mbb()`. Two implementations:
`make_es_trainer` (nlhe_mccfr's engine, one step = one round of T iterations) and `make_class_cfr_trainer`
(pushfold_exact's full-width DCFR on (a)/(b), `--trainer class-cfr`, one step = `--cfr-per-step` iterations: the
full-width curve on the class games, for comparison). The full-width blueprint trainer of MC11c's later steps adds
a third with its postflop over the same (node, bucket) rows, and every measure applies unchanged. Averaging
variants of ES go through the trainer options (`--average`) or a new implementation.

## 5. Results (short demonstrations, box, 2026-12-09)

RESULTS

## 6. Deferred runs

DEFERRED

## 7. Tests

`tests/mccfr_engine/test_mc11c.cpp` (gpusolver_mccfr_tests, filter `mc11c`):

* `mc11c_flop_set_deals`: deals draw flops by weight (3:1 within 4 SE over 40k deals), no card twice; refusals.
* `mc11c_flops_eval_matches_brute_force`: a 3 x 3-combo weighted-range game on one flop, a lean 5-bb-deep tree
  (500 chips), synthetic 3/3/3 buckets, a mixed profile: the evaluator's values and PR best response equal
  `mccfr::evaluate_exact` over all 17,820 deals with the PR class numbering (1e-9); the IR picks, played, are worth
  exactly the reported IR value (brute force in the game's own buckets and the evaluator itself); IR <= PR; sweeps
  monotone from at least the profile's value; class values average to the seat value.
* `mc11c_flops_eval_full_ranges_and_threads`: full ranges, two weighted flops: zero-sum, bit-identical for 1 and 5
  threads, and the exact value within 4 SE of a 200k-deal Monte Carlo of the game's own deals.
* `mc11c_flops_eval_zero_nashconv_at_full_width`: push/fold on one flop (perfect recall): CFR+ driven by the
  evaluator's own counterfactual values drives NashConv from 1842 mbb to 0.32 mbb in 200 iterations; IR = PR.
* `mc11c_distances`: 0 against itself, symmetric, bounded by 2; EV distance 0 against itself and symmetric; class
  values from pushfold_exact average to the seat values.
* `mc11c_es_on_flop_set_deterministic`: ES on a flop-set blueprint, deterministic mode: same tables at 1 and 4
  threads, another seed differs.

## 8. Open questions

OPEN
