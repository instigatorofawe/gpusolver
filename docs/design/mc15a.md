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

Box, 2026-12-07 17:53-20:30 (local time), binaries built from `0d301c6` (the code of `e30fff7`; later
commits only shrink the PCS discount tables and reformat: same arithmetic, the PCS tests print the same
numbers). One run per configuration, seed 1 for PCS and ES (Philox key 1 for ES; the PCS draw stream key 1).
Load: every run started with no compiler, test runner or other gpusolver binary running (the script checks);
the load average at start and end of each run was 2.7-16.1, i.e. the preceding run of this matrix decaying plus
this run's own 16 threads, except the first **S3 `pcs_8x8_lin`** run, which ended at 17.6 / 18.5 because
another package's `ctest` started 5 minutes before its end: that run was set aside and repeated on a quiet box
(0.152% then, 0.142% in the repeat; the table has the repeat). Peak RSS of PCS includes the discount tables at
48 bytes per iteration as measured (24 after `8a9227d`). Times are training time with best responses (and the
ES export) excluded; a time-to-target is the first check at or below the target, and checks are 1.25× apart in
iterations, so each is an upper bound within 25%. Logs, the merged CSV (`mc15a_ab.csv`), the summary and the
PNGs: `/private/tmp/claude-501/s/590796259784/scratchpad/pcsab/{ab,plots}/` (not committed;
`tools/mc15a/run_ab.sh` and `tools/mc15a/plot_ab.py` regenerate them).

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

| Method | Draw | 0.5% pot | 0.1% pot | At the end | Training memory |
|---|---|---|---|---|---:|
| full width | all 48 | **0.016 s** (73 it) | **0.036 s** (178 it) | 2.5e-4% (35 s, 179k it) | 15.4 MB |
| PCS | 1 river | 0.32 s | 4.8 s | 0.016% (134 s, 2.6e6 it) | 15.4 MB |
| PCS | 4 rivers | 0.24 s | 2.1 s | 0.024% (147 s) | 15.4 MB |
| PCS | 4 rivers, linear (1, 1, 1) | 0.18 s | 2.1 s | 0.020% (144 s) | 15.4 MB |
| **PCS** | **12 rivers** | **0.15 s** (434 it) | **0.72 s** (2,068 it) | 0.0091% (124 s) | 15.4 MB |
| ES (epoch E = T = 16,384 it) | – | 13.5 s (2.0e8 it) | 245 s (3.7e9 it) | 0.051% (747 s, 1.1e10 it) | 15.9 MB |
| **ES** (epoch E = 2^23 it) | – | **12.2 s** (2.0e8 it) | **222 s** (3.7e9 it) | 0.051% (676 s, 1.1e10 it) | 15.9 MB |

PCS (best draw) against ES (best epoch): **80× sooner at 0.5%, 310× at 0.1%**. Full width against PCS: 10× and
20×. The linear variant of PCS is a little faster to 0.5% and the same to 0.1%.

### 3.3 S3 (flop root: 49 turn × 48 river boards)

| Method | Draw (turn × river) | 0.5% pot | 0.1% pot | At the end | Training memory |
|---|---|---|---|---|---:|
| full width | all (49 × 48) | **17 s** (114 it) | **128 s** (847 it) | 0.036% (250 s, 1,654 it; 151 ms/it) | 2.79 GiB |
| PCS | 1 × 1 | 294 s | – | 0.27% (742 s, 2.1e6 it; 0.36 ms/it) | 2.79 GiB |
| PCS | 4 × 4 | 70 s | – | 0.11% (727 s; 1.7 ms/it) | 2.79 GiB |
| PCS | 8 × 8 | 48 s | 551 s | 0.084% (693 s; 4.8 ms/it) | 2.79 GiB |
| PCS | 8 × 8, linear (1, 1, 1) | 113 s | – | 0.14% (672 s; 4.7 ms/it) | 2.79 GiB |
| **PCS** | **16 × 16** | **30 s** (1,654 it) | **280 s** (15,407 it) | 0.061% (684 s; 18.2 ms/it) | 2.79 GiB |
| ES (epoch E = T = 16,384 it) | – | – | – | 52% (910 s, 8.3e7 it) | 4.19 GiB |
| ES (epoch E = 2^24 it) | – | – | – | 2.7% (921 s, 2.4e9 it) | 4.19 GiB |

ES's training memory is its tables and public tree (peak RSS 5.7 GiB includes the engine instance the
harness measures with). Tables: 357,577,245 infoset-actions (344,866 decision instances × the actor's hands ×
actions) at 12 bytes.
PCS adds 1.4 MB of stamps to the engine's arena and 24 bytes per iteration of discount tables. On S3 the linear
variant is 2.4× slower to 0.5% than DCFR at the same draw; the engine's DCFR stays the PCS default.

