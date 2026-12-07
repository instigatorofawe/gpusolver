# Hybrid live queries copy only what they read (eng/hybrid-query-copy, 2026-12-07)

Branch `eng/hybrid-query-copy` from `main` at a946dda. Fixes finding 1 of the S3b box measurements
(`gui_s3b.md`, "Linux / CUDA results", branch `s3/box`): on CUDA every live query during a solve copied the
GPU's shards back to the host.

## 1. Cause

`HybridSolver::average_strategy` and `current_strategy` (`src/hybrid/hybrid_solver_impl.hpp`) called
`ensure_host_current(kShardCumulative)` / `ensure_host_current(kShardRegrets)` before every read. The
orchestration kept one stale flag per half, set by every `iterate()`. So the first strategy read after an
iteration copied the whole cumulative (or regret) half of every device shard back to the arena, whatever it
read. That includes a flop node's strategy, whose rows never leave the host.

A navigation query (`api::NodeQuery` with `kStrategy | kReach`, the G-QoS harness's load, the GUI's Browser
tab) reads the average strategy of the node and of each decision ancestor. One query per iteration therefore
paid one whole-half sync: on S4 (86% of the river boards on the GPU) several GB through pinned staging (a
DRAM-bound host `memcpy`, `multiplatform.md §5.2`), about 0.38 s. The harness showed S4 hybrid at 0.62 of its
pure iteration rate with one query per second. In the GUI the Browser tab kept 0.71 (S3) and 0.29 (S4) of
bench's throughput, and running navigation p95 was 1084 ms on S4. Metal's unified memory makes the sync a
no-op, so the Mac never showed it.

## 2. Design

* **Optional device hook** `sync_rows_to_host(std::span<const ByteRange> rows)` (`gpu_device.hpp`). It copies
  only these arena ranges back. Each range lies inside one shard segment and is one river decision
  instance's regrets or cumulative strategy. It runs under the same conditions as `sync_shards_to_host`:
  every submitted part has completed. Devices without it (Metal) keep the whole-half call, which is a
  no-op there.
* **Orchestration** (`read_instance(half, NodeRef)`, called by `average_strategy` / `current_strategy`, which
  hold the lock it returns while they read):
  1. Return if the half is current on the host (an atomic flag, as before).
  2. Return if the instance is not a river decision instance on the device's boards (`on_device`: river
     node, offload on, board below its turn's `gpu_end`). The host's copy is then the only one, so flop,
     turn and CPU-board river reads take no lock and copy nothing.
  3. Otherwise take `row_readers` shared, then `sync_mutex`. If the row is already held, return holding the
     shared lock. The host keeps one bit per (river decision node, river board) and half, `host_rows`,
     cleared by `iterate()`.
  4. Otherwise copy exactly the bytes the accessor reads, `layout.offset(kind, node, board)` and
     `node_bytes(kind, node)`, set the bit, and return holding the shared lock.
* **Fallback for walks.** After `HybridSolver::kRowSyncLimit` (1024) row copies of a half in one iteration,
  the next miss syncs the whole half, and the half is then current. Some callers read every instance: the
  strategy sections of a save (`gsol.cpp`, `strategy_section`) and the CPU value pass
  (`ValueEvaluator::generic_pass`, only when `average_cfv` is unavailable). Per-row copies would cost them
  about 10 µs per row, on hundreds of thousands of rows on S4. With the fallback a walk costs at most 1024
  small copies more than before.
* **Bitwise.** A row copy moves the device's bytes into their arena slot, as the whole-half copy does for
  every row. A read therefore returns exactly what it returned after a whole sync. The device's storage is
  never written by a row sync, so training is unchanged. Rows are only copied between iterate calls (the
  existing contract), and a training traversal invalidates all of them (`forget_rows`, at the start of
  `iterate()`).
