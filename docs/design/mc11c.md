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
  postflop: IR sweep 0 = PR, tested). `mccfr::evaluate_exact` (include/gpusolver/mccfr/exact.hpp) picks one
  action per (public node, class) the same way but without the own-reach weighting: an abstract infoset never
  spans public nodes here (only private information is forgotten), so its result is a valid pure abstract
  strategy, exact with perfect recall and a lower bound (not necessarily at or above the profile's value) with
  imperfect recall. Its header said "upper bound" until the review fixes (§9); it now states both cases.

Both reported as NashConv and per-seat gain in mbb/hand (`nashconv_mbb`, `gain0/1_mbb`: PR; `nashconv_ir_mbb`,
`gain_ir0/1_mbb`: IR). Trainers on (c) are ranked by the IR curve with the seed spread and the distance to a
reference (decided, §7); PR is reported as the abstraction's ceiling (it can be dominated by the floor).

On (d): none (the abstract BR is out of reach); distances only.

### 2.2 Preflop strategy distance

`converge::strategy_distance` against a reference profile, per preflop decision: the L1 distance between the two
action distributions of each class (0 = equal, 2 = disjoint), weighted by P(actor holds the class and the node is
reached) in the reference (both seats' reach, card removal by the game's joint class-pair deal distribution),
summed over the decisions and divided by their total reach: the reach-weighted share of the range that plays
differently, x 2. The deal distribution is the game's own: the full deck's class-pair counts on (a), (b) and (d)
(`hu_pair_weights` / (1326 x 1225)); on (c) the flop set's, `HuFlopsEvaluator::class_pair_prob()` (each flop by
weight, the hands around it), so a class the flop blocks weighs what it is dealt (AA on 3c Kc Ad: 3 / 1,176, not
6 / 1,326) and `l1`, `l1_edge`, `edge_share`, the reach floor of `worst` and `node_ev_mbb` weight classes the same
way as the evaluator's class EVs (tested: the weights equal P(class) x own reach x the evaluator's opponent reach
mass at every decision). The weights are the reference's; the harness passes the same table for seed pairs.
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
distances of 2.2 and 2.3 between each seed and the first at the same schedule point. Each snapshot stands for the
last schedule point its budget reached (`point`; its budget is in [sched[point], sched[point + 1])), so two
snapshots at one point are at equal budget to within one schedule gap. A step that crosses several points
(long steps against the gaps: K = 16, the full menu, a large `--cfr-per-step`, a loaded box) leaves the earlier
ones without a snapshot; the harness prints which, and those points get no `pair` row (pairing by snapshot order
would compare different budgets; fixed in §9). On (d) and on (c) without a reference this is the only convergence
signal besides the bounds of 2.1.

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
`csv,...` (label, game, trainer, seed, snap, point, train_s, iterations, proxy_mbb, nashconv_mbb, gain0/1_mbb,
nashconv_ir_mbb, gain_ir0/1_mbb, value0/1_mbb, l1, l1_edge, edge_share, worst_l1, ev_mean_mbb, ev_max_mbb,
ev_se_mbb, node_ev_mbb, eval_s, worst; `snap` counts the seed's snapshots, `point` is the schedule point it stands
for) and `pair,...` (label, game, trainer, seed_a, seed_b, point, train_s_a, train_s_b, then the distances) to
stdout and `--csv`; `--json` adds the setup, the reference and the per-node distances. NaN (null in JSON) where a
measure does not apply. The header comments print the edge threshold, the reach floor and which deal weights the
distances use.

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

Smoke-scale curves on a shared box (load average 33-55 throughout, so the wall times are slow and noisy; one
run per config, measure-once). ES at the backend's defaults, 4 training threads; `--seeds 2`. Files in
`~/gpusolver/wf/mc11c1/runs/` (CSV, JSON, logs; `demos.sh` beside it has the commands). Taken before the review
fixes (§9): every seed of every run below got all its snapshots, so the seed pairs were at equal schedule points
anyway; on (c) the L1 columns (seed-pair and edge L1) used full-deck class weights, which overweight classes the
flop blocks (up to 2x), so they are not comparable with later (c) numbers (the bounds and class EVs are
unaffected).

