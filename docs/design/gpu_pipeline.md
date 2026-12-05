# GPU terminal pipeline (GPU side of M6)

Status: implemented 2026-12-05 on branch `gpu-pipeline` (based on the `kernels` commit b82a266: kernels read
a per-row `board_index`). Measured on the shared M4 Pro dev machine while other agents were running (load
average 5-8). All timings are indicative, min (or median) of 3-5 repetitions.

## 1. What is here

| File | Contents |
|---|---|
| `src/metal/terminal_pipeline.h` | `gs::metal::TerminalPipeline`: plain C++ header (pimpl), so solver `.cpp` files can include it |
| `src/metal/terminal_pipeline.mm` | implementation (Objective-C++) |
| `tests/test_terminal_pipeline.mm` | 3 tests: small layouts and the isomorphic QsJh2h SRP layout vs the CPU scan kernels (every item) and the naive reference (sample), several chunks in flight, both traversers, both encode and wait modes, repeated iterations; ring-conflict detection (in order and out of order), `acquire`, separate fold/showdown submissions, option and range validation |
| `bench/gpu_pipeline_bench.mm` | per-chunk GPU time, submit cost, latencies, N in flight, overlap headroom on the PLAN §3a large tree |

No kernel, layout, tree or solver code was changed.

## 2. API

```cpp
#include "metal/terminal_pipeline.h"

gs::metal::Context ctx;
gs::metal::TerminalPipeline pipe(ctx, layout, arena);          // setup, once per solve
pipe.acquire(chunk);                                            // the chunk's scratch rows are free
...                                                             // CPU writes the chunk's reach rows
gs::metal::TerminalTicket t = pipe.submit(chunk, traverser);   // async: all river terminals of the chunk
...                                                             // CPU does other work
pipe.wait(t);    // or pipe.poll(t)                             // cfv rows of the chunk are now valid
```

* **Constructor** `(Context&, const TreeLayout&, Arena&, TerminalPipelineOptions = {}, tables = {})`.
  `layout` and `arena` must outlive the pipeline. Optionally pass the two `RiverTerminalIndex` objects
  (traverser p: `trav = hands(p)`, `opp = hands(1 - p)`, over `unique_river_boards()`) if the CPU backend
  already built them; otherwise the pipeline builds them (~50-70 ms for both directions on the large tree).
  The tables are only read during construction.
* **`acquire(chunk, kinds = kAllTerminals)`**: blocks until no submission in flight touches the chunk's
  scratch rows: the same chunk with a common kind, or (pooled river scratch) any chunk with the same
  `chunk % scratch_ring`. The solver calls it before it starts writing the chunk's rows (top-down), which is
  when the hazard starts. In the M6 loop (section 5) it returns at once, because the ring-mate was waited
  for before its bottom-up; it makes the ring rule explicit and safe for other call orders.
* **`submit(chunk, traverser, kinds = kAllTerminals)`**: one command buffer with one compute encoder that
  holds the chunk's river fold batch and showdown batch. Returns at once. `kinds` can restrict it to folds or
  showdowns, so the solver can keep one kind on the CPU for load balancing. Fold and showdown rows of a chunk
  are disjoint, so the two kinds may also be submitted separately and be in flight together. Submissions
  use `max_in_flight()` resource slots round-robin; if the next slot is busy, `submit` blocks until its
  submission completes. It throws `std::logic_error` if a submission still running on the GPU touches the
  same rows (the `acquire` rule). That check is a debugging aid that runs after the fact (the caller has
  already written the rows); it runs before the wait for the reused slot, so it also fires for in-order
  submission of chunk `c + scratch_ring` while chunk `c` still runs.
* **`poll(t)`, `wait(t)`, `wait_all()`**: completion. `wait` spins for `spin_us` (default 200 µs) and then
  blocks on a per-slot `std::atomic` (C++20 `atomic::wait`). When `poll`/`wait` report completion from the
  event value, an acquire fence orders the caller's later reads of the cfv rows after it.
* **Errors**: a command buffer that fails on the GPU is fatal: every later `submit`/`wait`/`wait_all` throws
  `std::runtime_error`. In `kEventSpin` mode, `wait(t)` can return when the GPU signals `t`'s event, before
  `t`'s completion handler has recorded the failure (0-20 µs later). The failure is then reported by a later
  call, at the latest by `wait_all()` (which waits for every handler), so a failed solve still aborts, after
  using garbage cfv for at most the rest of that traversal. `kHandler` mode reports it on `wait(t)` itself.
  (GPU failures here would be page faults or timeouts, i.e. bugs, not conditions to recover from.)
