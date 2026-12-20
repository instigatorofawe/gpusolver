# gpusolver: background, design, and plan

Status: 2026-12-13. The PoC and M0-M6 are done (§0, §7). The exact HU postflop engine runs on
macOS and Linux (`cpu`, Metal hybrid, CUDA hybrid) with GPU best responses, and the v0.2 engine and GUI are complete
(iSolver in Slint, §9; docs/design/gui.md). Beyond this repo's first goal, the suite of §10 is complete across
its core tracks: NLHE preflop MCCFR with abstracted HU and 3-way postflop (preflop_scope.md), the exact 3-way
NLHE postflop engine (`mw3_postflop`, mw3.md) and 3-way blueprint flop projection/evaluation/GUI (bp3_flop.md),
one app for preflop and postflop (unified_app.md), and PLO (plo_scope.md: exact Omaha engine, PLO preflop and
card abstraction, PL10/PL11/PL14 streaming BR / HU blueprint / full-width trainer, and PL6x/PL7 PLO GUI in iSolver).
Windows (P5) is deprioritized. Current roadmap: end of §10. The sections below keep the original plan and research;
the design notes in docs/design/ record what was built.

## 0. Proof of concept (the first priority; done 2026-12-05)

**Show that we beat Desktop Postflop (its engine, b-inary/postflop-solver) on the same spots, and that the
GPU adds a measurable gain over our own CPU-only path.** Everything else (§9 GUI, §10 suite/database,
preflop/multiway, node locking, save/load, async API) is direction, deferred until the PoC is done.

PoC definition:
- **Spots**: the §3a SRP configs (small and large trees) with the same ranges, bet trees and thresholds as
  postflop-solver, on:
  - **a rainbow flop**: no suit isomorphism possible, so it is a like-for-like work comparison;
  - **QsJh2h**: two-tone. postflop-solver merges isomorphic turns/rivers; we must too (M1), or report the
    gap honestly.
- **Baseline**: postflop-solver built natively (`-C target-cpu=native`, 12 threads), fp32 and 16-bit
  compressed, with the best of the two reported.
- **Ours**: `cpu` (Eigen node ops + NEON terminal kernels, all cores) and `hybrid` (GPU-batched terminals
  overlapped with CPU node work).
- **Metric**: wall-clock time to 1% / 0.5% / 0.3% pot exploitability, plus ms/iteration and peak memory.
  Exploitability is computed by each solver's own best response, and our final EVs and strategies are
  cross-checked against postflop-solver's on the same spot.
- **Success**: `cpu` faster than postflop-solver, and `hybrid` meaningfully faster than `cpu`.

Shortest path: merge M1/M2 → minimal DCFR + best response on CPU (correctness on river/turn spots vs
postflop-solver EVs) → multithreaded `cpu` → `hybrid` with GPU terminals and turn-chunk pipelining →
PoC benchmark.

### PoC result (2026-12-05, reduced run: 1 run per contender, idle machine, AC power)

`tools/poc/run_poc.sh` on main 073ef6c; postflop-solver 9d1509f fp32 with custom-alloc on 12 threads (its
faster mode at this size); ours with isomorphism, 12 threads. The times are solve time to the first check at
or below each target; including setup changes the speedups by at most 0.03×.

| Spot | Target | postflop-solver | `cpu` | `hybrid` | cpu vs pfs | hybrid vs pfs | hybrid vs cpu |
|---|---|---:|---:|---:|---:|---:|---:|
| S3 QsJh2d | 1 / 0.5 / 0.3% | 12.2 / 17.8 / 27.1 s | 5.2 / 7.8 / 11.7 s | 4.5 / 6.4 / 9.9 s | 2.30–2.34× | 2.74–2.77× | 1.17–1.20× |
| S3 QsJh2h | 1 / 0.5 / 0.3% | 8.2 / 12.7 / 23.3 s | 3.5 / 5.6 / 8.5 s | 2.9 / 5.2 / 6.8 s | 2.29–2.75× | 2.45–3.41× | 1.07–1.24× |
| S4 QsJh2h | 1 / 0.5 / 0.3% | 112 / 205 / 239 s | 52.5 / 84.5 / 99.0 s | 38.7 / 69.6 / 74.7 s | 2.14–2.42× | 2.90–3.19× | 1.21–1.36× |

ms/iteration (pfs / cpu / hybrid): S3 QsJh2d 161 / 68.5 / 56.9; S3 QsJh2h 104.5 / 43.5 / 35.0; S4 QsJh2h
734 / 302 / 237. Peak memory is within ±8% of postflop-solver's. Root game values agree within 0.01% pot
across all three solvers, and iterations to each target agree. The one exception is S3 QsJh2h at 0.5%, where
hybrid needed 148 iterations against cpu's 129 (f32 trajectory noise; hybrid's time per iteration is still
1.24× faster). That cell is the only one below the driver's 1.10× hybrid-vs-cpu threshold.

**Verdict: both PoC criteria hold on every measured cell.**
- `cpu` beats Desktop Postflop's engine by **2.1–2.75×**, and `hybrid` by **2.45–3.4×**.
- `hybrid` is **1.07–1.36×** faster than `cpu`. The gain is larger on the large tree (1.21–1.36×), and it is
  limited mainly by CPU and GPU contention for the shared cache, memory fabric and power budget
  (docs/design/m6.md).
- Caveats:
  - single runs;
  - Spotlight indexing was using about one core at the start (load average about 3);
  - S4 on the rainbow flop was not re-run (M4's loaded measurement: cpu reached 1% in 102 s against pfs's
    164 s).
- Reports: results/poc_reduced_s3/ and results/poc_reduced_s4/ (gitignored).

### CUDA hybrid on the Linux box (2026-12-06; a different machine)

Not part of the PoC above and not comparable cell for cell: Ryzen 7 9700X (8 cores / 16 threads, Zen 5) with
an RTX 5070 (12 GiB, PCIe 5), Ubuntu 24.04, clang 18, CUDA 13.0. `bench/solve`, S3 QsJh2d, iso on, all 16
threads, the tuned CUDA defaults (GPU share 0.9 of the river boards, 8 parts). Three interleaved rounds each;
details in docs/design/mp_p4b_tuning.md §5.

| S3 QsJh2d | ms/iteration | to 1% | to 0.5% | to 0.3% pot |
|---|---:|---:|---:|---:|
| `cpu` (16 threads) | 154 | 11.97 s (77 it) | 17.65 s (114 it) | 26.24 s (170 it) |
| `hybrid` (CUDA) | 32.8 | 2.55 s (77 it) | 3.73 s (113 it) | 5.58 s (169 it) |
| hybrid vs cpu | 4.70× | 4.70× | 4.73× | 4.70× |

