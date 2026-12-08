# MC15a: public chance sampling vs external sampling vs full width on HU postflop (results 2026-12-07, review fixes 2026-12-08)

Package MC15a of docs/design/preflop_scope.md §8 (new row; scheduled early by the user on 2026-12-07, ahead of
the HU blueprint work MC10) and the measured A/B that §9.1 #13 asks for. Branch `mc/pcs-es-ab`, from main
`4450fc5` (MC2, MC3, MC4 merged). Ran in parallel with M1a (equity tables, push/fold) and MC0b (format v2).

**Continued by MC15b (mc15b.md, 2026-12-08):** PCS on the GPU hybrid, the GPU leg of this A/B and a many-flop
game. The GPU speeds every vector method up alike, so the conclusion of §4 stands on the GPU too. Across
K = 1-64 independent flops there is no crossover in compute, which holds by construction there (nothing is
decided above the flops), so the many-flop recommendation below stays a hypothesis for MC11b; the combined
recommendation is in mc15b.md §5.

## 1. What was built

| Item | Result | Files |
|---|---|---|
| **PCS training mode** in the exact HU engine (CPU) | `CpuSolverOptions::sampling` (`ChanceSampling`): per training iteration the public chance outcomes are drawn once for both traversals, `turn_cards` of the turn boards (flop roots) and below each drawn turn `river_cards` of its river boards (flop and turn roots), uniformly without replacement, from a counter-based stream keyed by (seed, iteration); the engine's own per-hand vector kernels then run on the drawn boards only (the upper levels' items and the river tasks are filtered per iteration) | `include/gpusolver/solver_cpu.hpp`, `src/core/cpu_engine.hpp`, `src/core/solver_cpu.cpp` |
| ES on the same game | `gs::mccfr::HuPostflopGame`: the engine's `ActionTree` instantiated on every board of its `TreeLayout` as an MCCFR `Game` (class = the actor's hand index, no abstraction), the engine's chance model and rake; `export_average_strategy` writes an ES average into a `Solver` so the engine's exact best response measures it | `include/gpusolver/mccfr/hu_postflop_game.hpp`, `src/mccfr/hu_postflop_game.cpp`, library `gs_mccfr_hu` (`cmake/GsMccfrHu.cmake`) |
| A/B harness | `bench/pcs_es_ab`: one spot (`.pfsref` header), one method (`fw`, `pcs`, `es`), exploitability in % pot and mbb/hand against training time, iterations and infoset touches, CSV rows; `tools/mc15a/plot_ab.py` collects the logs into one CSV and renders PNGs | `bench/pcs_es_ab.cpp`, `tools/mc15a/plot_ab.py` |
| Tests | PCS: bitwise equal to full width with every outcome drawn, thread-count independent, first iteration unbiased, catch-up discount equal to the explicit product of the missed factors (fix round), `set_iterations` rewind, converges on small spots, river root unchanged, no allocation. Adapter: instance tree, exact values and best responses equal the engine's (river, turn, raked turn, flop roots), deal distribution, ES trains and the engine measures it | `tests/test_solver_pcs.cpp`, `tests/mccfr_hu/` |

### 1.1 PCS: the algorithm as implemented

Johanson, Bard, Lanctot, Gibson & Bowling 2012, "Efficient Nash Equilibrium Approximation through Monte Carlo
Counterfactual Regret Minimization" (AAMAS): sample the public chance outcomes, walk the tree with a vector of
private hands per player. Here:

* **One draw per iteration**, shared by both players' traversals (the engine alternates: player 0's traversal,
  then player 1's on the updated regrets, as at full width). Every chance node of a street sees the same drawn
  cards (one public deal), runouts included.
* **Chance nodes**: a chance node with n outcomes of which k are drawn sums its drawn children times n / k
  (in f64, in board order, before the existing f32 finalization). The reach passed down keeps the engine's
  1/45, 1/44 chance factors. The value of every node above a chance node is therefore an unbiased estimate of
  its full-width value (a linear function of the children; tested on the first iteration, where it is exact
  in expectation over the draw).
* **Drawn instances** get exactly their full-width update for that board (counterfactual values with the true
  reach). Scaling the drawn subtree by n / k instead (the textbook importance weight 1/q on the sampled
  counterfactual values) would multiply every update of an instance by the same constant: regret matching and
  the normalized average are invariant to it, so the two are the same algorithm; not scaling keeps the f32
  rows in their full-width range.
