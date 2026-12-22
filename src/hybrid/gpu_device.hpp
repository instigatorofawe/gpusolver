// Hybrid backend: the GpuDevice concept (docs/design/multiplatform.md §5.4, §11.3) and what the portable
// orchestration (HybridSolver<Device>, src/hybrid/hybrid_solver_impl.hpp) hands a device.
//
// Plain C++ (no Objective-C, no device headers). Implementations: MetalDevice (src/metal/metal_device.hpp:
// zero-copy over the arena), CudaDevice (src/cuda/cuda_device.hpp: GPU-resident shards, §5.2), HostDevice
// (src/hybrid/host_device.hpp: test-only, runs the parts on a CPU thread, optionally modelling GPU-resident
// shards exactly as CudaDevice lays them out, src/hybrid/resident_layout.hpp).
//
// Life cycle (all calls but poll() / out_rows() from one thread at a time; see each method):
//   Device(log)                       may throw std::runtime_error (no device)
//   limits()                          shared (threadgroup) memory for the lane choice
//   load_kernel(lanes, raked)         returns the kernel's maximum threads per threadgroup
//   allocate_shards(arena, shards)    GPU storage of the offloaded boards' river regrets / cumulative
//   strategy upload_tables(tables)             programs, terminal tables, items; output rows and workspaces
//   per training traversal of p:  submit(part, p, prm, reach) for every part in order; settle(); then any
//                                 participant: poll(part) until true, then read out_rows() (with
//                                 kEvaluationModes, below, also per evaluation traversal: prm.mode != train)
//   before the host reads the arena:  sync_shards_to_host()     (training changed the shards; optionally only
//                                     the rows a strategy read needs, sync_rows_to_host: see below)
//   after the host wrote the arena:   sync_shards_to_device()   (set_average_strategy)
//   (optionally per half, sync_shards_to_host(ShardHalves) / sync_shards_to_device(ShardHalves): see below)
#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "hybrid/river_program.hpp"

namespace gs {
class Arena;
class RiverTerminalIndex;
}  // namespace gs

namespace gs::hybrid {

// Arena bytes [offset, offset + bytes).
struct ByteRange {
  size_t offset = 0, bytes = 0;
};

struct DeviceLimits {
  size_t max_threadgroup_memory = 0;  // bytes of threadgroup (shared) memory per threadgroup
  // Devices with their own memory (resident shards, §5.2: CudaDevice, ResidentHostDevice): the offloaded
  // boards' storage, the programs, items, output rows, workspaces and reach rows live in device memory, so the
  // orchestration caps gpu_fraction by a memory budget (HybridSolverOptions::gpu_memory_budget and
  // memory_available below; hybrid_solver_impl.hpp, fit_memory_budget). Zero-copy devices (Metal: unified
  // memory, the arena itself is the GPU's buffer) leave it false; the budget does not apply to them.
  bool resident = false;
  size_t memory_available = 0;  // resident: device memory the hybrid may use at most (0 = no limit known)
};

// The two halves of the shards: the offloaded boards' river regrets and their cumulative strategies. Most
// host reads need only one of them: evaluations under the average strategy (best response, root values,
// average_cfv) and average_strategy() read the cumulative strategies, current_strategy() the regrets;
// set_average_strategy() writes cumulative strategies only. A bit mask.
enum ShardHalves : unsigned { kShardRegrets = 1u, kShardCumulative = 2u, kShardsAll = 3u };

// The arena ranges a device must own during training: the river regrets and cumulative strategies of the
// offloaded boards (sorted, disjoint, adjacent ranges merged). Nothing else in the arena is written by a
// device; it reads only these and the reach rows passed to submit().
struct ShardMap {
  std::vector<ByteRange> ranges;
  size_t bytes = 0;  // sum of the ranges
};

// Everything a device runs, built once by the orchestration (host memory; the device copies what it needs
// during upload_tables(), except `terminals`, which outlive the device).
struct RiverTables {
  std::array<std::vector<SubtreeProg>, 2> progs;  // [traverser][root]
  std::array<std::vector<DecOp>, 2> decs;
  std::array<std::vector<uint32_t>, 2> child_rows;  // pairs (reach row, cfv row)
  std::array<std::vector<TermGroup>, 2> terms;
  std::array<const RiverTerminalIndex*, 2> terminals{};  // [traverser], over the unique river boards
  std::vector<uint16_t> board_index;                     // river board -> unique river board (table board)
  std::vector<RiverItem> items;                          // OffloadPlan item order
  // Public chance sampling (MC15b): the most active-list entries a traversal can have (every item); 0 without
  // sampling. A device allocates its active-list buffers for this many entries at upload_tables.
  size_t max_active = 0;
  // Launch shape.
  int lanes = 0, threads = 0, threadgroups = 0, parts = 0;
  uint32_t out_stride = 0;  // floats per output row
  uint32_t ws_floats = 0;   // floats per threadgroup workspace (rows x ss; zero rows must stay zero)
  std::array<size_t, 2> threadgroup_bytes{};  // [traverser] dynamic threadgroup memory of the kernel
};

// Completion records the orchestration keeps per part: the device reports each finished submission of a
// part, in that part's submission order, from any thread (Metal: its completion handlers).
class CompletionLog {
 public:
  static constexpr int kRing = 16;  // timings kept per part (by traversal ordinal)
  struct PartTiming {
    double commit = 0, start = 0, end = 0;  // seconds, device time base (start / end: execution)
  };

