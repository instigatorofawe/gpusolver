# Research: what the SwiftUI app needs from the C++ engine, and how to keep it suite-ready

Status: research and design only (2026-12-05). Nothing in the repo was modified. Most gaps of §2 have since
been implemented (the v0.2 engine is complete, docs/PLAN.md §10); §2.7 and §2.8 carry notes. References are
`file:line` in /Users/rliu/projects/gpusolver unless marked as a URL. "Agent-cycle" is the effort unit used in
docs/design/gui_scope.md §5: about one worktree, one interface contract and one review.

## 0. Summary

- **The engine already covers solving, strategy readout and path navigation.** The gaps a PioSolver-like UI
  needs are listed below; none of them needs a solver rewrite.
- **Six new pieces are needed:**
  1. an asynchronous `SolveSession` that owns the solver on one worker thread;
  2. values at any node (EV, equity, EQR, both players' reach);
  3. navigation through isomorphic cards;
  4. 169-class and hand-category aggregation;
  5. save and load;
  6. a Swift-friendly facade.
- **Three items are larger:**
  - tree editing (the `ActionTree` builder only knows size strings);
  - node locking;
  - a UPI-like text interface.
- **Node locking is cheaper than gui_scope.md assumed.** A *regret fix-up pass* after each traverser's
  traversal makes locked hands play their locked strategy in all three backends, including the GPU river
  kernel, without touching any kernel (§2.8).
- **The facade must be the only thing Swift sees.** It should use:
  - value structs, with per-hand data in a fixed 1326-combo order rather than the solver's hand order;
  - path-string node ids;
  - a `Status` result instead of exceptions, because Swift terminates on a C++ exception;
  - a polled progress snapshot instead of callbacks;
  - a handle that shares ownership through `std::shared_ptr`.
- **Suite readiness rests on two things, both designed in from the start:**
  - an engine-neutral `SpotSpec` that is compiled to `TreeConfig` by a HU-postflop adapter;
  - an engine-neutral `SolutionView` query interface, implemented by a live session now and by a database
    reader later.
  The GUI should code only against `SolutionView`, never against `gs::Solver`.

---

## 1. Inventory: what the GUI can use directly

| Capability | Where | GUI use | Caveats found in the code |
|---|---|---|---|
| Backend-neutral `Solver` interface | include/gpusolver/solver.hpp:56-117 | One type for `ref` / `cpu` / `hybrid` | Non-copyable (solver.hpp:60-61); `iterate`, `best_response_values`, `root_values` are not const and not thread-safe |
| Iterations | solver.hpp:67-68 | Solve loop, iteration counter | Granularity is one full iteration: no in-iteration cancel |
| Exploitability (chips, % pot) | solver.hpp:73-77, src/core/solver.cpp:23-28 | Live accuracy readout, stop criterion | Costs two best-response traversals (≈ one iteration) |
| Root EV / equity / game value | solver.hpp:48-54, 79; src/core/solver_common.cpp:120-167 | Root summary panel | Root only; allocates; equity computed once (cpu_engine `equity`, solver_cpu.cpp:881-885) |
| Average / current strategy at a node instance | solver.hpp:93-96; solver_common.cpp:92-104 | Strategy grid | Decision nodes only (throws, solver_common.cpp:94); output in **solver hand order**, action-major; blocked hands arbitrary |
| Inject a strategy | solver.hpp:102; solver_common.cpp:106-118 | Load saved strategies, "set strategy" UPI command | Writes the cumulative row; continuing to iterate treats it as cumulative |
| Path navigation | solver.hpp:109-116; solver.cpp:43-106 | Breadcrumb, node ids, deep links | Tokens are street "bet-to" amounts (`B90`), cards `D8h`; returns nullopt for isomorphic (non-instantiated) cards (solver.hpp:111) |
| Action labels | solver.hpp:114; action_tree.hpp:37-38; `ActionTree::line` action_tree.hpp:87-88 | Action buttons, breadcrumb | Labels need pot % (compute from `ActionTree::pot`, action_tree.hpp:76) |
| Tree structure | action_tree.hpp:45-96 | Node kind, actor, pot, commit, children | Template node ids are reordered by (street, group, depth) (action_tree.hpp:12-14): **not stable across tree edits** |
| Board instances, chance outcomes | tree_layout.hpp:183-202 (`board`, `child_boards`, `outcomes`) | Card picker at chance nodes (dealt / isomorphic / blocked) | `outcomes(s,b).iso` holds `IsoChild{card, rep, perm_id}` (isomorphism.hpp:64-77) |
| Hand permutations for isomorphic cards | isomorphism.hpp:99-117 | Remapping per-hand vectors under an isomorphic card | Six transpositions only; multi-street compositions must be composed by the caller |
| Memory estimate before allocation | tree_layout.hpp:95-119 (`estimate_memory`, `default_board_counts`) | "Build tree" preview | Needs board counts; with isomorphism use `enumerate_river_boards` (isomorphism.hpp:168-175) for exact counts |
| Actual memory | solver.hpp:105-106; hybrid `gpu_buffer_bytes` solver_hybrid.hpp:111 | Live memory readout | |
| Range parse / format | include/gpusolver/range.hpp:34-57 | Range text fields, round trip | `parse` throws `RangeParseError` (range.hpp:28-38); `to_string` round-trips exactly (range.hpp:50) |
| 1326-combo indexing | include/gpusolver/combos.hpp:1-88 | Fixed hand order for all GUI arrays | Lexicographic by the lower card (combos.hpp:3-5) |
| Hand classes (169) | src/core/range.cpp:147-178 (`class_combos`, `class_name`) | 13×13 grid | **Internal** (anonymous namespace): must be exposed |
| Bet-size syntax and tree config | include/gpusolver/tree_config.hpp:55-91 | Tree setup panel | `validate()` and `parse_bet_sizes` throw `std::invalid_argument` with a message (tree_config.hpp:56, 89) |
| Thread count / QoS | thread_pool.hpp:59-94; CpuSolverOptions solver_cpu.hpp:37-41; HybridSolverOptions solver_hybrid.hpp:39-44 | Performance setting | Fixed at construction (pool created in the engine constructor, solver_cpu.cpp:316-324) |
| Determinism vs thread count | solver_cpu.hpp:13-14; solver_hybrid.hpp:9-11 | Changing threads mid-solve does not change results | |
| Spot file (text) | include/gpusolver/pfs_ref.hpp:5-26 | Template for a text spot format | pfs-specific, no donk sizes (pfs_ref.hpp:67) |
| Hand evaluator | src/core/terminal_eval.cpp:41-57 (OMPEval) | Hand categories | **Internal**: no public rank API |

**Lifetime rules the facade must respect:**
- `tree` must outlive the solver. The rvalue constructors are deleted (solver_ref.hpp:56-61,
  solver_cpu.hpp:55-57, solver_hybrid.hpp:76-78), so the session must own `ActionTree` at a stable address
  (`unique_ptr`).
- `HybridSolver` throws `std::runtime_error` when Metal is unavailable or the arena exceeds the device's
  maximum buffer length (solver_hybrid.hpp:74-75). The session must catch this and fall back to `cpu`.
- `ThreadPool` allows one master at a time; a second concurrent caller gets `std::logic_error`
  (docs/design/threading.md:53-54). So `iterate`, `best_response_values` and `root_values` must all run on
  the same thread, which is the main argument for a single session worker.
- Exceptions thrown inside pool bodies are rethrown on the master (threading.md:55-67), so they reach the
  session worker and must be caught there.

---

## 2. Gaps for a PioSolver-like UI

For orientation, PioSolver's own scripting interface ("UPI") exposes:
- `go` / `stop` / `wait_for_solver`;
- `show_node`, `show_children`, `show_range`, `show_strategy`, `calc_ev`, `calc_eq_node`;
- `lock_node`, `combo_lock_node`, `set_strategy`;
- `add_line` / `remove_line` / `force_line`;
- `dump_tree` / `load_tree` with full / `no_turns` / `no_rivers` save modes and compression;
- `solve_partial` and `show_categories`.

Per-hand data comes as 1326 numbers in one fixed hand order (UPI command reference,
https://piosolver.com/docs/upi/commands/; node id format, https://piosolver.com/docs/upi/; the 2015 UPI PDF,
https://cdn.shopify.com/s/files/1/0769/9693/files/UPI-documentation_a376d6ff-e8ef-4b92-992e-5ea129b0fe7d.pdf).
The GUI workflows map onto the same primitives, so the gaps below are phrased as those primitives.

### 2.1 Async `SolveSession`

**Need:**
- build (with a memory preview), start, pause, resume, stop and continue (Pio lets you `go` again after
  `stop`);
- live progress;
- consistent reads while solving;
- cancellation;
- a thread and QoS policy suitable for a GUI.

**Proposed API** (core library, UI-agnostic, `src/session/`, no Swift or Apple UI dependency):

```cpp
namespace gs {
enum class SessionState : uint8_t { kEmpty, kBuilding, kReady, kRunning, kPausing, kPaused, kFinished,
                                    kFailed };
struct SolveTargets { double exploitability_pct = 0.3; uint32_t max_iterations = 5000; double max_seconds = 0; };
struct ProgressSnapshot {            // published atomically (mutex or seqlock), polled by the UI
  uint64_t seq;                      // increments on every publish
  SessionState state;
  uint32_t iteration;
  double elapsed_s, ms_per_iteration;
  double exploitability_pct;         // NaN until the first check
  uint32_t exploitability_iteration; // iteration of that check
  double eta_s;                      // from a log-log fit of the exploitability trace; NaN if unknown
  std::vector<float> trace_iter, trace_time_s, trace_expl_pct;  // sparkline
  uint64_t memory_bytes;
  std::string backend; int threads; ThreadQos qos;
  std::string error;                 // when kFailed
};
class SolveSession {
 public:
  Status build(const SpotSpec&, const EngineOptions&);  // async; state kBuilding -> kReady / kFailed
  Status start(const SolveTargets&);                    // kReady / kPaused / kFinished -> kRunning
  Status pause();                                       // returns at once; worker stops at the next batch boundary
  Status stop();                                        // pause + mark finished (resumable)
  Status set_performance(PerformanceProfile);           // threads / QoS, applied between batches
  ProgressSnapshot progress() const;                    // never blocks on the worker
  bool wait_progress(uint64_t after_seq, int timeout_ms, ProgressSnapshot* out) const;  // long-poll
  // Queries (§2.2-2.5): executed by the worker between batches; the caller blocks until served.
  Result<NodeView> node(const NodeQuery&);
  ...
};
}
```

**Implementation sketch:**
- **One worker thread owns** `ActionTree`, `Solver` and all caches. The loop is: drain the command and
  query queues, run `iterate(k)`, then exploitability if scheduled, publish progress, and repeat. Every
  engine call happens on this thread, which satisfies the single-master pool rule (threading.md:53).
- **Batch size:** `k = max(1, round(target_batch_ms / ms_per_iteration))`, with `target_batch_ms` of
  100–150 ms. One iteration takes S3 QsJh2h 35–43.5 ms and S4 QsJh2h 237–302 ms (PLAN §0 PoC table), so on
  S4 the query latency while solving is one iteration (about 0.3 s). That is acceptable; queries are
  instant while paused.
- **Consistent reads:** queries run only between `iterate()` calls, so they see a complete iteration.
  Strategy reads are cheap (µs). Value queries trigger the value pass (§2.2, ≈ one iteration of work), so
  while running the UI should show values from the last pass, labelled with its iteration. Recompute only
  on demand or every N batches.
- **Exploitability schedule:** reuse bench/solve's check-every and fine-ratio logic (bench/solve.cpp:35-40).
  Keep best-response time at or below about 10% of solve time, and stop at the target.
- **Cancellation:** a stop flag checked at batch boundaries (iteration granularity). Do not cancel inside a
  traversal: a half-finished traversal leaves regrets inconsistent.
  - Cancelling a build stops after the arena allocation returns; `Arena` throws `bad_alloc` on failure
    (arena.hpp:32-33).
  - Before allocating, refuse or warn when `estimate > available` (`os_proc_available_memory()` or
    `host_statistics64`).
- **Thread count at runtime:** the pool is a `unique_ptr` in `CpuEngine` (solver_cpu.cpp:320-324). Add
  `Solver::set_num_threads(n)`, which rebuilds the pool between batches. This is safe because results do
  not depend on the thread count (solver_cpu.hpp:13-14).
- **QoS at runtime:** add `ThreadPool::set_qos(q)`. Each worker applies `pthread_set_qos_class_self_np` at
  its next wake, and the session worker sets its own QoS because it is participant 0 (threading.md §3.5).
- **Default GUI policy:**
  - `Interactive`: threads = cores − 1, workers `kUserInitiated`. The SwiftUI main thread is
    user-interactive and must never be starved; threading.md §3.6 measured that twelve busy
    user-interactive workers starve other user-interactive threads for milliseconds.
  - `Max`: all cores, `kUserInteractive`, which is what M4/M6 measured.
  - `Background`: `kUtility` when the window is hidden or a batch is running.
  - Measure frame times on S4 `hybrid`, as gui_scope.md §4 item 5 already requires.
  - Note m6.md §4: utility QoS cost 30–50% throughput under load, and the `hybrid` submitting participant
    is latency-sensitive. So `Max` must stay one click away.

**Effort:** about 1 agent-cycle, including tests:
- the state machine;
- pause/resume equivalence: k batches give the same regrets as one `iterate(n)`, which holds because
  iterate is deterministic;
- query-between-batches consistency;
- the `hybrid` → `cpu` fallback.

### 2.2 Values at any node: EV, equity, EQR, both players' reach and ranges

**Need (Pio `calc_ev`, `calc_eq_node`, `show_range`):** for any node instance:
- each player's per-hand reach (the range at the node);
- per-hand EV and equity;
- EQR;
- for the actor, the per-action EV per hand (Pio shows EV by action).

**Formulas:** follow postflop-solver's interpreter (docs/design/pfs_semantics.md §5.1-5.5), already used at
the root (solver_common.cpp:147-167):
- **Reach:** `reach_p[h] = w_p[h] · Π avg_strategy[taken action][h]` over p's decisions on the path. Hands
  that intersect a dealt card get 0. This is a top-down walk along *one* path with O(depth · hands) work:
  microseconds.
- **Opponent mass:** `opp(h) = Σ_{o compatible with h and board} reach_q[o]`, computed with the same
  inclusion–exclusion as `fold_f64` (solver_common.cpp:63-90).
- **EV:** `EV_p[h] = cfv_p[h] · N · chance_factor / opp(h) + P0/2 + amount + bias` (pfs_semantics.md:344-371).
  `chance_factor` is 45 and/or 44 for chance nodes crossed. It matches the `1/(52-3-s-4)` scaling in
  `top_item` (solver_cpu.cpp:571-580).
- **Per-action EV of the actor:** the same formula with the child's cfv row. The opponent's reach is
  unchanged by the actor's action.
- **Equity:** generalize `root_equities` (solver_common.cpp:120-145) to take the opponent reach row and the
  node's dealt cards, enumerating only the boards consistent with the node. Cache one non-isomorphic
  `RiverTerminalIndex` per session. `root_equities` builds a fresh one per call with
  `use_isomorphism = false` (solver_common.cpp:122-123): fine once, too slow per click.
- **EQR:** `EV / (equity · pot_at_node)`, with Pio's convention. Write a unit test that pins down the
  treatment of the uncalled-bet `bias`.

**Where the cfv rows come from: the "value pass".**
- **Flop and turn instances.** `CpuEngine` runs with an unpooled upper-street scratch: `chunk_size = 0`,
  `scratch_ring = 0`, `river_scratch = false` (solver_cpu.cpp:200-208). After `traverse<kAverage>(p)`
  (solver_cpu.cpp:801-860), the scratch row of every flop and turn node instance holds traverser p's cfv
  under the average profile, with the opponent reach propagated from the root:
  - a decision node writes `scr(n,b,0)` bottom-up (solver_cpu.cpp:622-631);
  - a chance node writes row 1 (solver_cpu.cpp:606-620).
  This is exactly what pfs `finalize` caches for browsing (pfs_semantics.md §1.6), except that pfs
  overwrites regrets and we would not.
  - Add `CpuEngine::capture_values()`. It runs `traverse<kAverage>(0)`, copies the upper scratch region
    into `value_cache[0]`, then does the same for player 1.
  - Cost: one iteration (the same as `root_values()`, solver_cpu.cpp:881-885).
  - Memory: 2 × the upper scratch bytes (`region_bytes(kScratch)`), which is small next to regrets plus
    cumulative strategy. Optionally store it as f16.
  - Invalidate it when `iterations()` changes.
  - It also yields `root_values()` for free.
- **River instances** have no arena rows (`river_scratch = false`). Add
  `CpuEngine::river_values(p, turn_board, river_board, out_rows)`. It runs the existing
  `river_board<kAverage>` (solver_cpu.cpp:637) for that one board into a private workspace, seeded from the
  turn chance node's reach row in the cached pass, and returns the rows `slot[n]` of the requested river
  nodes (cpu_engine.hpp:126-129). Cost: microseconds to milliseconds. `HybridSolver` reuses this unchanged,
  because evaluation passes already run on the CPU (solver_hybrid.hpp:12-13).
- **`RefSolver`:** with `chunk_size = 0` / `scratch_ring = 0` every row is kept (solver_ref.hpp:41-46), so the
  same capture works. Keep `ref` as the oracle in tests.
- **Interface:** `virtual NodeValuesRaw node_values(NodeRef at, int player)` on `Solver`. It returns raw
  cfv, reach, opp mass, per-action child cfv and the normalizer. The `EV` / `EQR` arithmetic lives in
  shared code, so all backends agree.

**Tests:**
- at the root, equal to `root_values()`;
- at random nodes, equal to a brute-force evaluator built with `RefSolver(chunk 0, ring 0)`;
- `.pfsref`-style comparisons against pfs's `expected_values` at non-root nodes, using the existing pfs
  tooling (tools/pfs_baseline).

**Effort:** about 1 agent-cycle (medium). The hardest part is the normalizer and bias bookkeeping, which is
already documented.

### 2.3 Isomorphic card navigation

**Problem:** `find()` returns nullopt for a card that was merged into its representative (solver.hpp:111;
solver.cpp:60-66 only searches `child_boards`). Pio and Desktop Postflop let the user click any live card.

**Proposed API:**

```cpp
struct ResolvedPath {
  NodeRef solved;                       // instance actually stored
  std::array<uint8_t, 4> suit_map;      // displayed suit -> solved suit (identity if no isomorphic card on the path)
  std::array<std::vector<uint16_t>, 2> hand_perm;  // [player][displayed hand index] -> solved hand index
  std::string display_path, solved_path;
};
std::optional<ResolvedPath> Solver::resolve(std::string_view display_path) const;
```

**Implementation:**
- Walk the path keeping a cumulative suit permutation π, initially the identity.
- At a chance node instance `(s, b)`, map the requested card x to π(x):
  - if π(x) is in `outcomes(s,b).dealt`, continue below it;
  - if it is in `outcomes(s,b).iso` (isomorphism.hpp:64-77), take `rep` and compose π := σ_perm_id ∘ π.
- Betting tokens are suit-independent and need no mapping.
- At the end, build per-player hand permutations from π: `perm[i] = index(π(hand_i))`, via `hand_index_map`
  (range.hpp:69-71). Per-hand vectors are then `v_display[i] = v_solved[perm[i]]`.
- The hand lists are closed under every valid symmetry: that is condition 3 of the isomorphism
  (isomorphism.hpp:12-14).
- The 6-transposition `HandPermutations` (isomorphism.hpp:104-112) covers single steps. Compositions over
  turn and river are generic arrays, which is why the API returns arrays.

**Effort:** small, about 1/3 agent-cycle, including exhaustive tests on a two-tone flop: every live turn ×
river path resolves, and the remapped strategy equals a non-isomorphic solve's strategy within tolerance.

### 2.4 169-class aggregation and combo lists

**Need:**
- the strategy grid: per class, a reach-weighted action mix and total weight, used for cell opacity;
- per-combo drill-down;
- "range totals": each action's share and combo-weighted EV.

**Proposed API** (shared poker core, independent of player count):

```cpp
// hand_classes.hpp (expose what range.cpp:147-178 already has)
inline constexpr int kNumClasses = 169;
int class_of_combo(int combo);                 // 0..168, grid order: row = high rank, col = low rank, suited above diagonal
std::string class_name(int cls);               // "AKs", "QQ", "T9o"
std::span<const int> class_combos(int cls);    // 4, 6 or 12 combo indices
struct ClassAggregate { float weight; float combos; std::vector<float> mix; std::vector<float> value; };
// values: k rows x 1326 (fixed combo order); weights: 1326 (actor reach at the node)
std::vector<ClassAggregate> aggregate_classes(const float* values, int k, const float* weights);
```

The facade does the solver-order → 1326-order scatter once per query, so the GUI sees only 1326-indexed
arrays (§3.2).

**Effort:** small, about 1/4 agent-cycle.

### 2.5 Hand-category classifier: made hands, draws, blockers

**Need (Pio `show_categories`):** two category ids per combo, made hand and draw, plus filters and
aggregates by category. Desktop Postflop and GTO Wizard both show category breakdowns.

**Proposed API** (shared core, any board of 3–5 cards, no player assumptions):

```cpp
enum class MadeHand : uint8_t { kStraightFlush, kQuads, kFullHouse, kFlush, kStraight, kSet, kTrips,
  kTwoPair, kOverpair, kTopPair, kPocketBetweenTopAndSecond, kSecondPair, kThirdPair, kWeakPair /*under/bottom*/,
  kAceHigh, kNothing };
enum DrawFlags : uint16_t { kFlushDraw = 1, kNutFlushDraw = 2, kBackdoorFlushDraw = 4, kOesd = 8, kGutshot = 16,
  kDoubleGutshot = 32, kBackdoorStraight = 64, kOvercards = 128, kComboDraw = 256 };
struct HandCategory { MadeHand made; uint16_t draws; uint8_t kicker_class; bool board_plays; };
HandCategory classify(std::span<const Card> board, Hole h);
std::array<HandCategory, kNumCombos> classify_all(std::span<const Card> board);  // blocked combos flagged
uint64_t blocker_mask(...);  // e.g. "holds the nut-flush card", "holds a card of the top pair"
```

**Implementation:**
- Expose a thin `hand_rank(board, hole)` over OMPEval; today it is used only inside terminal_eval.cpp:41-57.
  The category is OMPEval's `rank >> 12`.
- Board-relative pair classes come from the rank multiset.
- Draws come from out counting: for each unseen card, does the 6- or 7-card hand reach a flush or straight
  that the board alone does not? Classify straight draws by out count and pattern, e.g. 8 outs for an OESD
  versus a double gutshot.
- Cost: 1326 × ≤ 47 evaluations, under 1 ms per board.

**Tests:** hand-written boards for each category, plus property tests (category monotone in rank).

**Effort:** about 1 agent-cycle. Definitions are the work; agree on Pio-like category names up front.

### 2.6 Save and load

**What must be stored to browse without re-solving:**
1. **Spot description:** `SpotSpec` (§4.1), including exact range text (`to_string` round-trips exactly,
   range.hpp:50), board, pot, stacks, bet rules and engine options (isomorphism matters: it decides which
   boards exist).
2. **The tree itself, explicitly:** a compact node list (parent, action kind, amount). Do not rely on
   rebuilding it from `TreeConfig`:
   - tree-builder semantics may evolve (m2.md rules);
   - edited trees (§2.7) are not expressible as size strings.
   Store a fingerprint and verify it on load.
3. **Board instances:** implied by the tree, hands, weights and the isomorphism flag, because
   `TreeLayout` is deterministic. Store a fingerprint of the instance list and verify it.
4. **Average strategy per decision instance:**
   - normalized, quantized to u16 (or u8 for "small" saves);
   - store k−1 actions, since the last is implied;
   - skip blocked and absent hands;
   - zstd per street section.
5. **Optional extras:**
   - regrets and cumulative strategy as f32 or f16 (a "full / resumable" save, like Pio's full saves);
   - the value cache (§2.2);
   - provenance: engine, git hash, DCFR params, iterations, exploitability trace, date, machine.

**Save modes (behaviour borrowed from Pio's documented `dump_tree` options):**
- `full`: resumable;
- `standard`: strategies only;
- `no_rivers`: strategies for flop and turn only;
- `no_turns`.

**Re-solving dropped streets on demand:** for `no_rivers`, browsing into a river node re-solves that river
subgame on demand. Build a river-root spot from the reach of both players at the turn's closing node (drop
zero-reach hands: `SpotData` requires weights > 0, solver_common.cpp:21-22) and the node's pot and stack,
then solve it with `cpu` in milliseconds to seconds. Pio does the same with `solve_partial` and its recalc
accuracy (UPI docs).

**Rough sizes** (estimate; measure before promising):
- The cumulative strategy is about half of the non-scratch arena. S3 QsJh2h's arena is 1.675 GiB
  (m4.md §5).
- u16 with k−1 actions plus zstd gives on the order of 100–200 MB.
- `no_rivers` gives a few MB to tens of MB, because rivers dominate the instance count.

**Loading:**
- **v0.2 path:** reconstruct a `CpuSolver` and bulk-load strategies (a bulk `set_average_strategies` instead
  of the per-instance call). Simple, but it allocates the full arena, including regrets.
- **Suite path:** a strategy-only `SolutionModel` (quantized strategies plus layout) with a standalone
  evaluator for values (§2.2 formulas). It needs about 1/4–1/8 of the arena and is what DB-backed browsing
  needs anyway (§4.3).

**Format:**
- A single file: magic, version, JSON header (spec, provenance, fingerprints, section table), then zstd
  sections addressed by offset, so streets can be loaded lazily (Pio's `load_tree ... fast` does the
  same).
- Use zstd (BSD) rather than Apple Compression, so the same blobs can go into the suite DB later.

**Effort:**
- v0.2 save and load (full and standard): about 1 agent-cycle.
- `no_rivers` with on-demand river re-solve: +1/2.
- Strategy-only `SolutionModel` and evaluator: about 1 more cycle.

### 2.7 Tree editing (add or remove lines at nodes)

*Implemented 2026-12-07 (E8, `docs/design/v02_e8.md`; bet-size provenance E8b, `v02_e8b_e10b.md`; contract
gui_contracts.md §4.7, §4.11): `tree.edits` ops `add_size`, `remove_action`, `replace_sizes`, `raise_cap`,
`describe_tree`, the stored tree section as the source of truth on open. The "Today" text below is the
research state of 2026-12-05; file:line references may have moved.*

**Today:**
- `ActionTree` is built only from `TreeConfig` size lists (`Builder::decision`, action_tree.cpp:154-193).
- There is a global per-street raise cap (tree_config.hpp:82-84) and `kMaxActions = 16`
  (action_tree.hpp:27-28).
- Node ids are renumbered by (street, group, depth) (action_tree.cpp:249-262). Every external reference
  (locks, saves, UI state) must therefore be a path, not an id.

**Proposal:** `TreeEdits` applied during the build. Paths here are template paths, with no cards, because
templates are card-independent.

```cpp
struct TreeEdit {
  enum class Op : uint8_t { kAddBet, kRemoveAction, kReplaceSizes /* subtree */, kSetRaiseCap /* subtree */ };
  Op op;
  std::string at;          // betting path from the root without D<card> tokens, e.g. "X/B18" (street totals)
  int32_t amount = 0;      // kAddBet: street total; kRemoveAction: matched with `token`
  std::string token;       // kRemoveAction: "B54", "F" (Pio allows removing folds and calls too)
  BetSizeOptions sizes;    // kReplaceSizes
  int raise_cap = -1;
};
struct TreeConfig { ...; std::vector<TreeEdit> edits; };  // empty = today's behaviour exactly
```

**Implementation:**
- `State` gains the current betting path string. `Builder::decision` looks up edits for that path, then
  filters or extends the amount list before recursing:
  - added amounts are validated (above the call, at most the stack, min-raise rules) and become `kAllIn`
    if they equal the stack;
  - removals drop whole subtrees;
  - `kReplaceSizes` overrides `cfg_.sizes` for the subtree.
- Pio-style `add_line` lines (cumulative chips across streets) are converted in the UPI layer.
- Add `TreeSummary describe_tree(const TreeConfig&)` (node list with paths, actions and pot, no layout) for
  the tree-editor UI and for `estimate_memory` previews after each edit.

**Tests:**
- an empty edit list reproduces today's trees bit for bit, including the m2 pfs cross-checks;
- edits applied then reverted are the identity;
- an add followed by a remove of the same bet is a no-op.

**Effort:** about 1 agent-cycle, plus GUI work.

### 2.8 Node locking: `RefSolver`, `CpuSolver`, `HybridSolver` (including the GPU river kernel)

*Implemented 2026-12-07 on every backend (E10, `docs/design/v02_e10.md`, `v02_e10_integration.md`; E10b,
`v02_e8b_e10b.md`; contract gui_contracts.md §4.13): gs.locks/1 documents with combo masks and all-runout
locks, `check_locks` / `apply_locks` / `clear_locks` / `get_locks`, Pio-2.0-style sliders
(`adjust_lock_strategy`), lock-aware best responses with per-seat gains, isomorphism conflicts with a rebuild
offer, locks in `.isol`; E10b adds setting a strategy without locking it (`"lock": false`, Pio's
`set_strategy`) and exact symmetrization of locks under isomorphism. The stop rule is the primary metric or a
seat's gain (`gain_pct_seat<i>`, `Targets::target_seat`) from constrained (lock-aware) best responses, not the
unlocked player's exploitability (Interactions below). The design notes below are the research state of
2026-12-05; file:line references may have moved.*

**Need (Pio `lock_node`, `combo_lock_node`, `set_strategy`, `lock_line`):** fix a node's strategy for all
hands or for selected combos, then re-solve.

**Key observation:** every backend derives the current strategy from the regret rows in the arena:
- regret matching `max(r,0)/Σ` (solver_common.hpp:39-59);
- the CPU traverser update `trav_k` reads regrets (solver_cpu.cpp:106-162);
- opponent pushes read regrets (solver_cpu.cpp:589, 663);
- the GPU kernel "regret matching on the regrets in the arena" (src/metal/shaders/river_solve.metal:6-11).

**Mechanism:**
1. **At lock time:** set the cumulative row for each locked (instance, hand) to the locked strategy (any
   positive multiple), and set the regret row to the locked strategy.
2. **After each `traverse<kTrain>(p)`:** rewrite the regret rows of p's locked (instance, hand) entries to
   the locked strategy.

**Why it works:**
- Regret matching of `locked ≥ 0` (sum > 0) returns the locked strategy, so:
  - in traversal q, the opponent push at p's locked nodes uses the locked strategy;
  - in traversal p, the bottom-up value at p's locked node uses it too.
- The cumulative update `cum·γ + σ` keeps `cum ∝ locked`, including at the power-of-4 resets where
  `cum = σ`. So the average strategy stays the lock.
- Only p's traversal changes p's regrets, so one fix-up per traversal is enough.

**Where:**
- `CpuEngine::iterate` (solver_cpu.cpp:863-870), between `traverse<kTrain>(0)` and `traverse<kTrain>(1)` and
  after the second.
- `RefSolver::iterate` likewise.
- (Note, 2026-12-06: P3 split `src/metal/solver_hybrid.mm` into `src/hybrid/` and
  `src/metal/metal_device.mm`; see mp_p3.md. The `solver_hybrid.mm:N` references below are historical:
  they match the file as of 5de7846, when this report was written. The file was last present at e01707d,
  the commit before the split, where the same lines sit a few lines lower.)
- `HybridSolver::iterate` is `CpuEngine::iterate` (solver_hybrid.mm:565). The GPU river kernel needs **no
  change**, because the CPU has consumed every GPU part before `traverse` returns (offload `wait_part`,
  cpu_engine.hpp:41-45).
- The arena is shared zero-copy with Metal (solver_hybrid.mm:294-301), so CPU writes after the traversal
  are visible to the next command buffer. Confirm the ordering with a test; the buffers are hazard-untracked
  (solver_hybrid.mm:63).

**Data:** precomputed at `set_locks`, a flat list of `{reg_offset, cum_offset, stride, k, hand index,
k locked floats}`. The fix-up cost is proportional to the locked entries:
- one flop node: 1 instance;
- "lock on all runouts" of a river node: a few thousand instances × hands. Still under 1 ms.

**API:**

```cpp
struct LockSpec {                       // facade-level, 1326 order
  std::string path;                     // instance path (with cards) or template path + all_runouts
  bool all_runouts = false;             // Pio lock_line
  std::vector<uint8_t> combo_mask;      // empty = whole node
  std::vector<float> strategy;          // k x 1326, rows renormalized per combo
};
Status Solver::set_locks(std::span<const LockSpec>);   // engine-level version uses NodeRef + hand order
```

**Interactions:**
- **Isomorphism:** a lock under an isomorphic card applies to its whole class through the representative.
  Locking a line on one specific turn that differs from its isomorphic siblings needs a rebuild without
  isomorphism (more memory). The session must detect this and offer a rebuild.
- **Exploitability with locks:** the profile is a constrained equilibrium. Report best-response values per
  player, and stop on the unlocked player's exploitability or on an iteration and time cap, the way Pio
  users do. Document this in the UI.
- **pfs:** `locking_strategy` overrides σ for locked hands (pfs_semantics.md:443-444), so the semantics
  match.

**Tests:**
- a lock equal to the converged strategy is a fixed point;
- locked rows stay exact after n iterations, on all backends;
- the `cpu` and `hybrid` locked solves agree within the M6 tolerances;
- a hand-made river spot where the best response to a locked overbluff is known.

**Effort:** about 1 agent-cycle, much less than gui_scope.md §3 implied (it assumed lock masks inside the
regret update and GPU kernel changes).

### 2.9 UPI-like text command interface

**Need:**
- scripting and batch solving (PLAN §9 "Automation");
- a debugging surface;
- later, an out-of-process engine for crash and memory isolation (an XPC service or a pipe).

**Proposal:** `gs::upi::Interpreter` on top of the facade (never the engine directly), so the GUI and scripts
exercise the same code. It provides `std::string execute(std::string_view line)`, plus a `gsupi` CLI that
reads stdin or `load_script` files.

**Commands:** a Pio-flavoured subset with our own names where they differ:
- **Spot:** `set_board`, `set_range OOP|IP <text|1326 floats>`, `set_pot`, `set_eff_stack`, `set_sizes`,
  `add_line` / `remove_line`.
- **Tree and solving:** `estimate_tree`, `build_tree`, `go [iters|seconds]`, `stop`, `wait_for_solver`,
  `show_progress`.
- **Browsing:** `show_node`, `show_children`, `show_strategy`, `show_range`, `calc_ev`, `calc_eq_node`.
- **Locking:** `lock_node`, `combo_lock_node`, `unlock_node`, `set_strategy`.
- **Files and categories:** `dump_tree <file> [full|standard|no_rivers]`, `load_tree`, `show_categories`,
  `show_hand_order`.

**Two compatibility details:**
- **Hand order.** Pio documents its 1326 order as starting "2d2c 2h2c 2h2d …", i.e. ordered by the higher
  card (UPI 2015 PDF). Ours is lexicographic by the lower card (combos.hpp:3-5). Same card indexing, a
  different permutation: the UPI layer must permute, and `show_hand_order` must print whichever order the
  output uses.
- **Node ids.** Pio's are `r:0:c:b100:c:8h…` with cumulative chips invested (https://piosolver.com/docs/upi/).
  Ours are `X/B90/C/D8h` with street "bet-to" amounts (solver.hpp:109-111). Accept both and convert using
  `TreeNode::commit` (action_tree.hpp:55).

**Effort:** about 1 agent-cycle for the core subset, plus incremental commands later.

---

## 3. Swift-friendly facade

### 3.1 Interop constraints that shape it

From Swift's C++ interop status page (https://swift.org/documentation/cxx-interop/status) and guide
(https://swift.org/documentation/cxx-interop/):
- **Exceptions.** Swift does not catch C++ exceptions: an exception that reaches Swift terminates the
  program. Today the engine throws:
  - `std::invalid_argument` from tree config, layout and solver constructors;
  - `RangeParseError` from range parsing;
  - `std::runtime_error` from the hybrid backend;
  - `bad_alloc` from the arena;
  - `logic_error` from the pool.
  **Every facade function is `noexcept` and returns a `Status` or `Result`.**
- **Templates.** Class templates are not directly usable, only through typedef'd specializations, and many
  function templates are not imported. Keep templates out of the facade.
- **Standard library types.** `std::string`, `std::vector`, `std::optional`, `std::array`, `std::span` and
  `std::shared_ptr` are supported. `std::variant` and `std::tuple` are not fully supported: do not use them.
  `std::function` is listed as supported, but calling Swift closures from C++ worker threads raises
  actor-isolation problems, so **no callbacks**.
- **Non-copyable C++ types** become `~Copyable` in Swift, and functions taking rvalue references are not
  available. `gs::Solver` is non-copyable (solver.hpp:60-61): keep it behind the facade.
- **Reference types:** `SWIFT_SHARED_REFERENCE` / `SWIFT_IMMORTAL_REFERENCE` / `SWIFT_UNSAFE_REFERENCE` are
  available. The simpler choice is a copyable handle struct holding `std::shared_ptr<Impl>`.
- **`std::vector` in Swift:** a `RandomAccessCollection` with explicit conversion (`Array(v)`). Passing it
  by value copies it, and `for-in` may deep-copy. Return flat vectors with documented strides, and convert
  once.

### 3.2 Facade rules

1. **Plain value types only:**
   - structs of scalars, enums, `std::string`, `std::vector<float|int32_t|uint8_t|NodeSummary>`;
   - no pointers or references into engine memory;
   - no `std::span` returns, because lifetimes would cross the boundary.
2. **Fixed 1326-combo order for every per-hand array.** Absent or blocked combos have weight 0 plus a
   `present` mask. This decouples the GUI from each solver's hand list, matches Pio's convention, and works
   for any engine (§4).
3. **Ids, not pointers:**
   - `NodeId` = canonical display path string (stable across saves and engines);
   - the facade may also return an opaque `uint64_t node_token` (packed `NodeRef` plus a session
     generation) for fast repeat queries, rejected with `kStale` after a rebuild.
4. **Explicit lifetimes:**
   - `EngineHandle` (process-wide: device info, estimates) and `SessionHandle` (one spot) are copyable
     structs around `shared_ptr`;
   - `close()` releases the arena deterministically, without waiting for the Swift ARC release.
5. **Errors:** `struct Status { Code code; std::string message; }`, with codes `kOk`, `kInvalidArgument`,
   `kParseError` (message names the token, as `RangeParseError` does), `kOutOfMemory`, `kMetalUnavailable`,
   `kNotFound`, `kBusy`, `kStale`, `kCancelled`, `kInternal`. Results are `template` + typedef
   specializations, or concrete structs `NodeResult { Status status; NodeView value; }` (concrete is
   friendlier to Swift).
6. **Threading contract:**
   - every method is thread-safe;
   - `progress()`, `estimate()` and `classify()` never block on the worker;
   - query methods block until served between batches, so call them from a Swift background task or actor,
     never the main actor;
   - `wait_progress(after_seq, timeout)` is a blocking long-poll for event-driven updates;
   - the engine never calls into Swift.
7. **Only facade headers are visible to Swift.** The module map includes `include/gpusolver/api/*.hpp`.
   Eigen, OMPEval, Metal and Objective-C++ headers stay out of the Swift module (faster builds, no template
   imports). The engine is a static library built by CMake. Enable interop with
   `-cxx-interoperability-mode=default`, which is Xcode's "C++ and Objective-C Interoperability" setting.

### 3.3 Facade sketch

```cpp
// include/gpusolver/api/types.hpp
namespace gs::api {
enum class Code : int32_t { kOk, kInvalidArgument, kParseError, kOutOfMemory, kMetalUnavailable, kNotFound,
                            kBusy, kStale, kCancelled, kInternal };
struct Status { Code code = Code::kOk; std::string message; bool ok() const { return code == Code::kOk; } };

enum class ActionKind : uint8_t { kFold, kCheck, kCall, kBet, kRaise, kAllIn };
struct ActionInfo { ActionKind kind; int64_t amount_street; int64_t amount_total; double pot_fraction;
                    std::string token; std::string label; };          // "B18", "Bet 18 (33%)"
struct PlayerInfo { int32_t index; std::string label; };               // "OOP"/"IP" today, "BTN"/"BB" later
enum class NodeKind : uint8_t { kDecision, kChance, kTerminalFold, kTerminalShowdown };
struct NodeView {
  std::string path;                 // canonical display path
  uint64_t token;                   // fast re-query handle
  NodeKind kind; int32_t actor;     // -1 for chance / terminal
  std::vector<int32_t> board;       // cards (display suits)
  int64_t pot; std::vector<int64_t> stacks; std::vector<int64_t> committed;  // per player
  std::vector<ActionInfo> actions;  // decision nodes
  uint32_t iteration;               // profile the data was read at
  // Per-hand data, 1326 order, flat:
  std::vector<float> strategy;      // actions.size() x 1326 (actor)
  std::vector<float> reach;         // players x 1326
  std::vector<uint8_t> present;     // players x 1326
  std::vector<float> ev, equity, eqr;          // players x 1326 (empty unless requested and available)
  std::vector<float> action_ev;     // actions.size() x 1326 (actor)
  std::vector<double> player_ev, player_equity;  // per player, range-weighted
  bool values_stale;                // from an earlier value pass while running
};
struct ChanceView { std::vector<int32_t> dealt, isomorphic, blocked; std::vector<int32_t> representative; };
struct NodeQuery { std::string path; uint64_t token = 0; bool with_values = false; bool with_equity = false; };
struct NodeResult { Status status; NodeView node; };
struct Estimate { Status status; int64_t template_nodes; std::vector<int64_t> boards_per_street;
                  uint64_t bytes_cpu, bytes_hybrid; bool fits_in_ram; bool fits_gpu_buffer; };
}
// include/gpusolver/api/session.hpp
namespace gs::api {
class Session {                       // copyable handle; shared ownership of the impl
 public:
  static Session create();            // noexcept
  Estimate estimate(const SpotSpec&, const EngineOptions&) const noexcept;
  Status build(const SpotSpec&, const EngineOptions&) noexcept;        // async
  Status start(const SolveTargets&) noexcept;
  Status pause() noexcept;  Status stop() noexcept;  Status close() noexcept;
  Status set_performance(PerformanceProfile) noexcept;
  ProgressSnapshot progress() const noexcept;
  bool wait_progress(uint64_t after_seq, int32_t timeout_ms, ProgressSnapshot& out) const noexcept;
  NodeResult node(const NodeQuery&) noexcept;                          // blocks until served
  ChanceViewResult chance(const std::string& path) noexcept;
  ClassGridResult class_grid(const NodeQuery&, int32_t player) noexcept;
  CategoryResult categories(const std::vector<int32_t>& board) const noexcept;
  Status lock(const LockSpec&) noexcept;  Status unlock(const std::string& path) noexcept;
  Status save(const std::string& file, SaveMode) noexcept;
  Status load(const std::string& file) noexcept;
  std::string upi(const std::string& line) noexcept;                  // §2.9
 private:
  std::shared_ptr<detail::SessionImpl> impl_;
};
}
```

**Swift side** (illustrative):
- `final class SolverModel: @unchecked Sendable` wraps `gs.api.Session`.
- An `actor EngineClient` serializes query calls off the main actor.
- An `@Observable @MainActor` view model receives copies, e.g.
  `Array(result.node.strategy)` reshaped as `[action][1326]`.
- A background `Task` loops on `wait_progress(seq, 250)` and publishes to the main actor. This gives smooth
  progress without timers, and no C++→Swift calls.

**Payload sizes:** a full `NodeView` with values is about (k + 2·5) × 1326 floats, about 100 KB. Copying is
trivial at interactive rates. The 13×13 grid comes precomputed (`class_grid`) so SwiftUI does not
aggregate.

### 3.4 Out-of-process option (later)

Every facade type is a value type with no pointers, so moving the session into an XPC service or helper
process later is mechanical: serialize the structs, or use the UPI text form.

**Benefits:**
- a crash or `bad_alloc` in a 19 GiB solve (S4 QsJh2d, m4.md §5) cannot take the GUI down;
- the OS can attribute memory pressure to the engine process.

**Plan:** not for v0.1, but do not add anything to the facade that would prevent it, such as callbacks or
shared pointers into engine memory.

---

## 4. Suite readiness

### 4.1 Engine-neutral spot description (`SpotSpec`)

Versioned JSON. One schema covers HU postflop now, and multiway and preflop later (PLAN §10 "Spot and tree
description as data").

```json
{
  "schema": "gs.spot/1",
  "game": { "variant": "nlhe", "bb": 2, "ante": 0, "rake": { "pct": 0, "cap": 0 }, "chip_unit": 1 },
  "players": [ { "id": "BB", "role": "OOP", "stack": 975 }, { "id": "BTN", "role": "IP", "stack": 975 } ],
  "start": { "street": "flop", "board": "QsJh2h", "pot": 55, "in_hand": ["BB", "BTN"], "to_act": "BB",
             "history": "BTN r5 / BB c" },
  "ranges": { "BB": "22+,A2s+,...", "BTN": "..." },
  "tree": {
    "rules": [
      { "when": { "street": "flop", "player": "*", "facing": "none" }, "sizes": ["33%", "75%"] },
      { "when": { "street": "*", "facing": "bet" }, "sizes": ["3x"], "raise_cap": 3 },
      { "when": { "players_in_pot_gte": 3, "street": "preflop" }, "allow": ["fold", "allin"] }
    ],
    "add_allin_threshold": 1.5, "force_allin_threshold": 0.15, "merging_threshold": 0.1,
    "edits": [ { "op": "add_bet", "at": "X/B18", "amount": 120 } ]
  }
}
```

- **Compilation:** a `HuPostflopAdapter` compiles `SpotSpec` to `TreeConfig`, `TreeEdits`, board and
  `PrivateHands`. Rules that do not map onto per-street, per-player size lists become `TreeEdits` or are
  rejected with a clear message. The adapter checks that there are exactly two players, a postflop street
  and equal effective stacks (`TreeConfig` has one `effective_stack`, tree_config.hpp:70).
- **Rule layer:** "3+ players in pot → all-in or fold" (PLAN §10) is a rule in this list, not engine code.
- **Spot key:** a hash of the canonical spec. Apply the canonical board (Waugh-style canonicalizer,
  PLAN §10) and the same suit permutation to the ranges, then hash.
  - The engine and engine options are kept *outside* the spot key, in the solution's provenance, so
    different engines' solutions of the same spot share a key.

### 4.2 One job and query interface for every engine

```cpp
namespace gs::suite {
struct Capabilities { bool exact_values, exploitability, node_locking, tree_editing, resumable,
                      multiway, preflop; };
class Engine {                                   // registry: "hu_postflop_cpu", "hu_postflop_hybrid", "mccfr_es", ...
  virtual EngineInfo info() const = 0;           // id, version, Capabilities
  virtual Estimate estimate(const SpotSpec&, const EngineOptions&) const = 0;
  virtual std::shared_ptr<Job> submit(const SpotSpec&, const EngineOptions&) = 0;
};
class Job {                                      // SolveSession implements this for the HU engine
  virtual ProgressSnapshot progress() const = 0; // metrics are named: {"exploitability_pct", ...} or {"avg_regret", "samples"}
  virtual Status pause() = 0, resume() = 0, stop() = 0;
  virtual std::shared_ptr<SolutionView> solution() = 0;   // live view; valid while running
};
class SolutionView {                             // live sessions, saved files, the DB, MCCFR results
  virtual const SpotSpec& spot() const = 0;
  virtual NodeResult node(const NodeQuery&) = 0;           // same NodeView as the facade
  virtual ChanceViewResult chance(const std::string& path) = 0;
  virtual Status export_to(SolutionStore&, const ExportOptions&) = 0;
  virtual Provenance provenance() const = 0;
};
}
```

The GUI's results browser and the future study browser both consume `SolutionView`, so they do not care
whether data is live, from a file or from the DB.

MCCFR engines plug in by implementing `Job` and `SolutionView`. Their capability flags tell the UI:
- values are *estimates* (`exact_values = false`);
- exploitability may be unavailable (multiway has no exploitability-based stop criterion), so the progress
  metrics are a named list, not a fixed field.

### 4.3 Solution store schema (sketch)

Database technology is open (PLAN §10). This sketch assumes SQLite for metadata plus chunked, compressed
blob files.

```
spots(spot_key TEXT PK, spec_json TEXT, canonical_board TEXT, variant TEXT, n_players INT, street TEXT,
      created_at, tags)
solutions(solution_id INT PK, spot_key FK, engine TEXT, engine_version TEXT, engine_options_json TEXT,
          tree_fingerprint TEXT, iterations INT, metrics_json TEXT /* exploitability trace etc. */,
          status TEXT, created_at, machine TEXT)
nodes(solution_id FK, node_id INT, path TEXT /* canonical action path incl. cards */, parent_id INT,
      street INT, kind INT, actor INT, pot INT, stacks BLOB, actions_json TEXT,
      PRIMARY KEY(solution_id, node_id), INDEX(solution_id, path))
payloads(solution_id FK, node_id FK, kind INT /* strategy|ev|equity|reach */, player INT, codec INT,
         file TEXT, offset INT, length INT, scale REAL)
```

**Canonical node identity:**
- an action path with amounts in chips (or in big-blind fixed point) and dealt cards in *canonical* suits;
- actor implied by the rules (Pio-style), with an explicit actor index stored in `nodes` for multiway
  safety.

**Payload codec per node instance:**
- a presence bitmap (1326 bits = 166 bytes);
- strategy: u8 or u16 for k−1 actions;
- EV: i16 with a per-node scale (pfs uses 16-bit with a per-node scale for its compressed mode,
  pfs_semantics.md:425-440);
- equity: u16;
- zstd per (street, chunk).

**Tiers** (Pio `no_rivers` analogue): store flop and turn for whole-tree studies and re-solve rivers on
demand with the HU engine (§2.6). This keeps 1,755-flop libraries tractable.

**Provenance:** engine and version (`build_info.hpp`), git hash, DCFR params, isomorphism flag, iterations,
final metrics, wall time, machine.

### 4.4 What to avoid now, so the GUI does not hard-code HU postflop

| Do not | Do instead |
|---|---|
| `std::array<…, 2>` per-player fields in GUI types; the names OOP and IP as types | `players: [PlayerInfo]`; "OOP"/"IP" as role labels from the spec |
| The solver's hand order or hand counts in the UI | A 1326 fixed order plus a `present` mask; 169-class views computed by the facade |
| Template node ids (`uint32_t`) in saved UI state, locks or bookmarks | Canonical path strings (node ids are renumbered on every tree change, action_tree.cpp:249-262) |
| One "effective stack" and "pot" as the whole state | Per-player stacks and commitments, plus pot |
| Street ∈ {flop, turn, river} as a closed enum in the UI | Include preflop in the shared enum now; the HU adapter rejects it |
| Exploitability as a mandatory progress field | Named metric list with capability flags |
| Bet labels computed in Swift from `TreeConfig` | `ActionInfo.label` and `pot_fraction` from the engine |
| Assuming values are exact and always available | `values_stale` / `exact_values` flags; the UI degrades gracefully |
| Assuming the whole solution sits in RAM | `SolutionView` with lazy per-node fetch (DB, `no_rivers` re-solve) |
| Swift calling `gs::Solver` or `ActionTree` directly | Only `gs::api` / `gs::suite` |
| PioSolver node id or hand-order formats inside the core | Convert in the UPI layer only (§2.9) |

---

## 5. Phasing and effort

| Package | Content | Depends on | Effort |
|---|---|---|---|
| A | `SolveSession`: worker, batches, progress, pause/resume/stop, cancel, runtime threads/QoS, `hybrid`→`cpu` fallback, estimate with free-RAM and GPU buffer checks | – | ~1 cycle |
| B | Values: reach along a path, capture pass (flop/turn), river on demand, EV/equity/EQR/action EV, tests vs `ref` and pfs | A (runs on the worker) | ~1 cycle |
| C | Isomorphic path resolution + 169 classes + 1326 scatter | – | ~0.5 cycle |
| D | Facade `gs::api` (value types, Status, handles), module map, Swift smoke app | A–C interfaces (mock first) | ~0.5–1 cycle |
| E | Hand categories classifier (+ public `hand_rank`) | – | ~1 cycle |
| F | Save/load v1 (full/standard), fingerprints, zstd sections | A | ~1 cycle |
| G | Tree edits (`TreeEdits`, `describe_tree`) | – | ~1 cycle |
| H | Node locking via regret fix-up, all backends, tests | A | ~1 cycle |
| I | UPI interpreter + `gsupi` CLI | D, and F/G/H for their commands | ~1 cycle |
| J | `SpotSpec` + HU adapter + `SolutionView`/`Engine`/`Job` interfaces (suite seam) | D | ~0.5 cycle (interfaces only) |
| K | `no_rivers` saves + on-demand river re-solve; strategy-only `SolutionModel` | B, F | ~1.5 cycles |

- **v0.1** (solve and browse): A, B, C, D, J. About 3.5–4 cycles; J is cheap now and expensive later.
- **v0.2:** E, F, G.
- **v0.3:** H, I, K.

---

## 6. Sources

**Repository (read only):**
- include/gpusolver/{solver,solver_ref,solver_cpu,solver_hybrid,range,isomorphism,tree_config,action_tree,
  tree_layout,cards,combos,chance,thread_pool,arena,terminal_eval,pfs_ref}.hpp
- src/core/{solver,solver_common,solver_cpu,range,action_tree,terminal_eval}.cpp, src/core/cpu_engine.hpp,
  src/core/solver_common.hpp
- src/metal/solver_hybrid.mm (split by P3 on 2026-12-06; last present at e01707d), src/metal/shaders/river_solve.metal
- bench/solve.cpp, bench/tree_info.cpp
- docs/PLAN.md §0, §4.3a, §9, §10
- docs/design/{gui_scope,threading,m3,m4,m6,pfs_semantics}.md

**Web:**
- PioSolver UPI command reference: https://piosolver.com/docs/upi/commands/
- PioSolver node id format: https://piosolver.com/docs/upi/
- PioSolver UPI documentation (2015, v1.6):
  https://cdn.shopify.com/s/files/1/0769/9693/files/UPI-documentation_a376d6ff-e8ef-4b92-992e-5ea129b0fe7d.pdf
- Swift C++ interop status: https://swift.org/documentation/cxx-interop/status
- Mixing Swift and C++: https://swift.org/documentation/cxx-interop/
- postflop-solver README (behaviour only, AGPL, no code used): https://github.com/b-inary/postflop-solver