* **Weighting: the engine's DCFR**, with a catch-up for instances that were not drawn. Full-width DCFR
  multiplies regrets (by alpha_t or beta_t by sign) and cumulative strategy (gamma_t) at every iteration. For an
  instance not drawn at iteration s, PCS's update is zero, so the full-width-equivalent state is the old one
  times the factors of s. Each decision instance keeps a stamp (the last iteration that trained it, 4 bytes per
  instance, not per hand); when it is trained again the products of the missed iterations' factors (prefix sums
  of logs, exact zeros tracked, so the power-of-4 average restarts happen too) are folded into that iteration's
  factors: one multiply per element, as before. The regrets thus carry exactly the full-width weights of a run
  whose regret updates on the missed iterations were zero. The cumulative strategy does not: full width adds
  the current strategy to it at every iteration (not reach-weighted), PCS only on the iterations that drew the
  instance, i.e. stochastically weighted averaging, unbiased up to the draw's constant rate. A zero factor
  (DCFR's alpha at iterations 0 and 1, gamma at the restarts) cannot wait for the next draw where it clears
  regrets, since the strategy of that draw is read from them first: after an iteration with a zero alpha or
  beta, every instance that missed it is settled at once (fix round). Without the catch-up a river
  instance drawn every 2,352nd iteration would see 1/2,352 of the discounting, i.e. a nearly uniform
  average. Why DCFR and not the linear/epoch weighting the plan names for ES (scope §3.3): PCS keeps the
  engine's exact per-hand vectors, its only noise is the board draw, and DCFR is the engine's weighting (its
  kernels, its tests, its pfs parity); linear CFR is the same mechanism with (alpha, beta, gamma) = (1, 1, 1)
  and no restarts (`--dcfr 1,1,1,0` in the harness), measured as a variant below. The scope's "DCFR under
  sampling measured worse" was for ES, where one hand pair per sample makes regrets far noisier.
* **Parallelism** (fix round): each drawn turn's rivers are split into segments as the full-width plan
  splits all of them (at least 192 river tasks where the draw has enough boards; partial f64 sums reduced in
  segment order, n / k applied after the reduction). Before the fix a drawn turn was one task per batch:
  S2 (one turn, one batch) ran its whole river work on one thread, S3 1 × 1 had 2 tasks and 16 × 16 32.
* **Evaluation stays full width** (best responses, values, root values), so every exploitability below is the
  engine's exact one.
* **Bit-identity guarantees**: sampling off (the default) is the old engine (unchanged code path: a pointer
  test per traversal and per chance node); with sampling options that draw every outcome (k >= n at every
  chance node, e.g. `turn_cards` alone on a turn root) the solver is the full-width engine (fix round; it
  first ran the sampling path). Forced onto the sampling path (`ChanceSampling::exhaustive_path`, tests
  only), every outcome drawn reproduces the full-width iterates bit for bit, with one river segment per turn
  and with the default segmentation, which is then the full-width plan's.
* **Limits**: no isomorphism (refused; the drawn board would need the representative's permutation; S1-S3 have
  no suit symmetry, §3); CPU only (a river offload with sampling is refused); the stamps are not part of the
  saved state: `set_iterations(t)` (resume, rewind) marks every instance trained in iteration t - 1, so a
  resumed PCS solve owes no catch-up for the iterations before it (fix round: before, a rewind left stamps
  past the iteration and amplified regrets, and t = 0 read past the discount tables); a river root has no
  chance node, so sampling changes nothing there.

### 1.2 ES: the adapter

`HuPostflopGame` builds the MCCFR public tree from the engine's instances: decision node (template, board) with
the template's actions and one class per hand of the actor (hands that the board blocks are never dealt), chance
nodes with one child per child board of the layout (the dealt card picks it), terminals with the engine's
payoffs (fold ± half pot, showdown by OMPEval ranks on the dealt board, rake as SpotData). A deal is a hand pair
drawn proportionally to w0(h0) w1(h1) over non-conflicting pairs (independent draws, restart on conflict: exact),
then the turn and river uniformly from the remaining cards, the engine's chance model. The MC4 trainer runs
unchanged: external sampling, Hogwild, linear weighting by epoch discounting every round (E = T = 16,384
iterations), SWA at every node (exact heads-up), no average pass. The tests check that `evaluate_exact` (the MC4
core's exact evaluator over the enumerated deals) gives the engine's values and best responses for the same
profile, river, turn and raked turn spots, to 2e-6 of the pot.

## 2. Method of the A/B (fixed before the measurements)

**Spots** (the bench's, `.pfsref` headers; bb = 10 chips, all three are 100bb deep):

| Spot | Board | Root | Pot / stack | Sizes | Hands OOP / IP |
|---|---|---|---|---|---|
| S1 | QsJh2h8d3c | river | 200 / 900 | 33%, 75%; raise 3x | 347 / 458 |
| S2 | QsJh2h8d | turn | 120 / 940 | 75%; raise 3x (turn, river) | 354 / 466 |
| S3 | QsJh2d | flop | 55 / 975 | flop 33%; turn and river 75%, raise 3x | 372 / 483 |

**Methods.** `fw`: the engine as it ships (DCFR 1.5 / 0 / 3 with restarts, every outcome). `pcs`: the same with
`turn_cards` x `river_cards` drawn (several sample sizes; the engine's DCFR and one linear variant). `es`: MC4
ES on `HuPostflopGame`, Hogwild, seed 1. Isomorphism off everywhere (on these boards it changes nothing: no two
suits are interchangeable on QsJh2d or QsJh2h8d; the layouts have 49 turn and 48 river boards per parent).

**Measure.** Exploitability = the engine's exact best response (`Solver::exploitability`, pfs's definition,
NashConv / 2), in % of the starting pot and in mbb/hand (1000 × chips / 10). Checks at geometrically spaced
iteration (round) counts, factor 1.25. The x axes: **training time** (best responses and, for ES, the export
excluded), iterations, and **infoset touches** (vector methods: (decision instance, hand) rows visited by both
traversals; ES: decision visits). Memory: training bytes (fw / pcs: `CpuSolver::memory_bytes`; es: the MCCFR
tables and the public tree) and peak RSS.

**Machine and protocol.** Linux box (Ryzen 7 9700X, 8 cores / 16 threads, 32 MB L3, 46 GB), Clang 18, the
`linux-clang-cuda` preset (CPU paths only, no GPU use), 16 threads for every method (the engine caps its pool at
the spot's parallel width and reports the effective count). One run per configuration, one seed (seed 1) per
sampled method; repeats only near a threshold or on a suspected regression. Load and the busiest processes are
recorded before each run; runs wait while other gpusolver builds run.

**Budgets (training time).** S1: 60 s every method. S2: fw 30 s, pcs 120 s, es 600 s. S3: fw 240 s, pcs 600 s,
es 900 s.

**Decision criterion (stated before any A/B run).**

1. *PCS vs ES for the HU postflop trainer (§9.1 #13).* On the spots with chance (S2, S3), compare the training
   time to reach 0.5% pot and 0.1% pot. **PCS is recommended** if, on both S2 and S3, its best configuration
   reaches each target that either method reaches at least 2× sooner than ES (or ES does not reach it within
   its budget while PCS does), with training memory no larger than ES's. **ES is recommended** under the mirror
   condition. Otherwise (within 2× either way, or the spots disagree) the result is "no clear winner": keep ES
   (one trainer for preflop, multiway and HU) and revisit PCS only as the GPU kernel (MC15).
2. *PCS vs full width for exact HU solving.* PCS replaces full width as the exact solver's default only if it
   reaches 0.1% pot sooner than full width on S3 at equal threads; otherwise full width stays.
3. *S1* has no chance node: PCS is full width there by construction (tested bit for bit); ES vs full width is
   reported, not gated.

## 3. Measurements

First round: box, 2026-12-07 17:53-20:30 (local time), binaries built from `0d301c6` (the code of `e30fff7`;
later commits only shrink the PCS discount tables and reformat: same arithmetic, the PCS tests print the same
numbers). **Every PCS row below is from the fix round** (§9: box, 2026-12-07 22:24 to 2026-12-08 01:06 and
03:50, binaries built from `1baddfa`, the code at the branch head), since the review found PCS's river work
under-parallelised; full width and ES did not change (full width bitwise, ES other code) and keep their
first-round rows. One run per configuration, seed 1 for PCS and ES (Philox key 1 for ES; the PCS draw stream
key 1).
Load: every run started with no compiler or test runner running (the first round's script checked only
those; review finding 3: the first **S3 `es`** run, E = T, started while another package's `gs_equity_table`
ran at 1527% CPU, and ES ran at 6.3e4 iterations/s for its first 20 s against 9.45e4 after; that run is not
decision-relevant, the E = 2^24 run was clean; the fix round's script waits for any busy process, §9);
the load average at start and end of each run was 2.7-16.1, i.e. the preceding run of this matrix decaying plus
this run's own 16 threads, except the first **S3 `pcs_8x8_lin`** run, which ended at 17.6 / 18.5 because
another package's `ctest` started 5 minutes before its end: that run was set aside and repeated on a quiet box
(0.152% then, 0.142% in the repeat; the table has the repeat). Peak RSS of PCS includes the discount tables at
48 bytes per iteration as measured (24 after `8a9227d`). Times are training time with best responses (and the
ES export) excluded; a time-to-target is the first check at or below the target, and checks are 1.25× apart in
iterations, so each is an upper bound within 25%. Logs, the merged CSV (`mc15a_ab.csv`), the summary and the
PNGs were kept outside the repository (not committed; `tools/mc15a/run_ab.sh` and `tools/mc15a/plot_ab.py`
regenerate them).

### 3.1 S1 (river root, no chance node)

PCS is full width here by construction (tested bit for bit), so the A/B is full width against ES. The engine's
pool is capped at the spot's parallel width: **one thread** for full width on a river root (one river batch);
ES ran 16.

| Method | Threads | 0.5% pot | 0.1% pot | Best | At the end (65 s) | Training memory |
|---|---:|---|---|---|---|---:|
| full width | 1 | **2.0 ms** (91 it) | **3.8 ms** (178 it) | 1.7e-5% at 17 s | 0.011% (4.1e6 it) | 0.32 MB |
| ES | 16 | 0.13 s (2.9e6 it) | 2.9 s (6.6e7 it) | 0.015% at 65 s (1.5e9 it) | 0.015% | 0.28 MB |

ES at 1e7 iterations: 0.23-0.27% pot (scope §6 V3: ≤ 0.8% pot, measured 0.38-0.41% on an S1-like river).
Full width is 65× (0.5%) to 760× (0.1%) faster on one thread against 16. Its exploitability is lowest at
about 1e5-1e6 iterations and then **rises** (1.7e-5% → 0.011% at 4e6 iterations): the f32 regret and
cumulative-strategy rows stop absorbing updates at that length (pre-existing; S2 shows it too, from 2.4e-5% at
14 s to 2.5e-4% at 35 s). Irrelevant at the targets here, worth knowing for very long reference solves.

### 3.2 S2 (turn root: 48 river boards)

PCS rows: the fix round's runs (§9; the first round ran PCS's river work on S2 in one task, i.e. on one
thread). Full width and ES: the first round (their code did not change).

| Method | Draw | 0.5% pot | 0.1% pot | At the end | Training memory |
|---|---|---|---|---|---:|
| full width | all 48 | **0.016 s** (73 it) | **0.036 s** (178 it) | 2.5e-4% (35 s, 179k it) | 15.4 MB |
| PCS | 1 river | 0.45 s (6,311 it) | 4.9 s (91,835 it) | 0.016% (135 s, 2.6e6 it) | 15.5 MB |
| PCS | 4 rivers | 0.14 s (1,654 it) | 1.2 s (15,407 it) | 0.0078% (141 s, 2.1e6 it) | 15.6 MB |
| PCS | 4 rivers, linear (1, 1, 1) | 0.16 s (1,323 it) | 1.4 s (19,259 it) | 0.017% (133 s) | 15.6 MB |
| **PCS** | **12 rivers** | **0.040 s** (434 it) | **0.185 s** (2,068 it) | 0.0042% (129 s, 1.7e6 it) | 15.8 MB |
| ES (epoch E = T = 16,384 it) | – | 13.5 s (2.0e8 it) | 245 s (3.7e9 it) | 0.051% (747 s, 1.1e10 it) | 15.9 MB |
| **ES** (epoch E = 2^23 it) | – | **12.2 s** (2.0e8 it) | **222 s** (3.7e9 it) | 0.051% (676 s, 1.1e10 it) | 15.9 MB |

PCS (best draw) against ES (best epoch): **300× sooner at 0.5%, 1,200× at 0.1%**. Full width against PCS:
**2.6× and 5.2×**. The linear variant of PCS is about the same as DCFR at the same draw (1.2× slower). PCS's
training memory now counts its draw buffers too (`memory_bytes`, fix round).

**Thread scaling** (5,000 iterations, seed 1, fix-round code; the first round's PCS ran its river work in one
task here):

| Method | 1 thread | 16 threads | Scaling | ms per iteration (16 threads) |
|---|---:|---:|---:|---:|
| full width | 5.35 s | 0.99 s | 5.4× | 0.198 |
| PCS 12 rivers | 1.45 s | 0.42 s | 3.4× | 0.084 |
| PCS 4 rivers | 0.55 s | 0.44 s | 1.2× | 0.087 |
| PCS 1 river | 0.21 s | 0.40 s | 0.5× | 0.080 |

A sampled turn-root iteration on 16 threads has a floor of about 0.08 ms: the pool's per-level
synchronisation (PCS 1 river takes 0.042 ms per iteration on one thread, 0.080 ms on 16). PCS 12 rivers
draws 25% of the boards at 42% of a full-width iteration and needs 12× the iterations to 0.1% pot. Small
draws cannot use the pool: one drawn river is one task (river tasks split a turn's rivers, not the hands).
The review's estimate from full width's scaling (1.3× and 2.8× behind full width) assumed the same 5.7×
scaling, which the per-iteration floor rules out.

### 3.3 S3 (flop root: 49 turn × 48 river boards)

PCS rows: the fix round (§9). The first round's PCS times, for reference (the river segmentation mattered
for the small draws: 1 × 1 had 2 river tasks for 16 threads, 4 × 4 8, 16 × 16 32): 1 × 1 294 s, 4 × 4 70 s,
8 × 8 48 s, 16 × 16 30 s to 0.5% pot; 8 × 8 551 s, 16 × 16 280 s to 0.1%.

| Method | Draw (turn × river) | 0.5% pot | 0.1% pot | At the end | Training memory |
|---|---|---|---|---|---:|
| full width | all (49 × 48) | **17 s** (114 it) | **128 s** (847 it) | 0.036% (250 s, 1,654 it; 151 ms/it) | 2.79 GiB |
| PCS | 1 × 1 | 296 s (855,285 it) | – | 0.27% (729 s, 2.1e6 it; 0.35 ms/it) | 2.79 GiB |
| PCS | 4 × 4 | 58 s (47,020 it) | – | 0.10% (673 s; 1.23 ms/it) | 2.79 GiB |
| PCS | 8 × 8 | 48 s (9,861 it) | 554 s (114,794 it) | 0.084% (692 s; 4.8 ms/it) | 2.80 GiB |
| PCS | 8 × 8, linear (1, 1, 1) | 114 s (24,074 it) | – | 0.14% (679 s; 4.7 ms/it) | 2.80 GiB |
| PCS | 16 × 16 | 39 s (2,068 it) | 292 s (15,407 it) | 0.061% (711 s; 18.9 ms/it) | 2.80 GiB |
| **PCS** | **16 × 48** (turns only) | **28 s** (542 it) | **164 s** (3,231 it) | 0.020% (626 s; 50.8 ms/it) | 2.80 GiB |
| ES (epoch E = T = 16,384 it) | – | – | – | 52% (910 s, 8.3e7 it) | 4.19 GiB |
| ES (epoch E = 2^24 it) | – | – | – | 2.7% (921 s, 2.4e9 it) | 4.19 GiB |

16 × 48 (sample the top chance level, full width below it) is new in the fix round (the review's
suggestion). 16 × 16 crossed 0.5% pot just after the check at 1,654 iterations (0.529% there; the first
round's code was at 0.495% at the same check). A repeat with seed 2 (the threshold rule, 120 s budget,
2026-12-08 03:50, load 0.5 at the start) gives the same: 0.518% at 1,654 iterations, 0.41% at 2,068 (39.3
s). The fix round's iterates differ from the first round's only by the settling after the zero-factor
iterations and the summation order of the segments; both seeds sit about 5% higher at that check, which moves
0.5% to the next check (a 25% step). Not investigated further: at 0.1% the check is the same (15,407
iterations) and 16 × 48 is the best draw either way.

ES's training memory is its tables and public tree (peak RSS 5.7 GiB includes the engine instance the
harness measures with). Tables: 357,577,245 infoset-actions (344,866 decision instances × the actor's hands ×
actions) at 12 bytes.
PCS adds 1.4 MB of stamps to the engine's arena, 24 bytes per iteration of discount tables and, since the
fix round, the drawn turns' partial river sums (up to 11 MB at 16 × 16). On S3 the linear variant is 2.4×
slower to 0.5% than DCFR at the same draw; the engine's DCFR stays the PCS default.

**Per unit of work.** A PCS iteration costs about its share of the boards: 16 × 48 draws 32.7% of the river
boards and took 33.6% of a full-width iteration (50.8 vs 151 ms), 16 × 16 10.9% → 12.5%, 8 × 8 2.7% → 3.2%,
4 × 4 0.68% → 0.81% (1.66 ms in the first round, with 8 river tasks). 1 × 1 pays a fixed cost (0.35 ms against
0.06 ms of board work: one drawn river is one task, plus the per-level barriers and the per-iteration item
lists). The segmentation costs 16 × 16 about 4% per iteration (18.9 against 18.2 ms; 192 tasks and a reduction
instead of 32 tasks). The loss is in convergence per touch: to reach 0.5% pot full width needed 3.4e10
infoset touches, PCS 16 × 48 5.2e10, 16 × 16 5.4e10-6.7e10 (the check at 1,654 or 2,068 iterations), 8 × 8
8.1e10, 4 × 4 9.9e10, 1 × 1 1.3e11; to 0.1% full width 2.5e11, 16 × 48 3.1e11, 16 × 16 5.0e11, 8 × 8 9.4e11.
The ranking by time is therefore the ranking by touches (larger draws better), not a parallelism artefact.

**Early phase.** Above about 5% pot (the first 3-5 s) PCS 8 × 8 and 16 × 16 are slightly ahead of full width
(at 3.5-3.7 s: 9.2% and 10.1% against 14.8%); from 5 s on full width leads and the gap widens (DCFR's fast
tail); 16 × 48 is behind full width from the start but closes to 1.4× at 0.5% and 1.3× at 0.1%. The PCS
curves also show DCFR's average restarts at powers of 4 as spikes (16 × 16: 0.84% → 2.5% across iteration 1,024):
the restarted average is briefly as noisy as the sampled current strategies.

### 3.4 ES epoch length (found during the runs)

The MC4 trainer applies linear weighting by discounting the whole table at every epoch boundary (scope §3.3).
With the default E = T = 16,384 iterations that sweep runs every round: on S3 (357.6 million infoset-actions,
4.2 GiB) one sweep takes about 0.17 s on the box, and 5,049 sweeps took about 860 of the 910 s of training, so
the E = T run measured the sweep, not ES (52% pot at the end). The E = 2^24 run (a sweep every 16.8 million
iterations) is the representative ES number on S3. On S2 (15 MB) the sweep is cheap and the two
epoch lengths differ by 10% in time (the table has both). For the blueprint trainer this is a sizing rule, not
a defect: E should grow with the table (Pluribus discounted every 10 minutes); `pcs_es_ab --epoch` documents
it.

### 3.5 Throughput: vector against scalar

A touch is one (decision instance, hand) pair for every method. Full width processes 5.7e9 touches/s on S2
(16 threads) and ES 3.1e8 (18× fewer), and each vector touch carries the exact expectation over the opponent's
range and the drawn boards where ES carries one sampled opponent hand and one runout: to reach 0.5% pot on S2
ES needed 3.8e9 touches, PCS (12 rivers) 1.2e8, full width 8.1e7. On S3 ES ran 1.0e8 touches/s (DRAM-bound:
the 4.2 GiB table is touched at random).

Plots: `mc15a_S{1,2,3}_{time,iterations,touches}.png` (exploitability against training time, iterations and
infoset touches; regenerated by `tools/mc15a/plot_ab.py`, not committed).

## 4. Conclusion and recommendation

**Criterion 1 (PCS vs ES), met for PCS.** S2: PCS (12 rivers) reaches 0.5% pot 300× and 0.1% pot 1,200×
sooner than the better ES configuration (0.040 / 0.185 s against 12.2 / 222 s), with the same memory (15.8 vs
15.9 MB). S3: PCS (16 × 48) reaches 0.5% in 28 s and 0.1% in 164 s; ES (the better epoch) does not reach 0.5%
within its 15-minute budget: 2.7% pot at the end, where PCS 16 × 48 was at about 9 s, 16 × 16 at 8 s and full
width at 7 s (about 100× less time). Training memory 2.80 GiB against 4.19 GiB. Both spots clear the 2×
margin by two to three orders of magnitude, so **PCS is recommended over ES for the heads-up postflop
trainer**. (First round, before the review's fix: 80× / 310× on S2; the fix only made PCS faster.)

**Criterion 2 (PCS vs full width), not met.** On S3 full width reaches 0.1% pot in 128 s, PCS at best (16 ×
48) in 164 s; at 0.5% 17 s against 28 s; on S2 full width is 2.6× (0.5%) and 5.2× (0.1%) ahead of the best
draw (12 rivers). **Full width stays the exact solver's default.** PCS only leads above about 5% pot (the
first seconds), and its per-iteration cost tracks the drawn share of the boards, so the loss is convergence
per unit of work (to 0.5% on S3: 1.5× full width's touches at 16 × 48, 1.6-2.0× at 16 × 16, 2.4× at 8 × 8,
3.9× at 1 × 1; to 0.1%: 1.2× at 16 × 48, 2.0× at 16 × 16). Larger draws are better on both spots, by touches
as well as by time: the best PCS is the largest draw measured (16 × 48 on S3, 12 of 48 rivers on S2), and the
limit of that trend is full width. On S2 a sampled iteration also has a fixed cost on 16 threads (about 0.08
ms, §3.2), which small draws cannot amortise. Within PCS, the engine's DCFR beats linear weighting on S3 (2.4×
to 0.5%) and on S2 (1.2×): DCFR with the catch-up discount is the right default.

**S1 (reported).** Full width on one thread reaches 0.1% pot 760× sooner than ES on 16 threads; ES at 1e7
iterations is at 0.23-0.27% pot, inside the scope's V3 bound (≤ 0.8%).

**Recommendation for the HU postflop trainer.** Train heads-up postflop with the vector engine, not with
scalar ES: full width wherever one iteration is affordable (every single-flop subgame the exact engine solves
today, the T0-T3 references, "Solve this spot"). ES stays the trainer for preflop and multiway (no change to
MC4-MC10's plan there). Where one full-width iteration is not affordable (many flops below one root: the HU
part of the blueprint, MC10, with the bucket-tied mode of MC11b supplying the abstraction), the data point to
a **hypothesis, not a measured result**: sample only the top chance level (the flops, or a share of them) and
run every level below it at full width. That is the trend here (16 × 48 beat every turn × river draw on S3,
larger draws beat smaller ones on both spots), but no many-flop tree was measured, and the configuration
for MC11b / MC10 to measure is "flops sampled, full width below" against full width over all flops (where
that fits) and against ES. Small turn × river draws are not recommended. What this does not settle either:
the blueprint's HU postflop subtrees hang below an ES-trained preflop; joining a vector postflop trainer to it
(ranges at the flop roots instead of sampled hands) is a design question for MC10/MC11b (§7, question 1).
The measurement is on the lossless game; with buckets both methods shrink, but ES still samples one hand pair
and one runout per iteration where the vector trainer sums over them, so a gap of two to three orders of
magnitude is unlikely to close (not measured: MC11b would).
Two by-products: the ES epoch must scale with the table (§3.4), and full width on S1/S2 drifts up after about
1e5-1e6 iterations (f32 state; §3.1), harmless at the targets the engine is used for.

## 5. What a GPU PCS kernel would add (estimate)

*Measured since in MC15b (mc15b.md §1.2, §3): on S3 the CUDA hybrid's PCS iteration is 1.49 / 4.30 ms at
8 × 8 / 16 × 16 (3.2× / 4.4× the CPU's), close to the estimate below; the ranking did not move.*

From the measured hybrid CUDA backend (multiplatform.md §5: S3 32.8 ms per iteration against 154 ms on the
CPU, 4.7×; river boards resident on the GPU, upper streets on the CPU):

* A PCS iteration is the same work restricted to the drawn boards, so a GPU PCS step would cost about the drawn
  share of 32.8 ms plus a fixed cost per iteration: kernel launches per tree level and the host-device
  exchange of the drawn turns' reach and values (the hybrid's sync points do not shrink with the draw). 16 ×
  16 (11% of the river boards): about 3.6 ms of board work + 0.5-1 ms fixed ≈ 4-5 ms, 4× the CPU's 18.9 ms.
  16 × 48 (33%): about 11-12 ms against 50.8 ms. 8 × 8: about 1-1.5 ms, 3-4×. 1 × 1 and 4 × 4: one to
  sixteen 400-hand river boards cannot fill the GPU; launch latency dominates, ≤ 1.5×.
* Full width gets the same 4.7×, so the ranking of §4 does not move on single-flop spots: estimated 0.5% pot on
  S3 in about 4 s full width (measured 3.73 s, PLAN.md) against about 6-7 s for GPU PCS 16 × 48 (542
  iterations) and 7-10 s for 16 × 16.
* The kernel pays off only where full width is not an option: many-flop HU trees with buckets (MC10 + MC11b),
  where the drawn flops' shards would be resident and the rest stay in host memory. Work: the PCS draw and
  catch-up discount ported to the device (per-instance stamps, the prefix-log tables), drawn-board task lists
  for the existing river kernels, and the bucketed gather/scatter of §3.9. Estimate **1.0-1.5 cycles** (the
  existing MC15 row), after MC11b; Metal the same, after CUDA.

## 6. Verification

* **Bitwise full width, S1-S3, box.** `solve` from main `4450fc5` and from this branch, default options, 16
  threads: identical exploitability (hex), state checksum and EVs on all three spots (logs `bits_*` on the
  box). Sampling off is the old code path. Repeated on the fix round's code (`1baddfa`, 40 iterations, 16
  threads, `--bits`): exploitability hex values, root values, current strategy and arena hash identical to main
  `4450fc5` on S1, S2 and S3.
* **PCS tests** (`tests/test_solver_pcs.cpp`, 9): every outcome drawn equals full width bit for bit on the
  forced sampling path (turn and two flop spots, three draw configurations, 21 iterations; one river segment
  per turn and the default segmentation); default unchanged, and sampling options that draw every outcome are
  the full-width engine; thread-count independent and seed-reproducible; first iteration unbiased (400 seeds,
  largest deviation 2.16 standard errors); converges on a turn and a flop spot (0.34% / 0.21% pot at equal
  river work); **catch-up discount** (fix round): on a turn spot with one river drawn per iteration, an
  instance's regret and cumulative rows at its next draw equal its previous rows times the explicitly
  multiplied DCFR factors of every missed iteration (four gaps, including gaps across the restarts at 64 and
  256): within 1.3e-7, against 0.29-1.07 without the catch-up; settling after the zero-factor iterations;
  **`set_iterations` rewind** (fix round): rewinding a sampled solve to t = 40 and to t = 0 after 120
  iterations and training on keeps the regrets finite and bounded (before the fix a rewind amplified them and
  t = 0 read past the discount tables); river root unchanged, isomorphism and bad options refused; `iterate` does not
  allocate.
* **Adapter tests** (`tests/mccfr_hu/`, 4, executable `gs_mccfr_hu_tests`): the public tree is the instance
  tree; exact values and best responses equal the engine's within 2e-6 of the pot (river, turn, raked turn
  and, since the fix round, a flop root, i.e. the turn-then-river deal path); sampled deals follow the chance
  model; ES trains (10.7% → 0.47% pot) and the engine's exploitability equals the core's NashConv / 2.
* **ctest.** First round: macOS (M4 Pro, `macos` preset) 54/54 (the 2 schema validators skipped as on main);
  box (`linux-clang-cuda`, CUDA tests included after checking `nvidia-smi`) 55/55. Fix round (`1baddfa`):
  macOS 54/54, box 55/55 (2 skipped each), CUDA included. The bench smoke test `pcs_es_ab_smoke_pcs` now runs a
  turn spot (R2, 4 rivers), where sampling is active.

## 7. Open questions for the user

Answered by the user on 2026-12-08 (with mc15b.md §6). Not pursued for now either: chance-sampled CFR and
other sampler comparisons for multiway; three-handed preflop stays ES with an abstracted postflop until the
real use case can be measured.

1. **The HU postflop trainer in the blueprint.** The A/B says vector beats scalar by two to three orders of
   magnitude on exact HU postflop (S2: 300× to 0.5% pot, 1,200× to 0.1%; S3: ES at 2.7% after 15 minutes,
   where PCS and full width were after 7-9 s). Accept the recommendation (vector trainer for HU postflop: full
   width per subgame; ES for preflop and multiway)? For many-flop trees the sampling configuration is a
   hypothesis for MC11b / MC10 to measure (flops sampled, full width below; §4), not a result. It changes
   MC10's HU part from ES over node × bucket to a vector trainer below an ES preflop, which needs a design for
   passing preflop reach into it.
   **Resolved as a leaning (user, 2026-12-08): heads-up postflop trained full width over MC9's buckets
   (MC11b's T0), with flop sampling only if memory forces it.** MC11b measures both before it is final.
2. **MC15 (GPU PCS kernel)**: keep it as an option after MC11b (as rescoped in preflop_scope.md §8), or drop it
   given that single-flop solving gains nothing from it (§5)?
   **Resolved (user, 2026-12-08): it stays an option, folded into MC11b** (mc15b.md §6 question 1).
3. **PLO (PL14)**: the same harness applies (the adapter and PCS are game-agnostic below the hand list); run
   it when the PLO engine exists, or take this NLHE result as the decision for both?
   **Resolved (user, 2026-12-08): decided later, by measurement** (when the PLO engine exists).
4. **PCS in the product**: keep `ChanceSampling` as an engine option only (bench and tests), or expose it?
   This package exposes nothing in the GUI or CLI, since full width wins on every spot the product solves.
   **Resolved (user, 2026-12-08): decided later, by measurement;** until then it stays an engine option.

## 8. Merge notes

* Files: new `cmake/GsMccfrHu.cmake` (`include(GsMccfrHu)` in `CMakeLists.txt` after `GsMccfrRules`),
  `include/gpusolver/mccfr/hu_postflop_game.hpp`, `src/mccfr/hu_postflop_game.cpp`, `tests/mccfr_hu/`,
  `tests/test_solver_pcs.cpp` (in `tests/CMakeLists.txt`), `bench/pcs_es_ab.cpp` (+ two smoke tests in
  `bench/CMakeLists.txt`), `tools/mc15a/`; changed `include/gpusolver/solver_cpu.hpp` (`ChanceSampling`, a
  new `CpuSolverOptions` field), `src/core/cpu_engine.hpp` and `src/core/solver_cpu.cpp` (PCS paths; full
  width unchanged bit for bit).
* `gs_mccfr_hu` is a separate library because `gs_mccfr` sets `-ffp-contract=off` publicly; the engine keeps
  its own flags.
* Main has moved since the branch point. At the first round `git merge-tree` with main at `fbb2515` was clean
  and the merged tree built and passed ctest on the box (54/54, CUDA included). After the fix round, with main
  at `7d8d915` (M1a's MC2t / MC5 and MC9 merged), `git merge-tree` reports three textual conflicts, all
  additive: `CMakeLists.txt` (`include(GsPushfold)` from main next to this branch's `include(GsMccfrHu)`: keep
  both), `tests/CMakeLists.txt` (main's `add_subdirectory(equity)` block and header check next to this branch's
  `tests/mccfr_hu` block: keep both) and `docs/design/preflop_scope.md` (the status lines at the top: keep
  both packages' notes). No conflict in the engine (`solver_cpu.hpp` auto-merges). The merged tree was not
  built in the fix round: build and run ctest after resolving.
* **M1a** (`mc/mc2t-equity-tables`, `mc/mc5-exact-refs`): no shared files expected (equity tables, push/fold
  references, `tools/pushfold_ref`); both add `include(...)` lines and test subdirectories next to MC3's in
  `CMakeLists.txt` / `tests/CMakeLists.txt`: trivial conflicts at most. Both may add rows to
  preflop_scope.md §8.
* **MC0b** (`mc/mc0b-format-v2`, merged into main): touches spot formats, CLI and session code, not the
  engine's training loop; the harness reads `.pfsref` headers, which MC0b did not change.
* `docs/design/preflop_scope.md`: §8 gains the MC15a row and MC15 is rescoped; §9.1 #13 records the result;
  §1.3, §3.9 and §7.8 point here. plo_scope.md (PL14) refers to MC15 and is not edited.

## 9. Fix round (adversarial review of `4b53459`)

The review found no blocker and one major finding; it confirmed the PCS estimator (unbiased, nested n / k
scales, the constant-q equivalence), the catch-up arithmetic, the ES adapter, full width bitwise unchanged,
and reproduced A/B points on the box. Code fixes in `1baddfa`, script fixes in `20e5a1e`, `d39643a`,
`55d776c`. Per finding:

| # | Finding | Action |
|---|---|---|
| 1 (major) | PCS river work not split into tasks: S2 one task (one thread), S3 1 × 1 2 tasks, 4 × 4 8, 16 × 16 32 | Fixed: `pcs_draw` splits each drawn turn's rivers into segments as `build_cpu_plan` does (`kMinRiverTasks` = 192, at most the fewest rivers a drawn turn has), partial f64 sums for the drawn turns only (`turn_pos`), n / k applied after the reduction. With every outcome drawn this is the full-width segmentation (bitwise test). Every PCS configuration re-run (§3.2, §3.3); S2 thread scaling measured (§3.2) |
| 2 | `set_iterations` ignores the stamps (amplified regrets, t = 0 out of bounds) | Fixed: `set_iterations(t)` sets every stamp to "trained in t - 1"; `pcs_factors` treats a stamp at or past the iteration as nothing owed. Test |
| 3 | Quiet check misses other binaries; doc's load claim false for S3 `es` | Fixed: `run_ab.sh` waits for three quiet checks a minute apart (named tools or any process above 50% of a core), samples other processes every 15 s during a run and repeats a run when another process was busy in two or more samples (`<log>.disturbed<N>` kept). §3 corrected (S3 `es` E = T is named as disturbed; not decision-relevant, not re-run: the E = 2^24 run is the ES number) |
| 4 | Catch-up discount untested | Fixed: test against the explicit product of the missed factors, gaps across the restarts at 64 and 256 (§6). Writing it showed a real defect: a zero factor (DCFR's alpha in the first iterations) was applied lazily, so an instance missed in that iteration had its next strategy read from regrets the zero should have cleared. Fixed: after an iteration with a zero alpha or beta, every instance that missed it is settled at once (one sweep, the first iterations only) |
| 5 | "PCS over many flops" goes beyond the data | Accepted: §4 and §7 state it as a hypothesis, with "flops sampled, full width below" as the configuration for MC11b / MC10 to measure; S3 16 × 48 (turns sampled, every river) added to the A/B and is the best PCS draw |
| 6 | PCS smoke test on a river root | Fixed: R2 (turn spot), 4 rivers |
| 7 | k >= n at every chance node runs the slow sampling path | Fixed: it is the full-width engine; `ChanceSampling::exhaustive_path` (tests only) forces the sampling path for the bitwise test |
| 8 | §1.1 wording on the cumulative strategy | Fixed (§1.1, header comment): regrets carry the full-width weights, the average is stochastically weighted |
| 9 | `memory_bytes` misses PCS buffers | Fixed: counts stamps, tables, zero lists, item and task lists, river list and partial sums |
| 10 | Scratchpad path in the doc; no iterations axis; no flop-root adapter test | Fixed: path removed; `plot_ab.py` writes an iterations plot; adapter exact values on a flop root (§6) |

**Fix-round measurements.** Box, CPU only, 16 threads unless stated, seed 1, one run per configuration;
each run waited for the quiet window above. Load average at the start 0.0-2.0 (the previous run's tail), at
the end 12-15 (the run's own 16 threads); no run kept was disturbed (two S3 runs were repeated after a
system daemon, `bluetoothd`, was busy above 50% of a core; one 8 × 8 attempt flagged under the first
one-sample rule was kept under the two-sample rule, the daemon at 53% once). S2 at 22:24-22:58, S3 at
23:00-01:06; the threshold repeat below at 03:50. Full width and ES were not re-run (unchanged code).

* S2 (§3.2): PCS best (12 rivers) 0.040 s / 0.185 s to 0.5% / 0.1% pot, first round 0.15 / 0.72 s. Full
  width's lead shrinks from 10-20× to 2.6× / 5.2×; PCS against ES grows from 80× / 310× to 300× / 1,200×. The
  review's estimate (1.3× / 2.8× behind full width) assumed full width's thread scaling; a sampled turn-root
  iteration has a floor of about 0.08 ms on 16 threads (pool synchronisation per level), so the measured gap is
  larger.
* S3 (§3.3): 4 × 4 is 1.35× faster per iteration (58 s against 70 s to 0.5%), 1 × 1 unchanged (one river is
  one task), 8 × 8 unchanged, 16 × 16 4% slower per iteration (more tasks and a reduction), 16 × 48 new and
  the best PCS (28 s / 164 s). 16 × 16 reached 0.5% one check later than in the first round (39 s
  against 30 s) at about the same cost per iteration; a seed-2 repeat (threshold rule) confirms it (§3.3).
* Both decisions stand: criterion 1 met for PCS by a wider margin, criterion 2 not met (full width 128 s
  against 164 s to 0.1% on S3). The narrative changes: on S2 full width's lead is 2.6-5.2×, not 10-20×, and
  the best PCS samples only the top chance level.

**Conclusion of the fix round.** PCS is unbiased, tested at the catch-up and rewind edges, and now uses the
pool like full width. It beats ES by two to three orders of magnitude on exact HU postflop and loses to full
width on single-flop spots by 1.3-5×, the gap shrinking as the draw grows. The recommendation is unchanged
for single flops (full width) and for preflop / multiway (ES); for many-flop HU trees it is a hypothesis to
measure: sample flops, full width below.
