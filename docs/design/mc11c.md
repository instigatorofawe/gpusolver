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

## 10. Step 2: the full-width blueprint trainer (design, 2026-12-10)

Branch `mc/mc11c-fw`. The trainer the roadmap row asks for (preflop_scope.md §8, MC11c): the HU blueprint trained
by full-width vector CFR instead of ES sampling, at the same abstraction, so the preflop stops depending on which
deals were sampled. It plugs into `mc11c_converge` as `--trainer fw` (§4.2) and is ranked against ES by the
measures of §2. It does not reduce the abstraction's loss: the postflop infosets are the blueprint's own
(root, node, bucket), and the real-game exploitability stays floored by them (MC11b).

Code (§10.11 splits it into work units): `src/mccfr_engine/fw_preflop.{hpp,cpp}` (the preflop class CFR over a
root-values interface), `fw_coupling.{hpp,cpp}` (the flop roots through T0, the flop-set class tables),
`fw_engines.{hpp,cpp}` (the engine factory, CPU and hybrid), `fw_trainer.{hpp,cpp}` (the facade),
`converge_fw.{hpp,cpp}` (`converge::make_fw_trainer`), the coupling hooks in `gpusolver/solver_tied.hpp`
(TiedTrainer's split iteration, TiedAccess's root reach and root values), the harness option, tests in
`tests/mccfr_engine/test_mc11c_fw*.cpp`.

### 10.1 The game it trains

Exactly the game ES trains (nlhe_game.hpp), heads-up:

* **Preflop infosets** (decision, hand class), 169 per decision; the chance model at class level with exact card
  removal between the two hands (mccfr.md §2.3): a class pair (c0, c1) has the deal probability of the game. On
  the whole blueprint, games (b) and (d), that is the full deck's (`ClassTables` from gs_equity: 1,326 x 1,225
  combo pairs). On game (c) the flop is dealt first and the hands around it (§1), so the class pairs get the flop
  set's weights: `flop_set_class_tables` (§10.4).
* **Preflop terminals.** Folds and all-in showdowns are class-level expectations: a fold pays the fixed chips times
  the joint class weight, an all-in pays fixed + pot x (win + tie / 2), the class pair's all-in equity over the
  game's boards (full deck: gs_equity's heads-up class table; game (c): the flop set's, §10.4). This is
  pushfold_exact's `ClassGame::terminal_cfv`, reused as is. Rake is refused (ClassGame is rake-free; the HU
  blueprint example has none); a raked spot is a follow-up (the engine's postflop already rakes, the class
  terminals would need the rake per outcome).
* **Flop roots with a postflop entry** (every heads-up root of the blueprint): the root's postflop subtree over the
  card abstraction, played by MC11b's T0 (§10.2). A flop root without an entry stays a leaf as in ES: equity or
  EQR (MC8) through `ClassGame`.
* **Postflop infosets** (root, template node, bucket of the actor's cards on that street): MC10's node x bucket
  storage, one table per root (roots never share regrets, as in the blueprint), shared across every flop and
  board of the street. Imperfect recall: the class, the earlier buckets and the board are forgotten, as in ES.
* **Multiway roots** do not exist heads-up; the trainer is heads-up only (it refuses more seats). 6-max needs the
  three-way class tables at the leaves and is out of scope for this step (§10.8).

### 10.2 The coupling at a flop root

Root r (preflop node `pre`, template ActionTree T_r, live seats oop = engine player 0 and ip = player 1) has one
exact-engine instance per flop f of the game (CpuSolver, or HybridSolver for the GPU), built over T_r on board f
with both players' full range minus the combos f blocks, initial weights 1. These engines are MC11b's TiedTrainer
members; their arena rows are scratch, the state is the tied tables.

**Down (preflop reach to the root).** Before seat s's traversal of member f, the opponent's root reach is set
per combo: `w_o(h) = reach_{o}(pre, class(h))`, the opponent's preflop reach of its class to the root under the
current preflop strategy (the product of its own action probabilities on the path, `ClassGame::edge_reach` at the
opponent's last edge into the root). This is the only thing that changes between iterations; the engine's
normalization N_f (the number of compatible hand pairs with weights 1, 1,176 x 1,081 for every flop) and its
payoff tables stay. New: `TiedAccess::set_root_reach(q, w)` writes the engine's root weights (the reach every
traversal starts from); `TiedAccess::root_cfv(p)` returns p's root counterfactual values of the last traversal.

**Up (root values to the preflop).** After the traversal, the engine's root cfv of seat s's hand h is
`sum over h' compatible with h and f of w_o(h') x E[payoff | h, h', f] / N_f`, which is exactly the game's
`sum_h' P(h, h' | f) x reach_o(h') x u`, since the game deals every compatible (h, h') around f with probability
1 / N_f. The class row of the root terminal is then

    tcfv[root, c] = S x chip_unit x sum_f P(f) sum_{h in c, h not on f} root_cfv_f(h)
                  + offset_s x sum_c' W[c, c'] x reach_o(c')

with S the class tables' total deal weight (ClassGame's scale), P(f) the flop's probability (or its draw weight
c / m with flop sampling, §10.5), `chip_unit` the projected spot's chip unit, and `offset_s` = the terminal's fixed
chips + half the contested pot (the engine counts from half the starting pot, the preflop game from the seat's
stack: with no dead money the offset is 0). These rows replace ClassGame's leaf rows for roots with postflop, and
the preflop regret update reads them like any terminal. Exact: no sampling, true card removal between the two
hands and the board at every postflop terminal (the engine's), and between the two hands preflop (the class
pair weights); the only rounding is the engine's f32 rows.

### 10.3 Iteration and update scheme

**Alternating updates**, the scheme of both halves already (pushfold_exact's `Solver` and the engine / T0). One
iteration t:

1. Every root's TiedTrainer begins the iteration (its discount factors; the flop draw when sampling, the same draw
   for every root: the flop is one public chance event below the preflop).
2. For seat s = 0, then 1:
   1. edge reach of both seats under the current preflop strategy sigma;
   2. ClassGame's terminal rows for s (folds, all-ins, leaves);
   3. for every root r: set the opponent's root reach in each member (10.2), T0's half-iteration for s's engine
      player (expand the stale regret rows, traverse, contract into the bucket accumulator, apply s's tied DCFR
      update), collecting s's root values into the root's terminal row;
   4. s's preflop regret and average update from those rows (pushfold_exact's arithmetic, below).
3. Every root's TiedTrainer ends the iteration.

So seat 1 plays against seat 0's already updated strategy, preflop and postflop alike, and one seat's preflop and
postflop updates come from the same traversal. T0's own `iterate()` is the same with no hooks (bitwise unchanged:
tested by MC11b's suite).

**Discounting.** Each half keeps the DCFR it was validated with:

