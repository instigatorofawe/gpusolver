# MC4: the MCCFR core (results, 2026-12-07)

Package MC4 of docs/design/preflop_scope.md §8 (row MC4; §3; contract docs/design/mccfr.md §3-5). Branch
`mc/mc4-mccfr-core`, from main `67f172f` (MC0 contracts and the MC1 core split merged). Ran in parallel with
MC2 (poker core) and MC3 (rule compiler); it uses neither. Pruning is not here (moved to MC10).

## 1. What was done

| Scope item | Result | Files |
|---|---|---|
| **ES visits/s microbenchmark (first deliverable)** | `mccfr_bench` on Kuhn, Leduc and a benchmark NLHE game (the real preflop trees of the tree-count goldens, an abstracted config-B HU postflop per flop root, true card removal); one run per configuration on the Mac and the Linux box; §3.8 of the scope replaced by the measurements (§3 here) | `bench/mccfr_bench.cpp`, `bench/mccfr_bench_nlhe.{hpp,cpp}`, `bench/mccfr_bench_matrix.sh` |
| External-sampling MCCFR over a Game interface | `Trainer<G>` for any `Game` (a concept): N players (up to 32), public tree with chance nodes, per-node private classes (so buckets and imperfect recall are a class function), players that exit (fold) | `include/gpusolver/mccfr/{game,trainer}.hpp`, `src/mccfr/{game,trainer}.cpp` |
| Dense Arena store | f32 regrets + f64 averages interleaved per infoset, u64 offsets, exact size before allocation; export/import in gs.sol/2 store order | `include/gpusolver/mccfr/store.hpp`, `src/mccfr/store.cpp` |
| Linear weighting by eager epoch discounting | every E iterations at a round boundary, R, S and the total weight W times k/(k+1); `discount_until` | `trainer.hpp` |
| Average strategy | SWA at nodes marked `kSwa` (traversals for other players), the Pluribus-style average pass at nodes marked `kPass` (own action sampled, others enumerated); per-node choice by the game, or forced for tests and A/B | `trainer.hpp` |
| Philox | Philox4x32-10, counter (draw, seat \| purpose << 8, t lo, t hi), key = seed; Random123 known-answer vectors pass | `include/gpusolver/mccfr/philox.hpp` |
| Hogwild + deterministic mode (C8 as amended) | Hogwild: relaxed atomic loads/stores on shared tables, bitwise at one thread. Deterministic: batch-synchronous with per-worker delta logs merged in iteration order, partitioned by address over the workers: bitwise identical for 1, 2, 3, 8 threads, and identical on macOS arm64 and Linux x86-64 | `trainer.hpp` |
| Checkpoint state | `TrainerState` (t + options) plus the two tables; `restore` checks the options and replays W and the epoch from t; N rounds + checkpoint + N rounds = 2N bit for bit (deterministic at any thread count, Hogwild at one thread) | `trainer.hpp`, `store.hpp` |
| Kuhn and Leduc with exact exploitability | `KuhnGame(N)` (N ≥ 2), `LeducGame`; `evaluate_exact`: values, best responses and NashConv of any profile for any player count by a vector walk over the enumerated deals | `include/gpusolver/mccfr/{test_games,exact}.hpp`, `src/mccfr/test_games.cpp` |
| Tests | `gs_mccfr_tests` (20 cases, links gs_mccfr only), `gs_core_header_check_gs_mccfr` (the core includes only gs_platform headers and its own) | `tests/mccfr/` |

The library is **`gs_mccfr`** (static, `cmake/GsMccfr.cmake`), on `gs_platform` only (ThreadPool, Arena): no
cards, no seats, no streets. The NLHE game (MC6) will be one `Game` among others.

## 2. Interfaces

### 2.1 The game (`game.hpp`)

A game is its **public tree** plus functions of the deal:

