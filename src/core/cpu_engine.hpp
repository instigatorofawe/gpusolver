// Internal: the engine behind CpuSolver (M4) and HybridSolver (M6). Not installed.
//
// CpuEngine is CpuSolver's whole implementation (docs/design/m4.md): upper (flop / turn) streets processed
// level-synchronously in the arena, the river by tasks (turn board, river subtree batch, board range) in
// per-thread workspaces, f64 chance sums in a fixed order. The hybrid backend (docs/design/m6.md) adds a
// RiverOffload: in training traversals a fixed share of the river boards of every turn board is solved by
// another device (the GPU), whose per-(river board, subtree root) root values the engine then sums in f64
// in board order like its own. Evaluation traversals (best response, average-profile values) use the same
// split when the device can run them (offload_eval; docs/design/eng_gpu_br.md), else the CPU alone.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_layout.hpp"
#include "node_lock.hpp"
#include "solver_common.hpp"

namespace gs::detail {

enum class Mode { kTrain, kAverage, kBestResponse };

// Storage aligned to PlatformTraits::kVectorAlign: CpuEngine::offload_task maps the f64 partial sums with
// Eigen::Aligned64, which x86-64 AVX-512 builds access with aligned instructions (vmovapd faults on the
// 16-byte alignment std::allocator gives).
template <class T>
struct VectorAlignedAllocator {
  using value_type = T;
  static constexpr std::align_val_t kAlign{platform::PlatformTraits::kVectorAlign};
  VectorAlignedAllocator() = default;
  template <class U>
  VectorAlignedAllocator(const VectorAlignedAllocator<U>&) noexcept {}
  T* allocate(size_t n) { return static_cast<T*>(::operator new(n * sizeof(T), kAlign)); }
  void deallocate(T* p, size_t) noexcept { ::operator delete(p, kAlign); }
  template <class U>
  bool operator==(const VectorAlignedAllocator<U>&) const noexcept {
    return true;
  }
};

// Another device that solves the river subtrees of some river boards in training traversals (and, with
// CpuEngine::offload_eval, in evaluation traversals: mode kAverage / kBestResponse).
class RiverOffload {
 public:
  virtual ~RiverOffload() = default;
  // Called by one participant per offloaded traversal of `p` in `mode`, after the upper top-down levels (the
  // turn chance nodes' reach rows are final) and before any task of the river level. Starts every part.
  virtual void submit(int p, Mode mode) = 0;
  // Run by the first participant to reach the river level after submit(), while the others start the
  // river tasks: lets the device's submission path make progress (may block briefly).
  virtual void settle() {}
  // Blocks until the results of part `part` of the current traversal are visible to the caller. Any
  // participant may call it, concurrently.
  virtual void wait_part(int part) = 0;
  // Root cfv row of `item` (OffloadPlan item numbering) of the current traversal: num_hands(p) floats.
  virtual const float* item_row(size_t item) const = 0;
  // Node locking (E10): the engine has just rewritten p's locked rows in the arena after p's training traversal
  // (CpuEngine::iterate), before the next submit(). A device with its own memory rewrites its copies here.
  virtual void locks_written(int p) {}
  // Public chance sampling (MC15b): between iterations (every part completed), the engine writes river rows of
  // the device's boards in the arena (the settling after a zero DCFR factor, CpuEngine::
  // pcs_settle_zero_factors). A device with its own memory copies its shards back in host_write_begin and
  // forward again in host_write_end.
  virtual void host_write_begin() {}
  virtual void host_write_end() {}
};

// Which river boards the offload device takes, and the numbering of its items. Items are
// (river board, river subtree root): for turn board t, item_base[t] + (rb - c0) * n_roots + root, for the
// river boards rb in [c0, gpu_end[t]) (c0 = first river board of t). Parts are contiguous item ranges over
// whole turn boards; part_of_turn[t] is the part that holds turn t's items.
struct OffloadPlan {
  double fraction = 0;
  std::vector<int> gpu_end;         // [turn board]
  std::vector<size_t> item_base;    // [turn board]
  std::vector<int> part_of_turn;    // [turn board], -1 if the turn has no offloaded board
  std::vector<size_t> part_begin;   // [part + 1] item ranges
  size_t n_items = 0;
  int64_t gpu_boards = 0, total_boards = 0;
};

class CpuEngine {
 public:
  struct Item {
    uint32_t node;
    int32_t board;
  };
  // River terminals of one kind in a batch, for one traverser: lane groups of W terminals; padding lanes read
  // the workspace's zero row and write its junk row, with payoff 0.
  struct Lanes {
    std::vector<uint32_t> in, out;  // workspace slots (reach, cfv)
    std::vector<float> pay;         // payoff / N
    std::vector<float> rk;          // raked showdowns only: SpotData::rake_pay per lane (else empty)
    std::vector<std::pair<int, uint32_t>> groups;  // (W, first index)
  };
  struct Batch {
    std::vector<uint32_t> roots;       // river subtree roots (parent: a turn chance node, or none)
    std::vector<int32_t> root_parent;  // chance node or -1
    std::vector<uint32_t> root_index;  // index over all batches' roots (partial sums)
    std::vector<uint32_t> dec;         // decision nodes, ascending id (= depth order)
    std::array<Lanes, 2> sd, fd;       // [traverser]: showdowns, folds
    int rows = 0;
  };
  static constexpr uint32_t kOffloadBatch = 0xFFFFFFFFu;
  // A river task: the boards [rb0, rb1) below turn board `turn` (-1 for a river-root spot) of one batch, or
  // (batch == kOffloadBatch) the sum of the offloaded boards' results of every root of `turn`. slot < 0:
  // the task covers all of the turn's boards and finalizes the chance nodes directly; else it stores f64
  // partial sums in partial slot `slot` of its turn.
  struct Task {
    uint32_t batch;
    int32_t turn;
    int32_t rb0, rb1;
    int32_t slot;
  };
  // Task list and partial sums of one traversal kind.
  struct RiverPlan {
    std::vector<Task> tasks;
    std::vector<Item> reduce_items;  // (root_index, turn board) when partial sums are used
    int nslots = 1;                  // partial slots per turn board
    std::vector<std::vector<uint8_t>> turn_slots;  // [turn]: slots in use, in summation order
    // [turn][slot][root_index][1 + gmax][ss] (written while traversing)
    mutable std::vector<double, VectorAlignedAllocator<double>> partial;
    // Public chance sampling (pcs.plan only; empty in every other plan): a task's [rb0, rb1) indexes
    // river_list, which holds the drawn river boards; turn_scale[turn board] (n / k of its rivers) multiplies
    // the f64 sums before the chance nodes are finalized (after the reduction when a turn's rivers are split
    // into segments); turn_pos[turn board] is the drawn turn's row of `partial` (empty: the turn board).
    std::vector<int32_t> river_list;
    std::vector<double> turn_scale;
    std::vector<int32_t> turn_pos;
  };
  // Public chance sampling (CpuSolverOptions::sampling, MC15a): the draw of the current training iteration
  // and the per-instance training stamps for the catch-up discount.
  struct Pcs {
    bool on = false;                      // sampling enabled and the spot has a chance street
    std::vector<int32_t> turns;           // drawn turn boards, ascending ({0} for a turn root)
    double turn_scale = 1;                // flop roots: n / k of the turn boards
    std::array<std::vector<uint8_t>, kNumStreets> active;  // [street][board]: board drawn (flop / turn)
    std::array<std::vector<std::vector<Item>>, 2> top, bot;  // the drawn boards' upper items
    RiverPlan plan;                       // the drawn boards' river tasks
    int segments = 1;                     // river segments per drawn turn (as cpu_plan)
    std::vector<uint32_t> batch_order;    // batches, larger first (as cpu_plan)
    // Decision instance (n, b) -> stamp[stamp_base[n] + b] = 1 + the last iteration that trained it (0 = never).
    std::vector<size_t> stamp_base;
    std::vector<uint32_t> stamp;
    // For alpha, beta, gamma (DiscountFactors of iteration s): prefix sums of log(factor_s) over the nonzero
    // factors (8 bytes per iteration and kind) and the iterations whose factor is 0 (ascending; DCFR: the first
    // iterations and gamma's restarts at powers of 4): products over missed iterations.
    std::array<std::vector<double>, 3> log_prefix;
    std::array<std::vector<uint32_t>, 3> zeros;
    std::vector<int32_t> scratch;         // draw buffer
    std::vector<std::pair<int32_t, int32_t>> spans;  // [drawn turn] -> range of plan.river_list
    // With a river offload (the hybrid, MC15b; docs/design/mc15b.md): plan holds, per drawn turn, CPU tasks
    // over its drawn CPU boards in partial slots 1.., and an offload task over its drawn device boards in
    // slot 0 (off_plan's layout); reduce_items finalize the chance nodes (times turn_scale). The device
    // trains the drawn device boards' items, listed here with their boards' catch-up factors.
    struct OffItem {
      uint32_t item;      // OffloadPlan item (river board, root)
      DiscountFactors d;  // the board's DCFR factors this iteration, missed iterations folded in
    };
    std::vector<OffItem> off_items;  // drawn turns ascending, their drawn device boards ascending, roots
    // [device part + 1]: off_items ranges over whole turns (trailing parts: empty).
    std::vector<size_t> off_part_begin;
    std::vector<int> off_part_of_turn;  // [turn board]: the part holding the drawn turn's device items, or -1
    // Device boards: every river decision instance of a board is trained exactly when the board is drawn
    // (both traversals of that iteration), so one stamp per board gives each of them pcs_factors()'s factors.
    std::vector<uint32_t> board_stamp;  // [river board]: 1 + the last iteration that trained it (0 = never)
  };
  // Per pool participant: river rows (max_rows + zero row + junk row), fold staging, f64 chance sums.
  struct Workspace {
    float* rows;
    float* stage;
    double* acc;
  };