* **`timing(t)`**: `submit_begin/end` (CPU), `gpu_start/end` (`MTLCommandBuffer` GPU times), all in
  `host_time_seconds()` (mach absolute time). Valid until `max_in_flight()` later submissions.
* `items(chunk, kinds)`, `real_items(...)`, `table_bytes()`, `scratch_bytes()` for statistics.

Threading: `submit`, `wait` and `wait_all` are called from one thread (the solver's orchestrating thread).
`poll` only reads atomics and the slot's event, so it can be called from any thread. Metal's completion
handlers touch only per-slot atomics.

**Options** (`TerminalPipelineOptions`): kernel lanes and threads per kind (default showdown L4/512, fold
L4/64, the PLAN §3b best configurations), `max_in_flight` (default `min(scratch_ring or 3, num_chunks)`),
`encode` (`kDirect` default, `kIndirect`), `wait` (`kEventSpin` default, `kHandler`),
`concurrent_dispatch` (default on), `spin_us`.

## 3. Decisions

**Wrap only the scratch region.** River terminal rows live in `kScratch`; regrets and cumulative strategy are
never touched by the GPU. The scratch region is page-aligned (M2), so `newBufferWithBytesNoCopy` wraps it
directly: 3.16 GiB (QsJh2h with isomorphism) or 3.65 GiB (rainbow) at chunk 4 / ring 3. Wrapping the whole
arena (14.8 / 22.9 GiB, lazily committed `mmap`) would make Metal map and wire memory that the GPU never
reads, and would get close to `maxBufferLength` (28.7 GB here).

**Static tables over unique boards.** One `RiverTerminalIndex` per traversal direction over
`unique_river_boards()`, with `river_board_index()` as the kernels' `board_index` buffer (the `kernels`
branch change). Large tree: 15.2 MB (QsJh2h, 799 boards) / 22.4 MB (rainbow, 1,176 boards) for both
directions, including payoffs, parameters and the board index.

**Everything per (traverser, chunk, kind) is precomputed.** `TerminalParams` sit in one buffer,
`[traverser][chunk][kind]` with 256-byte spacing, bound with `setBuffer:offset:`. Payoffs are one buffer
per (kind, traverser) (they are identical in every chunk, `TerminalGroup`). The threadgroup memory length of
the showdown kernel is precomputed per direction. `submit()` then does: one `commandBufferWithUnretainedReferences`, one
encoder, 2 x (pipeline + 9 buffer bindings + dispatch), `encodeSignalEvent`, `addCompletedHandler` with a
handler block created once per slot (adding a heap block is a retain, not a copy), `commit`. It runs inside
an `@autoreleasepool`, so a solver thread without a run loop does not accumulate autoreleased objects. No
heap allocation happens on our side. A test checks that `device.currentAllocatedSize` does not grow over
iterations.

**Untracked hazard tracking, its own queue, concurrent encoder.** All buffers are created with
`MTLResourceHazardTrackingModeUntracked`. Within a chunk the fold and showdown batches write disjoint rows,
so they go into one `MTLDispatchTypeConcurrent` encoder. Across chunks in flight the ring slots are disjoint
(this is checked at `submit`), so consecutive command buffers may overlap on the GPU. That overlap is worth
~7% (section 4: N=1 vs N=2; with tracked resources Metal would serialize them). The pipeline uses its own
`MTLCommandQueue`, so other GPU work on the `Context` queue does not order against it.

**Completion: per-slot `MTLSharedEvent` plus completed handler.** Slots are reused round-robin only after
their previous handler ran (the destructor also waits until each handler's last access to its slot, a
separate `exited` counter stored after `notify_all`), so each slot's event value and `done` counter are monotonic. This holds even if
command buffers finish out of order (they can, since they overlap). The handler records GPU times and
errors and wakes `wait`. In `kEventSpin` mode, `poll`/`wait` also read the event the GPU signals at the end
of the command buffer. **Measured: no latency difference** (GPU end → `wait` returns: 77-103 µs in both
modes). Both are kept: the event costs nothing, and a later GPU stage can `encodeWaitForEvent` on it
without a CPU round trip.