* Preflop: pushfold_exact's DCFR(alpha 1.5, beta 0, gamma 2): `r = (r + inst) x (r > 0 ? t^a / (t^a + 1) :
  t^b / (t^b + 1))`, the average `+= t^gamma x own reach x sigma` (reach-weighted, as CFR's average must be).
  With no postflop root (games (a), (b)) the trainer therefore does pushfold_exact's arithmetic step for step:
  bit for bit class-cfr (tested), which is what reaches the exact references' tolerances.
* Postflop: T0's DCFR (the engine's DcfrParams: alpha 1.5, beta 0, gamma 3, the average restarted at powers of
  4), regrets `R = R x (R < 0 ? beta_t : alpha_t) + acc` per (root, node, bucket).
* The postflop average is T0's unweighted average of the bucket's current strategy (MC11b §1.2), not weighted by
  the bucket's own reach. A bucket spans many boards and classes and has no single own reach; the preflop's
  changes in which classes reach a root are early and discounted away (gamma 3 and the restarts weight the last
  quarter of the run). An approximation of the CFR average, the one T0 and the engine make; §10.8 lists the
  reach-weighted variant as an option to measure.

Options (`FwOptions`: `FwPreflopOptions` and `FwPostflopOptions`): the preflop DCFR parameters (or CFR+), the
postflop DcfrParams, the engines (`FwEngineOptions`), the flop sampling, and iterations per `step()` in the
harness (`--cfr-per-step`, as class-cfr).

### 10.4 The flop-set class tables (game (c))

`flop_set_class_tables(flops)`: for each flop f (probability P(f)), every (turn, river) pair of the 49 cards left
is enumerated once, every hand off the board ranked on it, and every compatible hand pair counted into its class
pair: win, tie (integer counters per thread, summed in a fixed order: deterministic). Then
`W[c0, c1] = S x sum_f P(f) x pairs_f(c0, c1) / (1,176 x 1,081)` (equal to the flop-set evaluator's
`class_pair_prob()` x S: tested) and `eq[c0, c1] = (wins + ties / 2) / (pairs x 990)` pooled over the flops with
P(f). Cost about 7 x 10^8 hand-pair checks per flop (0.1-0.3 s per flop on 12 threads); (d) uses the full deck's
tables instead.

### 10.5 Flops: full width over a fixed set, or sampled

* Default: **full width over the game's flop set**: game (c) has K flops (each P(f) = weight / sum), game (d) the
  1,755 canonical flops with their class sizes (buckets and classes are suit-isomorphism invariant, so the
  canonical set with multiplicities is the full deal exactly). Every iteration traverses every (root, flop).
* `flops_per_iteration = m` (MC11b's TiedOptions): m flops drawn per iteration in proportion to P(f), with
  replacement, the same draw for all roots; each drawn flop trains at full width below the flop with weight
  c / m, and the preflop root rows use the same weights (unbiased for the root values, since the rows are linear
  in the weights and E[c / m] = P(f); so each iteration's instantaneous preflop regrets are unbiased too. The
  cumulative regrets and the regret-matched strategies are not: the DCFR discount depends on the sign of the
  sampled sum, the usual MCCFR caveat). Only the flop is sampled: the preflop and everything below the drawn flops
  stay full width.
* `resident = R`: engines kept built per root (MC11b's LRU; a rebuild costs about 20 traversals).

(d) at full width is out of memory by three orders (§10.6), so (d) needs m and R. The flop sampling is the
fallback the roadmap names; MC11b's ladder (k16-fw vs k16-m4) is its measurement.

### 10.6 Memory

* Preflop: 3 x profile size doubles (regrets, sigma, average; 169 x actions) plus reach and terminal buffers:
  under 1 MB on every game here.
* Postflop tables: per root 3 x 8 bytes (R, C, accumulator) per (decision node, bucket, action): 24 B x
  sum_r sum_n B_street(n) x k(n). The 100bb HU blueprint with 1,000 buckets: printed by the trainer
  (`table_bytes`), §10.9.
* Engines: one per (root, flop) at full width, `Solver::memory_bytes()` each: the arena (f32 regret and
  cumulative rows per (decision instance, hand), scratch rows) plus the bucket maps (4 B per (board, hand,
  player) per street). It grows with the root's tree (deep SPR roots are largest), the flop's turn x river boards
  (49 x 48) and the hands (1,081 each), so it is the term that decides what fits: measured per game in §10.9. For
  (c) at K flops: 7 K engines; for (d): 7 x R resident.
* GPU (CUDA hybrid): each engine is a HybridSolver whose device holds the river boards it offloads
  (`gpu_fraction`) within its share of the device budget (`gpu_memory_budget`, split evenly over the engines;
  `--gpu-memory-gb` 0 = the device's free memory when the trainer is built, so no engine sizes its share from what
  the earlier ones left); the host keeps the arena for the rest. 12 GB on the box bounds K x roots x the
  per-engine device share.
* Host check: before building any engine, TiedRootValues estimates the engines' arenas (TreeLayout's estimate, per
  root the resident engines or one per flop: the same for every flop) and refuses the game with an error naming the
  estimate when it is above the physical memory (`FwPostflopOptions::host_memory_limit` overrides). The arenas commit
  lazily, so without it an oversized game builds and is then killed or swaps in its first traversals.

### 10.7 GPU path

The engines are built by a factory option: `cpu` (CpuSolver, the reference and the Mac path) or `hybrid`
(gs::HybridSolver: the build's native device, CUDA on the box). Nothing else changes: T0's hooks (`tied_write`,
`tied_contract`, MC11b) expand and contract the device's river rows on the device; the root reach and the root
cfvs live on the host (the root is a flop node, the device only holds river boards). Parity: the same game on
both backends within float tolerance on the first iterations (DCFR amplifies last-bit differences, as MC11b §2
measured, so later iterations are compared by convergence, not bit for bit). Metal: the generic zero-copy path
of HybridSolver<MetalDevice> would run it, untested here (as in MC11b).

### 10.8 What is exact, what is approximated, what is left

Exact: the preflop class game (card removal between the hands, the flop set's on (c)); the root values (full
width over every flop, turn and river; true card removal at every postflop terminal); the regrets of every
preflop and postflop infoset are the counterfactual regrets of the abstract game (opponent reach and chance,
not own reach, summed over the boards and hands of the bucket: what ES estimates by sampling).

Approximated or chosen: the postflop average (unweighted per bucket, §10.3); f32 engine rows (f64 tables);
flop sampling when enabled (unbiased, not exact); imperfect recall postflop (the game ES trains: CFR's regret
bound does not cover it, the measures of §2 do).

Left: rake; 6-max (three-way leaves and the three-way class tables); a reach-weighted postflop average; the
re-targetable engine pool for (d) without rebuilds (MC11b §5); exposing the trainer as an nlhe_mccfr engine option
(§10.10).

### 10.9 Results

Each work unit fills its own subsection (10.9.1 U1, 10.9.2 U2, 10.9.3 U3, 10.9.4 U4) so the units do not edit the
same lines.

#### 10.9.1 U1: the preflop class CFR (2026-12-10, Mac)

`src/mccfr_engine/fw_preflop.cpp`: `FwPreflopCfr`, pushfold_exact's `Solver::step` with the roots' bracket and
their rows substituted between `ClassGame::terminal_cfv` and the bottom-up values (§10.3). Per seat pass:
`edge_reach(sigma)`, `terminal_cfv(s)`, the opponent's reach at each root (its `last_edge` into the root, ones if it
has not acted), `roots->seat_rows(s, ..., true, rows)` written over those terminals' rows, the values (pushfold's
`seat_pass` without best responses) and the DCFR / CFR+ update, every operation in Solver's order. Heads-up only
(throws for other seat counts); with roots, 169 classes and every root node a flop-root terminal of the class game,
each listed once (else `std::invalid_argument`). `current_values()` = the root node's values / `total_weight()`
(chips per hand), the roots by `seat_rows(train = false)` outside the bracket. `preflop_seconds()` counts everything
but `seat_rows`.

Two details the gates found:

* **Floating-point contraction.** gpusolver_mccfr compiles with `-ffp-contract=off` (it links gs_mccfr), gs_pushfold
  with Clang's default (contract within a statement). The first build differed from `Solver::step` in the last bits
  on game (b) after one iteration (push/fold happened to agree). `fw_preflop.cpp` therefore sets
  `#pragma clang fp contract(on)` (Clang only; GCC in ISO mode contracts in neither library), and so does the test
  file for its formula roots. The trainer is thereby exactly as cross-architecture deterministic as pushfold_exact
  (not more).
* **Header**: `regrets()` and `average_sums()` (Solver's raw state, same layout) added to `fw_preflop.hpp`, so the
  bitwise gate compares regrets and average sums, not only their normalized images; additive.

Gates (`gpusolver_mccfr_tests mc11c_fw_preflop`, all pass, Apple M4 Pro, Release):

| Gate | Test | Result |
|---|---|---|
| (1) without roots = `Solver::step` bit for bit (iterations, regrets, current, average sums, average) | `_pushfold_bitwise`, `_hu_leaf_bitwise` | equal after every chunk: (a) push/fold 10 bb, DCFR(1.5, 0, 2) to 622 iterations, DCFR(2, 0.5, 3) and CFR+ to 100; (b) hu-leaf 100 bb (14 decisions, 7 flop roots, 26 terminals) EQR and equity, DCFR to 300, CFR+ to 30 |
| (2) NashConv <= 1e-6 bb | `_reaches_reference` | (a) 9.44e-7 bb at 300 iterations (0.02 s); (b) EQR 8.13e-7 at 15,000 (7.1 s), equity 9.97e-7 at 19,000 (9.0 s); checked every 100 / 1,000 iterations |
| (3) echo roots change nothing | `_echo_roots` | bit for bit equal to the run without roots after 1, 2, 7, 57, 200 iterations and in `current_values()`, for: all 7 roots echoed by `terminal_cfv` on a reach holding only the handed-in opponent reach; every other root (in reverse order); on equity leaves, all roots computed independently from the class tables. Call protocol checked (begin, seat 0, seat 1, end per iteration; evaluations outside). Rows shifted by 1 chip per hand change the regrets |
| (4) `current_values()` = `evaluate_exact`'s values of `current()` | `_current_values` | within 1e-12 relative at iterations 0, 1, 11, 311 on (a) and (b) (both leaves, with and without echo roots); v0 + v1 = 0 within 1e-9 |
| refusals | `_refusals` | a decision node, a fold terminal, out-of-range ids, a duplicate root throw; an empty root list only brackets |

Time: the class game costs 0.47 ms per iteration on (b) (both seats, 1 thread), 0.07 ms on (a), so on (c) and (d)
the preflop half is negligible next to the roots. Test wall time 19.7 s, of which gate (2) is 16.7 s (it may belong
in the sanitizer fast-skip list, `tools/sanitizers/fast_skip.txt`, not edited here).

#### 10.9.2 U2: the flop-root coupling, CPU path (Mac, 2026-12-10)

Code: `src/mccfr_engine/fw_coupling.cpp` (TiedRootValues, flop_set_class_tables); tests
`tests/mccfr_engine/test_mc11c_fw_coupling.cpp` (filter `mc11c_fw_coupling`) and `tests/test_solver_tied_hooks.cpp`
(filter `tied_hooks`). No shared header changed. Until U1 lands the coupling tests drive TiedRootValues through a
local copy of §10.3's preflop arithmetic (pushfold_exact's Solver::step with the root rows substituted), the
FwRootValues contract exactly as FwPreflopCfr will call it.