  const ActionTree* tree;
  CpuSolverOptions opts;
  std::vector<Card> root_board;
  SpotData spot;
  TreeLayout layout;
  Arena arena;
  std::vector<RiverTerminalIndex> rix;  // [traverser], over layout.unique_river_boards()
  HandPermutations perms;
  // opts.compact_river, by unique river board u: row entry i < real[u] holds hand hand[u * ss + i], entries
  // [real[u], len[u]) are padding (reach 0); slot[u * ss + h] is hand h's entry, or kNoHand on a blocked
  // hand.
  struct RiverHands {
    std::vector<int> real, len;
    std::vector<uint16_t> hand, slot;
  };
  std::array<RiverHands, 2> rhands;  // [player], empty unless opts.compact_river
  void build_river_hands();
  // Copies a compact river cfv row of player p to one entry per hand (0 on blocked hands).
  void expand_river(int p, int unique_board, const float* row, float* out) const;
  // average_strategy / current_strategy of a river instance with compact rows.
  void river_strategy(NodeRef at, bool average, float* out) const;
  std::unique_ptr<ThreadPool> pool;

  size_t ss = 0;  // floats per scratch / workspace row
  Street s0 = Street::kFlop;
  bool river_root = false;
  std::array<int, 2> nh{};

  // Per node.
  std::vector<size_t> reg_off, cum_off, strat_bs;  // decision nodes: board 0 offset, bytes per board
  std::vector<size_t> cum_bs;  // of the cumulative strategy (== strat_bs unless opts.compact_average)
  std::vector<size_t> scr_off, scr_bs;             // flop / turn nodes
  std::array<std::vector<uint32_t>, 2> owner;      // [trav]: flop / turn: node holding the reach row;
                                                   // river: workspace slot holding the reach
  std::vector<uint32_t> slot;                      // river nodes: workspace slot (own cfv row)
  std::vector<uint32_t> batch_of;                  // river nodes: batch index
  std::array<std::vector<CardMask>, kNumStreets> mask;  // board masks of flop / turn boards