**Indirect command buffers (ICB): measured, not adopted (kept as `EncodeMode::kIndirect`).** One ICB holds
all `2 x chunks x 2` commands, built at setup with pipelines created with `supportIndirectCommandBuffers`.
`submit` then declares resources with `useResource(s)` and calls `executeCommandsInBuffer` with a range.
* The CPU gains nothing: submit costs 5-6 µs either way. A chunk has only 2 dispatches, so encoding them
  costs ~1 µs, and the rest is creating and committing the command buffer.
* GPU throughput gets 3-5% worse: consecutive ICB command buffers did not overlap on the GPU. The sum of
  per-command-buffer GPU times equals the GPU span, while direct-encoded ones overlap.

**Argument buffers: not adopted.** The kernels take 9 individually bound buffers. Binding them costs 18
`setBuffer` calls per submission (well under 1 µs). Argument buffers would mean changing the kernel
signatures (owned by the `kernels` branch), and they cannot reduce the ~5 µs floor, which is command-buffer
creation and commit.

**`max_in_flight` defaults to the scratch ring (3).** Two in flight already reach peak throughput (section 4);
the third is slack for jitter in the CPU's chunk time.

## 4. Measurements (`build/bench/gpu_pipeline_bench`, large tree, chunk 4, ring 3)

PLAN §3a large tree (flop 33/75% + 3x, turn/river 50/100% + 3x), SRP BTN vs BB, 372 / 483 hands.
"Items" are (terminal slot, board) pairs including lane padding; per traverser:

| Spot | River boards (unique) | Chunks | Fold items | Showdown items | Per chunk |
|---|---|---|---|---|---|
| QsJh2h, isomorphism | 1,429 (799) | 9 | 1.08 M | 1.33 M | ~268 k |
| QsJh2d, rainbow, no isomorphism | 2,352 (1,176) | 13 (last has 1 turn card) | 1.78 M | 2.19 M | ~305 k |

**Per-chunk GPU time, one submission at a time** (sum over chunks, min over 5 reps):

| Spot | trav | fold | showdown | both | per chunk (median) |
|---|---|---|---|---|---|
| QsJh2h | 0 (OOP) | 24.5 ms, 22.7 ns/item | 33.6 ms, 25.2 ns/item | 57.8 ms, 24.0 ns/item | 6.3 ms |
| QsJh2h | 1 (IP) | 20.4 ms, 18.9 ns/item | 33.8 ms, 25.4 ns/item | 54.7 ms, 22.7 ns/item | 6.0 ms |
| QsJh2d | 0 | 38.9 ms, 21.9 ns/item | 55.9 ms, 25.5 ns/item | 94.1 ms, 23.7 ns/item | 7.7 ms |
| QsJh2d | 1 | 32.9 ms, 18.5 ns/item | 56.2 ms, 25.6 ns/item | 89.5 ms, 22.5 ns/item | 7.3 ms |

Compared with the isolated-kernel numbers of PLAN §3b (showdown 27-28, fold 20-22 ns per terminal):
showdown runs better in the pipeline (25.2-25.6 ns), plausibly because a chunk batch is wider (~930
showdown terminals x 156-192 boards) than §3b's 64 terminals x 1,176 boards. Fold is about equal: traverser
1 is better (18.5-18.9 ns), traverser 0 slightly worse (21.9-22.7 ns here, 23.1 in the review run; about
5-10% above traverser 1, likely because its opponent range is the larger one, 483 hands).

**Submit cost and latencies** (1 in flight, median):

| | submit() CPU | commit → GPU start | GPU end → wait() returns |
|---|---|---|---|
| direct, event-spin | 5.0-5.5 µs (up to 28 µs on a busy machine) | 67-92 µs | 76-102 µs |
| indirect (ICB), event-spin | 5.5-5.8 µs | 69-94 µs | 77-103 µs |
| direct, handler | 5.1-5.8 µs | 67-100 µs | 77-100 µs |

Review round 1 (conflict check moved before the slot wait, kinds-aware conflicts, `acquire`, acquire fence):
interleaved A/B against the previous commit, 3 runs each (load 3-5): submit min 6.2-8.1 µs vs 5.2-8.6 µs,
N=3 wall 53.0-54.3 ms vs 52.6-53.0 ms; no difference beyond the noise.

So a command buffer costs ~150-190 µs of round-trip latency (cf. PLAN §3: ~108 µs for an empty one). It is
hidden as soon as 2 submissions are in flight.

**All chunks of one traverser, N in flight** (wall time from the first submit to the last wait, no CPU work):

