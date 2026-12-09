# MC11b: T0, bucket-tied vector CFR in the exact heads-up engine, and the bucket ladder (2026-12-09)

Package MC11b of docs/design/preflop_scope.md (T0 of §5.6). Branch `wf/mc11b`. It follows MC9 (the gsabs card
abstraction, mc9.md), MC10 (the HU blueprint, mc10.md) and MC15a/b (public chance sampling and the multi-flop
game, mc15a.md, mc15b.md).

The question: how much does the card abstraction itself cost, apart from sampling noise? T0 answers it with no
sampling at all. The exact engine's full-width vector CFR runs with its regrets and average strategy *tied per
card bucket*, so the trained profile is the abstraction's own equilibrium (what the blueprint converges to with
unlimited samples). The engine's exact best response then measures that profile in the real game. Run for each
gsabs abstraction, this gives the *bucket ladder*: real-game exploitability against bucket count.

## 1. What was built

| Item | Result | Files |
|---|---|---|
| **T0 trainer** | `TiedTrainer`: bucket-tied DCFR over one or several spots (members) that share one `ActionTree`, behind a chance root with weights. The state is two f64 tables per (template node, bucket, action): regrets R and cumulative strategy C. The engines' arenas are scratch. Bucket maps come from a function (street, board, hands → bucket ids) or are given per member. Also: `exploitability` (the weighted sum of the members' exact exploitabilities), `average_strategy(node, bucket)`, stats and memory. | `include/gpusolver/solver_tied.hpp`, `src/core/solver_tied.cpp` |
| **Engine access** | `Solver::tied_access()` returns a `TiedAccess` (check / expand / traverse / contract / write_average), or nullptr if the backend cannot do this. `CpuEngine::train_traversal(p, factors)`: one training traversal with the given DCFR factors. The host operations are in `core/tied_ops.hpp`; each is deterministic for any thread count. | `include/gpusolver/solver.hpp`, `src/core/tied_ops.hpp`, `src/core/cpu_engine.hpp`, `src/core/solver_cpu.cpp` |
| **Hybrid backend** | `HybridSolver<Device>::tied_access()`. Zero-copy devices (Metal, HostDevice) work on the arena in place. Resident devices work through shard syncs (ResidentHostDevice; correct, slow), or through optional *tied hooks* (gpu_device.hpp): the device writes the table into its rows and sums its rows per bucket itself. | `src/hybrid/hybrid_solver_impl.hpp`, `src/hybrid/gpu_device.hpp`, `src/hybrid/river_program.hpp` (`TiedNode`), `include/gpusolver/solver_hybrid.hpp` |
| **CUDA hooks** | `CudaDevice::tied_set_buckets / tied_write / tied_contract`. Kernels: `tied_write` (table → rows of every device board) and `tied_contract` (one warp per (node, bucket) over the bucket's members, kept as a CSR; f64 sums with a fixed reduction tree, so the result is deterministic). Only the tables cross the bus. | `src/cuda/tied.cu`, `src/cuda/launch.h`, `src/cuda/cuda_device.{hpp,cpp}`, `cmake/GpusolverCuda.cmake` |
| **Flop sampling** | `TiedOptions::flops_per_iteration` = m: each iteration draws m flops in proportion to their weights (with replacement) and trains each at full width below the flop, with weight count/m (unbiased). `TiedOptions::resident` caps the number of engines kept built; the others are rebuilt when drawn (their rows are scratch, so a rebuild changes nothing). | `src/core/solver_tied.cpp` |
| **Bucket-ladder harness** | `bench/t0_ladder`. One rung per entry of `--abs`: a gsabs fingerprint or file; `rank` (synthetic made-hand classes); `identity` (one flop); or `exact` (the plain engine, the reference). Spot: K canonical flops or `--board`, ranges, pot and stack from a `.pfsref`, lean tree. Modes: full width over the flops, or `--flops-per-iter m`. Backend: cpu or hybrid. Output: CSV of exploitability (% pot, mbb) against time, iterations and flop traversals, plus one RESULT line per rung (bucket counts, table and host memory, phase times, peak RSS). Two smoke tests run in ctest. | `bench/t0_ladder.cpp`, `bench/canonical_flops.hpp` (shared with `pcs_multiflop`), `bench/CMakeLists.txt` |
| **Ladder presets** | `b10000` and `b20000` in gsabs build (same settings as b5000, k = 10,000 / 20,000 per street) | `src/abs/build.cpp`, `include/gpusolver/abs/build.hpp`, `tools/gsabs/main.cpp` |
| **Tests** | §4 | `tests/test_solver_tied.cpp`, `tests/hybrid_suite.hpp` (`tied_matches_cpu`), `tests/test_hybrid_host.cpp`, `tests/cuda/test_cuda_hybrid.cpp`, `tests/abs/test_abs.cpp` |

### 1.1 The algorithm as implemented

The engine's DCFR per (node, board, hand) becomes DCFR per (node, bucket). Each iteration, for p = 0 then p = 1
(alternating updates, as in the engine), the trainer does the following for every member flop f (or every drawn
one):

1. **expand.** Every regret row of the member's decision instances gets its bucket's regret:
   `row[a][h] = float(R[n, bucket(board, h), a])`. A hand the board blocks gets 0. Only stale rows are written:
   after p's traversal p's rows hold instantaneous regrets, and the other player's rows still hold the current
   R.
2. **traverse.** One training traversal of p with every DCFR factor 0. The engine's update
   `(r * 0 + cfv_a) - cfv` leaves exactly the instantaneous counterfactual regret in p's rows. The cfvs include
   the opponent's reach and the chance factors from the root. The regret matching inside the traversal is the
   engine's own, on float(R), so every hand plays its bucket's strategy.
3. **contract.** p's rows are summed per bucket in f64, times the member's weight, into an accumulator. The
   order is deterministic: 16 fixed board chunks per node, reduced in chunk order. With the hooks, the device's
   boards are summed by the device, then added after the host's boards.

Then **apply**, once per bucket:
- sigma = the engine's regret matching on float(R);
- `C = keep ? C * gamma_t + sigma : sigma`;
- `R = R * (R < 0 ? beta_t : alpha_t) + acc`.

The factors are `discount_factors(dcfr, t)`, the engine's own, including the average restart at powers of 4.
The average is unweighted, as in the engine. **Evaluation** writes C into the cumulative rows of every
instance (blocked hands get 1, which is harmless), and the engine's exact best response measures the result.

Identity buckets (`identity_tied_buckets`) make T0 the engine's DCFR with an f64 accumulator. Buckets tied only
across suit-isomorphic boards, with perfect recall of the card order, make it lossless.

### 1.2 Decisions and deviations

* **Unweighted average.** C sums sigma per iteration, as in the engine (and pfs), not reach-weighted. A bucket
  spans many boards, so it has no single reach to weight by. This is the same choice the engine makes.
* **f64 tables.** R, C and the accumulator are f64; the rows stay f32. Summing about 10^5 per-hand regrets into
  one bucket in f32 would lose the small ones.
* **Isomorphism is refused** (`use_isomorphism = false` is required). An isomorphic instance stands for several
  boards, and their hands can fall in different buckets. ChanceSampling, node locks and browse-only engines
  are refused too: `TiedAccess::check` throws `std::logic_error`.
* **Draws with replacement.** Flop f drawn c times out of m gets weight c/m, so E[c/m] = w_f. Every bucket is
  discounted every iteration. The state is per bucket, so there is no per-instance catch-up as in PCS
  (mc15a.md §1.1).
* **Flop memory is O(resident).** Bucket maps computed by the function are dropped with their engine and
  recomputed on rebuild. Maps given to the constructor are kept.
* **Metal: not built or tested.** The Mac is not for builds in this package. `HybridSolver<MetalDevice>` gets
  T0 through the generic zero-copy path, the same code that `HybridSolver<HostDevice>` tests bitwise. No
  Metal-specific code was written.

## 2. Correctness: what the tests show

**DCFR amplifies last-bit differences.** This holds for the engine against itself. Run the engine once, and
once more with every regret moved by one ulp after iteration 1:
- from iteration 3, the two runs differ by up to 100% per regret;
- at 60 iterations they reach 0.40% vs 0.46% pot on the turn spot and 0.20% vs 0.33% pot on the flop spot.

The mechanism: a regret that rounds to 0 in one run and stays at ±1e-9 in the other switches a hand between
uniform and pure play. This was measured with a throwaway test, not committed. So a T0 run cannot be compared
with the engine trajectory by trajectory. The tests compare the first iterations closely, and the convergence
after that:

| Test | Shows |
|---|---|
| `tied_identity_matches_the_engine` | Identity buckets on a turn spot (158,490 table entries) and a flop spot (1.9 M). Iteration 1: R and C equal the engine's rows bit for bit. Iteration 2: worst relative regret difference 1e-6. 60 iterations: the engine 0.401% / 0.196% pot, T0 0.548% / 0.227% (each within 2x of the other; the engine against itself one ulp apart gives 0.40 vs 0.46 / 0.20 vs 0.33). |
| `tied_isomorphic_buckets_are_lossless` | Monotone flop Ks7s2s. Perfect-recall canonical classes against the engine with suit isomorphism: 10.0 vs 10.8, 0.299 vs 0.353 and 0.0286 vs 0.0331% pot at 10 / 40 / 120 iterations. Lossless, and converges to the exact equilibrium. (The blueprint's [2,5] river index takes the five board cards as a set, so it also ties turn T + river R with turn R + river T. That is imperfect recall of the card order, and an abstraction.) |
| `tied_lossy_buckets_converge` | Rank classes tied across every board. The average strategy settles (the drift between checkpoints shrinks from 347 to 100), and the real-game exploitability plateaus at about 8% pot, far below the uniform profile's. |
| `tied_thread_count_independent` | 1 and 5 threads give the same tables bit for bit. |
| `tied_flop_sampling` | Three flops tied by rank. m = 2 on one flop equals full width bit for bit. Draw frequencies match the weights within 4 standard errors over 600 draws. Seed determinism. Full width (100 iterations) and one flop per iteration (300 draws) both converge, 37% → 11.6% / 11.5% pot. Per-member exploitability sums to the game's. |
| `tied_resident_cap_changes_nothing` | With one engine resident (rebuilt per flop), the tables equal those with all three resident, both full width and sampled. |
| `tied_refusals` | Isomorphism, ChanceSampling and locks are refused. Out-of-range ids, maps of the wrong shape and zero weights throw. |
| `hybrid_host_tied_is_cpu_bitwise` | HybridSolver<HostDevice> (zero-copy) and <ResidentHostDevice> (shard syncs), at gpu_fraction 0.5 and 1: tables and exploitability equal to T0 over CpuSolver bit for bit at 1, 2, 12 and 40 iterations. |
| `cuda_hybrid_tied_matches_cpu` | CUDA with hooks vs CPU. Iteration 1: regret tables within 5.6e-7 (normwise), exploitability within 2e-7 relative. Iteration 2: exploitability equal within 2e-7. At 40 iterations: 8.0 / 8.6% vs the CPU's 7.0% pot. The device's terminal sums round differently, then chaos sets in. Also checks that the hooks ran and no shard was synced to the device. |
| `cuda_hybrid_tied_hooks_match_generic_path` | The CUDA hooks against the generic shard-sync path on the same device: regrets within 3e-17 absolute, exploitability equal. This checks the kernels, the CSR, the offsets and the slot mapping. |
| `abs_ladder_presets` | b10000 / b20000: k per preset, the other settings as b5000. |

## 3. Indicative results (one flop, loaded box)

These were smoke runs, not measurements: the box ran the b20000 clustering build at the same time (load
30-65). The setup:
- S3 ranges, pot 55, stack 975, lean tree (flop 50%, turn and river 75%);
- the first canonical flop, 3cKcAd;
- CPU with 6 threads, 200 iterations;
- `runs/k1_200.txt` in the box dir.

| Rung | Buckets / street | Exploitability at 64 / 128 / 200 iterations (% pot) | mbb at 200 | Train s (200 it) |
|---|---|---|---|---|
| gsabs b500 (74ab45dd) | 500 | 12.6 / 13.1 / 13.0 | 717 | 24.8 |
| gsabs default (83302f47) | 1,000 | 10.8 / 10.7 / 10.7 | 589 | 24.9 |
| gsabs b2000 (21b94368) | 2,000 | 10.2 / 10.3 / 10.4 | 574 | 32.5 |
| gsabs b5000 (01ca6c30) | 5,000 | 8.26 / 8.53 / 8.51 | 468 | 30.5 |
| gsabs b10000 (2c287325) | 10,000 | 7.23 / 7.66 / 7.68 | 422 | 26.4 |
| rank classes (synthetic) | 1,024 | 28.4 / 29.0 / 28.6 | 1,573 | 28.5 |
| exact engine | (none) | 0.379 / 0.118 / 0.062 | 3.4 | 14.1 |

* **Plateaus.** Every abstraction plateaus by about 64 iterations. The plateau is the abstraction's cost on
  this flop: 13% pot at 500 buckets down to 7.7% at 10k. The step from 1k to 2k is small. The synthetic rank
  classes (no draws, no blockers) are far worse than gsabs at the same size.
* **Cost per iteration.** About 1.8x the exact engine's. On a T0 iteration (CPU):
  - expand: about 18% of the time;
  - contract: about 25%;
  - traverse: about 56%;
  - apply: under 1%.

  Expand and contract are bandwidth-bound passes over the rows: the next thing to fuse (§5).
* **GPU hybrid** (one short run, GPU idle): 31 ms per T0 iteration against about 125 ms on the loaded CPU. The
  1k plateau there was 10.8% pot, the same as the CPU's (`runs/k1_gpu_smoke.txt`).
* **Builds.** One S3 flop engine takes about 0.7 s to build and 0.8 GB of host memory, against about 35 ms per
  traversal. With many flops and a small resident cap, rebuilding dominates (§5).

## 4. Deferred runs (exact commands)

Run on the box with the timing lock (box-first-compute: `~/gpusolver/.measure.lock`), one run per config. The
directory is `~/gpusolver/wf/mc11b` (build: `cmake --preset linux-clang-cuda -S src -B build -G Ninja`, then
`cmake --build build -j6 --target t0_ladder`). Fingerprints in `~/gpusolver/mc9/abs`:

| Preset | k | Fingerprint |
|---|---|---|
| b500 | 500 | `74ab45dda0ac49fe7a01a9277d7658ba636d60c77874bd2e963d24b587d11070` |
| default | 1,000 | `83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3` |
| b2000 | 2,000 | `21b943685ccc4f56893648ca7395ae1d3883f47c2dc69481c07a15b604f7786c` |
| b5000 | 5,000 | `01ca6c30cce565b37d54d0fed0940de8485f00d5ea596d2d622426bd05b91f1b` |
| b10000 | 10,000 | `2c287325d0573030029aa24c57ca6c836cc84733b5fa8511787292d5479009ae` |
| b20000 | 20,000 | (being built on 2026-12-09; its fingerprint is the new `.gsabs` file in that dir) |

```sh
cd ~/gpusolver/wf/mc11b
L="74ab45dda0ac49fe7a01a9277d7658ba636d60c77874bd2e963d24b587d11070,83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3,21b943685ccc4f56893648ca7395ae1d3883f47c2dc69481c07a15b604f7786c,01ca6c30cce565b37d54d0fed0940de8485f00d5ea596d2d622426bd05b91f1b,2c287325d0573030029aa24c57ca6c836cc84733b5fa8511787292d5479009ae,<b20000 fingerprint>,exact"

# 1. The ladder on one flop, to the plateau (7 rungs x 600 s = 70 min).
flock ~/gpusolver/.measure.lock build/bench/t0_ladder --abs-dir ~/gpusolver/mc9/abs --abs "$L" \
  --flops 1 --threads 8 --seconds 600 --label k1 > runs/ladder_k1.txt

# 2. The ladder on 16 flops, full width (16 engines resident: about 13 GB; 7 x 1800 s = 3.5 h).
flock ~/gpusolver/.measure.lock build/bench/t0_ladder --abs-dir ~/gpusolver/mc9/abs --abs "$L" \
  --flops 16 --threads 8 --seconds 1800 --label k16-fw > runs/ladder_k16_fw.txt

# 3. Full width vs flop sampling on 16 flops (abstraction rungs only; m = 4, all resident, and m = 4 with 4
#    resident: the rebuild cost).
flock ~/gpusolver/.measure.lock build/bench/t0_ladder --abs-dir ~/gpusolver/mc9/abs --abs "${L%,exact}" \
  --flops 16 --flops-per-iter 4 --threads 8 --seconds 1800 --label k16-m4 > runs/ladder_k16_m4.txt
flock ~/gpusolver/.measure.lock build/bench/t0_ladder --abs-dir ~/gpusolver/mc9/abs --abs "${L%,exact}" \
  --flops 16 --flops-per-iter 4 --resident 4 --threads 8 --seconds 1800 --label k16-m4-r4 > runs/ladder_k16_m4_r4.txt

# 4. GPU hybrid (only when nvidia-smi shows the GPU idle): the one-flop ladder.
flock ~/gpusolver/.measure.lock build/bench/t0_ladder --backend hybrid --abs-dir ~/gpusolver/mc9/abs --abs "$L" \
  --flops 1 --threads 8 --seconds 300 --label k1-gpu > runs/ladder_k1_gpu.txt
```

Collect with `grep -h '^csv\|^RESULT' runs/ladder_*.txt`. The CSV columns are
`label,rung,backend,flops,m,iter,flop_traversals,train_s,expl_pct,expl_mbb`. `flop_traversals` counts
flop-iterations (both players' traversals of one flop) for every rung, the exact one included. In RESULT,
`builds` / `build_s` are training builds only; the evaluations' builds under `--resident` are `eval_builds` /
`eval_build_s`.

## 5. Open questions and next steps

* **Many flops.** The whole flop game (1,755 classes) at full width needs about 1.4 TB of engines, so it runs
  with flop sampling and a resident cap. A rebuild (0.7 s) costs about 20 traversals. The fix is a pool of
  engines that are re-targeted to a new flop in place: the tree, the layout shape and the buffers stay; the
  boards, hands and terminal tables change. Until then, use K ≤ about 50 resident flops.
* **Fusing expand / contract into the traversal.** They take about 40% of a T0 iteration on the CPU. A regret
  read through the bucket map (gather) and an update written through it (scatter-add) inside the engine's
  kernels would remove both passes. That needs engine kernel changes; T0 deliberately reuses the engine
  unmodified.
* **Lloyd / blocked-value questions from MC9.** Is the plateau ordering 1k ≈ 2k < 5k < 10k stable across
  flops? Do the gsabs blocked-combo values (kNoBucket) matter? Run 2 answers the first. Comparing a gsabs file
  with a variant (Lloyd iterations, sample sizes; `gsabs build --iters / --lloyd-sample`) answers the second.
  That needs new clustering builds, so it is not started here.
* **Weighted averaging.** A reach-weighted average per bucket (sum over boards of reach × sigma) would be closer
  to MCCFR's. The unweighted engine average was kept for the identity equivalence.
* **CUDA board memory.** The CUDA hooks keep, per player, the bucket id of every (device board, hand) and a CSR
  of the bucket members: about 8 bytes per (device board, hand) per player, about 20 MB for an S3 flop. It counts
  in `buffer_bytes()` but not against the memory budget.

## 6. Review fixes

* **`flop_traversals` units.** `TiedStats::flop_traversals` counted one per (player, flop), twice the exact
  rung's one per flop-iteration. It now counts flop-iterations (a flop drawn twice in one iteration is trained
  once and counts one), so the exact and T0 rungs of one CSV compare directly. Tested in
  `tied_evaluation_leaves_training_alone` and `tied_flop_sampling`.
* **Evaluation under a resident cap.** `exploitability()` used to acquire every member through the training
  LRU: the builds landed in `builds` / `build_s` and the evaluation changed which engines were resident at the
  next `iterate()`. Now resident engines are evaluated in place without touching the LRU order; the others are
  built one at a time in the least recently used engine's slot, which is rebuilt afterwards (the cap still
  holds). Those builds are `TiedStats::eval_builds` / `eval_build_s`. The rebuilt engine re-expands its rows at
  its next use (a small expand cost, no result change). Test `tied_evaluation_leaves_training_alone`: with one
  engine resident, a run that evaluates every 2 iterations has the same tables, training builds and resident
  memory as one that never evaluates.
* **Blocked hands in bucket maps.** The header said `make_tied_buckets` throws for a bucket on a blocked hand;
  the code sets such hands to `kNoTiedBucket` (bucket functions need not know about blockers). The header now
  says what the code does. Test `tied_bucket_map_blocked_hands`.
* **Apply pool threads.** `TiedOptions::num_threads` (default: the hardware threads) sizes the trainer's apply
  pool; `t0_ladder --threads` sets it with the engines' threads. `tied_thread_count_independent` runs 1 and 5.
* **Fractional draw weights.** `tied_flop_sampling` now also compares the first iteration of a draw of 4 that
  hits at least two flops (weights c/4 not equal to 1) against a full-width trainer over the drawn flops with
  those weights, bit for bit.
* **CUDA board memory** (§5): about 8 bytes per (device board, hand) per player, not 4.