  // Flop / turn levels, by depth: [trav][depth] items.
  std::array<std::vector<std::vector<Item>>, 2> top, bot;

  // River.
  std::vector<Batch> batches;
  std::vector<int32_t> all_root_parent;  // by root_index
  std::vector<uint32_t> all_root_node;   // by root_index
  int max_rows = 0, max_roots = 0, n_roots = 0, segments = 1;
  RiverPlan cpu_plan;  // every river board on the CPU (CpuSolver, and evaluation in the hybrid)
  RiverPlan off_plan;  // training traversals with an offload
  RiverOffload* offload = nullptr;
  // Evaluation traversals (kAverage, kBestResponse) also hand the offloaded boards to `offload` (the device
  // reads the river cumulative strategies it holds); false: they run every river board on the CPU (cpu_plan).
  bool offload_eval = false;
  OffloadPlan oplan;
  // Training traversals with an offload (evaluation traversals are not counted): per participant, time in CPU
  // river tasks and in offload tasks (waiting for the device included); the master's wall time of the river
  // level.
  struct alignas(kCacheLine) WorkerStats {
    int64_t river_ns = 0, offload_ns = 0;
  };
  std::vector<WorkerStats> wstats;
  int64_t river_wall_ns = 0, offload_traversals = 0;

  // Isomorphism: for chance street c (0: flop -> turn, 1: turn -> river): perm ids of the isomorphic-card
  // groups below each board of street c, and per child board the groups that it represents.
  std::array<std::vector<std::vector<uint8_t>>, 2> grp_perm;
  std::array<std::vector<std::vector<uint8_t>>, 2> child_grps;
  int gmax = 0;