Implementation notes. One TiedTrainer per Blueprint root, members = the flops (GameSettings::flops, else
`all_flops`), engines from `make_fw_engine` over every combo off the flop (weight 1, combo order), buckets from
`Bucketing::board_buckets`. `seat_rows(s)`: per root, s's engine player p = the root's seat order, the opponent's
reach per class written as each member's root reach (hooks.before; a root whose opponent reach is 0 everywhere
skips its traversals: `stats().skipped`), the root cfvs summed per class times the member weight (hooks.after), then
the row of §10.2 with S = ClassGame::total_weight, chip_unit = the rules spot's and the offset from the class
game's TerminalInfo (0 here: no dead money). The constructor checks the root's engine pot x chip_unit against the
terminal's contested pot. `flop_set_class_tables` sweeps each runout's hands in rank order with running counts per
class and per (card, class) (wins = lower hands minus the two cards' blocked ones; ties the same over the rank
group): integer counters per worker, exact and pool-independent, 0.08 s per flop on one thread, 0.023 s on four.

Gates (all pass):

* (1) tables: `w2 / total` = `HuFlopsEvaluator::class_pair_prob()` within 3.4e-16 relative (two flops, weights 1 and
  2.5); eq2 equals a brute force over hands and runouts for eight class pairs (1e-12; flop-blocked classes and
  same-class pairs included), eq[i][j] + eq[j][i] = 1, the same tables on 1 and 4 threads. The full sum
  (opt-in, `MC11C_FW_FULL_TABLES=1`, 40 s on 4 threads): over the 1,755 canonical flops with their class sizes the
  tables are the committed heads-up class table, w2 within 2.5e-14 relative and eq2 within 2.2e-14.
