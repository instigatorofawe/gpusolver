# Terminal kernels: GPU row-to-board indirection and CPU kernel tuning

Status: implemented 2026-12-05 on branch `kernels`. Every number below was measured on the M4 Pro dev machine
while other agents were compiling and solving on it. They are **indicative**: CPU variants were timed in
interleaved rounds (min over rounds, min over several runs), GPU kernels as min GPU time over reps, and runs
were gated on the machine being quiet where possible. The orchestrator re-measures on an idle machine.

## 1. What changed

| File | Change |
|---|---|
| `src/metal/shaders/terminal_eval.metal` | `showdown_scan_l*` / `fold_scan_l*` take a `ushort` board-index buffer (slot 8): row `b` of a batch uses table board `board_index[board_offset + b]` |
| `src/metal/terminal_kernels.h` (new) | host mirror of `TerminalParams` and the kernels' buffer slots |
| `include/gpusolver/tree_layout.hpp`, `src/core/tree_layout.cpp` | additive: `TreeLayout::river_board_index()` (flat `ushort` copy of `river_unique_index()`); `TerminalBatch` comment updated |
| `include/gpusolver/terminal_eval.hpp`, `src/core/terminal_eval.cpp` | CPU `showdown_scan<W>` / `fold_scan<W>` reimplemented for W = 4, 8 and new 16 (same signatures and semantics); now safe in place, folds included |
| `bench/terminal_bench.mm`, `bench/legacy_scan.hpp` (new) | the M5 first-pass CPU kernels kept verbatim for A/B; interleaved timing rounds; `--reps`, `--cpu-only`, `--threads`, `--thread-sweep`, `--boards`, `--hot-rows`, `--in-place`; GPU rows with a shuffled board index |
| `tests/test_metal.mm` | kernels run with a non-identity board index (unique and shuffled table orders); every layout row checked against the CPU scan; new `isomorphic_layout_batches_on_gpu_use_unique_board_tables` |
| `tests/test_terminal_eval.cpp` | every lane count (1/4/8/16) for both kernels, in-place use, odd and tiny hand counts |

## 2. Part A: GPU row-to-board indirection

River terminal rows are river instances (runouts); the static tables (`RiverTerminalIndex`: concat order,
segments, lookups) only need one copy per unique 5-card board. With suit isomorphism on QsJh2h and the SRP
ranges that is 1,429 rows over 799 boards; without isomorphism a flop solve has 2,352 rows over 1,176
boards. The kernels used to index tables with `board_offset + b`, forcing tables in row order (56.8 MB
instead of 28.4 MB for the SRP ranges, both traversal directions; m2.md §4.4).

* **Kernel**: one extra `ushort` load per threadgroup, `gb = board_index[board_offset + b]`. Everything else
  (reach/out addressing, scratch row semantics, `TerminalBatch`) is unchanged. `board_offset` keeps its
  meaning: the river-instance index of the batch's first row, now used to index the board-index buffer.
* **Host**: build the tables over `layout.unique_river_boards()` and bind `layout.river_board_index()`
  (one buffer for the whole layout; every batch indexes it with its own `board_offset`). Tables in row order
  still work with the identity index. `TerminalParams` and the slot numbers live in
  `src/metal/terminal_kernels.h` so tests and bench no longer duplicate the struct.
* **Why a buffer rather than a per-batch remapped table**: a batch is one chunk of river instances, and with
  isomorphism a chunk's boards are not contiguous in the unique-board list (m1.md), so an offset cannot
  express the mapping. One `ushort` per row costs 2.9 KB for a flop solve.
* **Tests**: `metal_*_scan_matches_naive` now map 7 rows onto 5 tables out of order, with duplicates and a
  nonzero `board_offset`. The layout tests run every batch in place in the arena, check that the index maps
  each row to its instance's 5 cards, compare every (terminal, row) item with the CPU `showdown_scan<1>` /
  `fold_scan<1>` on the row's table board, and compare a sample (all rows for the turn layouts, rows with
  index % 11 == 0 for the isomorphic one) with the O(n^2) naive references. Tables are built in one of three
  orders: row order with the identity index; unique boards with `river_board_index()`; or unique boards in a
  shuffled table order with the index composed with the shuffle. `layout_batches_on_gpu_match_naive`
  (turn-root layouts, no isomorphism) uses row order and the shuffled order: without isomorphism
  `river_board_index()` is the identity, so only the shuffled order tests the indirection there.
  `isomorphic_layout_batches_on_gpu_use_unique_board_tables` builds a flop layout on QsJh2h with the SRP
  ranges and `isomorphic_outcomes` (1,429 rows, 799 tables; single chunk and 5-turn chunks with a 2-slot
  scratch ring) and runs both unique-board orders. Reverting the kernel to `board_offset + b` makes all four
  kernel tests fail (checked, including both layout tests).