  // Workspace layout (per pool participant, offsets in bytes).
  size_t ws_rows = 0, ws_stage = 0, ws_acc = 0, ws_bytes = 0;

  std::array<std::vector<float>, 2> root_cfv;
  // Node locking (E10, node_lock.hpp): the locked rows, rewritten after every training traversal of their
  // player; kBestResponse plays them as locked.
  LockTable locks;
  DiscountFactors df;
  uint32_t iteration = 0;
  bool average_missing = false;  // the last iteration ran before opts.average_start: no average strategy yet
  bool average_ahead = false;  // pair_average: the average already includes iteration `iteration`'s strategy
  void fill_uniform_average();
  void require_average() const;  // throws std::logic_error if average_missing
  Pcs pcs;
  bool pcs_now = false;  // inside a PCS training traversal
  std::array<std::vector<float>, 2> equity;

  // `who` prefixes exception messages ("CpuSolver", "HybridSolver").
  CpuEngine(const ActionTree& t, std::vector<Card> board, std::array<PrivateHands, 2> hands, CpuSolverOptions o,
            const char* who);

  // Hybrid setup (once, before iterating): offload about `fraction` of the river boards of every turn board
  // (the first ones of each turn, rounded per turn) to `off`, split into about `parts` parts. A river-root
  // spot or a fraction that rounds to no board leaves the engine CPU-only (offload stays null).
  void enable_offload(RiverOffload* off, double fraction, int parts);

  // ---- Solver operations ----
  void iterate(int n);
  // One training traversal of p with the factors `d` in place of the iteration's (bucket-tied training,
  // tied_ops.hpp: d = 0 leaves cfv_a - cfv in p's regret rows and sigma in its cumulative rows). The iteration
  // counter does not move; no lock fix-up (tied training refuses locks).
  void train_traversal(int p, const DiscountFactors& d);
  std::array<double, 2> best_response_values();
  std::array<double, 2> current_values();
  RootValues root_values();
  size_t memory_bytes() const;
  // Runtime configuration (Solver::set_num_threads / set_qos): rebuilds the pool between iterations; the work
  // decomposition never depends on it, so neither do the results.
  void set_num_threads(int n);
  void set_qos(ThreadQos qos);
  // Solver::average_cfv: an average-profile traversal of p, then sink() over every flop / turn instance.
  void average_cfv(int p, const Solver::CfvSink& sink);
  // Solver::set_locks: builds the persistent lock table and one-shot unlocked write table, then writes every
  // affected row into the arena (browse-only: refused). In two steps for callers with more to prepare
  // (HybridSolver: the device's copies): build_locks validates and builds both tables without changing anything
  // (throws as Solver::set_locks); install_locks makes `locked` the lock set and writes both tables (cannot fail).
  struct BuiltLocks {
    LockTable locked;
    LockTable unlocked;
  };
  BuiltLocks build_locks(const std::vector<Solver::NodeLock>& l) const;
  void install_locks(BuiltLocks&& b) noexcept;
  void set_locks(const std::vector<Solver::NodeLock>& l);