* (2) values: game (c) at 4 bb, lean, one flop, synthetic 6 / 6 / 6 buckets (2 roots): the driver's current values
  (class game + engine rows) against the flop-set evaluator's value of (sigma, `current_postflop()` as a
  TablePolicy) at iterations 0, 1, 3, 8: worst relative difference 7.6e-6 (gate 1e-5; about 2e-4 chips on 30 - 45
  chip values, 5e-7 of the 400-chip stack: the engines' f32 rows); the store-order rows have
  `TablePolicy::size_for(game)` entries; values-only calls change nothing.
* (3) T0 hooks: begin / train_player(0) / train_player(1) / end with empty hooks and with read-only hooks equals
  iterate() bit for bit (full width and 2 of 3 flops drawn); set_root_reach with the initial weights changes
  nothing (bit for bit); root_cfv equals root_values()' per-hand EV (cfv x N / compatible weight + pot / 2) within
  7.6e-8 pot for the current strategy of arbitrary tied regrets written as the average (flop and turn spot); a root
  reach w gives the root cfvs (x N) of an engine built with w as its initial weights (1.6e-7 relative).
* (4) IR NashConv falls: synthetic buckets (always on, 4 bb): 160.2 / 17.9 / 2.6 chips at 1 / 8 / 32 iterations.
  Default abstraction (opt-in `MC11C_FW_ABS_DIR`), game (c) K = 1 (first canonical flop), 100 bb, lean: IR NashConv
  of the average 28.71 / 18.12 / 2.95 / 1.07 bb at 1 / 4 / 16 / 32 iterations.
* (5) flop sampling: m = 3 draws of two flops holding both flops = full width with weights c / m for that iteration
  (preflop regrets, sigma, average and every root's R and C bit for bit; one engine resident per root, rebuilt as
  needed), every root draws the same flops, the same seed gives the same run and another seed another draw.

Memory and speed (Mac M-series, CPU, 4 engine threads + 4 apply threads, one run each, the Mac shared with other
work; engine memory = Solver::memory_bytes, arenas of the full-menu engines from TreeLayout's estimate with
CpuSolver's layout options, 4% under the built lean engines):

| game (c), 100 bb, default abstraction (1000 / 1000 / 1000) | engines | tables | s / iteration |
| --- | --- | --- | --- |
| lean, K = 1 (7 roots; templates 89 - 293 nodes) | 18.3 GB (4.2 GB per 293-node root) | 30 MB | 2.27 (traverse 0.95, contract 1.06, expand 0.26) |
| lean, K = 4, full width | 73 GB (4 x 18.3): does not fit the Mac (48 GB) | 30 MB | ~9 (4 x K = 1, not run) |
| lean, K = 4, resident 1 per root | 18.3 GB | 30 MB | 28.0 (builds 17.7 of it: 44 per iteration) |
| full menu, K = 1 (templates 133 - 4,577 nodes) | 186 GB per flop (root 0 alone 85 GB) | not built | not run |

Findings for U3 / U4: (i) the engines, not the tables, decide what fits: a full-range flop engine of the 100 bb lean
template is 4.2 GB, the full menu's largest 85 GB, so the full menu cannot run full width per flop on the Mac or a
12 GB device, and K = 4 lean needs a resident cap (rebuilds cost more than the traversals) or flop sampling;
(ii) T0's contract costs as much as the traversal at 1,000 buckets (34 of 73 s); (iii) the preflop is free
(0.02 s of 73 s). TiedTrainer::exploitability() of a root after coupled training evaluates with the last root reach
as the engines' weights (set_root_reach persists), not the full ranges.

#### 10.9.3 U3: the GPU path (Mac and box, 2026-12-10)

Code: no change to `fw_engines.{hpp,cpp}` was needed (the base's factory builds `gs::HybridSolver` with
`use_isomorphism` off, the engine threads, `gpu_fraction`, and `gpu_memory_gb` split evenly over `engines_total`).
Tests `tests/mccfr_engine/test_mc11c_fw_gpu.cpp` (filter `mc11c_fw_gpu`, in gpusolver_mccfr_tests, which now links
`gpusolver_hybrid_host` and `gpusolver_gpu`). They couple the engines as the trainer does without U1 / U2 code: one
TiedTrainer per Blueprint root over K flops (bench/canonical_flops.hpp, class-size weights), engines from
`make_fw_engine`, and per seat pass `train_player(p, hooks)` whose hooks set both seats' root reach per hand from a
class reach that moves over the first iterations (some classes at 0, so members are skipped) and sum p's
`root_cfv` per class times the member weight: the root rows up to ClassGame's scale.

Gates:

* **Factory** (`mc11c_fw_gpu_factory`): cpu always; hybrid only with a device (else `invalid_argument`); unknown
  backends refused; `make_solver` wins over the backend; on CUDA 1 GiB over 4 engines gives at most 256 MiB of
  device buffers.
* **Host-device parity** (`mc11c_fw_gpu_host_device_parity`, every platform, CPU-only machines included):
  `make_solver` = HybridSolver<HostDevice> (zero-copy) at gpu_fraction 0.5 and <ResidentHostDevice> (resident
  shards, synced around the host operations) at 0.5 and 1, two roots (the first and the last) x two flops, 32
  synthetic buckets: root rows, values, regret and cumulative tables bit for bit the CpuSolver engines' at
  iterations 1 - 3, and after `evaluate_player` (the values-only pass). The device roots run with the root overlap
  below (a thread per root); the CPU's one after the other.
* **CUDA vs CPU** (`mc11c_fw_gpu_native_matches_cpu`, box, RTX 5070), game (c) K = 1 (3cKcAd), every root, the
  device budget split over the roots as the trainer splits it. Default abstraction 1000 / 1000 / 1000, 100 bb,
  lean, 7 roots, 10 GiB: after iteration 1 root rows within 1.6e-6, values 1.2e-6, regrets 5.3e-6 (relative to
  the largest entry), cumulative equal (iteration 1's strategy is uniform); iteration 2's cumulative within 2.8e-4
  (regret matching of iteration 1's regrets, where a bucket whose regrets are near zero can flip). From iteration 3
  on the entries part (DCFR amplifies last-bit differences, MC11b §2) and the runs are compared by convergence: the
  sum of the roots' exploitabilities (each root's real subgame at the last root reach) is 3,309.2 / 3,313.0 chips
  (CPU / CUDA) at iteration 3 and 800.9 / 800.8 at iteration 12. CUDA's tied hooks ran (203 writes, 168 contracts)
  and no shard was synced in training. The same with synthetic 48-bucket maps at 30 bb (6 roots): 1.6e-6 / 8.3e-7
  / 3.9e-6 after iteration 1, exploitability 422.56 / 422.32 at 12. On the Mac's Metal (zero-copy) the same test
  gives 6.9e-7 / 8.5e-7 / 4.6e-6 and 422.56 / 423.95.
* **Root overlap** (`mc11c_fw_gpu_native_overlap`): the roots' passes of a seat at once, a thread per root (they
  are independent within a seat pass, §10.3), on the native device: bit for bit the same engines run one root
  after the other (3 roots, 4 iterations; CUDA and Metal), and on CUDA no shard synced.
* MC11b's `cuda_hybrid_tied_matches_cpu` and `cuda_hybrid_tied_hooks_match_generic_path` pass on the box with the
  base's coupling hooks (they had only run on the Mac's host devices).

**Through the whole trainer** (a scratch merge of U1, U2, U3 and U4 on the box, not committed: the code merges
without conflicts, only this file conflicts): `mc11c_converge --game reduced --flops 1 --lean` with the default
abstraction, `--trainer fw --cfr-per-step 1`, 4 threads, NashConv (perfect-recall bound / imperfect-recall) in mbb
of the average:

| iterations | 1 | 2 | 4 | 8 | 17 | 32 |
| --- | --- | --- | --- | --- | --- | --- |
| cpu | 28,721 / 28,710 | 26,918 / 26,719 | 18,419 / 18,120 | 4,723 / 4,597 | 3,222 / 2,965 | 1,248 / 1,066 |
| hybrid, 10 GiB | 28,721 / 28,710 | 26,917 / 26,721 | 18,693 / 18,393 | 5,201 / 5,020 | 3,981 / 3,631 | 1,358 / 1,189 |
| hybrid, fraction 0.2 | 28,721 / 28,710 | 26,918 / 26,719 | 18,480 / 18,186 | 5,146 / 5,051 | 3,185 / 2,901 | 1,236 / 1,041 |

(and hybrid at 5 GiB: 5,537 / 5,428 at 8). Equal at iteration 1, within 1e-4 at 2, then the trajectories part as
DCFR's do under last-bit differences: the device runs (which differ from each other only in which river boards are
on the device) bracket the CPU's at 17 and 32 (IR 1,041 - 1,189 vs 1,066), so there is no systematic offset. The
CPU's IR at 4 and 32 iterations equals U2's Mac run (18.12 and 1.07 bb). Peak RSS: CPU 18.9 GB; hybrid 13.4 GB at
10 GiB, 16.6 GB at 5 GiB (the host rows of the device's boards are never touched).

**Device memory** (box, `GPUSOLVER_FW_BENCH_MEMORY=1`: one engine per root at gpu_fraction 1, full range, flop
3cKcAd; 100 bb lean, default abstraction):

| root | pot / eff (chips) | template nodes | CPU engine | device at fraction 1 | hybrid host |
| --- | --- | --- | --- | --- | --- |
| 0, 1, 4 | 200 / 9,900; 800 / 9,600; 600 / 9,700 | 293 | 3,976 MiB | 3,940 MiB | 4,372 MiB |
| 5 | 2,400 / 8,800 | 221 | 2,446 MiB | 2,410 MiB | 2,842 MiB |
| 2, 6 | 3,200 / 8,400; 5,280 / 7,360 | 133 | 1,224 MiB | 1,216 MiB | 1,513 MiB |
| 3 | 7,040 / 6,480 | 89 | 613 MiB | 595 MiB | 849 MiB |
| all 7 (one flop) | | | 17.0 GiB (18.3 GB) | 16.9 GiB | 19.4 GiB (allocated) |

What fits in 12 GB: the device needs about what the CPU arena is (the offloaded boards' regret, cumulative and
scratch rows; the bucket ids and CSR of CUDA's hooks are per (board, hand), not per bucket). One flop of the lean
100 bb blueprint needs 16.9 GiB for every river board on the device, so even K = 1 runs at most about 65% of the
boards on the device (11 GiB usable) and K flops about 0.65 / K. The bucket count does not change the device's
share (the tables, 30 MB at 1,000 buckets, 24 B per (node, bucket, action), stay on the host). The host is the
binding limit for full width: 18.5 GB per flop (box 46 GB: K <= 2 resident; K = 4 needs `resident` or flop
sampling); the full menu (186 GB per flop, U2) is out on both. The even split wastes budget: at 10 GiB over 7 roots
each gets 1.43 GiB, so the 133- and 89-node roots stop at the default fraction 0.9 (2.2 GiB of 10 unused) while the
three 293-node roots, most of the work, get fraction 0.31 (the 221-node root 0.52). A split in proportion to each root's engine size would
put every root at about 0.6 (bench option `GPUSOLVER_FW_BENCH_SPLIT=need`, measured below); in the trainer it needs
the caller (TiedRootValues, U2) to pass each root's share, e.g. a per-engine weight in FwEngineOptions.

**Speed** (box, timing lock, one run per configuration; the bench couples every root's TiedTrainer as above, so the
preflop, 0.01 s per iteration in the trainer, is not in it):

game (c), 100 bb lean, default abstraction, flops from 3cKcAd on; 16 engine threads unless noted; device budget
11 GiB; seconds per iteration after a first one (3 timed iterations at K = 1, 2 at K = 4):

| configuration | s / iteration | expand / traverse / contract | device | gpu_fraction |
| --- | --- | --- | --- | --- |
| K = 1, cpu | 1.553 | 0.355 / 0.970 / 0.225 | | |
| K = 1, hybrid, budget split evenly (the factory's) | 0.983 (1.58x) | 0.193 / 0.652 / 0.136 | 8.6 GB, busy 0.23 s | 0.35 - 0.90 |
| K = 1, hybrid, split by engine size (bench option) | **0.808 (1.92x)** | 0.154 / 0.529 / 0.123 | 10.3 GB, busy 0.26 s | 0.42 - 0.60 |
| K = 1, cpu, roots overlapped (4 threads an engine) | 1.613 | | | |
| K = 1, hybrid, roots overlapped (4 threads an engine) | 0.919 | | 8.6 GB, busy 0.31 s | 0.35 - 0.90 |
| K = 4, cpu, resident 1 per root | 26.95 (builds 19.27) | 2.72 / 4.11 / 0.84 | | |
| K = 4, hybrid, resident 1 per root | 28.88 (builds 21.11) | 3.05 / 3.93 / 0.79 | rebuilt with the engine | |

Findings. (i) At K = 1 the device takes the iteration from 1.55 to 0.98 s, and to 0.81 s with the budget split by
engine size: the river boards left on the host decide the time (the device is busy 0.23 - 0.26 s of a 0.5 - 0.65 s
traversal), so the more of the big roots' boards the device holds, the faster; a split by size is worth 18% and
should become the trainer's (an `FwEngineOptions` weight per root that TiedRootValues sets, U2's loop: not done
here). The host also gains: the device's boards' host rows are never touched (process peak RSS 10.8 GB for the
split-by-size hybrid run against 18.6 GB with the CPU engines). (ii) Root overlap (a thread per root in a seat
pass) gains 7% on the device (0.92 vs 0.98 s) and nothing on the CPU: the engines already use the device and the
threads well one root at a time, so the trainer's root loop stays sequential (no change to fw_coupling.cpp).
(iii) K = 4 at full width does not fit the box's host memory (4 x 18.5 GB), and with one resident engine per root
the rebuilds (19 - 21 s of 27 - 29 s) dominate on both backends: the GPU path pays off only with every engine
resident, i.e. K <= 2 on this box at the lean menu; more flops need the re-targetable engine pool without rebuilds
(MC11b §5) or flop sampling with few resident engines per root. (iv) The box's CPU runs K = 1 at 1.55 s per
iteration (contract 0.23 s) against the Mac's 2.27 s (contract 1.06 s).

#### 10.9.4 U4: the harness and the integration (2026-12-10, Mac)

**Built.** `mc11c_converge --trainer fw` on every game; the measurement runs are the integrator's, after all
units are merged (§10.9.5).

* Tables per game (`converge::fw_class_tables`): the full deck's (the class games' own `load_equity_tables`) on
  (a), (b) and (d); on (c) `flop_set_class_tables(settings.flops)`, built once before the seeds and timed
  (`# fw: flop-set game, class tables ... (s)`). (d) also gets `all_flops` = the 1,755 canonical flops weighted by
  their class sizes (bench/canonical_flops.hpp).
* Options (`converge::fw_options`, validated in the argument parser, before any table or abstraction loads):
  `--fw-preflop dcfr|cfr+` (pushfold_exact's algorithms with their default parameters), `--backend cpu|hybrid`
  (refused where `fw_backend_available` says no), `--gpu-fraction f` and `--gpu-memory-gb g` (hybrid only;
  f <= 1, g >= 0), `--flops-per-iter m`, `--resident R` (both refused on the class games; **(d) requires m > 0 and
  R > 0**), `--fw-threads t` (each engine's pool and T0's apply pool; default `--threads`). The flop draw's seed is
  the run's seed (`--seed`, `--seeds n`: at full width fw is deterministic, so its `pair` rows are 0). The fw
  options with another trainer are refused. One step = `--cfr-per-step` iterations (default 10); the trainer's
  construction (engine builds) is not in `train_s`.
* Output: a setup line `# fw: preflop dcfr, P profile entries; postflop N roots x F flops, full width | m drawn an
  iteration (seed s), R resident engines a root, backend b (...), threads; tables X MB, engines and tables Y MB;
  total Z MB` (`converge::fw_describe`), per seed the build time and after the run `iterations in s, preflop s;
  postflop s (build, expand, traverse, contract, apply), engine builds, flop traversals, skipped; memory`, and a
  `fw` block in `--json` (game, tables_s, setup, per seed build_s / train_s / preflop_s / the postflop stats).
* A gate for any trainer: `--max-nashconv-mbb x` exits 1 unless every seed's last snapshot has `nashconv_mbb <= x`
  (exact on (a), (b); the PR bound on (c); refused on (d)).
* Code: `converge_fw.{hpp,cpp}` gains `FwCore` (what the wrapper drives: FullWidthTrainer, or a test's fake),
  `make_fw_trainer(core, per_step, game)`, `full_width_of(trainer)`, `FwGame`, `FwArgs`, `fw_options`,
  `fw_class_tables`, `fw_describe`; the declared `make_fw_trainer(tree, settings, tables, options, per_step, game)`
  is unchanged. `FullWidthTrainer` gains `preflop_seconds()` and loses its unused `tree_` member; otherwise the
  facade is as the base wrote it.

**Tests** (`gpusolver_mccfr_tests mc11c_fw_harness`, 3.1 s on the Mac): the wrapper over a fake core (steps of
`per_step` iterations, at least 1; the profile; the postflop rows as a TablePolicy that the flop-set evaluator reads,
zero-sum, PR >= IR; an iteration schedule 5, 10, 20 snapshotted at those iterations; refusals: postflop without the
game, rows of the wrong size, no core); the options per game (defaults, (d)'s requirements, backends, GPU options,
the preflop algorithm, the seed); the tables per game (full deck copies; refusals; on (c) w2 / total equal to
`HuFlopsEvaluator::class_pair_prob()` within 1e-12, needs U2); through the real trainer: (a) and (b) bit for bit
equal to `--trainer class-cfr` at every step (profiles and iterations) and (a) at NashConv <= 1e-6 bb at 1,000
iterations (needs U1), and the tiny (c) (5 bb, lean, Kd7h2c, synthetic 4/4/4 buckets) at full width with an
evaluable postflop whose IR NashConv falls from 2 to 40 iterations (needs U1 and U2). A case whose unit is not
merged prints `pending: ...` and returns (the stub's "not implemented yet (MC11c work unit ..)"); any other
exception fails it.

**ctest** (cmake/GpusolverMccfr.cmake; `SKIP_REGULAR_EXPRESSION` on the stubs' message, so they show as skipped
until U1 / U2 are merged): `mc11c_converge_fw_pushfold_gate` (1,000 iterations), `_hu_leaf_eqr_gate` (15,000),
`_hu_leaf_equity_gate` (20,000), each `--max-nashconv-mbb 1e-3` (the references' 1e-6 bb);
`mc11c_converge_fw_reduced_smoke` (the reduced smoke's tiny game, 16 iterations) and `mc11c_converge_fw_full_smoke`
(the full deal at 5 bb lean over synthetic buckets, `--flops-per-iter 2 --resident 2`, 4 iterations, 4,096 value
deals); `mc11c_converge_fw_full_needs_sampling` (the refusal, runs now).

**Checked against U1's commit** (0f9a08da, its `fw_preflop.{hpp,cpp}` checked out into this tree for the run only,
not committed): every harness test passes (the (a) / (b) cases bit for bit equal to class-cfr), and the three gates
pass: (a) 2.46e-7 bb at 1,000 iterations (0.07 s of training); (b) EQR 8.13e-7 bb at 15,000 (7.2 s), equity
8.70e-7 bb at 20,000 (9.4 s; 9.97e-7 at 19,000, too close to the bound for a gate across machines). U2 was not
committed when this was written: the (c) and (d) paths stop at its stubs (the class game of the blueprint trees
builds; `TiedRootValues` / `flop_set_class_tables` throw).

**For the integrator (§10.9.4's runs, not done here).** (a), (b): `--trainer fw` vs `class-cfr` vs `es` at the same
budget, e.g. `mc11c_converge --game hu-leaf --spot schemas/examples/v2/hu_100bb_blueprint.ispot --trainer fw
--cfr-per-step 100 --seconds 30 --snapshots 12`. (c) K = 1 on the Mac (CPU): `--game reduced --flops 1 --trainer fw
--cfr-per-step 1 --seconds S --save-ref fwref_k1.bin` for the long reference, then fw and ES runs with
`--ref fwref_k1.bin` (ES with `--seeds 3` for its spread). GPU (box): the same with `--backend hybrid
--gpu-memory-gb g` on K = 1 and 4, under the measure lock.

#### 10.9.5 Integration: the merge and the measurements (2026-12-10)

**Merge.** `mc/mc11c-fw` = the base dbb75e96 + U1 (0f9a08da), U2 (5e0d8d85), U3 (2b318f7a), U4 (c05a14db) with
`--no-ff`, in that order. Only this note conflicted (each unit's 10.9.x subsection at the same place; all kept, in
unit order). Integration changes: the stub skips are gone (U4's `unless_pending` in test_mc11c_fw_harness.cpp now
just runs its case, the ctest `SKIP_REGULAR_EXPRESSION` on the stub message is removed from
cmake/GpusolverMccfr.cmake); `tools/sanitizers/fast_skip.txt` gains the ten slowest new cases and ctest entries
(13 - 27 s each in Release). No source file outside the units' changed. U2's coupling tests still drive
`TiedRootValues` through their local copy of the preflop arithmetic; the real pair (FwPreflopCfr + TiedRootValues)
is covered by U4's `mc11c_fw_harness_reduced_game` and the ctest smokes.

**Tests.** Mac (M4 Pro, preset macos, Release): `gpusolver_mccfr_tests mc11c` 32 / 32 (2 min 33 s), `gpusolver_tests
tied_hooks` 4 / 4, full ctest 122 / 122 (19 skipped by their own conditions, as on the base). The fw ctest gates:
pushfold 0.44 s, EQR 15.8 s, equity 20.2 s, reduced smoke 13.5 s, full smoke 16.4 s, the refusal 0.01 s. Box
(preset linux-clang-cuda, sm_120, CUDA 13; tree c6d5cf57, before the notes and the fast-skip list):
`gpusolver_mccfr_tests mc11c` 32 / 32 (the mc11c_fw_gpu cases on CUDA: tied writes 174, contracts 144, 0 shard
syncs in training), `tied_hooks` 4 / 4, full ctest 123 / 123 (the CUDA label included; same skips).

**Runs.** All on the box (Zen 5, 16 threads; nothing else running), under the measure lock, one run per
configuration, 12 training and 12 evaluation threads, the CPU path (`--backend cpu`). Files in
`~/gpusolver/wf/mc11cfw/runs/` (scripts `red1_fw.sh`, `classgames.sh`, `full_smoke.sh`, `es_vs_fwref.sh`) and, for the
ES and class-cfr runs of step 1's deferred list, `~/gpusolver/mc11c_runs/`. fw and class-cfr are deterministic (one
run); ES has two seeds.

**(a) and (b): time to the exact references' tolerance** (NashConv <= 1e-6 bb = 1e-3 mbb; the first log-spaced
snapshot below it, so an upper bound; fw = class-cfr bit for bit by iteration, so the iteration counts agree; the
times can differ by a snapshot interval, as fw's 0.024 s against class-cfr's 0.10 s at 15 and 25 bb: the
snapshot schedules differ, not the trainers):

| game | fw | class-cfr | ES (2 seeds) at the end of its budget | fw reaches ES's final NashConv at |
| --- | --- | --- | --- | --- |
| (a) push/fold 10 bb | 0.10 s (1,240 it.; 300 it., 0.02 s, per §10.9.1) | 0.10 s | 60 s: 0.0145 / 0.0140 mbb, not reached | < 0.023 s (0.00125 mbb) |
| (a) push/fold 15 bb | 0.024 s (8.4e-4 mbb) | 0.10 s | 60 s: 9.4e-4 / 0.0148 mbb (seed 1 just reached) | < 0.024 s |
| (a) push/fold 25 bb | 0.024 s (9.1e-4 mbb) | 0.10 s | 60 s: 7.1e-4 / 2.7e-4 mbb (both reached at 60 s) | 0.024 - 0.10 s |
| (b) HU preflop, EQR leaves | 8.3 s (14,540 it.) | 8.3 s | 120 s: 0.247 / 0.222 mbb, 220 - 250x above | 0.65 s (0.168 mbb) |
| (b) HU preflop, equity leaves | 30 s snapshot (9.0 s at 19,000 it., §10.9.1) | 30 s | 120 s: 0.200 / 0.176 mbb, 180 - 200x above | 0.65 s (0.100 mbb) |

Distances at the end: on (b) EQR fw's L1 to the reference is 1.4e-5 at 8.3 s (ES at 120 s: 0.022 / 0.015, seed pair
0.012; class EV 0.001 mbb against 1.9 / 1.4 mbb); on (b) equity 0.0011 at 8.3 s (ES 0.017 / 0.016). So on the class
games the full-width trainer is two to three orders of magnitude faster than ES to any given NashConv, and reaches
the references' tolerance in 0.02 - 9 s where ES does not reach it in 60 - 120 s (except push/fold at 15 - 25 bb,
where ES gets there at 60 s, 600 - 2,500x later than fw).

**(c) K = 1 lean (3c Kc Ad, default abstraction 1,000 / 1,000 / 1,000), fw vs ES by the step-1 measures.** fw:
`--trainer fw --cfr-per-step 1 --seconds 1800 --snapshots 10 --first 10` (1.48 s an iteration on 12 threads; 18.5
GB of engines and tables, peak RSS 19.0 GB; build 2.8 s, not in train_s); its last snapshot is saved as
`runs/red1_fw1800.ref`. ES: step 1's `red1_es` (backend defaults: hogwild, T = 16,384, epoch 64 rounds; the same
schedule). Distances against step 1's ES reference `red1_lean_ref.ref` (2 h of ES; its own seed-pair L1 at 2 h is
0.051, the floor below which a distance to it means nothing). IR / PR NashConv in mbb/hand; L1 and edge L1 to the
reference; class EV mean distance in mbb.