**Per unit of work.** A PCS iteration costs about its share of the boards: 16 × 16 draws 10.9% of the river
boards and took 12% of a full-width iteration (18.2 vs 151 ms), 8 × 8 2.7% → 3.2%; only 1 × 1 pays a visible
fixed cost (0.36 ms against 0.06 ms of board work: per-level barriers and the per-iteration item lists, with 2
river tasks for 16 threads). The loss is in convergence per touch: to reach 0.5% pot full width needed 3.4e10
infoset touches, PCS 16 × 16 5.4e10, 8 × 8 8.1e10, 1 × 1 1.3e11.

**Early phase.** Above about 5% pot (the first 3-5 s) PCS 8 × 8 and 16 × 16 are slightly ahead of full width
(at 3.5 s: 9.2% against 14.8%); from 5 s on full width leads and the gap widens (DCFR's fast tail). The PCS
curves also show DCFR's average restarts at powers of 4 as spikes (16 × 16: 0.77% → 2.3% at iteration 1,024):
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

Plots: `mc15a_S{1,2,3}_time.png` (exploitability against training time) and `mc15a_S{1,2,3}_touches.png`
(against infoset touches) in the scratchpad's `plots/`.

## 4. Conclusion and recommendation

**Criterion 1 (PCS vs ES), met for PCS.** S2: PCS reaches 0.5% pot 80× and 0.1% pot 310× sooner than the
better ES configuration, with the same memory (15.4 vs 15.9 MB). S3: PCS (16 × 16) reaches 0.5% in 30 s and
0.1% in 280 s; ES (the better epoch) does not reach 0.5% within its 15-minute budget: 2.7% pot at the end,
where PCS 16 × 16 was at 8 s and full width at 7 s (about 120× less time). Training memory 2.79 GiB against
4.19 GiB. Both spots clear the 2× margin by one to two orders of magnitude, so **PCS is recommended over ES
for the heads-up postflop trainer**.

**Criterion 2 (PCS vs full width), not met.** On S3 full width reaches 0.1% pot in 128 s, PCS at best (16 ×
16) in 280 s; at 0.5% 17 s against 30 s; on S2 full width is 10-20× ahead. **Full width stays the exact
solver's default.** PCS only leads above about 5% pot (the first seconds), and its per-iteration cost tracks
the drawn share of the boards, so the loss is convergence per unit of work (1.6× the touches at 16 × 16,
2.4× at 8 × 8, 3.9× at 1 × 1 to 0.5% on S3). Larger draws are better on both spots: the best PCS is the
largest draw measured, and the limit of that trend is full width. Within PCS, the engine's DCFR beats linear
weighting on S3 (2.4× to 0.5%) and ties on S2: DCFR with the catch-up discount is the right default.

**S1 (reported).** Full width on one thread reaches 0.1% pot 760× sooner than ES on 16 threads; ES at 1e7
iterations is at 0.23-0.27% pot, inside the scope's V3 bound (≤ 0.8%).

**Recommendation for the HU postflop trainer.** Train heads-up postflop with the vector engine, not with
scalar ES: full width wherever one iteration is affordable (every single-flop subgame the exact engine solves
today, the T0-T3 references, "Solve this spot"), PCS where it is not: a tree whose full-width iteration is too
large per step, i.e. many flops below one root (the HU part of the blueprint, MC10, where a full-width
iteration would cover every flop), with the bucket-tied mode of MC11b supplying the abstraction. ES stays the
trainer for preflop and multiway (no change to MC4-MC10's plan there). What this does not settle: the
blueprint's HU postflop subtrees hang below an ES-trained preflop; joining a vector postflop trainer to it
(ranges at the flop roots instead of sampled hands) is a design question for MC10/MC11b (§7, question 1).
The measurement is on the lossless game; with buckets both methods shrink, but ES still samples one hand pair
and one runout per iteration where the vector trainer sums over them, so a gap of two orders of magnitude is
unlikely to close (not measured: MC11b would).
Two by-products: the ES epoch must scale with the table (§3.4), and full width on S1/S2 drifts up after about
1e5-1e6 iterations (f32 state; §3.1), harmless at the targets the engine is used for.

## 5. What a GPU PCS kernel would add (estimate)

From the measured hybrid CUDA backend (multiplatform.md §5: S3 32.8 ms per iteration against 154 ms on the
CPU, 4.7×; river boards resident on the GPU, upper streets on the CPU):

* A PCS iteration is the same work restricted to the drawn boards, so a GPU PCS step would cost about the drawn
  share of 32.8 ms plus a fixed cost per iteration: kernel launches per tree level and the host-device
  exchange of the drawn turns' reach and values (the hybrid's sync points do not shrink with the draw). 16 ×
  16 (11% of the river boards): about 3.6 ms of board work + 0.5-1 ms fixed ≈ 4-5 ms, 4× the CPU's 18.2 ms.
  8 × 8: about 1-1.5 ms, 3-4×. 1 × 1 and 4 × 4: one to sixteen 400-hand river boards cannot fill the GPU;
  launch latency dominates, ≤ 1.5×.
* Full width gets the same 4.7×, so the ranking of §4 does not move on single-flop spots: estimated 0.5% pot on
  S3 in about 4 s full width (measured 3.73 s, PLAN.md) against about 7-8 s for GPU PCS 16 × 16.
* The kernel pays off only where full width is not an option: many-flop HU trees with buckets (MC10 + MC11b),
  where the drawn flops' shards would be resident and the rest stay in host memory. Work: the PCS draw and
  catch-up discount ported to the device (per-instance stamps, the prefix-log tables), drawn-board task lists
  for the existing river kernels, and the bucketed gather/scatter of §3.9. Estimate **1.0-1.5 cycles** (the
  existing MC15 row), after MC11b; Metal the same, after CUDA.

## 6. Verification

* **Bitwise full width, S1-S3, box.** `solve` from main `4450fc5` and from this branch, default options, 16
  threads: identical exploitability (hex), state checksum and EVs on all three spots (logs `bits_*` on the
  box). Sampling off is the old code path.
* **PCS tests** (`tests/test_solver_pcs.cpp`, 7): every outcome drawn equals full width bit for bit (turn and
  two flop spots, three draw configurations, 21 iterations); default unchanged; thread-count independent and
  seed-reproducible; first iteration unbiased (400 seeds, largest deviation 2.16 standard errors); converges
  on a turn and a flop spot (0.33% / 0.21% pot at equal river work); river root unchanged, isomorphism and bad
  options refused; `iterate` does not allocate.
* **Adapter tests** (`tests/mccfr_hu/`, 4, executable `gs_mccfr_hu_tests`): the public tree is the instance
  tree; exact values and best responses equal the engine's within 2e-6 of the pot (river, turn, raked turn);
  sampled deals follow the chance model; ES trains (10.7% → 0.47% pot) and the engine's exploitability equals
  the core's NashConv / 2.
* **ctest.** macOS (M4 Pro, `macos` preset): all pass (54; the 2 schema validators skipped as on main). Box
  (`linux-clang-cuda`, CUDA tests included after checking `nvidia-smi`): 55/55 pass. Re-run on the final
  commit: macOS 54/54 (2 skipped), box 55/55 (2 skipped), CUDA included.

## 7. Open questions for the user

1. **The HU postflop trainer in the blueprint.** The A/B says vector beats scalar by 80-300× on exact HU
   postflop. Accept the recommendation (vector trainer for HU postflop: full width per subgame, PCS over many
   flops with MC11b's buckets; ES for preflop and multiway)? It changes MC10's HU part from ES over node ×
   bucket to a vector trainer below an ES preflop, which needs a design for passing preflop reach into it.
2. **MC15 (GPU PCS kernel)**: keep it as an option after MC11b (as rescoped in preflop_scope.md §8), or drop it
   given that single-flop solving gains nothing from it (§5)?
3. **PLO (PL14)**: the same harness applies (the adapter and PCS are game-agnostic below the hand list); run
   it when the PLO engine exists, or take this NLHE result as the decision for both?
4. **PCS in the product**: keep `ChanceSampling` as an engine option only (bench and tests), or expose it?
   This package exposes nothing in the GUI or CLI, since full width wins on every spot the product solves.

## 8. Merge notes

* Files: new `cmake/GsMccfrHu.cmake` (`include(GsMccfrHu)` in `CMakeLists.txt` after `GsMccfrRules`),
  `include/gpusolver/mccfr/hu_postflop_game.hpp`, `src/mccfr/hu_postflop_game.cpp`, `tests/mccfr_hu/`,
  `tests/test_solver_pcs.cpp` (in `tests/CMakeLists.txt`), `bench/pcs_es_ab.cpp` (+ two smoke tests in
  `bench/CMakeLists.txt`), `tools/mc15a/`; changed `include/gpusolver/solver_cpu.hpp` (`ChanceSampling`, a
  new `CpuSolverOptions` field), `src/core/cpu_engine.hpp` and `src/core/solver_cpu.cpp` (PCS paths; full
  width unchanged bit for bit).
* `gs_mccfr_hu` is a separate library because `gs_mccfr` sets `-ffp-contract=off` publicly; the engine keeps
  its own flags.
* Main has moved since the branch point (MC0b and U7 merged): `git merge-tree` with main at `fbb2515` is
  clean (no conflicts, `preflop_scope.md` included), and the merged tree builds and passes ctest on the box
  (54/54, the remaining schema validator skipped as on main, CUDA included).
* **M1a** (`mc/mc2t-equity-tables`, `mc/mc5-exact-refs`): no shared files expected (equity tables, push/fold
  references, `tools/pushfold_ref`); both add `include(...)` lines and test subdirectories next to MC3's in
  `CMakeLists.txt` / `tests/CMakeLists.txt`: trivial conflicts at most. Both may add rows to
  preflop_scope.md §8.
* **MC0b** (`mc/mc0b-format-v2`, merged into main): touches spot formats, CLI and session code, not the
  engine's training loop; the harness reads `.pfsref` headers, which MC0b did not change.
* `docs/design/preflop_scope.md`: §8 gains the MC15a row and MC15 is rescoped; §9.1 #13 records the result;
  §1.3, §3.9 and §7.8 point here. plo_scope.md (PL14) refers to MC15 and is not edited.