```cpp
struct PublicNode { NodeKind kind;          // kDecision, kChance, kTerminal
                    AverageKind average;    // kSwa or kPass (decision nodes)
                    uint8_t actor;          // decision nodes
                    uint32_t num_children, first_child, num_classes, exited, aux; };
class PublicTree { std::vector<PublicNode> nodes; std::vector<uint32_t> children;  // node 0 = root
                   void validate(int num_players) const; ... };

template <class G> concept Game = requires(...) {
  typename G::Deal;                                     // every chance outcome of one hand
  { g.num_players() } -> int;
  { g.tree() } -> const PublicTree&;
  g.deal(rng, deal);                                     // a fresh full deal
  { g.infoset_class(node, deal) } -> uint32_t;           // the actor's class at a decision node
  { g.chance_child(node, deal) } -> uint32_t;            // the outcome's child at a chance node
  { g.utility(node, player, deal) } -> double;           // at a terminal, or where `player` exited
};
// EnumerableGame adds for_each_deal(f(deal, probability)) for exact evaluation.
```

* An infoset is (decision node, class). Classes are chosen per node: 169 hand classes preflop, B buckets
  postflop, a Leduc card; imperfect recall needs nothing else.
* `exited` (a bit per player) marks players who have left the game at a node (folded). A traversal for such a
  player returns its utility at once (the early exit of mccfr.md §3), and so does the average pass.
* Chance nodes read their outcome from the deal, drawn before the traversal; the interface therefore assumes
  that chance does not depend on the players' actions (true for card games: one deck). A Leduc board is a
  chance node with a child per rank; a flop root in a bucketed blueprint is a chance node with one child.
* `Deal&` is mutable so a game can cache lazily computed data (7-card ranks, bucket lookups) per deal.
* `PublicTree::validate` checks the shape (one parent per node, everything reachable from the root, actors,
  action counts up to 32, classes, exited bits); the trainer also checks that pass nodes form a prefix.

### 2.2 The store (`store.hpp`)

`StoreLayout::of(tree)` gives, per decision node, the u64 byte offset, the action count k and the stride
`round_up(4k, 8) + 8k`: k f32 regrets, padding to 8 bytes, k f64 averages. 12 bytes per infoset-action
(4 bytes more per infoset with an odd k). `Store` allocates one `Arena` (mmap, zero-filled, lazily
committed), gives `regrets(node, cls)` / `averages(node, cls)`, exports and imports the two tables in store
order without padding (gs.sol/2 `state/regrets`, `state/averages`), and hashes itself (FNV-1a over the bytes).

### 2.3 The trainer (`trainer.hpp`)

```cpp
struct TrainerOptions { Mode mode;                 // kHogwild | kDeterministic
                        uint64_t seed;             // Philox key
                        uint32_t batch;            // deterministic: iterations per batch, divides T
                        uint64_t iterations_per_round;  // T (mccfr.md traversals_per_iteration)
                        uint64_t epoch_iterations;      // E, multiple of T; 0 = no discounting
                        uint64_t discount_until;        // 0 = discount for the whole run
                        uint64_t pass_every;            // P, any count; 0 = no pass (default 16)
                        AveragePolicy average;          // kPerNode | kAllSwa | kAllPass
                        void validate() const; };       // kInvalidArgument-style messages naming the option
template <Game G> class Trainer {
  Trainer(const G&, TrainerOptions, ThreadPool&);
  void run_rounds(uint64_t n);                      // n * T MCCFR iterations
  uint64_t iteration(), rounds(), epoch(); double weight();   // t, t / T, discounts so far, W
  void current_strategy(node, cls, double*), average_strategy(node, cls, double*);
  std::vector<double> avg_pos_regret();             // per player, game units per hand (mccfr.md §7 before mbb)
  TrainerStats stats();                             // traversals, node / decision / pass visits
  TrainerState state(); void restore(state, regrets, averages);
};
```

* MCCFR iteration t: for each player p in order, a deal and the traversal from the stream (seed, t, p,
  kTraversal); then, if t % P == 0, for each player an average pass from (seed, t, p, kAveragePass).