**(a) HU push/fold 10 bb** (ES: deterministic mode, T = 16,384, discounting every round). The reference: DCFR,
NashConv 7.8e-4 mbb.

| train s | ES iterations | NashConv mbb (seed 1 / 2) | L1 to exact | edge L1 | class EV mbb | seed-pair L1 |
|---|---|---|---|---|---|---|
| 0.2 | 0.8M | 1.72 / 2.14 | 0.052 / 0.062 | 0.53 / 0.66 | 6.6 / 12.4 | 0.050 |
| 1.3 | 5.8M | 0.24 / 0.43 | 0.017 / 0.025 | 0.22 / 0.33 | 3.0 / 9.4 | 0.026 |
| 8.0 | 35M | 0.036 / 0.070 | 0.0050 / 0.0091 | 0.069 / 0.126 | 1.9 / 1.8 | 0.0063 |
| 20 | 90M | 0.020 / 0.022 | 0.0050 / 0.0037 | 0.068 / 0.050 | 1.25 / 1.0 | 0.0054 |

Full-width class CFR (`--trainer class-cfr`, 1 thread of work per step): NashConv 0.088 mbb at 0.005 s, 4.4e-4
at 0.08 s, 5e-6 at 5 s; its L1 to the reference stops at 1.2e-4 (the reference's own tolerance: `--fw-target`
sets that floor). The edge infosets (7 % of the reach-weighted range: hands within 0.05 bb of indifference) carry
most of ES's distance: edge L1 is 10-14x the overall L1.

**(b) HU preflop, EQR leaves, 100 bb** (mc8_eqr hu's game; ES: hogwild, T = 16,384, epoch 64 rounds). The
reference: DCFR, 14,600 iterations, NashConv 9.6e-4 mbb, 12.4 s.

| train s | ES iterations | NashConv mbb (seed 1 / 2) | L1 to exact | edge L1 | class EV mbb | node EV mbb | seed-pair L1 |
|---|---|---|---|---|---|---|---|
| 0.5 | 2.1M | 21.9 / 23.0 | 0.218 / 0.225 | 0.42 / 0.44 | 17.7 / 26.5 | 34.0 / 34.3 | 0.183 |
| 3.4 | 12.6M | 4.18 / 4.28 | 0.077 / 0.080 | 0.18 / 0.18 | 6.9 / 6.8 | 12.7 / 11.4 | 0.069 |
| 23 | 88M | 0.94 / 1.17 | 0.033 / 0.043 | 0.079 / 0.104 | 3.9 / 3.7 | 5.7 / 6.7 | 0.042 |
| 60 | 220M | 0.56 / 0.61 | 0.035 / 0.035 | 0.085 / 0.087 | 2.4 / 2.5 | 4.2 / 4.2 | 0.029 |

Full-width class CFR: NashConv 0.56 mbb at 0.55 s (600 iterations), 0.0079 at 6 s, 2.6e-4 at 20 s; L1 to the
reference 0.048 at 0.55 s, 0.0024 at 6 s. On this game full width reaches ES's 60-second NashConv in about half a
second and its 60-second L1 in about a second: the class game is tiny (14 decisions), so this is an upper bound on
what a full-width blueprint trainer can gain, not a forecast. ES's L1 stops falling between 23 and 60 s at
0.035 while NashConv still halves: the remaining distance sits in the edge infosets (40 % of the range here), where
small value errors move whole actions; the seed-pair L1 (0.029) is the same size, so it is sampling noise in the
average, which is what MC11c is meant to remove.

**(c) Reduced blueprint, K = 1** (flop 3c Kc Ad; the lean menu: one bet size a street, raise cap 1; MC9 default
abstraction, 1,000 buckets a street; 1,495 public nodes, 923 river nodes; ES: hogwild, T = 16,384, epoch 64
rounds). No reference yet (deferred, §6): the exact bounds and the seed spread. Each evaluation (PR and one IR
sweep, both seats) took 41-49 s on 6 evaluation threads (about 2.5 effective cores on the loaded box), 329 MB of
buffers.

| train s | ES iterations (seed 1) | NashConv PR mbb (seed 1 / 2) | NashConv IR mbb | ES avg pos regret mbb | seed-pair L1 | edge L1 | class EV mbb |
|---|---|---|---|---|---|---|---|
| 2.0 | 1.0M | 1798 / 1874 | 1540 / 1612 | 6380 / 6392 | 0.54 | 0.59 | 70.5 |
| 4.7 | 1.9M | 1145 / 999 | 871 / 703 | 3775 / 3179 | 0.50 | 0.57 | 55.8 |
| 11 | 4.2M | 724 / 700 | 412 / 389 | 2012 / 1867 | 0.41 | 0.59 | 22.5 |
| 26 | 9.6M | 542 / 563 | 225 / 228 | 1048 / 1024 | 0.32 | 0.52 | 14.9 |
| 60 | 26M | 494 / 498 | 145 / 159 | 492 / 599 | 0.26 | 0.44 | 10.6 |

The two bounds separate as training goes on: IR (the abstract deviation) keeps falling (145 mbb at 60 s, down
35-45 % per 2.3x of time), while PR (the perfect-recall responder) flattens near 500 mbb. That plateau is the
abstraction's floor showing through PR: with 1,000 buckets the bucket sequence nearly identifies the hand, so PR
approaches the real-game best response, which no trainer at this abstraction can push down. Hence the IR curve
ranks trainers, and PR's gap above it measures the abstraction. The seed spread is still large at 60 s (a quarter
of the range plays differently between two seeds): one flop and one minute is far from converged preflop.