| Spot | N=1 | N=2 | N=3 | N=3 ICB | CPU time in submit() |
|---|---|---|---|---|---|
| QsJh2h | 57.0 ms (23.6 ns/item) | 53.2 ms | **53.1 ms (22.0 ns/item, 45 M items/s)** | 54.9 ms | 0.3-0.6 ms (0.5-1% of wall) |
| QsJh2d | 91.9 ms (23.2 ns/item) | 86.7 ms | **85.8 ms (21.6 ns/item, 46 M items/s)** | 90.3 ms | 0.2-1.0 ms |

Chunk size barely matters for GPU throughput: QsJh2h with chunks of 2 or 1 turn cards (18 / 36 submissions)
gives 52.0 / 52.5 ms at N=3. At N=1 the round trips show: 58.5 / 63.2 ms.

Per iteration (two traversals), the GPU's terminal work is ~106 ms (QsJh2h) or ~172 ms (rainbow). For
comparison, postflop-solver's large QsJh2h iteration is 867 ms on 12 threads, ~64% of it terminals (§3a).

**Overlap headroom.** The M6 loop (section 5) is run with CPU work between submissions, 3 in flight:

*(a) Synthetic CPU work* (spinning, no memory traffic): X per chunk, half before submit (top-down), half
after wait (bottom-up).

| CPU per chunk / GPU per chunk | QsJh2h wall (ideal = max(CPU, GPU)) | hidden | QsJh2d wall (ideal) | hidden |
|---|---|---|---|---|
| 50% | 56.3 ms (53.1) | 88% of CPU time | 91.6 ms (85.8) | 87% |
| 100% | 59.2 ms (53.1) | 89% | 96.3 ms (85.8) | 88% |
| 150% (CPU-bound, the M6 regime) | 79.8 ms (79.7) | **100% of GPU time** | 129.1 ms (128.8) | 100% |

What is not hidden is the pipeline fill and drain: the first chunk's top-down and the last chunk's
bottom-up, about one chunk's CPU work. With chunks of 1 turn card it drops to 6% (94% hidden). The CPU thread
that submits is free >99% of the time: `submit()` takes 0.5-1% of the wall time, and waiting is free time.

*(b) Memory traffic of the terminal rows*: all cores (GCD) write every terminal reach row of the chunk
before `submit` (`reach = src x w`, 483 floats) and reduce every cfv row after `wait`. This is only the
terminal-row part of the real top-down and bottom-up passes.

| Spot, trav | CPU alone | GPU alone | pipelined | serial | CPU work under overlap | cmd-buffer GPU time under overlap |
|---|---|---|---|---|---|---|
| QsJh2h, 0 | 102 ms | 53 ms | 136 ms | 155 ms | +33% | +14% |
| QsJh2h, 1 | 126 ms | 53 ms | 151 ms | 179 ms | +19% | +20% |
| QsJh2d, 0 | 231 ms | 86 ms | 262 ms | 316 ms | +11% | +36% |
| QsJh2d, 1 | 213 ms | 86 ms | 257 ms | 299 ms | +20% | +25% |

Takeaways:
* **Bandwidth contention is real.** When both sides stream terminal rows at the same time, each slows by
  10-35%, so pipelining recovers only part of the GPU time (QsJh2h: 155 → 136 ms instead of → 102 ms).
* **The terminal rows themselves are a large DRAM cost in the hybrid.** Rainbow: 3.97 M items x 483 floats
  = 7.7 GB of reach rows per traversal that the CPU writes and the GPU reads, plus cfv rows of similar size
  going the other way. That is ~30 GB per traversal across the two devices, ~130 ms at the 232 GB/s
  combined roofline (PLAN §3). A CPU-only backend can evaluate a terminal while its reach row is still in
  cache, so it never pays this. This is the main risk for M6 (section 6).

## 5. How the M6 solver calls it

Setup, once per solve:

```cpp
TreeLayout layout(tree, flop, hands, {.chunk_size = 4, .scratch_ring = 3, .use_isomorphism = true},
                  isomorphic_outcomes, weights);
Arena arena(layout.arena_bytes());
RiverTerminalIndex ix[2] = {{hands[0], hands[1], layout.unique_river_boards()},
                            {hands[1], hands[0], layout.unique_river_boards()}};   // shared with CPU kernels
metal::Context ctx;
metal::TerminalPipeline gpu(ctx, layout, arena, {}, {&ix[0], &ix[1]});
const int C = layout.num_chunks(), W = gpu.max_in_flight();   // W <= scratch_ring
```

Per iteration, per traverser p (alternating updates):