| train s | fw iterations | fw IR / PR | ES IR (seed 1 / 2) | ES PR | fw L1 / edge L1 | ES L1 (seed 1 / 2) | fw EV | ES EV |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 10 | 7 | 4,031 / 4,229 | 128 / 128 | 485 / 493 | 0.977 / 1.03 | 0.238 / 0.222 | 512 | 23.6 / 21.2 |
| 32 | 21 | 3,205 / 3,506 | 102 / 103 | 495 / 494 | 0.804 / 0.843 | 0.182 / 0.178 | 222 | 10.9 / 11.4 |
| 101 | 66 | 1,201 / 1,562 | 96 / 89 | 524 / 505 | 0.582 / 0.656 | 0.139 / 0.138 | 109 | 8.4 / 5.1 |
| 180 | 117 | 257 / 603 | 94 / 92 | 524 / 523 | 0.411 / 0.506 | 0.114 / 0.115 | 45.9 | 5.2 / 4.2 |
| 320 | 210 | 143 / 491 | 90 / 92 | 540 / 535 | 0.280 / 0.365 | 0.101 / 0.091 | 25.9 | 3.2 / 3.0 |
| 568 | 378 | 114 / 574 | 93 / 94 | 548 / 546 | 0.155 / 0.211 | 0.088 / 0.074 | 5.2 | 2.6 / 2.9 |
| 1,011 | 678 | 104 / 601 | 93 / 90 | 558 / 554 | 0.090 / 0.124 | 0.076 / 0.072 | 3.5 | 2.4 / 2.1 |
| 1,800 | 1,217 | 111 / 621 | 94 / 93 | 557 / 558 | 0.059 / 0.082 | 0.068 / 0.052 | 2.7 | 1.6 / 1.8 |