* **CUDA** (`CudaDevice::sync_rows_to_host`). The arena ranges map to device ranges through the resident
  layout's segments, indexed by arena offset (`ResidentLayout::segment_of`, built with the layout and shared
  with `set_locked_rows` and the host model). They are merged and copied with the existing chunked transfer
  (`transfer_ranges`, the generalized `transfer_shards`), with one lane only: `cudaMemcpyAsync` device →
  pinned staging on copy stream 0, `cudaStreamSynchronize`, then `memcpy` into the arena on the calling
  thread, with no extra threads. Ordering is the whole-sync one: the copy stream is non-blocking, and the host
  has already observed every part's end event (and `apply_locked_rows` waited for its copy kernel) before any
  query runs. New counters: `row_syncs_to_host`, `rows_to_host`, `row_bytes_to_host`. The `shard_*` counters
  keep counting whole-half syncs only.
* **ResidentHostDevice** (test model of CUDA's memory) does the same through its segments. It records the
  rows it copied and poisons them with NaN again at the next training submit, together with the halves. A
  read that skips its row sync, or reads the wrong half, therefore returns NaN.
* **Concurrency.** Reads may come from several threads, between iterations, as before. The bitset and the
  row counters live under `sync_mutex`, as the whole sync already did. A read of a copied row holds
  `row_readers` shared while it reads, and a whole-half copy (`ensure_host_current`: the fallback, `arena()`,
  evaluations on the CPU) takes it exclusively first. A whole-half copy rewrites the bytes of rows already
  copied, with the same values, so without the lock it would race with their readers (review finding 1, §7).
  No other thread reads a row while it is being copied: a reader of the same row first sees its bit, which
  is set under `sync_mutex` after the copy. Host-owned reads and reads of a current half stay lock-free: no
  copy writes their bytes.

## 3. What each query kind copies (CUDA, `gpu_evaluation` on: the default)

| Query | What it reads | Copied back before | Copied back now |
|---|---|---|---|
| Node strategy (`NodeView` `kStrategy`, `Navigator::strategy1326`) | `average_strategy` of the node | the whole cumulative half (first read per iteration) | nothing on the flop / turn / CPU river boards; one row (`node_bytes`) for a device river instance |
| Reach, matchups, real frequency (`kReach`, `Navigator::reaches`, `ValueEvaluator::reach` / `matchups`) | `average_strategy` of each decision ancestor on the path | the whole cumulative half | the rows of the river ancestors on device boards (≤ the river depth); nothing above the river |
| Current strategy (`current_strategy`) | the instance's regrets | the whole regret half | nothing, or its regrets row |
| Value pass (EV / EQR, `ValueEvaluator::value_pass`) | `average_cfv` (device evaluation) plus `average_strategy` of upper-street instances (`finish_pass`) | nothing (device) | nothing |
| Node values of an upper-street node | stored value-pass rows plus reach | nothing | nothing |
| Node values of a river node (`ValueEvaluator::eval`) | `average_strategy` of the node's river subtree on its board | the whole cumulative half | the subtree's decision rows on that board, if it is a device board |
| Equity (`kEquity`) | reach plus showdown sweeps | as reach | as reach |
| Exploitability / best response, `root_values`, `current_values` | device evaluation | nothing | nothing |
| Best response with locked rows on device boards | every river instance (the device kernels ignore locks) | the whole cumulative half | the whole cumulative half (unchanged) |
| Any evaluation with `gpu_evaluation` off | every river instance | the whole cumulative half | the whole cumulative half (unchanged) |
| `set_locks` with unlocked (one-shot) writes on device boards | writes rows; untouched rows must survive | both halves back, both forward | unchanged |
| `set_locks` locked rows | nothing read; both sides written | nothing | nothing |
| `set_average_strategy` (file loads) | writes one instance | the cumulative half back and forward | unchanged (loads run before training, when nothing is stale) |
| Save: strategy sections | `average_strategy` of every instance | the whole cumulative half | 1024 rows, then the whole cumulative half |
| Save: Full state (`arena()`), continuation (`state_arena()`) | everything | both halves | both halves (unchanged) |

On Metal nothing changes: unified memory, and the whole-half calls are no-ops.

## 4. Tests

New bodies in `tests/hybrid_suite.hpp`, registered on every device:

* `strategy_reads_copy_only_their_rows` (`hybrid_host_strategy_reads_copy_only_their_rows` on
  `ResidentHostDevice`, `cuda_hybrid_strategy_reads_copy_only_their_rows` on CUDA). It uses a flop spot at
  f = 0.5 (40,092 host-owned and 40,656 device decision instances) and the device's counters:
  * (a) Reads of every host-owned instance, both halves, copy nothing.
  * (b) A device instance copies exactly its row of the half it reads (byte count checked), and nothing on
    a repeated read.
  * (c) Every device instance's answers equal those of a solver whose state was forced whole (`arena()`),
    bitwise. After 1024 rows per half, the next miss copies the whole half (2,048 rows and 2 whole syncs
    counted).
  * (d) Training after the reads is bitwise training without them, and the next iteration's read copies the
    row again.
* `concurrent_strategy_reads` (`hybrid_host_*` on both memory models, `solver_hybrid_*` on Metal,
  `cuda_hybrid_*`; added for review finding 1). Four threads read every instance (80,748) in their own
  orders, twice, with an `arena()` on one thread in the second round, so row copies, both halves' fallbacks
  and a whole sync overlap other threads' reads of copied rows. Every answer equals a forced whole sync's,
  bitwise, and training afterwards equals an unread solve. Under ThreadSanitizer (§5.1) it is clean, and it
  reports the race when the whole sync does not wait for the readers.
* `reads_between_iterations_change_nothing` (`hybrid_host_*` on both memory models, `solver_hybrid_*` on
  Metal, `cuda_hybrid_*`). It reads a rotating sample of every street's instances (both halves, each twice)
  between six iterations. The solve equals an unread solve bitwise, and each answer equals the answer after
  a forced whole sync.
* `hybrid_host_full_offload_is_cpu_bitwise` now also reads strategies between its rounds on the resident
  model. The answers equal `CpuSolver`'s bitwise, and the solve stays bitwise `CpuSolver`'s.
* Updated expectations: `hybrid_host_half_syncs`, `hybrid_host_device_evaluation_syncs_nothing` and
  `cuda_hybrid_half_syncs` now expect a row, not a half, for a strategy read.

Results per platform: §5.

## 5. Results

### 5.1 Tests per platform

After the review fixes (§7; 319bea9):

| Platform | Build | Result |
|---|---|---|
| macOS (M4 Pro, Metal), Release, `-j6` | no new warnings | `ctest` 25/25 (`gpusolver_schema_validate` skipped as on main); `gpusolver_tests` 411/411 |
| Linux arm64 (Docker `gpusolver-dev:24.04`, clang, Makefiles) | no warnings | `ctest` 25/25 (schema validation skipped); `gpusolver_tests` 381/381 |
| Linux box (Ryzen 7 9700X, RTX 5070, CUDA 13.0; `linux-clang-cuda`, Ninja, `-DCMAKE_CUDA_ARCHITECTURES=120`, `-j16`) | no warnings | `ctest` 26/26 (schema validation skipped); `gpusolver_cuda_tests` 43/43; `gpusolver_tests` 386/386 |

Before the review (c7a9eae): macOS 409/409, Linux arm64 `ctest` 25/25, box `gpusolver_cuda_tests` 42/42.

**ThreadSanitizer** (box, clang 18, CPU-only build, `-fsanitize=thread -shared-libsan`; the test binary
replaces `operator new`, which the static runtime rejects): `hybrid_host_concurrent_strategy_reads`,
`hybrid_host_strategy_reads_copy_only_their_rows` and `hybrid_host_reads_between_iterations_change_nothing`
report nothing. With the whole sync's exclusive lock removed (one line), `hybrid_host_concurrent_*` reports 3
data races: `copy_halves`' `memcpy` (from `ensure_host_current`) against `normalize_rows` reading a copied row
under the shared lock, finding 1 exactly. The Docker image has no arm64 TSan runtime, hence the box.

The box build carried the `s3/box` commit 6297e40 (the Linux port of `tools/gqos`) as an uncommitted patch,
so that the harness builds there. It is not part of this branch: it lands with `s3/box`.

One row read against a forced whole sync, on the test spot (`strategy_reads_copy_only_their_rows`; 384-byte
rows, 17 MB per half on CUDA):

| Device | One row read | Forced whole sync (both halves) |
|---|---|---|
| CUDA, RTX 5070 | 0.018 ms | 4.70 ms |
| ResidentHostDevice, M4 Pro | 0.025 ms | 1.94 ms |
| ResidentHostDevice, Linux arm64 Docker | 0.003 ms | 1.82 ms |

### 5.2 G-QoS harness on the box

`gqos --spot <spot> --backend hybrid --rounds 1 --window W --warmup 2`, with W = 20 s on S3 and 60 s on S4.
The load is one query per second (the root and its children, `kStrategy | kReach`, i.e. flop instances),
against `--no-queries`. There was one run per configuration, through the S3b wrapper (`run.sh`): it waits
for other processes to use < 150% CPU and for no other GPU compute process. At every start the others used
0–2% CPU and the GPU had no other process. The 1-minute load, 2.6–14, is the previous run's own solve: the
runs went back to back.

| Spot | Config | it/s, 1 query/s | it/s, no queries | Ratio (target ≥ 0.97) | Query p95 (max) ms | Before (S3b): it/s with queries, query p95 |
|---|---|---|---|---|---|---|
| S4 QsJh2h | Default | 6.953 | 6.954 | **1.000** | **132.8** (141.0) | 4.291 (0.618 of bench's 6.948), 516.8 ms |
| S4 QsJh2h | Max | 7.040 | 7.039 | 1.000 | 135.6 (141.6) | 4.346, 508.1 ms |
| S4 QsJh2h | (N−1) user-initiated | 7.070 | 7.071 | 1.000 | 134.0 (139.1) | 4.400, 518.5 ms |
| S4 QsJh2h | (N−1) user-interactive | 7.083 | 7.080 | 1.000 | 130.7 (142.1) | 4.408, 519.8 ms |
| S3 QsJh2h | Default | 46.817 | 46.805 | **1.000** | **112.0** (112.9) | 44.274 (0.945 of bench's 46.84), 175.4 ms |
| S3 QsJh2h | Max | 46.795 | 46.790 | 1.000 | 123.3 (127.9) | 44.120, 176.2 ms |
| S3 QsJh2h | (N−1) user-initiated | 46.906 | 46.903 | 1.000 | 108.3 (113.5) | 44.205, 182.4 ms |
| S3 QsJh2h | (N−1) user-interactive | 46.875 | 46.887 | 1.000 | 118.7 (119.3) | 44.197, 179.0 ms |

* **Queries cost no measurable throughput.** S4 hybrid with one query per second runs at 6.953 it/s, which
  is bench's pure rate (6.948) and its own no-query rate. Before the fix it ran at 4.291 it/s. Default /
  Max is 0.988 (S4) and 1.000 (S3), as with no queries.
* **Query latency** (end to end in the harness: the wait for the batch boundary, then the query). It is now
  bounded by the iteration: S4's p95 of 133 ms is just under one 144 ms iteration, against 517 ms before,
  which was an iteration plus a 0.38 s copy. S3's 112 ms p95 is the batch wait: JobCore sizes batches to
  `batch_ms` = 120 ms, about six 21 ms iterations. The query itself copies nothing. The idle rows (no solve)
  answer in 0.1–0.2 ms.
* The "before" numbers are S3b's (`gui_s3b.md` on `s3/box`, `runs/gqos.txt`): the same box, harness and
  wrapper, built from `s3/box` (main at 530b5ba plus the gqos port). They were not re-run for this package.

## 6. Open issues

* **The GUI was not re-measured on the box** (no desktop session; Xvfb's software GL distorts frames, as
  S3b found). The engine cause of the GUI's Browser-tab drop (0.71 / 0.29 of bench) and of S4's running
  navigation p95 of 1084 ms is the copy removed here. The harness, which runs the same query through
  JobCore, shows it gone. Re-run S3b's `--perf` Browser and navigation rows on the box when a desktop
  session is available.
* **River queries are measured only in the tests.** The harness queries the root and its children (flop
  instances). A query of a river node on a GPU board copies one row per decision instance it reads: the
  node and its river ancestors, plus for values its river subtree on that board. On the test spot that is
  0.018 ms per row on CUDA. S4's rows are larger (actions × the actor's hand stride × 4 bytes, tens of KB),
  still well under a millisecond per query. A `gqos` option for deep paths would measure it.
* **Whole-half syncs remain** where every instance is read (`arena()`, Full saves, continuation, CPU-path
  evaluations, best responses with locked rows on GPU boards), for `set_average_strategy` (file loads,
  before training, when nothing is stale), and for `set_locks`' unlocked one-shot writes on GPU boards. That
  last one is a user edit between batches: it costs one whole sync of both halves, as before. It could move
  to row syncs plus a row push (a `sync_rows_to_device` hook) if lock editing during a solve becomes
  frequent.
* **The walk fallback is a heuristic** (review finding 2, §7). `kRowSyncLimit` = 1024 bounds a full walk's
  extra cost (about 20 ms on CUDA) before the whole-half copy. A caller that reads more than 1024 GPU rows
  per iteration, but far fewer than all of them, pays one whole-half sync per iteration, as before this
  change. Nothing does so today. A `Solver` hook for callers about to walk every instance (saves) would
  remove the extra 20 ms.
* **Strategy saves while solving** still copy the whole cumulative half once, after the first 1024 rows.
  The strategy section reads every instance, so no smaller copy exists. A save could read the GPU rows in
  bulk without making the host half current, but the arena copy is the natural destination.

## 7. Review (2026-12-07)

The review of c7a9eae found no blocker or major issue; it reproduced the bitwise claims and the harness
numbers on the box. Its findings and what was done:

| # | Finding | Done |
|---|---|---|
| 1 (minor) | Formal data race: a reader of a copied row reads the arena unlocked while another thread's whole-half copy (the fallback, `arena()`) rewrites the same bytes | **Fixed** (319bea9): readers of copied rows hold `row_readers` shared for the read, whole-half copies take it exclusively (§2, Concurrency). The contract for concurrent reads predates this change (`sync_mutex` with the double-checked flag), so it was kept rather than narrowed in the doc. New test `concurrent_strategy_reads` on every device; TSan clean, and it flags the race with the lock removed (§5.1) |
| 2 (minor) | The fallback can cost more than before: a walk pays 1024 row copies plus the whole half | **Not changed.** At the measured 0.018 ms per row on CUDA, 1024 rows are about 20 ms, against S4's ~0.38 s half copy and a strategy save that quantizes and compresses every instance (seconds). Avoiding it needs a new `Solver` hook ("about to walk everything") for callers to announce it, which is more API than the saving justifies. It stays an open issue (§6) |
| 3 (nit) | Arena-to-segment lookup duplicated (CUDA `set_locked_rows`, `transfer_rows`, host model) | **Fixed** (0b9eb56): `ResidentLayout::segment_of`, indexed once when the layout is built; all four sites (both devices' `set_locked_rows` and row syncs) use it |
| 4 (nit) | Host model's `seg_by_arena` never cleared | **Fixed** by 3: the index lives in the layout (indices, not pointers) |
| 5 (nit) | `kRowSyncLimit` in the device header | **Fixed** (8d51913): `HybridSolver::kRowSyncLimit`, documented with the strategy accessors; tests read `H::kRowSyncLimit` |
| 6 (nit) | The tests' `on_gpu_board` duplicates the engine's split rule | **Not changed.** It is the tests' independent statement of the split: classifying instances with the solver's own `on_device` would make check (a) partly check the code against itself. Drift is caught either way (checks (a) and (c)) |
| 7 (nit) | Over-long line in `multiplatform.md` §5.2 | **Fixed** (rewrapped) |

The fixes do not touch training or the reads the harness makes (flop instances: no copy, no lock), and the
segment lookup is the same binary search, so the §5.2 harness numbers stand and were not re-measured.