* **Cost**: about 1-3% on showdowns, none on folds (the review's own interleaved A/B measured 2-3%,
  e.g. L4/512 OOP 28.5 → 29.1, IP 27.2 → 28.1). Interleaved A/B of the old and new binaries (4 gated
  rounds, min GPU time per direction, OOP / IP traverses): showdown L4/512 28.2 / 26.6 → 28.7 / 27.4 ns per
  terminal, fold L4/64 22.8 / 19.5 → 22.9 / 19.7 ns. The bench also times the production configuration
  with tables in a shuffled board order reached through a non-identity index: no slower than the identity
  index (showdown 27.0 vs 28.1, fold 21.3 vs 21.3), so the scattered table access of isomorphic layouts
  costs nothing measurable. A host flag that skips the load for an identity index was not added: the `gb` load
  is already the first load in each threadgroup, production layouts (M6, isomorphism) never have an identity
  index, and the difference is within shared-machine noise; worth re-measuring on an idle machine.

## 3. Part B: CPU terminal kernels

### 3.1 Starting point

The M5 first pass (now `bench/legacy_scan.hpp`) ran W terminals of one board as W SIMD lanes. For every one
of the ~1,300 concat entries it gathered W scalars from W reach rows (W `ld1` lane inserts), kept a single
prefix accumulator (a 3-cycle add-latency chain per entry), read 11 prefix values per traverser hand and
scattered outputs one lane at a time.

Phase breakdown of that design, measured cache-hot on one P-core with a scratch harness (OOP traverses:
372 traverser / 483 opponent hands, ns per terminal): legacy 8 lanes ~370 in total. After the interleave
step below, with a single accumulator: interleave 25, scan 127, outputs 96 (86 without the stores). The scan
was bound by the add-latency chain (~3.5 cycles per entry) and the outputs by load and issue throughput.

### 3.2 What the kernels do now (W = 4Q lanes, Q quads)

1. **Interleave**: transpose the W reach rows into a lane-interleaved buffer with 4x4 in-register transposes
   (`trn1/trn2/zip1/zip2`), sequential 16-byte loads. Every later access to an opponent hand is one vector
   load per quad instead of W scalar gathers. A zero entry at index `n_opp` stands in for "no same hand".
2. **Scan** (showdown): exclusive prefix over the board's concat order with **two accumulators** (even and
   odd entries, `P[k] = a + c`), which halves the loop-carried latency at the cost of one extra add per
   entry. Scan cost 127 → ~70 ns per terminal at 8 lanes.
   **Card sums** (fold): per card list, two accumulators.
3. **Per-card table**: `A[c] = P[s_c] + P[e_c] - total / 2` (showdown) or `csum[c] - total / 2` (fold), so
   a hand needs 8 prefix reads instead of 11 (showdown: `P[g_lt] + P[g_le] - P[c1_lt] - P[c1_le] - P[c2_lt]
   - P[c2_le] + A[c1] + A[c2]`) or 3 (fold: `R[same] - A[c1] - A[c2]`).
4. **Lookup decode**: a `TravLookup` is read as two 64-bit words and the fields are extracted with shifts:
   one load instead of eight.
5. **Outputs**: 4 traverser hands at a time, transposed back in registers, so each output row gets one
   contiguous 4-float store per block. A per-hand bit mask zeroes hands blocked by the board (branch-free).
6. **Planes ("SoA by quad")**: the interleaved reach, prefix and per-card arrays are stored as one plane per
   quad (lanes 4g..4g+3) with packed runtime strides. An entry of a plane is then a single
   `ldr q, [plane, idx, lsl #4]`, with no address arithmetic per access; lane-major storage needed an
   `add` per position. About 10% faster single-thread (229 → 210 ns cache-hot, OOP, 8 lanes).