- **Best-response caveat (resolved on CUDA by GPU best response, 2026-12-06).** Before GPU best response,
  every exploitability check on CUDA copied the GPU-resident river storage back to the host (2.6 GB on S3,
  235–271 ms per check; cut to 157.8 ms by S2's per-half syncs, eng_followups.md §4), so with the PoC's 85
  checks wall time to 0.3% pot was 25.5 s (1.17× `cpu`) and 17.34 s (1.73× `cpu`) after per-half syncs.
  - **Done (eng_gpu_br.md):** CUDA evaluations (best response, `current_values`, `root_values`, `average_cfv`)
    now run on the resident river shards with zero shard bytes moved, paired with a power-law predicted check
    schedule (`CheckSchedule`, default `--check-rule predict`, skipping ~52% of checks across 17 trajectories /
    466 crossings with 0 late crossings — measured, not guaranteed). On S3 QsJh2d `hybrid`: a best response drops from 138–164 ms to **21.4–21.6 ms**
    (`cpu` 43 ms), ms/iteration is unchanged (32.85), wall time with checks to 1 / 0.5 / 0.3% pot drops from
    5.17 / 9.82 / 17.34 s to **2.89 / 4.31 / 6.40 s** (2.71×; **4.36×** `cpu`'s 27.91 s), and peak RSS drops
    from 2.06 GB to 0.78 GB (0.72 GiB). On S4 QsJh2h: best response 569 → **89 ms**, 0.3% pot with checks
    120.4 → **51.6 s** (2.33×), peak RSS 7.57 → 2.68 GiB. Metal evaluations stay on the CPU (zero-copy unified
    memory, bitwise unchanged; the predicted schedule still skips ~48 of 87 checks on S3). CUDA Graph replay
    stays a possible later follow-up.
- **Same-machine postflop-solver comparison on the Linux box (2026-12-06, docs/design/pfs_box.md).** Timed
  all three solvers on the box (16 threads, PoC method, median of 3 on S3, single run on S4; "best pfs" =
  faster of fp32 and 16-bit compressed per cell):

  | Spot (to 0.3% pot) | best pfs | `cpu` | `hybrid` (CUDA) | cpu vs pfs | hybrid vs pfs | hybrid vs cpu |
  |---|---:|---:|---:|---:|---:|---:|
  | S3 QsJh2d — solve only | 25.96 s (c16) | 26.15 s | 5.58 s | 0.99× | **4.65×** | 4.69× |
  | S3 QsJh2d — with checks | 37.34 s (c16, fine) | 27.85 s (predict) | 6.40 s (predict) | 1.34× | **5.84×** | 4.35× |
  | S3 QsJh2h — solve only | 18.27 s (c16) | 18.62 s | 4.06 s | 0.98× | **4.50×** | 4.59× |
  | S3 QsJh2h — with checks | 25.89 s (c16, fine) | 19.50 s (predict) | 4.61 s (predict) | 1.33× | **5.62×** | 4.23× |
  | S4 QsJh2h (1 run) — solve only | 245.7 s (fp32) | 212.9 s | 46.5 s | 1.15× | **5.29×** | 4.58× |
  | S4 QsJh2h (1 run) — with checks | 342.9 s (fp32, fine) | 223.9 s (predict) | 51.6 s (predict) | 1.53× | **6.65×** | 4.34× |

  Across 1 / 0.5 / 0.3% pot, CUDA `hybrid` beats pfs by **4.1–5.3×** in solve time and **4.6–6.7×** with
  checks. Root EVs agree within 0.0104% pot (≤ 0.0034% on S3 QsJh2d and S4).
- **x86 CPU finding (pfs_box.md §5; diagnosed in docs/design/eng_cpu_x86.md).** On the box our `cpu` path
  only ties pfs in solve time (0.98–1.01× on S3, 153.8 vs 151.8 ms/it on S3 QsJh2d; 0.85–1.16× on S4), whereas
  on the M4 Pro it was 2.1–2.75× faster. **Cause (measured, `eng/cpu-x86`, merged):** the `cpu` path is bound
  by DRAM bandwidth on the box: one S3 iteration moves 7.36 GB of regrets and cumulative strategies, 47.9 GB/s
  at 153.8 ms against a measured roof of about 48 GB/s for that read/write mix (the M4 Pro reaches 237 GB/s, so
  there the iteration is compute-bound). Build flags, the x86 kernels (AVX-512 / AVX2 vector code at W = 8) and
  threading are ruled out; the compute floor with the state in cache is 41 ms/it. The one result-preserving
  change, skipping the strategy rows of zero-reach hands in the opponent push, is bitwise identical and saves
  1.2–1.8% (eng_cpu_x86.md §6.1 has the new box numbers). The remaining lever is 16-bit storage (estimated
  ~1.9× on the box), which changes results: **user decision 2026-12-07: an opt-in option in a package after
  v0.2, f32 stays the default** (eng_cpu_x86.md §8 item 1). The tables above predate the change.
- **Other spots and discrete-GPU scaling.** The discrete GPU has no shared-SoC interference, so `hybrid` is
  ~1.7× faster than on the M4 Pro (32.8–33.0 vs 56.9 ms/it on S3 QsJh2d) and takes 90% of the river boards.
  Per-spot hybrid/cpu ratios on the box (solve only): S4 QsJh2h 4.47× (144.8 vs 647 ms/it; VRAM caps the GPU
  share at 0.865), S3 QsJh2h 4.52×, while the small turn tree S2 is slower on the hybrid (0.54×) because its
  arena fits in L3 cache. How the gain depends on VRAM and tree size is in multiplatform.md §5.7.

## 1. Goal

Build a heads-up no-limit hold'em **postflop** solver. Given a flop, turn, or river spot, both ranges, the pot, the
stacks, and a bet-size abstraction, it computes an approximate Nash equilibrium to a target exploitability
(for example 0.3% of the pot).

The research question: **on Apple Silicon, can Metal (GPU) and/or Accelerate (AMX/SME matrix units) beat a
well-optimized, all-cores CPU implementation in wall-clock time to a given exploitability?**

A GPU speedup only counts against a strong CPU baseline. So:

* the optimized CPU backend uses the same data layout, all cores, and NEON, and
* we time it against [b-inary/postflop-solver][pfs] on the same spots, so we know our baseline is
  competitive before we claim GPU wins.

Out of scope for now: preflop, multiway pots, card abstraction, node locking, GUI.

## 2. Background

### 2.1 The game

* The **public tree** has action nodes from the bet abstraction and chance nodes for the turn and river cards.
  Each public node holds per-hand vectors for both players (**vector-form CFR**), so one traversal updates all
  hands at once.
* Each player has up to 1326 hole-card combos. Each board removes some of them: 1081 remain with 5 board cards.
* Size: a flop tree with 2–3 bet sizes per street has a few hundred action nodes per street "template". Those
  are replicated across ~49 turn cards × ~48 river cards, which gives 10^5–10^6 public nodes. Each node stores
  values for ~10^2–10^3 hands per action, so the arrays hold 10^8–10^9 floats.

### 2.2 Algorithm

* **Discounted CFR** ([Brown & Sandholm 2019][dcfr]) with alternating updates, α = 1.5, β = 0, γ = 2.
  postflop-solver uses γ = 3 and resets the average strategy at powers of 4; we can try both.
* **Fold terminals.** One player's value is ±payoff × (opponent reach that does not conflict with the hand's
  cards). This is O(n) by inclusion–exclusion: `T − C[c1] − C[c2] + p[same combo]`, where `T` is total opponent
  reach and `C[c]` is the opponent reach that contains card `c`.
* **Showdown terminals.** O(n) *sorted sweep*. Hands are sorted by river rank and swept twice, once ascending
  for wins and once descending for losses. Each pass keeps a running total and 52 per-card running sums for card
  removal.
  The dense equivalent is `v = S · p` with `S_ij = sign(rank_i − rank_j) · [i, j share no card]`, which is a
  GEMM. The question is whether a matrix unit's higher throughput makes up for doing O(n²) work instead of O(n).
* **Chance nodes** sum their children with blocker masking. Suit isomorphism reduces the number of turn and
  river children.
* **Exploitability** is a best-response pass: the same traversal, taking the max over actions instead of the
  σ-weighted sum.

### 2.3 Prior art

| Work | Relevance |
|---|---|
| [b-inary/postflop-solver][pfs] (Rust, CPU, DCFR) | Best open-source CPU reference. Our correctness cross-check and performance yardstick. Uses isomorphic chance merging and optional 16-bit compression. Development suspended in Oct 2023. |
| [TexasSolver][texas] (C++, CPU) | Another open CPU solver, useful for config/feature parity. |
| DeepStack ([Moravčík et al. 2017][deepstack]) | GPU (Torch) re-solving. Showdown "terminal equity" computed as a **matrix multiply**: the dense-S approach. |
| ReBeL ([Brown et al. 2020][rebel]) | Vectorized CFR on subgames on GPU (PyTorch). |
| [Kim 2024, *GPU-Accelerated CFR*][kim] | CFR as sparse/dense matrix ops. Up to ~114× faster than OpenSpiel C++ on large games but slower on small ones, so batch width matters. |
| [Li & Huang 2026, *Real-Time Parallel CFR*][li] | CPU–GPU heterogeneous pipeline for real-time poker solving. |
| [Apple vs. Oranges (2025)][oranges] | M-series HPC study. On base M4: MPS ≈ 2.9 TFLOPS FP32 vs Accelerate ≈ 1.5 TFLOPS. |
| [OMPEval][omp] ([fork with CMake][ompfork]) | Fast 7-card hand evaluator. We depend on it (see 2.4). |

### 2.4 Where OMPEval fits

OMPEval evaluates about **1.8 G hands/s** (sequential) on this machine. We use it **at setup** to build
`rank[river_board][combo]` tables (uint16) and the per-board sort orders. A full flop solve needs about
1081 combos × ~2.3k runouts ≈ 2.5 M evaluations, which takes milliseconds.

The per-iteration showdown never calls the hand evaluator. It reads the precomputed ranks and sort order on the
CPU and on the GPU alike. So OMPEval makes tree construction cheap and simple. It does not change per-iteration
cost: that depends on the sweep or GEMM, which is the focus of M5.

We use only `omp::HandEvaluator`, pinned to commit `1c5f824` of the fork. It builds cleanly on arm64 using
its scalar paths. One of the fork's own tests fails (`EquityCalculator` "hand limit"); that is in code we
don't use.

## 3. Hardware facts (measured on this machine)

Apple M4 Pro: 8P + 4E CPU cores, 16-core GPU, 48 GB unified memory, about 38 GB recommended GPU working set.
Source: `build/bench/hw_probe`.

| Probe | Result |
|---|---|
| STREAM triad, CPU 1 / 2 / 4 / 8 / 12 threads | 127 / 186 / 189 / 204 / **211 GB/s** |
| STREAM triad, GPU | **226 GB/s** |
| CPU (8 thr) + GPU concurrently | 62 + 170 = **232 GB/s total** |
| Command buffer round trip (commit + wait) | ~108 µs |
| Serial dispatches inside one encoder | ~0.5 µs GPU, ~0.1 µs CPU encode, per dispatch |
| Dispatch granularity (16k nodes × 1024 hands) | per-node serial 9 GB/s, per-node concurrent 75 GB/s, batched 183–245 GB/s (see point 2 below) |
| Showdown, O(n) sweep, 1 core, scalar | n=256: 0.67 µs; n=512: 1.28 µs; n=1081: 2.64 µs per terminal |
| Showdown as GEMM, n=1081 (K=256 / 1024 terminals per board) | Accelerate 0.77 / 0.69 µs, MPS fp16 2.4 / 0.40 µs per terminal |
| Showdown as GEMM, n=256 (K=256) | Accelerate 0.074 µs, MPS fp16 0.074 µs per terminal |

The MPS numbers are noisy at these sizes; the GPU clock is still ramping up. M5 will redo them with warm-up.

What this means:

1. **CPU and GPU have about the same memory bandwidth.** Twelve CPU threads reach 93% of the GPU's bandwidth,
   and the two together barely exceed the GPU alone. Most of a CFR iteration streams regrets and strategy
   arrays, so for those parts the speedup ceiling is about **1.1×**. A hybrid split adds no bandwidth either.
   GPU wins therefore have to come from:
   * **terminal evaluation**, which is compute- and latency-bound on the CPU (serial sweep, card-removal
     lookups) and parallelizes well;
   * **reaching the roofline more easily**: simple GPU kernels hit peak bandwidth, while CPU code with irregular
     access usually doesn't;
   * **fewer bytes**: fp16/bf16/int16 storage. This helps the CPU equally, so we must apply it to both for a
     fair comparison.

   A realistic expectation is a modest end-to-end speedup, maybe 1.5–3×. M4–M6 will show whether that holds.
   "No meaningful speedup" is also an acceptable, publishable answer.
2. **Never synchronize inside an iteration, and make each dispatch cover many nodes.** The CPU can walk the
   tree and queue GPU work as it goes without blocking: encoding costs about 0.1 µs per dispatch. The problem
   is GPU utilization when each dispatch is one public node (about 1024 hands). Same total work (16k nodes ×
   1024 hands, triad):

   | Issue pattern | Dispatches | GPU time | Effective bandwidth |
   |---|---|---|---|
   | 1 per node, serial encoder | 16384 | 22.8 ms | 9 GB/s |
   | 1 per node, concurrent encoder | 16384 | 2.7 ms | 75 GB/s |
   | 1 per 64 nodes | 256 | 1.1 ms | 183 GB/s |
   | 1 for all nodes | 1 | 0.8 ms | 245 GB/s |

   So the CPU should walk the **template** tree (a few hundred nodes) and emit one dispatch per template node
   that covers all boards, or one per level. That is "queue as we traverse" at a granularity the GPU can use.
   A flop iteration then needs hundreds of dispatches, and encoding takes tens of µs.

   Fine-grained per-node dependencies do not pay off either. Concurrent encoders only have encoder-wide
   barriers (`memoryBarrierWithScope:`), not per-dependency edges. A node-level dependency graph therefore
   collapses to "all nodes at depth d, barrier, depth d+1", which is the level-synchronous schedule.

   The schedule is also **static**: vanilla CFR visits every node every iteration, and nothing the CPU sees
   during traversal changes what it dispatches. So it can be encoded once, into an indirect command buffer or
   a cached encode list, and replayed every iteration. Data-dependent pruning (regret-based pruning) would
   change that, so it is deferred.
3. **Dense-GEMM showdown is not a clear win.** At n = 1081 the GPU or AMX GEMM roughly matches a multicore
   O(n) sweep (2.64 µs ÷ ~10 cores ≈ 0.26 µs per terminal). For narrow ranges (n ≈ 256) the two are about equal.
   The more promising GPU approach is a **parallel sweep**: prefix sums over rank order, plus a short
   per-card scan of about 46 hands per card. Also worth trying is a **fused `simdgroup_matrix` kernel** that
   generates S tiles on the fly from ranks and card masks, so S never touches memory.
4. **Unified memory means zero-copy.** Tree arrays live in `MTLStorageModeShared` buffers, and the CPU reads
   results (exploitability, strategies) directly. Switching backends or running a hybrid needs no data
   movement.

5. **Unified memory is what makes the CPU+GPU split viable.** A hybrid iteration passes every terminal's
   opponent reach to the GPU and gets the terminal values back. For the small tree in §3a that is ~673k
   terminals × ~3.4 KB ≈ **2.3 GB per iteration**. Here it is zero-copy: the GPU reads what the CPU just
   wrote, often from the system-level cache. On a discrete GPU the same exchange crosses PCIe: ~90 ms at
   ~25 GB/s (PCIe 4.0 x16), against postflop-solver's 158 ms for the whole iteration. That would force
   the entire solve onto the GPU, and the whole tree into VRAM. Unified memory also gives ~38 GB of
   GPU-visible memory, against 8–24 GB of VRAM on typical consumer cards.
   The flip side: a high-end discrete GPU has 1–3.4 TB/s of its own bandwidth, versus 273 GB/s shared
   between CPU and GPU here. A fully GPU-resident solver on such a card would win on raw throughput; Apple
   Silicon's advantage is cheap cooperation, not bandwidth.

## 3a. Baseline: where postflop-solver spends its time (measured 2026-12-05)

postflop-solver `9d1509f`, built with `-C target-cpu=native`, rayon on 12 threads. It was profiled with
Instruments Time Profiler on a scratch copy where a few functions were marked `#[inline(never)]` so samples
can be attributed to phases; that changed timing by 0.3%. Tools and steps: `tools/pfs_baseline/`.

Spot: SRP BTN vs BB, 100bb, ranges of 372 (OOP) / 483 (IP) combos.

| Tree | Flop | Memory (f32) | ms/iter | Showdown | Fold | Regret matching | malloc/free | Other node ops |
|---|---|---|---|---|---|---|---|---|
| Large: flop 33/75% + 3x raise; turn/river 50/100% + 3x | QsJh2h | 11.9 GiB | 867 | 42.6% | 21.2% | 10.8% | ~5.5% | ~20% |
| Small: flop 33%, no raise; turn/river 75% + 3x | QsJh2h | 1.7 GiB | 158 | 40.2% | 19.6% | 11.8% | ~5.5% | ~23% |
| Small, monotone | 9s6s3s | 0.8 GiB | 80 | 41.4% | 20.5% | 10.4% | ~6% | ~22% |

* **Terminal evaluation is 60–64% of CPU time** on every tree and texture, so f ≈ 0.6 in the §3 model.
* **Per terminal**: the large tree evaluates 2.66M showdowns and 2.17M folds per iteration (both
  traversals), averaging 428 traverser hands each. That costs about **1.5 CPU-µs per showdown** and **0.9 CPU-µs
  per fold**. These are the numbers our terminal kernels must beat.
* **The solver is compute-bound, not bandwidth-bound.** Thread scaling is 1 / 4 / 8 / 12 threads →
  6290 / 1730 / 973 / 862 ms/iter, near-linear on the P-cores. With 16-bit compressed storage it runs at 905
  ms/iter, slightly *slower* than fp32: halving the bytes does not help. Effective bandwidth is only about
  30–40 GB/s, 15–20% of the roofline.
* **Allocation**: it allocates vectors at every node visit (`cfv_actions`, the strategy returned by
  `regret_matching`, and chance-node scratch). Its allocation-free `custom-alloc` path needs nightly Rust.
  That costs ~5.5% in malloc/free. Another ~4% (memmove/memset) is real copying and zeroing work.

Takeaway: the GPU's target is terminal evaluation, which is compute-bound, embarrassingly parallel across
terminals × boards, and most of the time. A hand-tuned CPU can also gain here (f32, NEON across terminals,
no allocation, and our scan formulation). So the fair comparison is our own optimized CPU path, not
postflop-solver.

## 3b. Terminal-evaluation study (M5, first pass, 2026-12-05)

`build/bench/terminal_bench`: the real QsJh2h ranges (372 / 483 hands), all 1,176 river boards × 64
terminals per board, in both traversal directions. Every variant is checked against the O(n²) reference;
max relative error ≤ 2e-6, except fp16 GEMM at 4e-4. "Machine" means all 12 CPU cores (GCD) or the whole
GPU. Three runs agree within ~5%; MPS varies by up to 2×.

| ns per terminal (machine) | Showdown | Fold |
|---|---|---|
| CPU f64 sweep / bins (postflop-solver style), 12 cores | 281–296 | 114–124 |
| postflop-solver in-solver (from §3a, ~11 cores busy) | ~135 | ~85 |
| CPU f32 scan, 1 terminal per pass | 163–184 | 72–76 |
| CPU f32 scan, NEON 8 terminals per pass (first pass) | 46–55 | 33–35 |
| **CPU f32 scan, tuned (8 lanes showdown, 16 lanes fold; kernels branch, shared machine)** | **33** | **27** |
| CPU f32 scan, tuned, reach/out rows cache-resident (`--hot-rows`) | 25.5 | 16 |
| GPU scan, first version (1 / 4 terminals per threadgroup) | 54–57 / 46–48 | 43–45 / 26 |
| **GPU scan, tuned (4 terminals per threadgroup; 512 threads showdown, 64 fold)** | **27–28** | **20–22** |
| MPS batched GEMM fp32 / fp16 | 80–234 / 66–83 | – |
| Accelerate sgemm (1 board per core / BLAS threads) | 167 / 496 | – |

* **The prefix-scan formulation is the right algorithm on both CPU and GPU.** With SIMD lanes spanning
  terminals on the same board, the CPU version is ~6× faster than the f64 sweep and ~3× faster than
  postflop-solver's in-solver cost.
* **Dense GEMM is dropped.** It is slower than the scan on both Accelerate and MPS, and fp16 loses
  precision. No `accel` backend.
* **The GPU's lead on terminals is now ~1.2×.** The first GPU tuning pass made it ~1.7× faster than the
  12-core NEON CPU (showdown 27.6 vs 47 ns, fold 21 vs 33 ns). The CPU kernels were then tuned too
  (docs/design/kernels.md), reaching 33 / 27 ns streaming. **So the hybrid's gain has to come mainly from
  overlap**: GPU terminals run concurrently with CPU node work (~40% of the time), rather than the GPU
  outrunning the CPU on terminals. GPU tuning steps and their effect on showdown, in ns per terminal:
  - shared-memory array sized to the range, gather fused into the scan, lane count and threadgroup size
    swept: 47 → 32;
  - power-of-two sections: ~0 (it did not matter at 4 lanes);
  - staging reach rows in threadgroup memory: worse (32 → 40–48; costs occupancy). Reverted;
  - in-place fix-up pass instead of an offset lookup per access: 32 → 27.6.

  Ablation of the tuned showdown kernel (ns per terminal): output phase ~12, reach gather ~6, launch, scan
  and barriers ~10. Two levers remain:
  - **reach layout**: if the reach of the 4 terminals sharing a threadgroup were interleaved
    (`[board][hand][lane]`), each gather would be one float4 load instead of 4 scattered loads, saving up
    to ~6 ns;
  - **output-phase occupancy**: only 372 of 512 threads have a hand to process.

  The bandwidth floor is ~15 ns (~3.4 KB moved per terminal at ~220 GB/s).
* **Overlap is still the bigger win.** While the GPU evaluates terminals, the CPU does the node math.
  Terminals are ~60% of the work, so perfect overlap gives up to ~2.5× over CPU-only, plus the GPU's
  per-terminal advantage. Both sides use well under the 232 GB/s combined bandwidth.
* **The CPU kernels have not had the same tuning effort.** For example: prefetching, no output scatter
  across 8 rows, the same interleaved reach layout. The CPU-vs-GPU ratio should be re-checked once both
  get it.
* Caveat: reach vectors in a real solve are sparser than our synthetic ones (regret matching produces
  exact zeros). The sweep's zero-skip benefits from that; the scan does not. We will re-measure in-solver.

## 4. Architecture

### 4.1 Data layout: street templates × boards

Under a chance node, the action subtree is the same for every dealt card. Pot and stack sizes depend on the
betting history, not on the card. So we store each street's action tree once, as a **template**, with a
**board batch dimension**:

```
regret / strategy / cum_strategy : [template_node][board][action][hand]   (hand innermost, padded to 32)
reach / cfv scratch              : [template_node][board][hand]
rank tables                      : [river_board][hand]  (+ sort order, per-card lists)
```

* Each kernel processes one depth level of one template across **all boards** and all nodes at that depth.
  That gives huge parallel width on the turn and river, which is exactly what the GPU needs (Kim 2024: GPU
  CFR loses on narrow games).
* Each player has one fixed combo list for the whole solve (from the root range). Combos that a board
  blocks are masked to zero. This wastes at most ~15% versus compacting per board, and keeps indexing trivial
  on both CPU and GPU.
* **The optimized CPU backend uses the same layout.** Then the comparison measures the execution engine, not
  differences in data structures.
* Suit isomorphism (merging equivalent turn/river cards) is designed in but implemented later (M7). It needs a
  hand-permutation map at chance nodes.
* Runouts after an all-in become a "multi-runout showdown" terminal: equity over the remaining cards, with no
  action template below it.

### 4.2 CPU side: Eigen, static sizes, no allocation during the solve

* **Arena allocation**: every per-node array (regrets, cumulative strategy, and reach/cfv scratch) is allocated
  once, when the tree is built, in `MTLStorageModeShared` memory so the GPU can see it. The solve loop never
  allocates. Reach and cfv share one buffer per node: once a node's reach has been consumed (by its children
  or its terminal evaluation), the bottom-up pass overwrites it with the node's counterfactual values.