Seed spread: ES's seed-pair L1 at 1,800 s is 0.075 (class EV 1.7 mbb); fw has none (deterministic: the same run
gives the same profile). The other ES variants of step 1 (no discounting, discount until 1e8, swa, pass average;
`~/gpusolver/mc11c_runs/red1_es_*`) end at 1,800 s at IR 91 - 95 mbb and L1 0.061 - 0.069, the same as the default.
The other direction: ES (one seed, 600 s) against fw's 1,800 s profile as the reference: L1 0.251 at 10 s, 0.131 at
117 s, 0.092 at 600 s, as far as ES is from its own reference at that budget (0.074 - 0.088 at 568 s); fw's
endpoint is 0.059 from the ES reference, near that reference's own seed floor (0.051). So the two trainers
approach the same preflop strategy, within ES's noise.

Reading. On (c) ES is ahead by the ranking measure (§7): its IR is about 100 mbb at 32 s (102 / 103) and 89 - 96
from 101 s on (90 - 94 from 180 s); fw needs about 1,000 s to get near 100 and then sits at 104 - 114, with one rise
in the snapshots (104 at 678 iterations to 111 at 1,217, after the postflop average's restart at 1,024; whether
each restart at a power of 4 causes a rise the log-spaced snapshots cannot show: there is none just before 64 or
256). PR, the abstraction's ceiling, is 8 - 12% higher for fw (601 - 621 against 554 - 558). In distance to the reference fw catches up only at the end of the 30
minutes (0.059 against 0.052 - 0.068), and its class EV distance stays above ES's (2.7 against 1.6 - 1.8 mbb). The
GPU would move fw's curve left by U3's 1.6 - 1.9x (§10.9.3: 0.98 s an iteration with the factory's even budget
split, 0.81 s split by engine size, against the CPU's 1.55 s on 16 threads): fw's 1,011 s point at about 530 s,
where ES has IR 93 and L1 0.074 - 0.088. That is about parity in distance and still behind in IR. The
cost is the postflop: 1,000 buckets on 1,495 public nodes over every turn and river need hundreds of full-width
iterations (the preflop is 0.8 s of 1,801), each 1.5 s, while ES gets 3.6 million sampled iterations a second.

**(d) with flop sampling (smoke).** `--game full --lean --flops-per-iter 1 --resident 1 --cfr-per-step 4
--iterations 16`, default abstraction, CPU: runs end to end (16 iterations in 83 s: 5.2 s an iteration, of which
3.6 s are engine rebuilds, 119 builds for 112 flop traversals; 18.6 GB engines and tables, peak RSS 18.7 GB; MC19
values computed). The full menu does not fit (U2: 186 GB a flop). No (d) curve: with one flop drawn an iteration
and the rebuilds dominating, fw on (d) needs the re-targetable engine pool (MC11b §5) before a curve against ES
means anything.

**GPU curve (after the integration, box, measure lock, quiet box, 2026-12-10 15:54).** (c) K = 1 as `red1_fw` with
`--backend hybrid --gpu-memory-gb 11` (`runs/red1_fw_gpu.sh`), one run: 1,918 iterations in 1,800 s (0.94 s an
iteration against the CPU's 1.48 s, 1.6x), peak RSS 12.9 GB (CPU 19.0 GB).

| train s | GPU iterations | GPU IR / PR (mbb) | GPU L1 | CPU IR (§ above) | CPU L1 |
| --- | --- | --- | --- | --- | --- |
| 101 | 103 | 456 / 800 | 0.464 | 1,201 | 0.582 |
| 319 | 332 | 118 / 563 | 0.190 | 143 | 0.280 |
| 568 | 597 | 109 / 595 | 0.114 | 114 | 0.155 |
| 1011 | 1,071 | 109 / 621 | 0.072 | 104 | 0.090 |
| 1801 | 1,918 | 107 / 602 | 0.062 | 111 | 0.059 |

Ahead of the CPU run in time to about 17 minutes (L1 0.072 against 0.090 at 1,011 s), level with it at 30 minutes
(0.062 against 0.059): IR settles at 104 - 111 mbb on both (ES 90 - 95). The GPU reaches ES's 30-minute L1 (0.052 -
0.068) at about 25 - 30 minutes, so the 1.6x moves fw's parity point little: the extra iterations go into the IR
plateau. (DCFR trajectories part after a few iterations, §10.9.3; one run each.)
The GPU does not change the conclusion below: fw's IR plateau sits above ES's. K = 16 at full width needs 16 x 18.5
GB of host memory and does not fit the box; with a resident cap it is rebuild-bound (U3's K = 4: 28.9 s CUDA against
27.0 s CPU an iteration). (d) on the GPU was not run (rebuild-bound as on the CPU).

**Conclusion.** The full-width trainer speeds up preflop convergence over ES at the same abstraction where the
game below the preflop is small: on the class games (a) and (b) by two to three orders of magnitude (the exact
tolerance in 0.02 - 9 s; on push/fold 10 bb and (b) ES stays 14 - 250x above it after 60 - 120 s), with no seed noise. With the blueprint's
1,000-bucket postflop on (c) K = 1 it does not: ES is ahead on the abstract exploitability (IR) at every budget to
30 minutes and fw only matches ES's distance to the reference after about 30 minutes on the CPU (the GPU curve, 1.6x the
iterations, reaches the same IR plateau), though deterministically and towards the same strategy. On (d) it is out of memory at full
width and rebuild-bound with flop sampling. So fw is not a faster blueprint trainer than ES at this abstraction; it
is a seed-noise-free reference trainer for small and medium games. What would change that (follow-ups, none
measured here): a reach-weighted postflop average without restarts (the IR plateau may come from T0's unweighted,
restarted average; the snapshots show one rise after a restart, not a pattern: a run with snapshots around the
restarts would tell), the device budget split by engine size in the trainer (U3: 18%), fewer postflop buckets
for the full-width trainer, and the re-targetable engine pool for (d).

#### 10.9.6 Fix pass after the two reviews (2026-12-10)

Two reviews of 26318200 (one "ready", one "needs fixes"); every finding was checked and fixed:

* **GPU-free builds** (major, confirmed): test_mc11c_fw_gpu.cpp named `gs::HybridSolver` after a run-time
  `kHasGpuDevice` check, so linux-clang (x86-64, arm64), linux-clang-asan and a Metal-off Mac did not compile the test
  binary. The device-only parts of `mc11c_fw_gpu_native_matches_cpu` and `mc11c_fw_gpu_bench` are now under
  `#if GPUSOLVER_HAS_GPU_DEVICE`. Checked: on the box, preset linux-clang (CPU only, no CUDA), the test binary builds
  and `gpusolver_mccfr_tests mc11c_fw` passes 23 / 23 (the native-device cases print "no GPU device in this build").