  void init(int parts) {
    parts_ = parts;
    timing_.assign(size_t(parts), {});
    handled_ = std::make_unique<std::atomic<uint64_t>[]>(size_t(parts));
  }
  // Device side: the next submission of `part` finished, ok or not, executing on [start, end].
  void record(int part, double start, double end, bool ok) {
    if (!ok) failed_.store(true, std::memory_order_release);
    std::atomic<uint64_t>& h = handled_[size_t(part)];
    PartTiming& t = timing_[size_t(part)][h.load(std::memory_order_relaxed) % kRing];
    t.start = start;
    t.end = end;
    exec_ns_.fetch_add(int64_t((end - start) * 1e9), std::memory_order_relaxed);
    submissions_.fetch_add(1, std::memory_order_relaxed);
    h.fetch_add(1, std::memory_order_release);  // publishes t
  }

  // Orchestration side.
  bool failed() const { return failed_.load(std::memory_order_acquire); }
  int parts() const { return parts_; }
  PartTiming& timing(int part, uint64_t ordinal) { return timing_[size_t(part)][ordinal % kRing]; }
  const PartTiming& timing(int part, uint64_t ordinal) const { return timing_[size_t(part)][ordinal % kRing]; }
  uint64_t handled(int part) const { return handled_[size_t(part)].load(std::memory_order_acquire); }
  int64_t exec_ns() const { return exec_ns_.load(); }
  int64_t submissions() const { return submissions_.load(); }
  void reset_counters() {
    exec_ns_ = 0;
    submissions_ = 0;
  }