* Traverser nodes: all actions, regrets += v(a) − Σ σ v (never floored). Other players: SWA if the node is a
  SWA node, then one action sampled from regret matching. Action sampling uses one uniform and never picks
  a zero-probability action.
* Rounds: Hogwild runs the T iterations of a round with `parallel_for` (dynamic chunks of up to 64);
  deterministic mode runs batches of b iterations, each traversal writing (address, deltas) records into its
  worker's buffer for the owner of the address (a hash of the address modulo the worker count), then each
  worker applies its owner's records in iteration order. After the round: t += T, W += T, and at an epoch
  end the discount sweep (parallel over nodes) and W *= k/(k+1).
* Arithmetic is the same in both write paths (`float(double(R) + Δ)`, `S += σ`), with floating-point
  contraction off in the trainer, so the deterministic hashes are the same on arm64 and x86-64.

### 2.4 Exact evaluation (`exact.hpp`)

`evaluate_exact(game, policy)` → per-player values, best-response values and NashConv, for any
EnumerableGame and any player count, by walking the public tree with a vector over the enumerated deals
(opponent reach × chance per deal; the responder's choice per (node, class)). Exact for perfect recall.
Checked against known numbers: Kuhn uniform NashConv 11/12 and value 1/8; the α = 0 Kuhn equilibrium value
−1/18 with NashConv 0 (1e-12); Leduc uniform NashConv 4.747222 (OpenSpiel's number for the same rules).

## 3. Measurements

### 3.1 The benchmark game

`bench/mccfr_bench_nlhe.*` builds a `Game` for the benchmark before MC2/MC3/MC6/MC9 exist; where it uses a
stand-in, the stand-in costs about what the real part will:

* Preflop: the real public tree (the `nlhe_mccfr_stub`'s `McTree`, which reproduces the tree-count goldens:
  6-max v1 522 decisions / 1,125 actions / 49 flop roots; push/fold 2 / 62 decisions), 169 classes, average
  pass nodes.
* Postflop (blueprint mode): per flop root an `ActionTree` with config B (flop 33/75%, turn and river 50/100%,
  raise 3x, at most 3 raises after the bet, all-in always offered). 6-max: 32,324 postflop decisions and 83,840
  actions (scope §2.4: 31,892 and 83,040); HU: 5,744 decisions. B buckets per postflop node, SWA.
* Deal: 2N hole cards and 5 board cards by a partial Fisher-Yates shuffle (exact for full ranges, mccfr.md
  §2.2). Showdowns: OMPEval 7-card ranks, lazily once per seat and deal, side pots by commitment layers.
  Flop roots without postflop: a showdown on the dealt board (stand-in for MC8's EQR leaf). Buckets: one random
  u16 load per (seat, street) from tables of the real sizes (1,286,792 / 13,960,050 / 123,156,254 entries,
  277 MB), at a hashed index; the Waugh indexer's own cost (MC2) is **not** included.
* A self-check refuses to run unless every terminal is zero-sum on 20 deals.

A **visit** is a node entered by a traversal (decision, chance or terminal); **decision visits** are infoset
touches; **pass visits** are nodes entered by average passes (cheap: no terminal values, no regret update).
Each run: warm-up (1-5 s) from zero tables, then the measured part. Early in a run the strategies are close
to uniform, so visits per iteration differ from a long run's (§3.4).

### 3.2 Mac: M4 Pro (8 P + 4 E cores), macOS 26, Apple Clang 21

One run per configuration, 4 s measured. Load average 2.0 before the matrix (other sessions); during the
12-thread runs the load (mostly the benchmark's own threads) rose to about 12.

| Game | Tables | 1 thread: iterations/s | visits per iteration | ns per visit | 12 threads: iterations/s | visits/s |
|---|---:|---:|---:|---:|---:|---:|
| Kuhn 2p | 12 infosets | 7.2e6 | 10.6 | 11.1 | 5.2e6 (contention) | 5.7e7 |
| Leduc | 288 infosets | 3.0e6 | 40.8 | 7.7 | 5.3e6 | 2.1e8 |
| HU push/fold 10bb, P = 1 | 338 infosets | 4.0e6 | 7.2 | 17.7 | 2.2e7 | 1.6e8 |
| 6-max push/fold 10bb, P = 1 | 0.2 MB | 4.2e5 | 47.7 | 8.9 | 2.5e6 | 1.2e8 |
| 6-max v1 100bb preflop-only | 2.3 MB | 6.9e5 | 66.2 | 13.0 | 4.7e6 | 3.3e8 |
| 9-max v1 100bb preflop-only | 20 MB | 1.0e5 | 147 | 9.3 | 1.1e6 | 1.4e8 |
| HU blueprint, B = 1,000 | 188 MB | 2.3e5 | 157 | 28.1 | 2.0e6 | 3.4e8 |
| 6-max blueprint, B = 200 | 209 MB | 1.5e5 | 220 | 24.9 | 1.9e6 | 3.4e8 |
| **6-max blueprint, B = 1,000** | **1,037 MB** | **1.1e5** | **252** | **29.3** | **1.3e6** | **2.6e8** |

P = 16 unless noted. "ns per visit" is per thread and counts pass visits too.

Deterministic mode (batch 1,024): HU push/fold 3.7e6 (1 thread) / 1.8e7 (12 threads) iterations/s; 6-max
preflop-only 6.4e5 / 4.0e6; 6-max B = 1,000 9.7e4 / 8.5e5 (−14% / −35% against Hogwild).
Average pass (6-max preflop-only, 12 threads): none 6.0e6, P = 16 4.7e6, P = 1 1.1e6 iterations/s.

### 3.3 Linux box: Ryzen 7 9700X (8 cores, 16 threads, 32 MB L3), Ubuntu 24.04, Clang 18

One run per configuration, 8 s measured. 1 and 8 threads: load average 1.2 before the matrix; during the
8-thread runs it rose to about 12 (8 of it the benchmark's own threads; another package's tests may have run
briefly). The first 16-thread pass was disturbed by two other packages' test runs that started in the middle of
it (6-max B = 1,000 measured 1.16e6 instead of 1.61e6), so the 16-thread part was **repeated once** on an idle
box (load 0.99 before; the busiest other process was checked before every run: none, except a short
single-threaded benchmark of another package before the Leduc run). The table shows the repeat.

| Game | Tables | 1 thread: iterations/s | ns per visit | 8 threads | 16 threads: iterations/s | visits per iteration | visits/s |
|---|---:|---:|---:|---:|---:|---:|---:|
| Kuhn 2p | 12 infosets | 7.2e6 | 12.8 | 1.3e7 | 1.7e7 | 10.9 | 1.9e8 |
| Leduc | 288 infosets | 2.6e6 | 9.3 | 9.5e6 | 1.5e7 | 40.9 | 6.0e8 |
| HU push/fold 10bb, P = 1 | 338 infosets | 2.3e6 | 30.7 | 1.6e7 | 3.0e7 | 7.2 | 2.2e8 |
| 6-max push/fold 10bb, P = 1 | 0.2 MB | 3.2e5 | 11.7 | 1.6e6 | 3.0e6 | 47.7 | 1.5e8 |
| 6-max v1 100bb preflop-only | 2.3 MB | 5.6e5 | 16.3 | 3.0e6 | 5.6e6 | 69.3 | 3.9e8 |
| 9-max v1 100bb preflop-only | 20 MB | 1.1e5 | 9.3 | 6.8e5 | 1.4e6 | 134 | 1.9e8 |
| HU blueprint, B = 1,000 | 188 MB | 1.9e5 | 32.4 | 9.1e5 | 2.2e6 | 176 | 3.9e8 |
| 6-max blueprint, B = 200 | 209 MB | 1.5e5 | 26.6 | 1.5e6 | 2.4e6 | 167 | 4.1e8 |
| **6-max blueprint, B = 1,000** | **1,037 MB** | **8.9e4** | **37.6** | **6.7e5** | **1.6e6** | **193** | **3.1e8** |

Deterministic mode (batch 1,024), 1 / 8 / 16 threads: HU push/fold 3.2e6 / 1.4e7 / 2.4e7 iterations/s;
6-max preflop-only 5.9e5 / 2.6e6 / 4.9e6; 6-max B = 1,000 7.9e4 / 4.0e5 / 1.3e6 (−11% / −41% / −18% against
Hogwild). Average pass, 16 threads: 6-max preflop-only none 7.0e6, P = 16 5.6e6 (−21%), P = 1 1.4e6
iterations/s; 6-max B = 1,000 none 1.76e6, P = 16 1.61e6 (−8%; this pair run back to back later, load 1.2
before, the P = 16 run repeating the matrix number exactly).

Observations:

* **Per visit**, one thread: 9-16 ns on cache-resident preflop tables, 27-38 ns on 0.2-1 GB tables (the scope
  measured 138-217 ns for *dependent* random visits; a traversal's visits are mostly independent and
  partly sequential, and preflop infosets are hot).
* **Scaling** from one thread to all hardware threads, NLHE games: 10-18× on the box (8 cores + SMT; SMT
  helps the memory-bound blueprint runs most: 6-max B = 1,000 goes from 6.7e5 at 8 threads to 1.6e6 at 16),
  6-13× on the Mac (12 cores, 4 of them efficiency cores). Tiny games scale badly in Hogwild (Kuhn 0.7-2.4×,
  Leduc 1.7-5.6×): every thread writes the same few cache lines.
* **Visits per iteration** in the short runs: 6-max preflop 66-70 (the scope's 70), 9-max 134-147, 6-max
  blueprint 193-252 (scope: 360-560). They fall as the run goes on and the strategies sharpen (fewer
  multi-way continuations); §3.4 has a long run.
* **Deterministic mode** costs 10-40% on the 1 GB blueprint (the delta logs double the memory traffic and the
  merge is a second pass) and about nothing on small tables (sometimes it is faster: no write sharing between
  threads).

### 3.4 Long run and convergence checks

* **HU push/fold 10bb against the reference** (the user's full-width CFR+ push/fold solver: SB pushes
  58.28% of hands, BB calls 37.38%). Box, deterministic mode, 16 threads, the average pass every iteration,
  one run each: after 1e8 iterations (4.2 s) push 58.72% / call 37.60%; after 1e9 (42 s) push 58.00% / call
  37.34%, avg_pos_regret 0.00084 bb per hand. The remaining 0.28 points of push frequency are about one
  four-combo hand class near indifference; ES noise at 1e9 iterations is of that size. Load 1.3 before.
* **Steady state of the 6-max B = 1,000 blueprint** (box, 16 threads, Hogwild, P = 16; 300 s warm-up, then
  30 s measured; one clean run, load 1.2 before, other processes sampled every
  30 s: none above 0.3% CPU): **2.14e6 iterations/s, 158.5 visits per iteration, 3.4e8 visits/s, 38.5 ns per
  visit per thread**, 6.6e8 iterations in all. So the steady state is *faster* than the short runs of §3.3
  (1.61e6, 193 visits per iteration): as the strategies sharpen, fewer branches continue. 1e9 iterations then
  take about 8 minutes on the box. (A first attempt measured 1.16e6 with the load rising to 20.6: another
  package's jobs ran during it; it was repeated once, as above.)
* **Exact convergence** (tests, §5): Kuhn 2p and 3p, Leduc; and the pass-interval runs of §4 item 1.

### 3.5 What changes in preflop_scope.md §3.8

The scope's §3.8 had *estimates* (dependent-access latency × assumed visits, threads extrapolated, on a
loaded Mac): 6-max blueprint 1e9 iterations in 1.5-5 h. Measured: about 13 min on the Mac (12 threads,
short-run rate) and 8 min on the box (16 threads, steady-state rate), before the Waugh indexer and real leaf
values, which might add 20-50%. The estimate was 7-35× pessimistic, for two reasons: a traversal's node
visits are mostly not dependent cache misses (the preflop part is hot, postflop subtrees are contiguous per
flop root), and visits per iteration are lower (159 in the steady state, 193-252 early in a run; not
360-560). The scope's §3.8 now holds the measured table and the wall times derived from it; the iteration
counts per target stay estimates until MC6/MC10 runs.

## 4. Deviations from the plan

1. **Average pass inside the iterations, any P, default 16** (mccfr.md §3, §4, §6 said: at round boundaries, P
   a multiple of T, default T = 16,384). With P = T a 6-max preflop infoset gets only about 300-600 pass
   samples over 1e9 iterations. Measured on Leduc with every node a pass node (1 thread, T = E = 2,000, three
   seeds each, exact NashConv of the average after 4e6 iterations; scratch run, not a test):

   | Averaging | NashConv at 1e5 / 1e6 / 4e6 iterations (mean of 3 seeds) |
   |---|---|
   | SWA everywhere | 0.073 / 0.026 / 0.012 |
   | pass, P = 1 | 0.078 / 0.027 / 0.012 |
   | pass, P = 16 | 0.100 / 0.031 / 0.015 |
   | pass, P = 256 | 0.45 / 0.091 / 0.050 |
   | pass, P = 2,000 (= T) | 1.4 / 0.31 / 0.15 |

   A pass is cheap per node but large (it enumerates every other seat's actions: about 155 nodes per pass on
   6-max preflop), so P = 1 costs 4-5× on preflop-only trees; P = 16 lowers iterations/s by about 21% there and by 8% on
   the 6-max B = 1,000 blueprint (§3.2, §3.3). The pass runs
   in iteration t when t % P == 0, after that iteration's traversals, through the same writer, so it is
   logged and merged in deterministic mode and needs no alignment with T. mccfr.md carries notes; the engine
   default is the user's call (open question 1).
2. **The pass adds the current strategy vector** at the seat's own node instead of 1 for the sampled action
   (Pluribus' `UPDATE-STRATEGY`, as the scope recalls it): the same expectation, less variance.
3. **Store padding:** 4 bytes per infoset with an odd action count, so f64 averages stay aligned (6-max
   blueprint: 1,037 MB instead of 1,009 MB at exactly 12 B per infoset-action; `StoreLayout` reports the exact
   number).
4. **f32 averages (opt-in in mccfr.md §6) are not implemented:** f64 only. It needs a second store type; left
   to MC6 if wanted.
5. **Checkpoint state without a file format:** `TrainerState` and the store order of gs.sol/2's `state/*`
   sections; W and the epoch are recomputed from t (gs.sol/2's `state` header does not list W). Writing gs.sol/2
   is MC6.
6. **Chance is drawn before the traversal** (the Game interface assumes chance independent of actions); a
   game with action-dependent chance would need a lazily sampling variant.
7. The benchmark uses the stub's `McTree` (MC0) for the preflop tree, since MC3's compiler is not merged.

## 5. Tests and verification

| Check | Result |
|---|---|
| `gs_mccfr_tests` (20 cases, 0.7 s on the Mac) | Philox KATs and stream layout; store layout, export/import, tree validation, option alignment; Kuhn (2p, 3p) and Leduc trees (Leduc: 96 decision nodes, 288 infosets) and exact evaluator; convergence: Kuhn 2p NashConv < 0.01 at 3e5 iterations with SWA and with the pass, Kuhn 3p < 0.02, Leduc < 0.1 at 5e5 (measured 0.0025 / 0.0031, 0.0092, 0.033); discount weight W = T·K/2; deterministic mode identical at 1, 2, 3 and 8 threads (SWA and pass); Hogwild one-thread reproducibility and multi-thread convergence; checkpoint resume bit for bit; the pass-prefix rule; pinned deterministic hashes for Kuhn 3p and Leduc |
| `mccfr_bench_smoke` | builds the 3-handed benchmark game (its zero-sum self-check runs) and trains 0.2 s |
| `gs_core_header_check_gs_mccfr` | gs_mccfr headers and sources include only gs_platform headers and their own |
| macOS, full CTest (`macos` preset, Metal, `-j3` build) | 45 tests: 43 passed, the 2 schema-validation tests skipped as on main; build without new warnings |
| Linux box, full CTest incl. CUDA (`linux-clang-cuda`, `-j6`) | 46 tests (the Mac's 45 plus `gpusolver_cuda_tests`): 44 passed incl. the CUDA tests (RTX 5070 idle beforehand), the same 2 skipped; no build warnings |
| HU engine unchanged | No HU or shared-core source changed (only `CMakeLists.txt` gained one `include`). On the box, main `67f172f` and this branch built side by side: the 21 non-CUDA objects of `gpusolver_core`, `gs_platform`, `gs_poker`, the hybrid backend and `bench/solve` are byte-identical; the three CUDA objects differ only in nvcc's path-derived `_GLOBAL__N__` hash (host disassembly and SASS identical after masking it), as in mc1.md §4.1. So no `bench/solve` timing run was needed |

## 6. Open questions for the user

1. **Average-pass interval:** P = 16 as the engine default (one pass per seat every 16 MCCFR iterations,
   inside the iterations) instead of the contract's P = T = 16,384? P = T is too sparse (§4 item 1).
2. **Throughput is not the bottleneck any more** (§3.5): at the measured rates a 6-max blueprint at 1e9
   iterations takes minutes to tens of minutes, not hours. The iteration count needed for the §0 targets is the
   open number; it may make B = 2,000-5,000 or richer trees affordable earlier than the scope assumed. The
   bucket count is still decided by the MC9 ladder.
3. **Deterministic mode as the default for small games** (already the contract for trees without flop roots):
   on 1 GB tables it costs 10-40% of the iterations/s, so Hogwild stays the blueprint default. Agree?

## 7. Merge notes

* **Files:** new `cmake/GsMccfr.cmake`, `include/gpusolver/mccfr/*`, `src/mccfr/{game,store,trainer,test_games}.cpp`,
  `tests/mccfr/*`, `bench/mccfr_bench*`, `docs/design/mc4.md`; edits: `CMakeLists.txt` (one `include(GsMccfr)`
  line before the HU engine block), `tests/CMakeLists.txt` (appended `add_subdirectory(mccfr)`),
  `bench/CMakeLists.txt` (appended block), `docs/design/mccfr.md` (pass notes), `docs/design/preflop_scope.md`
  (status, §3.8, §8).
* **MC3** (rule compiler): scope §7.1 names a library `gpusolver_mccfr` in `src/mccfr/` for "rule compiler, game,
  store, traverser, terminals, evaluators". MC4's game-agnostic part is `gs_mccfr`; MC3's compiler can live
  in `src/mccfr/` beside it under other file names (or in its own library) and link `gs_mccfr` only if it needs
  `PublicTree`. If MC3 also adds `tests/mccfr/CMakeLists.txt`, merge the two lists. MC6's NLHE game (MC3's tree
  + MC2's showdown and indexer) implements the `Game` concept; `bench/mccfr_bench_nlhe.*` shows the shape.
* **MC2:** nothing shared. When MC2 merges, the benchmark game can switch to `hand_eval` / the N-seat showdown
  / the Waugh indexer (then the indexer's cost is in the numbers).
* **MC6:** map `TrainerState` and `Store::export_*` to gs.sol/2's `state` header and `state/*` sections;
  `avg_pos_regret_mbb` = 1000 / bb × mean of `Trainer::avg_pos_regret()`; `samples` = `stats().traversals`;
  the options schema (the stub's `kOptionsSchema` says P is a multiple of T, "default 1 round") follows
  open question 1 (the C7 fixture regenerates then). The sampler for weighted ranges (rejection, mccfr.md
  §2.2) belongs to the NLHE game.
* **preflop_scope.md:** on merge, change "on branch `mc/mc4-mccfr-core`, pending merge" to "done" (status line
  and the §8 MC4 row).