Per-thread scratch (`thread_local`, ~340 KB, sized for 16 lanes and 1,326-hand ranges); no allocation per
call. W = 1 keeps the scalar scan (the fold now stages `reach[same_hand]` first, so it is in-place safe too).

**In place.** Phase 1 consumes every reach row before anything is written, so `out[w] == reach[w]` works
for both kernels. That removes the river-fold hazard documented in `tree_layout.hpp` for CPU folds that
use these kernels (the GPU fold kernel still needs a separate output row).

### 3.3 Accuracy

f32 throughout. Max error relative to the opponent's total reach times |payoff|, vs the f64 naive reference
on the bench's real ranges: showdown 2.0e-6 (legacy 1.8e-6), fold 3.0e-7 (legacy 3.7e-7). The unit tests
hold every lane count to 1e-5 on random ranges, tie-heavy boards (board plays, quads on board), identical
ranges (same-hand correction), and 1- to 1,326-hand ranges.

### 3.4 Results

`terminal_bench` on QsJh2h with the SRP ranges, 1,176 river boards x 64 terminals, average of both
traversal directions, ns per terminal. "1 thread" is one core (P-core under user-interactive QoS),
"machine" all 12 cores via GCD. Default mode streams ~260 MB of reach and output rows per kind from DRAM;
`--hot-rows` gives each thread its own rows of 2 boards, reused for every board it runs (only the per-board
tables stream); `--in-place` writes showdown values
over the reach rows, as the solver's scratch layout does.

| ns per terminal | Showdown, 1 thread | Showdown, machine | Fold, 1 thread | Fold, machine |
|---|---|---|---|---|
| CPU f64 sweep / bins (postflop-solver style) | 2453 | 281 | 1020 | 113 |
| CPU f32 scan, 1 terminal per pass | 1544 | 164 | 619 | 75 |
| CPU f32 scan, 8 lanes, M5 first pass | 343 | 43.1 | 234 | 33.6 |
| CPU f32 scan, 4 lanes (now) | 290 | 37.3 | 189 | 31.2 |
| **CPU f32 scan, 8 lanes (now)** | **240** | **33.1** | 155 | 28.0 |
| **CPU f32 scan, 16 lanes (now)** | 242 | 32.9 | **138** | **26.8** |
| GPU scan (L4; 512 / 64 threads) | – | 28.1 | – | 21.3 |
| `--hot-rows`: M5 first pass, 8 lanes | 326 | 36.3 | 213 | 24.5 |
| `--hot-rows`: now, 8 lanes | 225 | 25.0 | 132 | 15.6 |
| `--hot-rows`: now, 16 lanes | 230 | 26.0 | 121 | 14.5 |
| `--in-place`: M5 first pass, 8 lanes | 346 | 44.3 | | |
| `--in-place`: now, 8 / 16 lanes | 229 / 239 | 31.3 / 31.2 | | |
| `--in-place`: GPU scan L4/512 | – | 26.9 | | |

Min over 4 runs x 5 interleaved rounds (12:04-12:12, runs gated on other processes using < 1.3 cores). Max
relative error of every CPU f32 row: showdown 2.0e-6, fold 3.0e-7. The `--hot-rows` rows were re-measured
after the review fix that gave each thread its own rows (before, threads running boards b and b + 16 shared
rows, a benign data race that made machine numbers pessimistic): min over 6 runs, load average ~5.

* **Single-thread**: showdown 1.43x and fold 1.70x faster than the M5 first pass; 10x (showdown) and 7x
  (fold) faster than the postflop-solver-style f64 sweep.
* **Whole machine, streaming**: the gain shrinks to 1.30x (showdown) and 1.25x (fold): the CPU is now close
  to the memory system's limit. With hot rows the gains are 1.45x and 1.69x (25.0 and 14.5 ns); one to
  twelve cores scale 9.0x there (225 → 25.0) against 7.3x when streaming (240 → 33.1). Each streamed
  terminal moves ~3.4 KB (1.9 KB reach in, 1.5 KB out), probably plus a read-for-ownership of the output
  lines when they are separate from the reach rows; writing in place gains ~5% (33.1 → 31.3).
