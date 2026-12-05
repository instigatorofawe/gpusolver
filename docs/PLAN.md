# gpusolver: background, design, and plan

Status: draft, 2026-12-05. Milestone M0 (repo/build setup + hardware probe) is done.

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
2. **Never synchronize inside an iteration.** One `MTLCommandBuffer` per iteration (or per several iterations),
   with one dispatch per tree level and stage. About 100 dispatches cost ~50 µs, which is negligible next to
   an iteration measured in tens of milliseconds.
3. **Dense-GEMM showdown is not a clear win.** At n = 1081 the GPU or AMX GEMM roughly matches a multicore
   O(n) sweep (2.64 µs ÷ ~10 cores ≈ 0.26 µs per terminal). For narrow ranges (n ≈ 256) the two are about equal.
   The more promising GPU approach is a **parallel sweep**: prefix sums over rank order, plus a short
   per-card scan of about 46 hands per card. Also worth trying is a **fused `simdgroup_matrix` kernel** that
   generates S tiles on the fly from ranks and card masks, so S never touches memory.
4. **Unified memory means zero-copy.** Tree arrays live in `MTLStorageModeShared` buffers, and the CPU reads
   results (exploitability, strategies) directly. Switching backends or running a hybrid needs no data
   movement.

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

### 4.2 An iteration as level-synchronous passes

For traverser p (alternating):

1. **Regret matching**: current strategy σ from positive regrets. Elementwise per (node, board, hand).
2. **Top-down pass**: propagate opponent reach level by level. Multiply by σ at the opponent's nodes; apply
   blocker masks at chance nodes.
3. **Terminals**: fold and showdown values for all terminals × boards.
4. **Bottom-up pass**: aggregate counterfactual values. At p's nodes, update regrets (with DCFR discount) and
   the average strategy. Fuse step 1 into this pass where possible.

Each stage is one dispatch per level. On Metal the whole iteration is encoded into a single command buffer.
We start in fp32. Reduced-precision storage for regrets and cumulative strategy comes next, because bytes
moved is the bottleneck.

### 4.3 Backends

| Backend | Purpose |
|---|---|
| `cpu_ref` | Recursive, scalar, simple. Correctness oracle for small spots. |
| `cpu` | Level-major, multithreaded, NEON. **The baseline.** |
| `accel` | `cpu` plus Accelerate where it wins (GEMM showdown variant, vDSP/vForce). |
| `metal` | Custom compute kernels, plus an MPS GEMM showdown variant for the M5 study. |
| `hybrid` | CPU+GPU split by board range or by stage. Only if M5/M6 data justifies it, given the shared bandwidth. |

All backends sit behind one interface: `iterate(n)`, `exploitability()`, `strategy(node)`, `ev(node)`.

### 4.4 Repository layout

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
* **Backend equivalence**: `cpu` vs `cpu_ref` vs `metal` agree within 1e-4 relative after N iterations from
  the same initial state.
* **Exploitability is the ground truth** for every performance claim: we compare time to a target
  exploitability, not just ms per iteration.

## 6. Benchmark methodology

* **Spots**: S1 river (small ranges), S2 turn, S3 flop SRP 100bb BTN vs BB (2 sizes per street plus all-in,
  1 raise size), S4 flop 3-bet pot.
* **Metrics**: ms/iteration; time to 1% / 0.5% / 0.3% pot exploitability; peak memory; achieved GB/s
  (bytes model ÷ time) as a % of the measured roofline in §3.
* **Configurations**: cpu 1 thread, cpu 8 (P-cores), cpu 12, accel, metal, hybrid, and postflop-solver on the
  same spot.
* **Procedure**: warm-up, ≥5 runs, report the median. On AC power. Report sustained throughput, not burst
  (watch thermals on long runs).

## 7. Milestones

| # | Milestone | Exit criteria |
|---|---|---|
| M0 | Repo, CMake, Metal embed pipeline, OMPEval, hardware probe | ✅ builds; tests pass; §3 numbers |
| M1 | Poker primitives: cards/combos (1326 indexing), range parser (weights, Pio-style syntax), boards, rank tables via OMPEval, suit-isomorphism utilities | Brute-force-checked tests |
| M2 | Game tree: config (pot, stacks, bet/raise sizes per street, all-in threshold, raise cap), builder producing templates × boards, memory estimator | Node counts match hand-computed / postflop-solver configs |
| M3 | `cpu_ref`: DCFR + best response, river → turn → flop | Exploitability → 0 on S1; EVs match postflop-solver on S1/S2 |
| M4 | `cpu`: optimized level-major multithreaded backend | Within ~1.5× of postflop-solver on S3 (or faster); roofline utilization reported |
| M5 | Terminal-evaluation study: scalar/NEON sweep, GEMM (Accelerate, MPS fp32/fp16), GPU parallel sweep, fused simdgroup-matrix kernel | Decision backed by data for each backend |
| M6 | `metal`: full iteration on GPU, one command buffer per iteration | Matches `cpu` within tolerance; S1–S4 timings |
| M7 | Optimization: reduced-precision storage (both backends), kernel fusion, isomorphism, hybrid experiments | Time-to-exploitability table, CPU vs GPU |
| M8 | Usability: CLI with JSON config, strategy dump/query, optional Python bindings | — |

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