* **Eigen for node math**: regret matching, reach × strategy, Σσ·cfv, DCFR regret and strategy updates. These
  use `Eigen::Map<Array…, Aligned64>` views over arena memory (vectorized with NEON, expression templates
  fuse the loops, and nothing is allocated).
* **Static sizes wherever possible**: compile-time capacities, e.g. `kMaxHands = 1326` padded to a multiple of
  16, `kMaxActions`, 52-entry card tables, and fixed-capacity per-thread scratch (`std::array` /
  `Eigen::Array<float, Dynamic, 1, 0, kMaxHands, 1>`). Runtime sizes (the actual range size and action count)
  only select a prefix.
* **Hand-written kernels for gather/scan work**: terminal evaluation (sorted sweep or prefix-scan formulation)
  is gather-heavy and doesn't map onto Eigen. It uses plain C++ with clang vector types (NEON). Lanes run
  across terminals that share a board, so the gather indices are the same in every lane.

### 4.3 GPU side: batched across nodes, only where it pays

The GPU does not run the whole iteration by default. It takes **batches of work that profiling shows it does
better**: first terminal evaluation, then other stages only if measured to win.

* **One dispatch covers many nodes**: all fold or showdown terminals × all boards in a chunk of the tree, so
  thousands of (terminal, board) items, as measured in §3 point 2.