* **CPU vs GPU**: in the streaming regime the GPU kernels are now only 1.18x (showdown, 33.1 vs 28.1) and
  1.26x (fold, 26.8 vs 21.3) faster than the whole CPU, down from 1.5-1.6x against the M5 first pass in the
  same runs (PLAN §3b quoted ~1.7x). In place: 1.16x (31.3 vs 26.9). The CPU is close to its memory limit
  in this regime; the GPU's remaining edge is mostly that it does this work without the CPU cores, which
  matters for overlap (PLAN §4.3).

### 3.5 Lane count, threads

* **Lanes**: 8 lanes is best for showdowns. 16 lanes does not help: the prefix array alone is 83 KB at 16
  lanes and, with the interleaved reach and the rows, overflows the 128 KB P-core L1. Folds have no prefix
  array, and 16 lanes is ~10% faster than 8 there. 4 lanes is ~20% slower than 8 (for groups smaller than 8).
  Recommendation for the M4 CPU backend: `showdown_scan<8>`, `fold_scan<16>` (then 8, 4, 1 for the tail of a
  terminal group).
* **Threads** (`--thread-sweep`, machine ns per terminal, showdown x8 / fold x16, streaming then hot rows;
  hot rows re-measured with per-thread rows, min over 3 runs): GCD user-initiated 35.3 / 28.0 and
  27.2 / 16.1; GCD user-interactive 35.8 / 27.0 and 27.9 / 15.6; pool of 12 threads 34.0 / 26.9 and
  26.6 / 15.2; pool of 8 (one per P-core) 37.7 / 25.6 and 30.2 / 17.8; pool of 4 60.9 / 38.9 and
  55.5 / 31.0. GCD and a 12-thread pool are within noise; 8 threads lose ~5-10% (the
  E-cores add a little); 4 threads give about half. macOS has no hard affinity; QoS is only a hint. The bench keeps GCD over boards (one work
  item = one board x all its terminals, so the board's tables stay in L1/L2).

### 3.6 What did not help

* **Software prefetch** of the next terminal group's reach rows (and of its output rows for write) while
  the current group computes: no gain, slightly worse (the hardware prefetcher already follows the 8-16
  sequential row streams).
* **Non-temporal stores** (`stnp`) for outputs: fold, machine-wide, 28 → 25 ns, but single-thread slower and
  16 lanes much worse (16 concurrent non-temporal streams). In a solver the cfv rows are read back right away
  by the bottom-up pass, so evicting them would cost more than the bench saves. Not adopted.
* **16 lanes for showdowns** (L1 capacity, above).
* **Two independent scan streams** instead of two accumulators: scanning the global segment backward as
  negated suffix sums and the card lists forward needs no gap slot (both frames are 0 at the shared position
  `n_valid`), and the formula only changes `-total` into `+total`. But the card-list stream is twice as long
  and stays latency-bound: slower than two accumulators (115 vs 96 ns cache-hot including the interleave).
  More streams would need gap slots in the concat layout (a CPU-specific table).
* **Folding `A[c]` into the card-segment prefixes** (6 instead of 8 loads per hand): each card segment needs
  its own frame, which needs gap slots between segments and a card-sum pre-pass over 2 x n_valid entries.
  Estimated pre-pass cost about equals the saving. Not done.
* **`ldrh` per lookup field** instead of two 64-bit loads: 236 vs 210 ns cache-hot (the output loop is
  load- and issue-bound).

## 4. Deviations from the brief

* None in the kernel signatures or semantics. Additive behaviour: `W = 16` instances and in-place safety.
* `src/metal/terminal_kernels.h` is new host code shared by tests and bench; there is still no host-side
  wrapper class for the kernels (M6).

## 5. Open questions

* The PoC's GPU-over-CPU claim for terminals is now small in isolation (~1.15-1.25x streaming). The case for
  `hybrid` rests on overlap: the GPU evaluates terminals while the CPU does node math (PLAN §4.3). Worth
  re-measuring in-solver, where rows were just written by the top-down pass and are partly cache-resident
  (the `--hot-rows` and `--in-place` numbers bracket that).
* A GPU equivalent of `--hot-rows` is not in the bench (the kernels address rows by terminal and board), so
  the cache-resident CPU numbers have no GPU counterpart yet.
* The CPU kernels are now load- and issue-bound in the output phase (~8 cycles per hand at 8 lanes). The next
  step would be a CPU-specific table: gap slots to allow 3-4 scan streams and per-segment frames (dropping
  the `A` loads). Expected gain ~10-15% single-thread, less machine-wide while streaming.