  // ---- Addressing ----
  float* scr(uint32_t n, int b, int row) {
    return arena.at<float>(scr_off[n] + size_t(b) * scr_bs[n] + size_t(row) * ss * sizeof(float));
  }
  float* reg(uint32_t n, int b) { return arena.at<float>(reg_off[n] + size_t(b) * strat_bs[n]); }
  float* cum(uint32_t n, int b) {
    return arena.at<float>(cum_off[n] + size_t(b) * strat_bs[n]);
  }  // f32 rows only
  // Regret rows of either format for the node kernels.
  struct RegretRows {
    std::byte* p;
    size_t stride;  // elements
    bool half;      // LayoutOptions::half_regrets, in units of 1 / scale
    float scale;
  };
  RegretRows regret_rows(uint32_t n, int b) {
    const bool h = opts.half_regrets;
    const int pl = tree->node(n).player;
    return {arena.at<std::byte>(reg_off[n] + size_t(b) * strat_bs[n]),
            size_t(h ? layout.regret_stride(pl) : layout.strategy_stride(pl)), h, h ? regret_scale[n] : 1.f};
  }
  std::vector<float> regret_scale;  // [node], opts.half_regrets only
  void build_regret_scales();
  // Average rows of either format.
  struct AverageRows {
    std::byte* p;
    size_t stride;  // elements
    bool u16;       // LayoutOptions::compact_average
  };
  AverageRows average_rows(uint32_t n, int b) {
    const bool c = opts.compact_average;
    const int pl = tree->node(n).player;
    return {arena.at<std::byte>(cum_off[n] + size_t(b) * cum_bs[n]),
            size_t(c ? layout.average_stride(pl) : layout.strategy_stride(pl)), c};
  }
  // Reach of an upper (flop / turn) node instance for traverser p.
  float* upper_reach(int p, uint32_t n, int b) { return scr(owner[p][n], b, 0); }
  float* upper_cfv(uint32_t n, int b) { return scr(n, b, cfv_row(tree->node(n))); }
  Workspace workspace(int w) const {
    std::byte* base = pool->scratch(w).data();
    return {reinterpret_cast<float*>(base + ws_rows), reinterpret_cast<float*>(base + ws_stage),
            reinterpret_cast<double*>(base + ws_acc)};
  }
  std::pair<int, int> turn_rivers(int t) const { return layout.child_boards(Street::kTurn, t); }

  // ---- Setup ----
  static LayoutOptions layout_options(const CpuSolverOptions& o);
  size_t par_width = 1;  // widest parallel level of the traversal (caps the pool size)
  void make_pool(int requested, ThreadQos qos);
  void build_upper_schedule();
  void build_batches();
  void build_iso_groups();
  void build_cpu_plan();
  void alloc_partial(RiverPlan& plan) const;
  void build_pcs();
  // Draws the public chance outcomes of training iteration `iteration` and builds its items and tasks.
  void pcs_draw();
  // Discount factors of the current iteration for training decision instance (n, b), with the discounts of
  // the iterations it missed folded in; marks the instance trained in this iteration.
  DiscountFactors pcs_factors(uint32_t n, int b);
  // The same for a training stamp `st` (1 + the last iteration that trained it; updated to this iteration).
  DiscountFactors pcs_catch_up(uint32_t& st);
  void pcs_extend_tables(uint32_t upto);
  // Hybrid: the drawn boards' tasks (CPU boards in segments, device boards in one offload task per turn),
  // reduce items, device items and parts (after pcs_draw drew the boards).
  void pcs_offload_plan();
  // After an iteration whose alpha or beta factor is 0 (DCFR: iterations 0 and 1): applies the discounts owed
  // by every instance trained before and not in this iteration, so no later strategy is read from regrets a
  // zero factor should have cleared.
  void pcs_settle_zero_factors();
  // set_iterations(t): every trained instance counts as trained in iteration t - 1 (no catch-up owed).
  void pcs_rewind();
  // advance_iterations(t): iterations [iteration, t) pass without a draw on this engine (settling as iterate).
  void pcs_advance(uint32_t t);

  // ---- Traversal ----
  template <Mode M>
  void traverse(int p);
  template <Mode M>
  void top_item(int p, const Item& it, const Workspace& ws);
  template <Mode M>
  void bot_item(int p, const Item& it, const Workspace& ws);
  template <Mode M>
  void river_task(int p, const RiverPlan& plan, const Task& task, const Workspace& ws);
  template <Mode M>
  void river_board(int p, const Batch& B, int rb, int turn, const Workspace& ws);
  void offload_task(int p, const RiverPlan& plan, const Task& task);
  void reduce_item(int p, const RiverPlan& plan, const Item& it);
  double* partial_at(const RiverPlan& plan, int turn, int slot, uint32_t root_index) {
    const size_t root_stride = size_t(1 + gmax) * ss;
    const size_t row = plan.turn_pos.empty() ? size_t(turn) : size_t(plan.turn_pos[size_t(turn)]);
    return plan.partial.data() +
           ((row * size_t(plan.nslots) + size_t(slot)) * size_t(n_roots) + root_index) * root_stride;
  }
  // out[i] = float(acc[0][i] + sum_g acc[1 + g][perm_g[i]]) over the groups of `perm_ids`.
  void finalize_chance(int p, const double* acc, const std::vector<uint8_t>& perm_ids, float* out) const;
};

}  // namespace gs::detail