 private:
  int parts_ = 0;
  std::vector<std::array<PartTiming, kRing>> timing_;  // [part][ordinal % ring]
  std::unique_ptr<std::atomic<uint64_t>[]> handled_;   // [part] submissions recorded so far
  std::atomic<bool> failed_{false};
  std::atomic<int64_t> exec_ns_{0}, submissions_{0};
};

// A device that runs the river training program (river_program.hpp) for the offloaded boards.
template <class D>
concept GpuDevice =
    std::constructible_from<D, CompletionLog&> &&
    requires(D& d, const D& cd, Arena& arena, const ShardMap& shards, const RiverTables& tables, int part, int p,
             const RiverParams& prm, std::span<const ByteRange> reach, int lanes, bool raked) {
      // Arena base alignment the device needs (Metal's no-copy buffer: 16 KiB); the core's kArenaPageSize
      // must be a multiple (checked when HybridSolver<D> is instantiated).
      { D::kArenaAlignment } -> std::convertible_to<size_t>;
      { cd.name() } -> std::convertible_to<std::string>;  // the GPU, for logs ("Apple M4 Pro")
      { cd.limits() } -> std::same_as<DeviceLimits>;
      // Selects the training kernel for `lanes` terminal lanes (raked variant if `raked`); returns its maximum
      // threads per threadgroup. Throws std::runtime_error if the kernel is unavailable.
      { d.load_kernel(lanes, raked) } -> std::convertible_to<int>;
      // Takes the arena (whole, zero-copy; or copies of the shard ranges into device memory). Throws
      // std::runtime_error if the device cannot hold it. Before the first submit.
      d.allocate_shards(arena, shards);
      // Uploads the tables and allocates output rows (items x out_stride floats), workspaces and counters.
      d.upload_tables(tables);
      // Starts part `part` of the current training traversal of traverser p over items [prm.item_begin,
      // prm.item_end). `reach` lists the arena ranges the part reads besides the shards (the parent turn
      // chance nodes' reach rows, final when submit is called). Parts are submitted in order, each part once
      // per traversal, and the previous traversal's parts have all completed (poll() was true). Returns the
      // host commit time in the device's time base (seconds, as the CompletionLog's start / end).
      { d.submit(part, p, prm, reach) } -> std::convertible_to<double>;
      // After the last submit of a traversal, on one participant while others start CPU tasks: lets the
      // device's submission path make progress (may block briefly; Metal waits until it is scheduled).
      d.settle();
      // Non-blocking: true once part `part` of the current traversal completed and its out rows are visible
      // to the caller (with an acquire fence after it). Any thread, concurrently.
      { cd.poll(part) } -> std::same_as<bool>;
      // Host-visible root cfv rows of every item (item * out_stride floats): valid for a part's items once
      // poll(part) returned true, until the next submit of that part.
      { cd.out_rows() } -> std::same_as<const float*>;
      // Copies the shards back to their arena slots (no-op when the device works on the arena in place).
      // Called only when every submitted part has completed.
      d.sync_shards_to_host();
      // Copies the shards' arena slots to the device after the host changed them (no-op in place).
      d.sync_shards_to_device();
      // Memory we allocated for the device. Host memory unless the device also has host_buffer_bytes():
      // then buffer_bytes() is the device's own memory (CudaDevice: VRAM) and host_buffer_bytes() the host
      // memory it allocated besides (pinned staging); HybridSolver::memory_bytes() counts only host memory.
      { cd.buffer_bytes() } -> std::convertible_to<size_t>;
    };

// Optional per-half syncs (HybridSolver<D> uses them when present, else the whole-shard calls above):
//   d.sync_shards_to_host(ShardHalves h)    copies only the halves in h back to their arena slots
//   d.sync_shards_to_device(ShardHalves h)  copies only the halves in h forward
// The orchestration keeps a stale flag per half on each side, so an evaluation that reads only the average
// strategy moves only the cumulative-strategy half (about half of the bytes), and a forward sync never sends
// a half whose host copy is stale. Same contract as the whole-shard calls otherwise.

// Optional row syncs (docs/design/eng_hybrid_query_copy.md), for devices with their own memory:
//   d.sync_rows_to_host(std::span<const ByteRange> rows)
//                            copies only these arena ranges back to their arena slots: each lies inside one
//                            shard range, and is one river decision instance's regrets or cumulative strategy
//                            (strat_bs bytes of one node on one offloaded river board). Same conditions as
//                            sync_shards_to_host (every submitted part has completed). HybridSolver<D> uses it
//                            for strategy reads (average_strategy / current_strategy), so a read of an instance
//                            the host owns copies nothing and one on the device's boards copies its row only; it
//                            remembers the rows it holds until the next training, and after
//                            HybridSolver::kRowSyncLimit row copies of a half in one iteration copies the whole
//                            half instead (a walk over every instance: saves, value passes on the CPU). Without
//                            it a strategy read of a device instance syncs its whole half (Metal: no-op).

// Optional evaluation modes (docs/design/eng_gpu_br.md):
//   D::kSkipAverage = true       training submits honour RiverParams::keep == kCumSkip (average_start)
//   D::kEvaluationModes = true   submit() also runs RiverParams::mode kRiverAverage / kRiverBestResponse
//                                (river_program.hpp): the average profile's values / a best response over the
//                                part's items, reading only the cumulative strategies the device holds and
//                                writing only its out rows. HybridSolver<D> then runs evaluations (best
//                                responses, values, average_cfv) with the device's boards on the device, so
//                                no shard is synced back for them. An evaluation submit() does not change the
//                                shards, so the host's copies stay as they are (a resident model must not
//                                treat it as the start of device ownership). Without it (Metal: zero-copy,
//                                nothing to sync) evaluations run on the CPU.

// Optional node-locking hooks (E10, docs/design/v02_e10.md), for devices with their own memory (resident):
//   d.set_locked_rows(std::span<const ByteRange> rows, std::span<const float> values, size_t budget)
//                            the arena ranges of the locked rows that lie in the shards (regrets and cumulative
//                            strategies of locked (river instance, hand) rows on the device's boards) and their
//                            values (bytes / 4 floats per range, in range order; the host arena does not hold
//                            them yet). The device keeps a copy, writes them into its storage now and again at
//                            every apply_locked_rows(). An empty span drops them. Between iterate calls. Strong
//                            guarantee: on an exception the previous rows stay in effect. Its copies count in its
//                            device bytes (buffer_bytes(), DeviceMemoryLedger); if they would take the device
//                            bytes over `budget` (0 = no limit) or the allocation fails, it throws
//                            DeviceOutOfMemory (a std::bad_alloc; device_memory.hpp).
//   d.apply_locked_rows()    rewrites them in the device's storage, ordered after the traversal's parts (all
//                            completed: CpuEngine::iterate calls it after traverse returns) and before the next
//                            submit(); once per training traversal (the engine's regret fix-up).
// HybridSolver<D> calls them when present; a resident device without them refuses locks on its boards. Zero-copy
// devices (Metal, HostDevice) need neither: the engine's fix-up writes the arena they work on, before the next
// submit (Metal: CPU writes to a shared, hazard-untracked buffer made before a command buffer's commit are visible
// to it; tests/test_solver_hybrid.mm, solver_hybrid_lock_rows_reach_the_next_command_buffer).

// Active list (public chance sampling, MC15b; docs/design/mc15b.md), required when
// HybridSolverOptions::sampling is on (HybridSolver<D> refuses sampling on a device without it):
//   d.set_active_items(std::span<const ActiveItem> list)
//                            the active list of the next training traversal (at most RiverTables::max_active
//                            entries): the drawn boards' items, turn by turn, with their boards' DCFR
//                            factors. Called before the traversal's first submit, when every part of the
//                            previous traversal has completed. Training submits with RiverParams::active = 1
//                            then run list entries [item_begin, item_end) (river_program.hpp); a resident
//                            device uploads those entries and the reach rows of their turns with the part.
//                            The output rows stay indexed by item. Parts may be empty (item_begin ==
//                            item_end): they are submitted and complete like the others.

// Bucket-tied hooks (MC11b; gpusolver/solver_tied.hpp, docs/design/mc11b.md), optional, for devices with their
// own memory (resident). Without them a resident device's tied training syncs the regret half both ways per
// traversal (correct, slow); zero-copy devices need none (the host works on the arena they use).
//   d.tied_set_buckets(int p, std::span<const uint32_t> ids, std::span<const uint32_t> boards, uint32_t n_hands,
//                      uint32_t buckets)
//                            the river bucket of every hand of player p (n_hands) on every offloaded river board:
//                            boards[slot] is the slot's river board (all offloaded boards, ascending), ids holds
//                            n_hands ids per slot (kNoTiedBucket for blocked hands), ids < buckets. Kept until
//                            replaced. Between traversals.
//   d.tied_write(int p, std::span<const TiedNode> nodes, std::span<const float> table, bool cum, float none)
//                            writes, on every offloaded board, the regret rows (cum: the cumulative-strategy rows)
//                            of the nodes (river decision nodes of p):
//                            row[a][h] = table[node.table + bucket(h) * k + a], `none` for a hand without bucket.
//                            Synchronous (done when it returns, ordered before the next submit).
//   d.tied_contract(int p, std::span<const TiedNode> nodes, std::span<double> out)
//                            out[node.table + b * k + a] = the sum over offloaded boards and hands h in bucket b of
//                            the regret rows' entry [a][h] (f64, in a fixed order: deterministic). Synchronous,
//                            after every part of the last traversal has completed.
//   d.tied_hooks_enabled()   false: HybridSolver ignores the hooks (the generic path; tests).

// Optional device defaults (HybridSolver<D> uses them when present, else the generic ones in brackets):
//   D::kDefaultGpuFraction   gpu_fraction when HybridSolverOptions::gpu_fraction < 0   [kDefaultGpuFraction]
//   D::kDefaultGpuParts      gpu_parts when 0                                          [4]
//   d.default_threadgroups(threads, concat_stride) -> int, after load_kernel: persistent threadgroups per part
//                            when gpu_threadgroups is 0; concat_stride is the larger of the two traversers'
//                            (threadgroup memory); <= 0 = no preference                [128]
// None of them changes values: the board split is a function of the fraction, and items do not depend on the
// threadgroup that runs them.

}  // namespace gs::hybrid
