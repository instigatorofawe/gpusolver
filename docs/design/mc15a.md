# MC15a: public chance sampling vs external sampling vs full width on HU postflop (results, 2026-12-07)

Package MC15a of docs/design/preflop_scope.md §8 (new row; scheduled early by the user on 2026-12-07, ahead of
the HU blueprint work MC10) and the measured A/B that §9.1 #13 asks for. Branch `mc/pcs-es-ab`, from main
`4450fc5` (MC2, MC3, MC4 merged). Ran in parallel with M1a (equity tables, push/fold) and MC0b (format v2).

## 1. What was built

| Item | Result | Files |
|---|---|---|
| **PCS training mode** in the exact HU engine (CPU) | `CpuSolverOptions::sampling` (`ChanceSampling`): per training iteration the public chance outcomes are drawn once for both traversals, `turn_cards` of the turn boards (flop roots) and below each drawn turn `river_cards` of its river boards (flop and turn roots), uniformly without replacement, from a counter-based stream keyed by (seed, iteration); the engine's own per-hand vector kernels then run on the drawn boards only (the upper levels' items and the river tasks are filtered per iteration) | `include/gpusolver/solver_cpu.hpp`, `src/core/cpu_engine.hpp`, `src/core/solver_cpu.cpp` |
| ES on the same game | `gs::mccfr::HuPostflopGame`: the engine's `ActionTree` instantiated on every board of its `TreeLayout` as an MCCFR `Game` (class = the actor's hand index, no abstraction), the engine's chance model and rake; `export_average_strategy` writes an ES average into a `Solver` so the engine's exact best response measures it | `include/gpusolver/mccfr/hu_postflop_game.hpp`, `src/mccfr/hu_postflop_game.cpp`, library `gs_mccfr_hu` (`cmake/GsMccfrHu.cmake`) |
| A/B harness | `bench/pcs_es_ab`: one spot (`.pfsref` header), one method (`fw`, `pcs`, `es`), exploitability in % pot and mbb/hand against training time, iterations and infoset touches, CSV rows; `tools/mc15a/plot_ab.py` collects the logs into one CSV and renders PNGs | `bench/pcs_es_ab.cpp`, `tools/mc15a/plot_ab.py` |
| Tests | PCS: bitwise equal to full width with every outcome drawn, thread-count independent, first iteration unbiased, converges on small spots, river root unchanged, no allocation. Adapter: instance tree, exact values and best responses equal the engine's, deal distribution, ES trains and the engine measures it | `tests/test_solver_pcs.cpp`, `tests/mccfr_hu/` |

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
  factors: one multiply per element, as before. Without the catch-up a river instance drawn every 2,352nd
  iteration would see 1/2,352 of the discounting, i.e. a nearly uniform average. Why DCFR and not the
  linear/epoch weighting the plan names for ES (scope §3.3): PCS keeps the engine's exact per-hand vectors, its
  only noise is the board draw, and DCFR is the engine's weighting (its kernels, its tests, its pfs parity);
  linear CFR is the same mechanism with (alpha, beta, gamma) = (1, 1, 1) and no restarts (`--dcfr 1,1,1,0` in
  the harness), measured as a variant below. The scope's "DCFR under sampling measured worse" was for ES, where
  one hand pair per sample makes regrets far noisier.
* **Evaluation stays full width** (best responses, values, root values), so every exploitability below is the
  engine's exact one.
* **Bit-identity guarantees**: sampling off (the default) is the old engine (unchanged code path: a pointer
  test per traversal and per chance node); with sampling on but every outcome drawn (k >= n), the PCS path
  (filtered items and tasks, n / k = 1, nothing missed) reproduces the full-width iterates bit for bit when both
  use one river segment per turn (the full-width default splits a turn's rivers into segments whose f64 partial
  sums associate differently).
* **Limits**: no isomorphism (refused; the drawn board would need the representative's permutation; S1-S3 have
  no suit symmetry, §3); CPU only (a river offload with sampling is refused); the stamps are not part of the
  saved state (a resumed PCS solve restarts the catch-up); a river root has no chance node, so sampling changes
  nothing there.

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
| S2 | QsJh2h8d | turn | 120 / 940 | 75%; raise 3x (turn, river) | 354 / 460 |
| S3 | QsJh2d | flop | 55 / 975 | flop 33%; turn and river 75%, raise 3x | 347 / 458 (approx.) |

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

(Filled in from the runs.)

## 4. Conclusion and recommendation

(Filled in from the runs.)

## 5. What a GPU PCS kernel would add (estimate)

(Filled in.)

## 6. Verification

(Filled in.)

## 7. Open questions for the user

(Filled in.)

## 8. Merge notes

(Filled in.)