**(c) Reduced blueprint, K = 4** (the first four canonical flops 3c Kc Ad, 4c 4d Qc, 2c 6c Ad, 2c Td Qh, weights
12 / 12 / 12 / 24; otherwise as K = 1). Evaluations 140-171 s, 1.3 GB of buffers (1.8 GB peak RSS).

| train s | ES iterations (seed 1) | NashConv PR mbb (seed 1 / 2) | NashConv IR mbb | ES avg pos regret mbb | seed-pair L1 | edge L1 | class EV mbb |
|---|---|---|---|---|---|---|---|
| 6.0 | 2.2M | 1859 / 1753 | 1407 / 1302 | 6659 / 6204 | 0.47 | 0.57 | 51.1 |
| 19 | 6.1M | 1003 / 982 | 566 / 522 | 2814 / 2651 | 0.38 | 0.56 | 25.7 |
| 60 | 20M | 765 / 754 | 275 / 269 | 1148 / 1093 | 0.25 | 0.40 | 12.1 |

The same shape as K = 1 one step behind (the postflop has four times the boards for the same buckets): PR is
flattening (765 mbb), IR falls 2x per 3x of time. The seed spread at 60 s (L1 0.25) equals K = 1's: it is set
by the preflop sampling, not by the number of flops. The ES proxy (average positive regret) tracks neither bound
closely: it falls faster than PR and slower than IR, and it is not a bound for this imperfect-recall game.

**(d)** was smoke-tested only (synthetic 8/8/8 buckets, 2M iterations, `--save-ref` then `--ref`, MC19 root values
with 32k deals): the path works end to end; no curve yet.

## 6. Deferred runs

Long measurements, each under the timing lock, one run per config. From `~/gpusolver/wf/mc11c1` (or any build
with `mc11c_converge`), with

```
B=build/mc11c_converge
SPOT=src/schemas/examples/v2/hu_100bb_blueprint.ispot
ABS="--abstraction 83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3 --abs-dir $HOME/gpusolver/mc9/abs"
L="flock $HOME/gpusolver/.measure.lock"
```