```cpp
top_down_flop_level(p);                       // flop nodes (chunk 0 of the flop street); not pooled
std::vector<TerminalTicket> t(C);             // (allocate once per solve in real code)
auto issue = [&](int c) {
  gpu.acquire(c);                             // ring slot free (returns at once in this loop order)
  top_down_chunk(c, p);                       // turn + river levels of chunk c: regret matching, reach;
                                              // writes every river terminal's reach row (reach_offset)
  t[c] = gpu.submit(c, p);                    // river folds + showdowns of chunk c on the GPU
};
for (int c = 0; c < std::min(C, W - 1); ++c) issue(c);
for (int c = 0; c < C; ++c) {
  if (c + W - 1 < C) issue(c + W - 1);       // CPU: next chunk's top-down while the GPU runs chunk c
  cpu_terminals_off_river(c, p);              // turn folds / anything not on the GPU (could also go here)
  gpu.wait(t[c]);                             // usually already done when CPU-bound
  bottom_up_chunk(c, p);                      // reads cfv rows (cfv_offset), exactly num_hands(p) entries;
                                              // regret / strategy updates; accumulates the flop-level
                                              // chance cfv (row 1, not pooled)
}
bottom_up_flop_level(p);
```

Rules:
* **Ring**: at any time the live chunks are `c` (bottom-up), up to `W - 1` submitted chunks, and the one in
  top-down. With `W = scratch_ring = 3` that is exactly the ring: `issue(c + 2)` happens after
  `bottom_up(c - 1)` finished, and `c + 2` shares its slot with `c - 1`. `acquire(c + 2)` makes this explicit
  (it waits if the order is ever changed); `submit` throws if a running submission shares the slot.
* **Reach rows must be fully written before `submit`.** `commit` orders the CPU's earlier stores before the
  GPU's reads on unified memory. Results must not be read before `wait`/`poll`.
* **Valid entries** (M2 §4.2): the cfv row of a showdown is in place over the reach, valid on
  `[0, num_hands(p))`. River fold cfv is in row 1.
* **Within a chunk the worker threads** (M4's thread pool) do the top-down and bottom-up. Only the
  orchestrating thread calls `submit`/`wait`. `wait` spins up to 200 µs and then sleeps, so one core is not
  burned while the GPU works.
* **Load balancing**: if the GPU becomes the bottleneck (it does not on these trees, see §4), submit
  `kShowdownTerminals` only and evaluate the folds with the CPU NEON kernel in `bottom_up_chunk`.
* Exploitability (best response) uses the same loop with the same tickets. Only the node ops differ.

## 6. Open questions

* **Terminal-row DRAM traffic** (§4b) is the main cost the hybrid adds. Options, in order of effort:
  1. **Fuse reach into the GPU kernel.** Pass the parent's reach row and the action's strategy row instead of
     a materialized terminal reach row. The parent reach is shared by its fold and call children, so the CPU
     writes nothing per terminal and the GPU reads ~the same bytes. This needs a kernel variant (gather
     from `parent_reach * sigma`), owned by the `kernels` branch.
  2. **Fuse the bottom-up step into the GPU**: have it write `sigma_a * cfv_a` sums per parent.
  3. **Smaller chunks**, so that rows written by the CPU are still in the SLC when the GPU reads them. This
     is unlikely to help: a chunk of 1 turn card is still ~250 MB of reach rows.
* **Contention-aware scheduling**: the CPU top-down of chunk c+1 and the GPU both stream at the same time.
  A real solver profile (M6) will tell whether the 10-35% slowdowns measured here hold when the CPU also
  streams regrets.
* **Chunk size**: 1-2 turn cards hide more of the fill/drain (94% vs 88%) at no GPU cost. The scratch ring
  shrinks too. The CPU side (per-chunk parallelism for M4's thread pool) decides.
* **Latency**: ~70 µs to start and ~80-100 µs to notice completion per command buffer, with no difference
  between event polling and the completed handler. Irrelevant with 2+ in flight. It would matter for a
  `metal_full` backend with many dependent stages, which should chain stages GPU-side with
  `encodeWaitForEvent` on the slot events.
* **Indirect command buffers serialize** consecutive command buffers in this test (no cross-buffer overlap).
  Not investigated further since they bring no CPU gain here.
* **Thermals and an idle machine**: all numbers were taken under load from other agents. The orchestrator
  should re-run `gpu_pipeline_bench --reps 7` on an idle machine.