* **Device budget default** (minor): with `--gpu-memory-gb` 0 each HybridSolver sized its share from the free memory
  at its own setup, so the first engines could take the device and a later one fail ("cannot hold one river
  board"). TiedRootValues now resolves 0 to the device's free memory before building any engine
  (`spot::gpu_limits().memory_available`, devices with their own memory) and splits it evenly like an explicit
  budget; `fw_describe` prints the budget used. On the box: `mc11c_converge --game reduced --lean --boards 3cKcAd` (default
  abstraction, 100 bb) `--trainer fw --backend hybrid` without `--gpu-memory-gb` builds all 7 engines ("device budget
  10.63 GiB = the free memory over every engine") and trains (10 iterations, 20.3 GB host; not a timing run).
* **Host memory check** (minor): §10.6. mc11c_converge `--game reduced --lean --flops 16` (synthetic buckets) now
  stops at construction with "the engines need about 281.1 GB of host memory (7 roots x 16 engines a root), above the
  51.5 GB of physical memory" (Mac); new ctest `mc11c_converge_fw_memory_refusal` (32 flops). The estimate equals the
  built engines' `arena_bytes()` exactly (refusals test).
* **Test memory** (minor): the cases that run on every platform use narrower ranges: `mc11c_fw_gpu_factory` 5.1 ->
  1.5 GB peak RSS, `host_device_parity` 8.9 -> 3.5 GB (25 classes, still bitwise on both test devices),
  `native_matches_cpu` (synthetic default) 8.8 -> 2.3 GB (20 bb and 57 classes); `gpusolver_mccfr_tests mc11c` peaks at
  6.2 GB (was 11.7).
* **Nits**: `--gpu-memory-gb` is clamped before the size_t conversion (1e30 was undefined behaviour); fw_options
  refuses a NaN `--gpu-fraction` and any GPU option on the class games (pushfold, hu-leaf: no engines);
  `TiedTrainer::Hooks::skip(member)` is asked before the member's engine is acquired, so a seat pass with zero
  opponent reach builds nothing under a resident cap (new `tied_hooks_skip_builds_nothing`: 6 builds against 12 in
  3 iterations), and skipped members no longer count as flop traversals.
* **Gate 2 coverage** (minor, first review): `mc11c_fw_coupling_values_match_evaluator` now runs four games: one
  flop; three flops of weights 1 / 2.5 / 0.7 (the sum over flops against the evaluator's deal); a big-blind ante of
  40 (dead money at the roots: offset_s != 0); chip unit 10. The tolerance is absolute, 8e-4 chips (2e-6 of the
  400-chip stack, as the zero-sum check), not 1e-5 relative. Worst differences: 2.5e-4, 2.5e-4, 3.0e-4 chips; chip
  unit 10 against the same game at chip unit 1: 3.9e-6 chips at iterations 0 and 1.
* **Docs** (nits): §10.5 now says the instantaneous preflop regrets are unbiased under flop sampling, not the
  cumulative ones; §10.9.5's statements on ES's IR range, on fw's rises after the average's restarts (one rise
  visible, not a pattern) and on the (a) timings (snapshot schedules) now follow their tables.

**Found here (pre-existing, outside MC11c), fixed afterwards on fix/chip-unit:** PreflopGame (MC10's game, which
ES trains and HuFlopsEvaluator walks) added the heads-up template's postflop commitments, which are in engine units
(chips / chip_unit: the template's starting pot is the root's pot / chip_unit), to the preflop chips (c_pre, pot)
at heads-up postflop terminals (`post_utility`, `paid_at`; the prune bound mixed them too). With chip_unit != 1 its
values were not the game's: on the chip-unit-10 game above the evaluator reported 34.02 chips at the uniform profile
where the same game at chip unit 1 (and fw at either unit) gives 33.49, and -12.5 against -45.1 after three
iterations. Every spot measured so far has chip_unit 1. The same mix was in the three-way postflop Terminal
(preflop chips + the template's commitments), LBR (`post_terminal_utility` and its walk's win / lose payoffs), the
backend's postflop node headers (pot, stacks, committed, the actions' street_to / total_commit / labels) and the
gs.sol/2 `tree/v2` postflop records (amount, pot, commitments). The fix scales the templates' amounts by the chip
unit wherever they meet chips (`Blueprint::chip_unit` / `to_chips` / `pot_chips`, blueprint.hpp; mc10.md §2.3);
chip unit 1 is unchanged bit for bit (the same integers). Tests: `test_chip_unit.cpp` builds the same games at chip
units 1 and 10 (heads-up with antes, with and without rake; three seats with three-way roots) and requires equal
paid_at, pruning thresholds, terminal utilities (and gs::settle_pots from independently scaled chips), LBR terminal
payoffs, `tree/v2` bytes, ES store bits, HuFlopsEvaluator values (uniform and trained), LBR results and api headers;
gate 2's chip-unit-10 game is now also compared with the evaluator (iterations 0, 1, 3: 33.49039 / -39.01632 /
-45.10467 chips, worst driver difference 2.5e-4 chips) besides chip unit 1. Path tokens below a blueprint's flop
roots stay the template's (engine units, as the projected heads-up spot's and a heads-up postflop solution's).

**Tests after the fixes.** Mac (M4 Pro, preset macos, Release): `gpusolver_mccfr_tests mc11c` 32 / 32 (peak RSS
6.2 GB; gate 2 now 25 s), `gpusolver_tests tied` 15 / 15, full ctest 123 / 123 (19 skipped by their own conditions,
as before; the new `mc11c_converge_fw_memory_refusal` 9 s). Box (RTX 5070, CUDA 13; preset linux-clang-cuda tree):
`gpusolver_mccfr_tests mc11c_fw` 23 / 23 (CUDA native parity at iteration 1: rows 1.1e-6, values 3.8e-7, regrets
1.6e-6 relative; exploitability after 12 iterations CPU 263.65, device 263.23 chips; tied writes 145, contracts 120,
0 shard syncs in training; overlap bitwise; peak RSS 5.5 GB), `gpusolver_tests tied` 15 / 15; the CPU-only build as
above. Timing comparisons: none in this pass.

### 10.10 Engine option

Not in this step. nlhe_mccfr's backend (preflop_backend*.cpp) is built around the ES Engine: its checkpoints,
gs.sol/2 writer, progress (average positive regret), node locks and value queries all read the Engine's store.
A full-width engine option needs its own store adapter (the preflop profile and the per-root tied tables as
the store's rows), checkpoints of the T0 state and a memory gate for the engines in the session's estimate (the
trainer's own host check, §10.6, refuses at construction); a follow-up package.

### 10.11 Work units (2026-12-10)

The implementation is split into four units that build in parallel from the design commit, each in its own
worktree. The base commit holds the design, the interfaces (headers with the declarations below), stub
implementations that throw `std::logic_error("... not implemented yet (MC11c work unit Ux)")` so the tree builds,
and two pieces that every unit needs and that are done:

* **T0's coupling hooks** (`include/gpusolver/solver_tied.hpp`, `src/core/solver_tied.cpp`, `src/core/tied_ops.hpp`,
  `src/hybrid/hybrid_solver_impl.hpp`): `TiedTrainer::begin_iteration / train_player(p, Hooks) / end_iteration /
  evaluate_player(p, Hooks)` (iterate() is now begin, train_player(0), train_player(1), end without hooks; MC11b's
  `tied` tests and `hybrid_host_tied_is_cpu_bitwise` pass unchanged on the Mac) and `TiedAccess::set_root_reach(q,
  w)` / `root_cfv(p)` for CpuSolver and HybridSolver<any device> (host rows: the root is a flop node);
* **the engine factory** (`fw_engines.{hpp,cpp}`): CpuSolver, or gs::HybridSolver under GPUSOLVER_HAS_GPU_DEVICE,
  or a caller's factory; `gpusolver_mccfr` links `gpusolver_gpu` for it.

Shared files no unit may edit except its owner: `solver_tied.*` and `tied_ops.hpp` (U2, only if a hook must
change), `fw_engines.*` (U3), `fw_trainer.*` and `converge_fw.*` (U4), `tools/mccfr/mc11c_converge.cpp` (U4). Each
unit writes its results only in its own subsection of §10.9 and its tests in its own test file. The interfaces
below are the contract: a unit that needs one changed says so before merging.

**U1: the preflop class CFR** (`src/mccfr_engine/fw_preflop.cpp`; test file `tests/mccfr_engine/test_mc11c_fw_preflop.cpp`,
filter `mc11c_fw_preflop`).

```cpp
class FwRootValues {  // fw_preflop.hpp; implemented by U2, by U1's tests with fixed leaf values
 public:
  virtual const std::vector<int32_t>& root_nodes() const = 0;
  virtual void begin_iteration() = 0;
  virtual void end_iteration() = 0;
  virtual void seat_rows(int s, std::span<const double> opp_reach, bool train, std::span<double> rows) = 0;
};
struct FwPreflopOptions { pushfold::Algorithm algorithm; double alpha = 1.5, beta = 0, gamma = 2; };
class FwPreflopCfr {
 public:
  FwPreflopCfr(const pushfold::ClassGame& game, FwPreflopOptions opt = {}, FwRootValues* roots = nullptr);
  void iterate(int64_t n = 1);
  int64_t iterations() const;
  std::vector<double> average() const;
  const std::vector<double>& current() const;
  std::array<double, 2> current_values();
  double preflop_seconds() const;
};
```

Implements §10.3's preflop: per iteration `roots->begin_iteration()`; for s = 0, 1: `edge_reach(sigma)`,
`terminal_cfv(s)`, the opponent's reach at every root (`last_edge(root, 1 - s)`), `roots->seat_rows(s, ..., true,
rows)` replacing those terminals' rows, the bottom-up values and pushfold_exact's DCFR / CFR+ update; then
`end_iteration()`. Gates: (1) without roots, `iterate(n)` equals `pushfold::Solver::step(n)` bit for bit (regrets,
current, average) on games (a) and (b) (push/fold 10 bb; the hu-leaf game with EQR and with equity leaves); (2) it
reaches the exact references' tolerance (NashConv <= 1e-6 bb on (a) and (b), as `solve` with `--fw-target`); (3)
with a test FwRootValues that returns ClassGame's own leaf rows for the flop roots (an "echo" object), the result
equals the run without roots bit for bit (the substitution path is exact); (4) `current_values()` equals
`pushfold::evaluate_exact`'s values of the current profile (1e-12 relative). Needs nothing from the other units.

**U2: the flop-root coupling, CPU path** (`src/mccfr_engine/fw_coupling.cpp`; test file
`tests/mccfr_engine/test_mc11c_fw_coupling.cpp`, filter `mc11c_fw_coupling`; tests of the T0 hooks in
`tests/test_solver_tied_hooks.cpp`).

```cpp
pushfold::ClassTables flop_set_class_tables(std::span<const GameSettings::Flop> flops, ThreadPool* pool,
                                            double total = 1326.0 * 1225.0);
struct FwPostflopOptions { DcfrParams dcfr; FwEngineOptions engines; int flops_per_iteration = 0; int resident = 0;
                           uint64_t seed = 1; int threads = 0; std::vector<GameSettings::Flop> all_flops; };
class TiedRootValues final : public FwRootValues {
 public:
  TiedRootValues(const pushfold::ClassGame& game, const GameSettings& settings, FwPostflopOptions opt = {});
  // FwRootValues, plus:
  int roots() const; int flops() const;
  std::vector<float> average_postflop() const;  // TablePolicy rows (store order)
  std::vector<float> current_postflop() const;
  const TiedTrainer& tied(int root) const;
  FwPostflopStats stats() const; uint64_t table_bytes() const; uint64_t memory_bytes() const;
};
```

Implements §10.2, §10.4, §10.5: one TiedTrainer per Blueprint root (members = the flops, engines from
`make_fw_engine`, buckets from `Bucketing::board_buckets`), the hooks setting the root reach and collecting the root
values per class, the row formula of §10.2, the store-order rows (public node = root.first + template node;
rows per decision: buckets of its street x actions), and `flop_set_class_tables`. Gates (CPU, the Mac): (1)
`flop_set_class_tables`' w2 / total equals `HuFlopsEvaluator::class_pair_prob()` (1e-12) and its eq2 averaged over
all 1,755 canonical flops with their class sizes equals gs_equity's heads-up class table (1e-9; or a cheaper
subset check if the full sum is too slow for a test); (2) **values**: on a small game (c) (one flop, lean menu,
small stack, synthetic buckets), `FwPreflopCfr::current_values()` with this object equals the flop-set
evaluator's `value` for the same current profile (preflop `current()`, postflop `current_postflop()` as a
TablePolicy) within float tolerance (1e-5 relative), at iteration 0 (uniform) and after a few iterations (needs U1;
until U1 lands, the same check through a small local driver of §10.3's arithmetic in the test); (3) the T0 hooks:
train_player with empty hooks equals iterate() bit for bit; set_root_reach with the initial weights changes
nothing; root_cfv equals root_values()' per-hand EVs in the engine's units; (4) on game (c) K = 1 (lean, the default
abstraction), the evaluator's IR NashConv of the average falls over iterations; (5) flop sampling: m draws with all
flops drawn equal full width for that iteration (weights c / m), and the same seed gives the same run. Stubs it can
use until U1 lands: none needed (the test driver of gate 2). Results in §10.9.2: memory per game (engines,
tables) and seconds per iteration on (c) K = 1 and 4, lean and full menu.

**U3: the GPU path** (`src/mccfr_engine/fw_engines.cpp` if anything changes; test file
`tests/cuda/test_cuda_fw.cpp` or `tests/mccfr_engine/test_mc11c_fw_gpu.cpp` under `GPUSOLVER_HAS_CUDA`, filter
`mc11c_fw_gpu`; the box).

```cpp
struct FwEngineOptions { std::string backend = "cpu"; std::function<...> make_solver; int threads = 0;
                         double gpu_fraction = -1; double gpu_memory_gb = 0; };
bool fw_backend_available(const std::string& backend);
std::unique_ptr<Solver> make_fw_engine(const FwEngineOptions& o, const ActionTree& tree, std::vector<Card> board,
                                       std::array<PrivateHands, 2> hands, int engines_total);
```

The factory exists; U3 makes the hybrid path work and fast for many engines at once: (1) parity: on game (c) K = 1
(lean, default abstraction) the CUDA hybrid's root rows, values and tables after iteration 1 within float tolerance
of the CPU path's (as MC11b: relative 1e-6 on the first iteration; later iterations by convergence: IR NashConv
within the CPU's seed-free trajectory band), and the hooks ran with no shard synced; a host-device parity test
with `FwEngineOptions::make_solver` = HybridSolver<ResidentHostDevice> in gpusolver_tests (CPU-only machines run it);
(2) device memory: 7 roots x K engines share 12 GB (`gpu_memory_gb` split; report what fits: K and the menu);
(3) speed: seconds per iteration GPU vs CPU on (c) K = 1 and 4 (timing runs under the measure lock, one per config);
(4) batching roots: the roots' traversals are independent within a seat pass, so they can overlap on the device
(several engines' traversals in flight, e.g. a thread per root over the shared device streams) if (3) shows the
device idle between roots; a change to TiedRootValues' loop then goes through U2's owner (or lands after U2 as its
own commit on fw_coupling.cpp). Can start at once with t0-style direct use of `make_fw_engine` + TiedTrainer hooks
on one root (no need for U1 / U2). Results in §10.9.3.

**U4: the harness and the integration** (`fw_trainer.cpp`, `converge_fw.cpp`, `tools/mccfr/mc11c_converge.cpp`;
test file `tests/mccfr_engine/test_mc11c_fw_harness.cpp` and a ctest smoke, filter `mc11c_fw_harness`).

```cpp
struct FwOptions { FwPreflopOptions preflop; FwPostflopOptions postflop; };
class FullWidthTrainer {  // fw_trainer.hpp: ClassGame + TiedRootValues (if postflop) + FwPreflopCfr
 public:
  FullWidthTrainer(const rules::PreflopTree& tree, GameSettings settings, pushfold::ClassTables tables,
                   FwOptions options = {});
  void iterate(int64_t n = 1); int64_t iterations() const;
  std::vector<double> average_profile() const; const std::vector<double>& current_profile() const;
  bool has_postflop() const; std::vector<float> average_postflop() const; std::vector<float> current_postflop() const;
  std::array<double, 2> current_values(); const pushfold::ClassGame& class_game() const;
  const TiedRootValues* postflop() const; uint64_t memory_bytes() const;
};
namespace converge {
std::unique_ptr<ConvergeTrainer> make_fw_trainer(const rules::PreflopTree& tree, GameSettings settings,
                                                 pushfold::ClassTables tables, FwOptions options, int64_t per_step,
                                                 const PreflopGame* game);
}
```

The facade and the wrapper are written (they forward to U1 / U2). U4 adds `--trainer fw` to mc11c_converge: the
tables per game ((a), (b): the full deck's, as class-cfr; (c): `flop_set_class_tables(settings.flops)`; (d): the
full deck's plus `all_flops` = the 1,755 canonical flops, with `--flops-per-iter m --resident R` required: §10.5),
options `--backend cpu|hybrid --gpu-fraction --gpu-memory-gb --flops-per-iter --resident --fw-threads`, the
`--cfr-per-step` budget, the setup lines (roots, flops, table and engine memory), and the runs of §10.9.4: (a) and
(b) fw vs class-cfr vs ES; (c) K = 1 on the Mac (CPU path) against ES: IR curve, seed spread (fw is deterministic:
its spread is 0, so the `pair` rows show ES's), distance to a fw long-run reference (`--save-ref`); the GPU runs of
(c) K = 1 / 4 with U3. Gate: `--trainer fw` on (a) and (b) reaches the reference tolerances. Until U1 and U2
land, the stubs throw, so U4 writes the option parsing, the table setup per game and the smoke tests first, and runs
the (a) / (b) gates when U1 lands and the (c) runs when U2 does. The nlhe_mccfr engine option stays deferred
(§10.10) unless the others finish early.

Order: U1, U2, U3 start together; U4 starts on the harness at once and runs its gates as U1 and U2 land. Merge
order U1, U2, U3, U4.