1. **(c) K = 1 reference** (2 x 2 h of ES plus about 25 evaluations at about 1 min on a quiet box):
   `$L $B --game reduced --flops 1 --lean --spot $SPOT $ABS --trainer es --seconds 7200 --snapshots 12 --first 30
   --seeds 2 --threads 12 --eval-threads 12 --save-ref runs/red1_lean_ref.ref --label red1_lean_ref
   --csv runs/red1_lean_ref.csv --json runs/red1_lean_ref.json`.
   Its `pair` rows at 2 h are the floor for distances to it.
2. **(c) K = 1 curves against the reference** (ES defaults, then the variants of §4.1):
   `$L $B --game reduced --flops 1 --lean --spot $SPOT $ABS --trainer es --seconds 1800 --snapshots 10 --first 10
   --seeds 2 --threads 12 --eval-threads 12 --ref runs/red1_lean_ref.ref --label red1_es --csv runs/red1_es.csv
   --json runs/red1_es.json`; the same with `--epoch-rounds 0` (no discounting), `--discount-until 1e8`,
   `--average swa` and `--average pass`, each with its own `--label`.
3. **(c) K = 4 and K = 16**: as 1 and 2 with `--flops 4` (about 4x the evaluation time and buffers) and
   `--flops 16` (about 16x: roughly 15 min an evaluation on a quiet box, about 5 GB of buffers; use
   `--snapshots 6`). A K = 4 reference at 4 h.
4. **(c) with the full menu** (no `--lean`, K = 1): about 10x the lean evaluation time; `--snapshots 6`,
   `--ir-sweeps 1`, optionally `--no-pr` to halve it. Decides whether the lean menu ranks trainers as the full one
   does.
5. **(d) reference**: `$L $B --game full --spot $SPOT $ABS --trainer es --seconds 14400 --snapshots 8 --first 600
   --seeds 2 --threads 12 --eval-threads 12 --value-deals 1e6 --save-ref runs/full_ref.ref --label full_ref
   --csv runs/full_ref.csv --json runs/full_ref.json`; then curves with `--ref runs/full_ref.ref --seconds 3600`.
6. **(b) with equity leaves** (`--leaf equity`) and **(a) at 15 and 25 bb**, ES vs `--trainer class-cfr`, a few
   minutes each (not timing-critical, but the CSV times are wall times, so a quiet box is better).

## 7. Decisions and open questions

Decided (2026-12-09, after the review; not to be reopened without new measurements):

* **Ranking measure.** Trainers are ranked by the IR curve (the abstract lower bound) together with the seed
  spread (`pair` rows) and the distance to a reference (§2.2, §2.3). PR is reported alongside as the
  abstraction's ceiling: an upper bound that, with 1,000 buckets, mostly measures the abstraction (it plateaued at
  about 500 mbb on (c) K = 1), not a ranking measure. IR is found by coordinate ascent, not the exact abstract best
  response; more sweeps (`--ir-sweeps n`) raise it monotonically (on the brute-force case the second sweep added
  0.1 %).
* **Flops of (c).** The first K entries of the benches' shuffled canonical list (bench/canonical_flops.hpp, class
  sizes as weights) by default; `--boards` for any other list (e.g. a stratified choice by texture).
* **Evaluator cost.** The GPU port of the flop-set evaluator, or a perfect-recall-major layout of the river, is
  deferred until the curves show the evaluator is the bottleneck. Today one evaluation of the lean K = 1 game
  takes 40-50 s (about 25 core-seconds of memory-bound vector work); the perfect-recall combine (random access
  over sparse groups) is the largest piece (`GS_FLOPS_EVAL_PROFILE=1` prints the split).
* **Thresholds.** The edge threshold (`--edge-gap-bb`, 0.05 bb) and the worst-class reach floor (`--min-reach`,
  1e-3) stay as first guesses; the harness prints both in its header, and the per-node JSON keeps enough to
  recompute.

Open:

* **Game (c) is a different preflop game** (preflop ranges see only K flops). Ranking trainers on it assumes the
  ranking carries over to (d); K = 4 and 16 runs (§6) check that it is stable in K.
* **ES in hogwild mode** (the default with flop roots) is not reproducible per seed; the seed spread includes the
  thread interleaving. `--mode deterministic` makes seeds reproducible (tested) at some speed cost.
* **(a)/(b) reference tolerance**: `--fw-target` (1e-6 bb) puts a 1e-4 L1 floor under distances; ES is two orders
  above it, the full-width class CFR reaches it.

## 8. Tests

`tests/mccfr_engine/test_mc11c.cpp` (gpusolver_mccfr_tests, filter `mc11c`):

* `mc11c_flop_set_deals`: deals draw flops by weight (3:1 within 4 SE over 40k deals), no card twice; refusals
  (zero weight, a repeated card, cards 52, 64 and 200: range-checked before the mask is built).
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
* `mc11c_es_on_flop_set_deterministic`: ES on a flop-set blueprint, deterministic mode: the same tables, average
  profile and postflop rows at 1 and 4 threads and on a repeat of the same run, and the flop-set evaluator's
  values, bounds, class values and action values of the average bit-identical among them; another seed differs.
* `mc11c_basis_weights_flop_set`: push/fold on 3c Kc Ad: the evaluator's joint class distribution sums to 1 with
  the evaluator's class probabilities as marginals (AA: 3 / 1,176); the basis built with it equals P(class) x own
  reach x the evaluator's opponent reach mass at every (decision, class) (to 1e-12), where the full-deck basis
  gives AA 6 / 1,326.
* `mc11c_schedule_pairs_by_point`: the snapshot schedule: each snapshot's budget lies in [sched[point],
  sched[point + 1]); the review's case (steps of 0.082 s and 0.072 s on 12 points from 0.05 s to 3 s) skips
  different points per seed, so order would misalign; pair_by_point pairs exactly the common points.
* ctest `mc11c_converge_schedule_points_smoke`: class CFR in steps of 300 iterations on a 12-point iteration
  schedule from 50: the harness reports the skipped points (0 1 2 3 5) and pairs the seeds by point.
* `mc11c_root_values_match_exact`: (d)'s values: MC19's sampled root values through `values_of_root` (blinds
  subtracted) agree with pushfold_exact's 338 class values and 169 root action values (max |z| 3.7 at 2^19 deals).

## 9. Review fixes (2026-12-09)

The independent review (verdict ready; 2 minor, 2 nits) and one follow-up:

* **Seed pairs by schedule point** (minor). Rows were paired by snapshot order; a step that crossed several
  schedule points gave a seed fewer snapshots, so row i of two seeds could stand for different budgets. Now the
  schedule loop is `converge::run_schedule` (each snapshot records the last point reached), pairs come from
  `converge::pair_by_point`, the CSV / JSON carry `point`, and skipped points are printed (§2.4). Tests:
  `mc11c_schedule_pairs_by_point`, ctest `mc11c_converge_schedule_points_smoke`.
* **Distance weights on (c)** (minor). `make_basis` weighted classes by full-deck class-pair counts; on (c) the
  flop removes combos, so blocked classes counted up to 2x. `make_basis` takes the game's joint class distribution
  (`pair_prob`), the evaluator provides it (`class_pair_prob()`), and the harness passes it on (c) (§2.2). Test:
  `mc11c_basis_weights_flop_set`.
* **Test comment** (nit). `mc11c_es_on_flop_set_deterministic` claimed repeat runs and reproducible evaluator
  values without checking them; it now checks both (§8).
* **Flop-set validation** (nit). `PreflopGame` range-checks the flop's cards before `card_bit` (a shift by 64 or
  more is undefined); tested with cards 52, 64 and 200.
* **`mccfr::evaluate_exact`'s header** called its imperfect-recall best response an upper bound; it is a valid
  pure strategy over the game's (public node, class) infosets, so exact with perfect recall and a lower bound
  with imperfect recall (§2.1). Comment only.