* **Unified memory**: the CPU writes terminal reach vectors into shared buffers, the GPU writes terminal cfvs
  back in place, nothing is copied. Synchronization uses `MTLSharedEvent` or completion handlers per batch,
  never per node.
* **Overlapping CPU and GPU**: within one traversal, the subtrees under different turn cards are independent.
  Chunk the tree by turn card (or a group of turn cards) and pipeline the chunks: the CPU runs the top-down
  pass for chunk i+1 and the bottom-up pass for chunk i−1 while the GPU evaluates chunk i's terminals. The
  CPU then never waits for the GPU, provided GPU batch time ≤ CPU work per chunk.
* Turn-street and flop-street terminals (folds, early all-ins) are few. They can stay on the CPU if batching
  them isn't worth it.

An iteration for traverser p (alternating updates):

1. **Top-down (CPU, Eigen)**: regret matching → σ, then reach propagation. Chance nodes apply blocker masks.
2. **Terminals (GPU batch, or CPU)**: fold and showdown cfvs for every terminal × board in the chunk.
3. **Bottom-up (CPU, Eigen)**: aggregate cfvs; at p's nodes update regrets (DCFR discount) and the cumulative
   strategy.

fp32 throughout at first. Reduced-precision storage is deferred until something is actually bandwidth-bound
(the baseline shows postflop-solver isn't).

### 4.3a Backends

| Backend | Purpose |
|---|---|
| `cpu_ref` | Recursive, scalar, simple; per-thread depth-indexed scratch preallocated. Correctness oracle for small spots. |
| `cpu` | Optimized CPU-only solver (Eigen node ops, NEON terminal kernels, all cores). **The baseline.** |
| `hybrid` | `cpu` with GPU-batched terminal evaluation (and later any other stage that measures faster), pipelined by chunk. **The main target.** |
| `metal_full` | Optional experiment: the whole iteration on GPU (level-synchronous kernels). Only if `hybrid` profiles show the CPU-side node ops dominating. |
| `accel` | Experiment: GEMM-based showdown via Accelerate (AMX/SME); kept only if the M5 study shows a win. |

All backends sit behind one interface: `iterate(n)`, `exploitability()`, `strategy(node)`, `ev(node)`.
Because a GUI is planned (§9), that interface must also support:
- an asynchronous solve with progress reporting (iteration count, exploitability, ETA) and pause, resume and cancel;
- thread-safe read-only queries at any node while solving or after: strategy, EV and equity per hand, plus
  aggregates by hand class;
- node locking;
- save and load.

### 4.4 Repository layout

The original layout; the current one (hybrid, CUDA, platform, API, app core, GUI) is in README.md "Layout".

```
include/gpusolver/   public C++ headers (platform-neutral)
src/core/            cards, ranges, rank tables, tree builder, CPU solvers
src/metal/           Metal host code (Objective-C++), shaders/ (*.metal, embedded into the binary)
cmake/               build helpers (Metal shader compile + embed)
tests/               unit tests (self-contained harness, CTest)
bench/               hardware probe, micro-benchmarks, end-to-end benchmark spots
docs/                this plan, results
```

## 5. Validation

* **Primitives**: combo indexing, range parsing, and rank tables compared against brute force. The showdown
  sweep compared against the naive O(n²) sum on random ranges and boards, ties included.
* **Solver**: on small river spots exploitability → 0, and EVs match closed-form or [postflop-solver][pfs]
  results on the same config.
* **Backend equivalence**:
  - `cpu_ref` with `f64_terminals` is **bit-identical to postflop-solver**: every strategy at every node on
    S1 and S2 (docs/design/m3.md).
  - In f32, regret matching's discontinuity at zero amplifies one-ulp differences, so trajectories diverge
    after ~15 iterations while converging at the same rate. Faster backends (`cpu`, `hybrid`) must therefore
    match `cpu_ref` within 1e-4 relative on the first few iterations, and on any fixed profile (best
    response, EVs). Beyond that they are compared on converged values and time to a target
    exploitability, not on per-iteration state.
* **Exploitability is the ground truth** for every performance claim: we compare time to a target
  exploitability, not just ms per iteration.

## 6. Benchmark methodology

* **Spots**: S1 river (small ranges), S2 turn, S3 flop SRP 100bb BTN vs BB (2 sizes per street plus all-in,
  1 raise size), S4 flop 3-bet pot.
* **Metrics**: ms/iteration; time to 1% / 0.5% / 0.3% pot exploitability; peak memory; achieved GB/s
  (bytes model ÷ time) as a % of the measured roofline in §3. `bench/solve` reports peak memory as
  `peak_rss_bytes` (on Linux correct only since S2's engine follow-ups; before, it was 1024× too small), and
  `--bits` prints exploitabilities, root values and an arena hash in a form that compares two builds bitwise.
* **Configurations**: cpu 1 thread, cpu 8 (P-cores), cpu 12, accel, metal, hybrid, and postflop-solver on the
  same spot.
* **Procedure (updated 2026-12-06/07, user decision):** **one run per configuration by default** (after
  warm-up, on AC power). Report sustained throughput, not burst (watch thermals on long runs). Use repeated or
  interleaved runs (e.g. 3 rounds as in poc_bench.md) only when a result is close to a decision threshold, when
  a number fails or looks disturbed, or when a regression is suspected. (The original plan wrote "≥ 5 runs,
  report the median".)

## 7. Milestones

| # | Milestone | Exit criteria |
|---|---|---|
| M0 | Repo, CMake, Metal embed pipeline, OMPEval, Eigen, hardware probe, postflop-solver baseline profile | ✅ builds; tests pass; §3, §3a numbers |
| M1 | **✅ done (docs/design/m1.md)** Poker primitives: cards/combos (1326 indexing), range parser (weights, Pio-style syntax), boards, rank tables via OMPEval, suit-isomorphism utilities | Brute-force-checked tests |
| M2 | **✅ done (docs/design/m2.md); node counts match postflop-solver exactly** Game tree: config (pot, stacks, bet/raise sizes per street, all-in threshold, raise cap), builder producing templates × boards, memory estimator | Node counts match hand-computed / postflop-solver configs |
| M3 | **✅ done (docs/design/m3.md; semantics independently audited in docs/design/pfs_semantics.md)** `cpu_ref`: DCFR + best response, river → turn → flop | Exploitability → 0 on S1; EVs match postflop-solver on S1/S2 |
| M5 | **Terminal-evaluation study (pulled forward; done, §3b; GPU and CPU kernels tuned, docs/design/kernels.md)**: f64 sweep (postflop-solver style), f32 prefix-scan formulation (scalar and NEON across terminals), GPU batched scan kernel, GEMM (Accelerate / MPS) | Per-terminal cost table on the real ranges; decision for CPU and GPU paths |
| M4 | **✅ done (docs/design/m4.md, threading.md): ~2.3–2.4× faster per iteration than postflop-solver at 12 threads** `cpu`: optimized backend (Eigen node ops, M5 terminal kernels, arena allocation) | Faster than postflop-solver on S3; profile breakdown |
| M6 | **✅ done (docs/design/m6.md): the GPU solves whole river subtrees for ~35% of river boards while the CPU solves the rest; ~16–22% faster than `cpu` on S3. The terminal-only pipeline (gpu_pipeline.md) is not used by the solver** `hybrid`: originally GPU-batched terminal evaluation, pipelined by turn-card chunks | Matches `cpu` within tolerance; S1–S4 time-to-exploitability vs `cpu` |
| M7 | Optimization: move further stages to GPU only where measured faster; isomorphism; reduced precision if bandwidth-bound; optional `metal_full` | Time-to-exploitability table, CPU vs hybrid |
| M8 | **✅ done (the `isolver` CLI, multiplatform.md P2; gs.sol saves and Full saves, v02_e7b.md, v02_e7c.md)** Usability: CLI with JSON config, strategy dump/query, save/load solved trees, scriptable command interface | — |
| M9 | **✅ v0.1 and v0.2 done (gui.md)** Native GUI emulating PioSolver's UX (§9) | Range/tree/board setup, live solve, strategy browser on par with PioSolver's core workflow |

Follow-ups recorded at the M1/M2 merge (not blocking the PoC unless noted):
- **GPU kernels need a per-row board index (needed for M6 with isomorphism).** River rows are runouts
  (1,429 on QsJh2h) but static tables are unique boards (799). The kernels currently use
  `board_offset + row`, so either build tables per runout (57 MB instead of 28 MB) or read
  `RiverBoardSet::runout_board` in the kernel (one extra load).
- **Fold rows.** The fold kernel cannot run in place because it reads `reach[same_hand]` while writing,
  so river folds keep 2 rows. Staging that read in threadgroup memory would save 0.8 GiB at chunk 4 /
  ring 3.
- **Shared types are still 2-player.** `isomorphism.hpp` and `ChanceProvider` use `std::array<…, 2>` hand
  lists. Generalize to N players when the suite work starts (§10); not needed for the PoC.
- **Memory parity.** postflop-solver's own report is 11.87 GiB for the large QsJh2h tree. Ours,
  estimated with isomorphism, chunk 4 / ring 3, is 14.65 GiB in fp32 and 8.92 GiB in 16-bit. The
  difference is our stored per-node scratch.

## 8. Risks and open questions

* **Bandwidth parity** (§3) caps the gain on the memory-bound phases. If the CPU backend gets close to the
  roofline, the GPU advantage may be small. That is still a valid result.
* **Memory**: flop trees with wide ranges and many sizes can exceed 10 GB in fp32. Compressed storage is
  probably required for S3/S4 in any case.
* **Reduced precision with DCFR discounting**: fp16 regrets can lose information. postflop-solver uses int16
  with a per-node scale. We need to check the effect on convergence, not just speed.
* **Isomorphism on GPU**: hand permutations at chance nodes add gather indirection.
* **Thermals**: sustained combined CPU+GPU load may throttle, so measure sustained performance.
* **MPS limits**: MPS only helps with GEMM-shaped work. Most of the solver will be custom Metal kernels.

[pfs]: https://github.com/b-inary/postflop-solver
[texas]: https://github.com/bupticybee/TexasSolver
[dcfr]: https://arxiv.org/abs/1809.04040
[deepstack]: https://www.science.org/doi/10.1126/science.aam6960
[rebel]: https://arxiv.org/abs/2007.13544
[kim]: https://arxiv.org/abs/2408.14778
[li]: https://arxiv.org/abs/2605.19928
[oranges]: https://arxiv.org/abs/2502.05317
[omp]: https://github.com/zekyll/OMPEval
[ompfork]: https://github.com/instigatorofawe/OMPEval

## 9. Long-term: native GUI emulating PioSolver

Designed in docs/design/gui.md, research in docs/design/gui_research/. **Toolkit decided (2026-12-05): Slint**
(C++ API) on macOS, Linux and later Windows (gui.md "Revision 3"); the SwiftUI prototype was retired. The
toolkit list below is the original plan. **Layout and IP rules (user, 2026-12-07):** the screens follow
PioSolver's layouts for familiarity (docs/design/ui_layout_plan.md: Browser first, Pio's 3.3+ three-column
Browser, the tree-building tab in Pio's order; gui.md decisions 16–17). We replicate structure, workflow,
control placement and short labels; longer option text, help and docs are our own words; no Pio names, logos,
icons, card art or screenshots in the repository, docs or app, except that design notes may cite Pio as the
reference product (gui.md decision 17, ui_layout_plan.md §1.2).

Goal: a native desktop GUI that follows **PioSolver's UX as closely as possible**, since that is the gold
standard serious players already know. We emulate its workflows, layout conventions and interaction model,
not its branding or assets.

**Toolkit (to decide later):**
- **Slint**: the first candidate. It has a C++ API and a declarative `.slint` markup, GPU-rendered, and is
  cross-platform. Its build needs a Rust toolchain, which we already have.
- **SwiftUI/AppKit**: alternatives if a fully Mac-native feel matters more. Swift↔C++ interop makes the core
  directly callable.
- **Dear ImGui**: for a quick internal tool.

The GUI must sit on the core's public API only, so the toolkit can be chosen and swapped independently.

**PioSolver-like features to plan for:**
- **Setup**: range editor (13×13 grid with per-combo weights, paste and export in standard range text);
  board input; tree builder with bet and raise sizes per street and player, donk sizes, all-in thresholds,
  and a preview of tree size and memory.
- **Solving**: run, pause and stop, with live exploitability (% pot), iterations and memory, and an accuracy
  target.
- **Results browser**:
  - navigate the game tree by action sequence and turn/river cards;
  - strategy grid (13×13 colored by action frequencies) with per-combo drill-down;
  - EV, equity and EQR views;
  - range-vs-range comparison;
  - filters by hand class and blockers.
- **Analysis**: node locking (set or lock a strategy at a node, then re-solve); aggregated reports over many
  flops (batch solves).
- **Automation**: a scriptable text command interface for the engine, in the spirit of PioSolver's UPI. The
  GUI and batch scripts drive the same engine through it.

**Implications for the engine now:**
- keep the core UI-agnostic, with the asynchronous, queryable API in §4.3a;
- design node locking into the regret/strategy layout (per-node lock masks);
- give solved trees a stable serialization format;
- keep strategy readout cheap: unified memory lets the GUI read results directly from the arena.

## 10. Long-term: part of a larger suite

This repo's exact HU postflop engine is **one engine in a larger suite**:

| Part | Approach | Notes |
|---|---|---|
| HU postflop engine (this repo today) | Exact vector-form DCFR, CPU + Metal | Highest accuracy for single spots; Pio-like solve UI (§9) |
| Multiway postflop engine | Monte Carlo CFR (sampled), likely with some abstraction | 3+ players: terminal evaluation is no longer a 2-player prefix scan; needs its own math and kernels |
| Preflop engine | MCCFR, with card/action abstraction or postflop approximations | Full-game or preflop-only with postflop value estimates; HU and multiway |
| Solution database | Common schema for every engine's output | Spot definition, tree, per-node strategies/EVs/equities, provenance |
| Study browser | GTO-Wizard-style interface over the database | Preflop charts → click into postflop spots, aggregate reports, drill-down |
| Batch pipeline | Job runner that fills the database | Many spots × configs, deterministic and versioned |

**Implications for what we build now:**
- **Shared poker core, independent of player count**: cards, combo indexing, range parsing, hand evaluation
  (OMPEval), board/runout enumeration and suit isomorphism. Nothing in it should assume two players, so it
  can later become its own library used by every engine. HU-specific pieces (2-player terminal scan kernels,
  `RiverTerminalIndex`, vector-form DCFR) stay inside the HU engine.
- **Done (E14, 2026-12-06, docs/design/e14_canon.md): Waugh-style canonicalizer** (`src/canon/`). Multi-round
  `RoundIndexer` giving canonical form, dense index and suit permutation (verified exhaustively on `[3]`
  1,755 flops, `[4]` 16,432, `[3,1]` 63,193, `[5]` 134,459, `[3,1,1]` 2,554,656, `[2]` 169, `[2,3]`
  1,286,792, `[6]` 962,988, and against Burnside on all 18 PLO4/5/6 specs), 1,755-flop multiplicity weights,
  board-set texture tags and street-transition tags, and `spot_key` v2 (`gs::api::spot_key_v2`; v1 untouched; since
  MC0b both are replaced by spot key version 3, `gs::api::spot_key_v3`).
  M1's chance isomorphism was tested for agreement (`e14_canon.md §2.3`) and not re-expressed through it
  (optional; M1's setup cost is under 1 ms per solve).
- **Spot and tree description as data**: game format, positions, stacks, pot, rake, board, ranges and bet
  tree in a serializable, engine-neutral form. The same description drives solving, database keys and the
  browser.
- **Save/load = export to the common solution schema.** Plan for:
  - canonical action-path node IDs;
  - per-combo strategies, EVs and equities, compressed (8–16-bit);
  - provenance (engine, version, config, exploitability);
  - flop canonicalization (1,755 strategically distinct flops) so aggregate reports and lookups work across
    suit-isomorphic boards.
- **Common engine interface**: submit a job, report progress, query, export. That way the batch pipeline
  and both UIs can drive any engine.
- **MCCFR algorithm choice for the multiway and preflop engines:**
  - **Baseline: external-sampling MCCFR** (Lanctot et al. 2009), with Pluribus-style linear/discounted
    weighting and negative-regret pruning.
  - **Where it fits the GPU path (HU preflop): public chance sampling** (Johanson et al. 2012). It samples
    only public board cards and keeps per-hand vectors, which reuses this engine's vector-form, batched
    terminal machinery.
  - **Later experiments**: variance-reduced MCCFR (baselines) and ESCHER.
- **Preflop complexity caps as tree rules**: preflop trees are bounded by explicit constraints, the main one
  being that **once a pot is 3-way or larger preflop, the only actions are all-in or fold**. Consequences:
  - multiway preflop branches end in folds or all-in showdowns, which are pure equity calculations (exact
    enumeration or sampled runouts in MCCFR), so there is no multiway postflop play inside preflop solves;
  - only heads-up pots continue postflop, valued either by this exact HU engine (precomputed or from the
    database) or by cheaper approximations (equity-realization models, abstracted postflop) for large sweeps;
  - the multiway *postflop* engine becomes an optional tool for specific multiway spots, not a dependency
    of preflop solving;
  - the spot/tree description therefore needs a **rule layer**: allowed actions as a function of state
    (players in pot, raise level, position, effective stack), raise caps, limp permissions, and per-position
    size lists. These are not hard-coded in any engine.
- **Next engine after the current GUI waves (plan item, 2026-12-06): Monte Carlo CFR for preflop.** A
  plausible next step once the S-waves are done, not scheduled. Validation targets: this repository's exact
  HU engine on postflop spots, and the user's existing push/fold solvers (`~/projects/portfolio`: `pushfold/`,
  `lookups/`) on push/fold preflop games, where exact answers exist.
- **Database technology (decided in W1 / implemented in E7b, 2026-12-06):** SQLite 3.54.1 amalgamation
  fetched from source (`cmake/GpusolverSqlite.cmake`, public domain) for the rebuildable library index
  (`schemas/gs.index.v1.sql`, `src/store/`, `gs::api::Store`), with `.isol` solution files (`gs.sol/1`; `gs.sol/2` since MC0b) as the
  source of truth.

### Landings of 2026-12-06/07 (history)

Recorded at the time (since S2); the current roadmap follows.
- **GPU best response + predicted check schedule** (`docs/design/eng_gpu_br.md`): done (CUDA resident-shard
  evaluations, `CheckSchedule`, `bench/solve` and `JobCore`). CUDA Graph replay stays a possible follow-up.
- **E14 canonicalizer, 1,755-flop weights, textures, `spot_key` v2** (`docs/design/e14_canon.md`): done.
- **Metal runtime-shader fallback fix**: done (guarded duplicate definitions across `.metal` sources;
  `GPUSOLVER_METAL_RUNTIME_SHADERS=ON` option to test the fallback).
- **S3a** (`docs/design/gui_s3a.md`): done (error paths, About box with verbatim third-party notices, portable
  macOS/Linux packages with ad-hoc signing + `notarize.sh`, CI packaging, `slint_timer_bug.md`).
- **v0.2 engine wave A** (`docs/design/v02_wave_a.md`): done and integrated — W1 contracts (`v02_w1.md`), E6
  hand categories (`v02_e6.md`), E9 runouts / outline / line frequency (`v02_e9.md`), E7b Full saves,
  continuing, optional sections, browse-only open and SQLite `Store` (`v02_e7b.md`).
- **Linux box postflop-solver comparison** (`docs/design/pfs_box.md`): done.
- **v0.2 engine wave B** (`docs/design/v02_wave_b.md`): done and integrated — E7c (Full saves continue on
  `cpu` or `hybrid`, bitwise on the same backend and board split; `Solution::save` for Save As; typed build
  errors through `Progress::error`; queries answered before the exploitability check), E8 (`TreeEdit` ops,
  `describe_tree`, canonical edits in `spot_key`, stored-tree load; `tree_editing` true), E2b (`kMatchups` and
  real frequency, EQR fields, automatic in-run value refresh).
- **E10 node locking** (`docs/design/v02_e10.md`, integrated with wave B in `v02_e10_integration.md`): done on
  cpu, Metal hybrid and CUDA hybrid — `check_locks` / `apply_locks` / `clear_locks` / `get_locks`, combo masks
  and all-runout locks, `adjust_lock_strategy` (Pio-2.0-style sliders), lock-aware best responses with per-seat
  gains and `Targets::target_seat`, isomorphism conflicts with a rebuild offer, locks saved in `.isol` and
  restored on continue; `node_locking` true.
- **E8b / E10b** (`docs/design/v02_e8b_e10b.md`): done — bet-size provenance for the tree editor (the
  `tree_provenance` section), `"lock": false` (set a strategy without locking it), exact symmetrization of locks
  under isomorphism, `schemas/gs.locks.v1.json` and `gs.tree_provenance.v1.json`. **The v0.2 engine is
  complete.**
- **x86 `cpu` path** (`docs/design/eng_cpu_x86.md`): done — DRAM-bandwidth bound on the box (§0), zero-reach
  skip in the opponent push (bitwise, −1.2 to −1.8%), optional phase timers.
- **S3b / S3c on macOS** (`docs/design/gui_s3b.md`): end to end on S3 / S4 passes (same iterations as `bench/solve`
  or within a few, root EVs within 1e-4 chips); S3c redraws only on change (idle solving at the 10 Hz update rate,
  S3 throughput 0.98–1.02× `bench/solve`); **user decision 2026-12-07:** the Default profile keeps all cores
  and S4's frame p95 of ~40 ms while solving is accepted (the ≤ 20 ms criterion holds for S3-sized arenas).
- **UX-2a design tokens** (`docs/design/ux_tokens.md`): done — light / dark themes, the Warm action palette
  with per-action label ink, red–green heat, type scale, `ThemeSync`, the `isolver_token_lint` ratchet. The
  defaults flip to the light theme and Warm colours in the layout packages.

### Roadmap (status 2026-12-13)

The package tables are the detailed record: GUI `docs/design/gui.md` §6, platforms `multiplatform.md`, NLHE
preflop / MCCFR `preflop_scope.md` §8, the unified app `unified_app.md` §4, PLO `plo_scope.md` §8.2. Each
package's design doc holds its results and open issues.

**Done**
- **Exact HU postflop engine:** `cpu`, Metal hybrid and CUDA hybrid (multiplatform.md P1-P4, mp_p4b.md), GPU best
  response and the predicted check schedule (eng_gpu_br.md), E14 canonicalizer (e14_canon.md), the x86 `cpu`
  diagnosis (DRAM-bandwidth bound; eng_cpu_x86.md), the same-machine postflop-solver comparison on the box
  (pfs_box.md). Prototype, not a default: the device-resident CUDA engine with CUDA Graph replay
  (eng_gpu_resident.md; follow-ups in its §8).
- **v0.2 engine:** wave A (v02_wave_a.md), wave B (v02_wave_b.md), E10 node locking (v02_e10_integration.md),
  E8b / E10b (v02_e8b_e10b.md).
- **iSolver GUI:** S0-S3 (v0.1; gui_s3a.md, gui_s3b.md), UX-2a tokens (ux_tokens.md), layouts L1-L4
  (ui_layout_plan.md), the v0.2 UI packages (ui_v02_integration.md). User decision 2026-12-07: the Default profile
  keeps all cores, and S4's ~40 ms frame p95 while solving and its 638 ms `cpu` running navigation are accepted
  as hardware exceptions (the ≤ 20 ms and 0.4 s criteria hold for S3-sized arenas).
- **NLHE preflop / MCCFR:** MC0-MC12b (incl. MC0b's gs.spot/2 and gs.sol/2, MC5 / M1a exact push/fold, MC9
  abstraction, MC10 blueprint postflop, MC11 HU bridge, MC12a/b LBR and AIVAT), MC14 three-way postflop
  (abstracted), MC15a/b PCS vs ES (full width wins on single flops), MC18 preflop node locking, MC19 trustworthy
  preflop EVs, and MC11c + weighted non-restarted T0 postflop averaging fix (`TiedAverageMode::kReachWeighted`,
  mc11c.md, pl14.md).
- **Preflop tree control (2026-12-12):** MC20a (`tree.capped_raises`: cold 4-bets and squeezes with sizes, calls
  still capped; mc20a.md), MC20b (the setup tab's size fields: per-position opens, SB / BB / IP 3-bets, squeeze,
  4-bets IP / OOP / cold, size lists; presets write `capped_raises: "rules"`; mc20b.md), MC21a (per-node and
  pattern edits over the rules, `tree.edits`, chip-free selectors, provenance in `describe_tree`; mc21.md, the
  design's §11 decisions accepted by the user). MC21b (the Preflop Tree Editor window: per-spot and pattern edits with
  provenance, scopes, stale edits with re-anchoring, staged edits with one Apply; setup-tab Tree edits row, field
  marks and prompts; browser "Edit this spot…"; edited spots off `pushfold_exact`; mc21.md §14, review fixes
  included). The 6-max preset grows from 522 to 1,596 preflop decisions.
- **Exact 3-way NLHE postflop (`mw3_postflop`, 2026-12-13, mw3.md):** full-width vector DCFR over all combos for
  three seats with $O(52n + 52^3)$ SIMD terminals, exact 3-seat best response / NashConv, suit isomorphism, `f32`
  and opt-in `c16` storage, exact per-node EV / action EV / 3-way equity / matchups / EQR at every street (live
  and opened files), half-RAM browse-only arenas, `SaveMode::kStandard` and `SaveMode::kFull` with bitwise resume,
  `derived_from` provenance, LPT turn-board scheduling + spin tuning (up to 4.16× speedup on Turn 2-size `c16`,
  1.70× on Flop 1-size SRP), and Metal FP64/threadgroup-memory assessment (not added).
- **3-way flop game from a blueprint (2026-12-13, bp3_flop.md):** 3-way `Solution::project` (`postflop_root_spot_n`,
  suit-canonical 3-seat `spot_key`, `mw3_flop_projection`), blueprint 3-way flop quality measure (`mc14_threeway
  blueprint-eval` and `isolver eval`: sampled BR in `FlopGame` + exact unabstracted 3-way T1 lift & T3 EV bias in
  `Mw3Solver`), and linked GUI "Solve This Flop Exactly" for 3-way blueprint pots (routing to `mw3_postflop` with
  3-seat Root EV bar, From Blueprint, Compare with Blueprint, and Solve Further).
- **Unified app:** UA1-UA7 (one browser, exact flop solves from a blueprint, one way to start, 3-way postflop,
  custom rake, stable layout, the abstraction library), Copy Range, and Max postflop (2 or 3 players) in setup.
- **PLO:** PL0-PL3, PL1m, PL3r, PL4 (+ PL4b), PL4v, PL4k, PL4g, PL5, PL6 (+ PL6w, PL6x), PL7 (PL7a-d PLO GUI in
  iSolver for both PLO heads-up postflop and PLO preflop/blueprint: Classes tree table, Top two 13×13, Made × draw,
  Hands tab, PLO filters/explorer/graph, PLO RangeSheet, `hu_postflop_omaha_stub`, Gallery page 8, `gate_pl7`;
  pl7.md), **PL7e** (2026-12-19, pl7e.md: Key cards tab on a multi-membership `holds` group key, PLO runouts
  with group focus for PLO and NLHE, Compare with Blueprint for PLO as a Classes table), PL8 (+ PL8b), PL9, **PL10** (streaming exact BR cross-checked to `0.000e+00` rel on turn & 4BP flop,
  Omaha T0 bucket-tied exact CFR, `pl10_eval` PV5-PV7 harness; pl10.md), **PL11** (calibrated HU PLO4 blueprint
  report, monotonic Q1/Q2 ladders, Q4 blocker diagnostic, Q5 merge lossless, PV7 T1/T0 = 1.00–1.02×; pl11.md), and
  **PL14** (full-width over buckets HU PLO blueprint trainer with `OmahaOffload` CUDA seam, 7.1× faster with lower
  T1 on turn-root T1 and −30.3% root-0 T1 on reduced HU PLO4 blueprint vs ES, ES kept as fallback; pl14.md). PL4k
  missed two of its speed targets (K4 1.61x vs 2x, full turn 1.18x vs 1.3x; river 2.63x); PL4g's CUDA offload is
  opt-in (3.5x river, 4.1x turn on full ranges; loses below a few thousand hands).
- **Trainer (TR1-TR5 complete 2026-12-14; trainer.md, tr1_tr3.md, tr2_tr5.md, tr4.md):**
  - **TR1 + TR3:** `Solution::hand_row` with fast single-combo overrides across all hold'em backends, `gs::practice`
    (`Dealer`, unified `Source` over preflop / pushfold / blueprint / exact HU / exact 3-way `mw3_postflop` /
    abstracted 3-way, `Table` for postflop drill / preflop drill / end-to-end with suit-isomorphic flop projection
    and blueprint fallback, JSON `gs.hand/1` and generic text HH formatters), `gs::api::PracticeTable` (`noexcept`),
    `isolver practice` CLI, and TR3 scoring (exact all-in adjustment, unbiased AIVAT across all sources, hero EV
    loss, streaming session aggregates and breakdowns).
  - **TR2:** board-free `spot_family_key` (`3f:...`), `family_key` column/index and `Store::families_json()`
    (`gs.index/1` v3; also indexes `nlhe_preflop` / `nlhe_blueprint` / `nlhe_postflop3`), arena-free
    `LeanPostflopSource` (`hu_postflop` / `mw3_postflop` / `nlhe_postflop3`, on-demand zstd chunk LRU), background
    `PrefetchLoader`, and `practice_open_files` wired into `isolver practice`.
  - **TR4:** 8-bit strategy-only `SaveMode::kLean` across `hu_postflop`, `mw3_postflop`, `LeanPostflopSource`,
    `Store` (`mode:lean`), and `isolver solve --save lean`; deterministic texture-stratified canonical flop
    subset presets (`25`, `49`, `95`, `184`, `all` 1,755 flops); resumable `gs::api::FlopSetJob` with atomic
    `gs.flopset/1` manifest, blueprint flop-root projection (`derived_from` preserved), and Library indexing;
    `isolver batch` CLI with graceful Ctrl-C stop and `--resume`.
  - **TR5:** persistent `trainer.sqlite` (`schemas/gs.trainer.v1.sql`, `gs::api::TrainerStore`), toolkit-free
    `gs::app::TrainerModel` (Practice/Play modes, 3-line SVG cumulative graph, step-by-step Replayer with Open in
    Browser), Slint `TrainerWindow` + `TrainerController` (`Analysis ▸ Trainer...`, zero token-lint violations),
    and self-registering GUI gate `gate_tr5.cpp`.
- **Code health:** health1.md (self-registering gate steps, globbed sources, deterministic JobCore test,
  `SolveBackend::route`), ASan + UBSan and TSan builds in CI.

**Next**
The entire Trainer track (**TR1-TR5**) is complete (`docs/design/tr1_tr3.md`, `tr2_tr5.md`, `tr4.md`).
Pick the next track from **Waiting on the user** or **Proposed** below.

**Waiting on the user**
- **The Linux box** is back online (2026-12-19; disk cleaned, main `7da35ac8` passes its CPU and CUDA ctest
  suites there). Waiting for the GPU to be free: timing of the merged PLO tree (PL4g + PL4k) and PL14 CUDA runs.
  Also pending: MC14's deferred runs (mc14.md §11) and 9/10-max V6 certification.
- **MC17** (6-max production run and V8 report; about 10-15 min of training at B = 1,000 plus hours of report,
  now with 3-way blueprint evaluation via `bp3_flop.md`) needs the user's OK. Whether it uses the 3-way postflop
  blueprint (mc14.md §8: 4.05 GB store, trained only as a smoke so far) is open.
- **`isolver pio`:** the CLI subcommand and its help name the commercial format (the no-product-names rule vs
  interop).
- **PL4k's remaining speed targets** need inexact math.

**Engine follow-ups (open, not scheduled):** wave A's `summary/categories` contract and `Store` indexing of
`spot_key` v2 / textures; the streaming state writer for Full-save peak memory (S3 2.0 → 3.4 GB, v02_e7b.md
open issue 4); the open issues of v02_wave_b.md §7, v02_e10_integration.md §6 (e.g. a lock-aware CUDA
best-response kernel, locks dropped on rebuild, compact CUDA lock tables) and v02_e8b_e10b.md §8.2; PL4g's
remainder (flop roots, API option, copy overlap, batched turn-street folds; pl4g.md §6.4); `hu_postflop_omaha`
isomorphism / node locking / Full saves (Compare Nodes for PLO waits on node locking); `mw3_postflop` node
locking; PL7e's open items (pl7e.md: real-engine solve-time estimates, PLO group locks, the Compare filter's
suit-map limit, exact runout row weights, NLHE Blockers on the Key cards grid).

**Deferred or options (by user decision unless noted)**
- PL12 6-max PLO (abstracted 3-way postflop; exact 3-way PLO is computationally infeasible), PL13 PLO5 / PLO6.
- MC16 9/10-max scale-out; MC13 store seam and MC9g GPU k-means (options); CS-CFR and other three-handed
  samplers (revisit once the real use case runs).
- 16-bit strategy-state storage for the `cpu` path (opt-in, f32 stays the default; eng_cpu_x86.md §8 item 1).
  Proposal, not decided: physical cores by default on SMT x86 (§8 item 2).
- GPU capacity options (mapped-row counting, blocked hands per river board, regrets-only GPU tier): "leave it
  alone for now".
- gpures follow-ups (wiring into HuBackend, resident + CPU share, batching trees per graph).
- macOS Developer ID signing and notarization (`GPUSOLVER_CODESIGN_IDENTITY`, `packaging/macos/notarize.sh`;
  ad-hoc stays the default); Windows (P5).
