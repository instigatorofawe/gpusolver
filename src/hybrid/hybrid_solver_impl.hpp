// Hybrid backend: the portable host orchestration, hybrid::HybridSolver<Device> (docs/design/m6.md,
// multiplatform.md §5.4). Plain C++: compiles with clang on every platform. A device's library includes this
// header once and instantiates the template explicitly (src/metal/hybrid_metal.cpp, src/hybrid/host_device.cpp).
//
// What lives here (device-independent):
//   * the static board split and the part planning (CpuEngine::enable_offload; parts are contiguous turn
//     ranges), the river training program (build_program), the item list, the shard map and the per-part
//     reach ranges;
//   * the RiverOffload hooks the engine calls in offloaded traversals (training; evaluations too with
//     device evaluations, below): submit (all parts of a traversal),
//     settle, wait_part (poll + spin / sleep), item_row; the offload tasks and the f64 sums into partial
//     slot 0 are the engine's (CpuEngine::offload_task);
//   * statistics (completion timings folded per training traversal) and the evaluation hooks: before the host
//     reads the arena the device's shards are synced back, after it writes the arena they are synced forward;
//   * evaluations on the device (best response, average-profile values; docs/design/eng_gpu_br.md): with a
//     device that declares kEvaluationModes, those traversals hand the offloaded boards to the device too
//     (RiverParams::mode), so they need no shard sync; the CPU solves the other boards and the upper streets.
// What the device does (GpuDevice, gpu_device.hpp): memory, uploads, submission and completion.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/cpu_engine.hpp"
#include "core/tied_ops.hpp"
#include "gpusolver/solver_hybrid.hpp"
#include "hybrid/gpu_device.hpp"
#include "hybrid/program_builder.hpp"

namespace gs::hybrid {

namespace impl {

inline int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// One step of the short spin before wait_part() sleeps.
inline void spin_hint() {
#if defined(__aarch64__)
  __builtin_arm_yield();
#elif defined(__x86_64__)
  __builtin_ia32_pause();
#endif
}

inline CpuSolverOptions engine_options(const HybridSolverOptions& o) {
  CpuSolverOptions c;
  c.use_isomorphism = o.use_isomorphism;
  c.dcfr = o.dcfr;
  c.num_threads = o.num_threads;
  c.qos = o.qos;
  c.batch_rows = o.batch_rows;
  c.river_segments = o.river_segments;
  c.sampling = o.sampling;
  c.average_start = o.average_start;
  c.pair_average = o.pair_average;
  c.compact_average = o.compact_average;
  return c;
}

// Sorts and merges touching or overlapping ranges.
inline void coalesce(std::vector<ByteRange>& v) {
  std::sort(v.begin(), v.end(), [](const ByteRange& a, const ByteRange& b) { return a.offset < b.offset; });
  size_t n = 0;
  for (const ByteRange& r : v) {
    if (n && r.offset <= v[n - 1].offset + v[n - 1].bytes) {
      v[n - 1].bytes = std::max(v[n - 1].bytes, r.offset + r.bytes - v[n - 1].offset);
    } else {
      v[n++] = r;
    }
  }
  v.resize(n);
}

// Device defaults (gpu_device.hpp, "Optional device defaults").
template <class Device>
constexpr double default_fraction() {
  if constexpr (requires { Device::kDefaultGpuFraction; })
    return double(Device::kDefaultGpuFraction);
  else
    return kDefaultGpuFraction;
}
template <class Device>
constexpr int default_parts() {
  if constexpr (requires { Device::kDefaultGpuParts; })
    return int(Device::kDefaultGpuParts);
  else
    return 4;
}

}  // namespace impl

template <class Device>
struct HybridSolver<Device>::Impl final : gs::detail::RiverOffload {
  static_assert(GpuDevice<Device>, "Device does not model hybrid::GpuDevice (src/hybrid/gpu_device.hpp)");
  static_assert(Device::kArenaAlignment > 0 && kArenaPageSize % Device::kArenaAlignment == 0,
                "the arena alignment (kArenaPageSize, gpusolver/arena.hpp) does not satisfy the device");

  HybridSolverOptions opts;
  gs::detail::CpuEngine eng;
  // Declared before `dev`: the device reports completions into it until its destructor has waited for them.
  CompletionLog log;
  std::optional<Device> dev;  // only when the offload is enabled
  int lanes = 4, threads = 256, n_tg = 128, parts = 1;
  uint32_t out_stride = 0, ws_floats = 0;
  const float* out = nullptr;                                   // dev->out_rows()
  std::array<std::vector<std::vector<ByteRange>>, 2> reach_rows;  // [traverser][part]: what submit() reads

  // Host / device copies of the shards (devices with their own memory; no-ops for Metal), per half
  // (ShardHalves bits). host_stale: the device trained since that half's last sync to the host; device_stale:
  // the host wrote that half since (set_average_strategy: the cumulative strategies only).
  mutable std::atomic<unsigned> host_stale{0};
  mutable std::mutex sync_mutex;
  unsigned device_stale = 0;

  uint64_t traversal_seq = 0;  // GPU traversals submitted

  // Public chance sampling (HybridSolverOptions::sampling; docs/design/mc15b.md): a sampled training
  // traversal hands the device the drawn device boards' items (the engine's pcs.off_items) as its active
  // list, in the draw's parts (pcs.off_part_begin), with the reach rows of the drawn turns only. Parts the
  // draw leaves empty are submitted too (the device's per-part bookkeeping) but no offload task waits for
  // them: drain_parts() waits for them before the next submit and before iterate() returns.
  static constexpr bool kActiveItems =
      requires(Device& d, std::span<const ActiveItem> l) { d.set_active_items(l); };
  std::vector<ActiveItem> active;
  std::array<std::vector<std::vector<ByteRange>>, 2> pcs_reach;  // [traverser][part], rebuilt per traversal
  bool parts_unwaited = false;
  void drain_parts() {
    if (!parts_unwaited) return;
    for (int k = 0; k < parts; ++k) wait_part(k);
    parts_unwaited = false;
  }
  // Evaluation traversals on the device (eng.offload_eval mirrors it): a device with kEvaluationModes and
  // HybridSolverOptions::gpu_evaluation / set_gpu_evaluation.
  static constexpr bool kDeviceEval = requires { requires bool(Device::kEvaluationModes); };
  bool device_eval = false;
  // Per traversal ordinal (mod the completion ring): an evaluation traversal (not folded into the statistics).
  std::array<bool, CompletionLog::kRing> eval_trav{};
  // Device time, submissions and CPU waits (settle / wait_part) of evaluation traversals since the last reset
  // (subtracted from the log's and from wait_ns).
  int64_t eval_exec_ns = 0, eval_submissions = 0, eval_wait_ns = 0;

  // Statistics. Per-traversal timings are folded in by fold_timings() (submitting participant, or stats()
  // between iterate calls).
  std::atomic<int64_t> wait_ns{0};
  mutable uint64_t folded = 0;  // traversals whose timings are folded in
  mutable int64_t gpu_busy_ns = 0, start_lat_sum_ns = 0, start_lat_max_ns = 0;
  int64_t submit_ns = 0;
  gs::detail::CpuEngine::WorkerStats base_cpu{};  // engine counters at the last reset
  int64_t base_wall = 0, base_trav = 0;

  Impl(const ActionTree& t, std::vector<Card> board, std::array<PrivateHands, 2> hands, HybridSolverOptions o)
      : opts(o), eng(t, std::move(board), std::move(hands), impl::engine_options(o), "HybridSolver") {
    const double f = opts.gpu_fraction < 0 ? impl::default_fraction<Device>() : opts.gpu_fraction;
    if (!(f >= 0 && f <= 1)) throw std::invalid_argument("HybridSolver: gpu_fraction must be in [0, 1]");
    lanes = opts.gpu_lanes;  // 0: chosen in setup_gpu()
    threads = opts.gpu_threads ? opts.gpu_threads : 256;
    n_tg = opts.gpu_threadgroups ? opts.gpu_threadgroups : 128;
    if (lanes != 0 && lanes != 1 && lanes != 2 && lanes != 4)
      throw std::invalid_argument("HybridSolver: gpu_lanes must be 0, 1, 2 or 4");
    if (threads % 32 || threads < 64 || threads > 1024)
      throw std::invalid_argument("HybridSolver: gpu_threads must be a multiple of 32 in [64, 1024]");
    if (n_tg < 1 || opts.gpu_parts < 0 || opts.gpu_parts > 64)
      throw std::invalid_argument("HybridSolver: gpu_threadgroups must be >= 1 and gpu_parts in [0, 64]");
    if ((eng.opts.average_start > 0 || eng.opts.pair_average || eng.opts.compact_average) &&
        !requires { requires bool(Device::kSkipAverage); })
      throw std::invalid_argument(
          "HybridSolver: average_start, pair_average and compact_average are not supported by this device");
    if (eng.pcs.on && !kActiveItems)
      throw std::invalid_argument("HybridSolver: this device cannot run chance sampling (no active list)");
    eng.enable_offload(this, f, max_parts());
    if (eng.offload) setup_gpu();
    set_device_eval(opts.gpu_evaluation);
  }

  int max_parts() const { return opts.gpu_parts ? opts.gpu_parts : impl::default_parts<Device>(); }
  void setup_gpu();
  void build_program(int p, RiverTables& T, uint32_t& max_rows) const;
  size_t resident_bytes(const RiverTables& T, int64_t gpu_boards, int max_parts) const;
  void fit_memory_budget(const DeviceLimits& lim, const RiverTables& T);
  ShardMap shard_map() const;
  void plan_reach_rows();

  // ---- RiverOffload ----
  void submit(int p, gs::detail::Mode mode) override;
  void settle() override;
  void wait_part(int part) override;
  const float* item_row(size_t item) const override { return out + item * out_stride; }
  void locks_written(int p) override {
    if constexpr (kLockHooks)
      if (dev && dev_locked) dev->apply_locked_rows();
  }
  // PCS settling (CpuEngine::pcs_settle_zero_factors; within iterate, so the shards stay stale for the host
  // afterwards: training continues).
  void host_write_begin() override {
    if (!dev) return;
    drain_parts();
    ensure_host_current(kShardsAll);
  }
  void host_write_end() override {
    if (!dev) return;
    if constexpr (kHalfSyncs)
      dev->sync_shards_to_device(kShardsAll);
    else
      dev->sync_shards_to_device();
    host_stale.store(kShardsAll, std::memory_order_release);
    forget_rows();
  }

  // ---- Node locking (E10) ----
  static constexpr bool kLockHooks = requires(Device& d, std::span<const ByteRange> r, std::span<const float> v) {
    d.set_locked_rows(r, v, size_t());
    d.apply_locked_rows();
  };
  bool dev_locked = false;  // some locked rows lie on the device's boards
  size_t mem_budget = 0;    // a resident device's memory budget (fit_memory_budget; 0 = none)
  // True if the river instance (node, board) lies on the device's boards.
  bool on_device(uint32_t node, int board) const {
    if (!eng.offload || eng.tree->node(node).street != Street::kRiver || eng.river_root) return false;
    const int t = eng.layout.parent_board(Street::kRiver, board);
    return board < eng.oplan.gpu_end[size_t(t)];
  }
  // Strong guarantee (Solver::set_locks): the tables are built and the device takes its persistent lock copies
  // (it may throw: memory) before the host's lock set and arena change; installing them cannot fail.
  // Unlocked one-shot writes (E10b, locked == false) on device boards sync shards to host first so untouched
  // rows are preserved, write into the host arena, and mark device_stale (pushed before the next traversal or
  // device evaluation).
  void set_locks(const std::vector<Solver::NodeLock>& l) {
    gs::detail::CpuEngine::BuiltLocks b = eng.build_locks(l);
    bool locked = false;
    bool unlocked_on_dev = false;
    if (dev) {
      for (const auto& e : b.unlocked.entries()) {
        if (on_device(e.node, e.board)) {
          unlocked_on_dev = true;
          break;
        }
      }
      if (unlocked_on_dev) ensure_host_current(kShardsAll);
      if (eng.opts.compact_average)  // the devices keep locked rows as f32 values
        for (const auto& e : b.locked.entries())
          if (on_device(e.node, e.board))
            throw std::logic_error(
                "HybridSolver: compact_average does not support locked rows on the device's boards");
      std::vector<std::pair<size_t, size_t>> r;
      std::vector<float> vals;
      for (const auto& e : b.locked.entries())
        if (on_device(e.node, e.board)) b.locked.ranges(e, r, &vals);
      locked = !r.empty();
      if constexpr (kLockHooks) {
        std::vector<ByteRange> rows;
        rows.reserve(r.size());
        for (const auto& [off, bytes] : r) rows.push_back({off, bytes});
        dev->set_locked_rows(std::span<const ByteRange>(rows), std::span<const float>(vals), mem_budget);
      } else {
        // Zero-copy devices work on the arena: the engine's writes are the device's. A resident device needs the
        // hooks to keep its copies locked.
        if (locked && dev->limits().resident)
          throw std::logic_error("HybridSolver: this device cannot lock rows on its own boards");
      }
    }
    eng.install_locks(std::move(b));
    dev_locked = locked;
    if (unlocked_on_dev) host_wrote_arena(kShardsAll);
  }
  // Best responses respect the locks (CpuEngine's kBestResponse); the device's evaluation kernels do not know
  // them, so with locked rows on the device's boards the best response runs every river board on the CPU (from
  // the cumulative strategies synced back).
  std::array<double, 2> best_response_values() {
    if (!(device_eval && dev_locked)) return evaluate([this] { return eng.best_response_values(); });
    ensure_host_current(kShardCumulative);
    eng.offload_eval = false;
    struct Restore {
      Impl* m;
      ~Restore() { m->eng.offload_eval = m->device_eval; }
    } restore{this};
    return eng.best_response_values();
  }

  // ---- Shards ----
  static constexpr bool kHalfSyncs = requires(Device& d) {
    d.sync_shards_to_host(kShardsAll);
    d.sync_shards_to_device(kShardsAll);
  };
  // Makes the host's copy of the halves in `need` current (a device without per-half syncs moves both). With
  // row syncs it first waits for the readers of rows already copied into a stale half (row_readers, below):
  // the whole-half copy rewrites their bytes too (with the same values, but a data race all the same).
  void ensure_host_current(unsigned need = kShardsAll) const {
    if (!(host_stale.load(std::memory_order_acquire) & need)) return;
    std::unique_lock<std::shared_mutex> readers;
    if constexpr (kRowSyncs) readers = std::unique_lock<std::shared_mutex>(row_readers);
    std::lock_guard<std::mutex> lock(sync_mutex);
    const unsigned stale = host_stale.load(std::memory_order_relaxed);
    if (!(stale & need)) return;
    Device& d = const_cast<Device&>(*dev);
    if constexpr (kHalfSyncs) {
      d.sync_shards_to_host(ShardHalves(stale & need));
      host_stale.store(stale & ~need, std::memory_order_release);
    } else {
      d.sync_shards_to_host();
      host_stale.store(0, std::memory_order_release);
    }
  }

  // ---- Row syncs (docs/design/eng_hybrid_query_copy.md) ----
  // A device with sync_rows_to_host (gpu_device.hpp) lets a strategy read copy back only the instance it reads:
  // one river decision node on one offloaded river board, strat_bs bytes of one half. The host tracks which of
  // those rows it already holds since the last training (host_rows; only meaningful while the half is stale),
  // so repeated reads in the same iteration copy nothing. After kRowSyncLimit row copies of a half in one
  // iteration (a walk over the whole tree: a save, a CPU value pass), the next miss copies the whole half.
  // Locks: row_readers (shared by a read of a copied row while its half is stale, for the whole read; exclusive
  // for a whole-half copy), then sync_mutex (host_stale's transitions, the bitsets and counters, the copies).
  static constexpr bool kRowSyncs = requires(Device& d, std::span<const ByteRange> r) { d.sync_rows_to_host(r); };
  std::vector<uint32_t> row_base;  // [node]: bit of (node, river board 0) in host_rows; river decision nodes only
  mutable std::array<std::vector<uint64_t>, 2> host_rows;  // [0] regrets, [1] cumulative strategies
  mutable std::array<int, 2> row_syncs{};                  // row copies per half since the last training
  mutable bool rows_marked = false;                        // some host_rows bit is set
  mutable std::shared_mutex row_readers;

  void plan_rows() {
    if constexpr (kRowSyncs) {
      const int nr = eng.layout.num_boards(Street::kRiver);
      row_base.assign(eng.tree->size(), UINT32_MAX);
      size_t bits = 0;
      for (uint32_t n = 0; n < uint32_t(eng.tree->size()); ++n) {
        const TreeNode& N = eng.tree->node(n);
        if (N.kind != NodeKind::kDecision || N.street != Street::kRiver) continue;
        row_base[n] = uint32_t(bits);
        bits += size_t(nr);
      }
      if (bits > UINT32_MAX) throw std::logic_error("HybridSolver: too many river instances");
      for (auto& v : host_rows) v.assign((bits + 63) / 64, 0);
    }
  }
  // Training changed the device's rows: the host holds none of them any more.
  void forget_rows() {
    if constexpr (kRowSyncs) {
      if (rows_marked)
        for (auto& v : host_rows) std::fill(v.begin(), v.end(), uint64_t(0));
      rows_marked = false;
      row_syncs = {};
    }
  }
  // A strategy read of instance `at` in `half` (kShardRegrets or kShardCumulative): makes what it reads current
  // on the host and returns the lock to hold while reading it. Nothing (and no lock) for an instance the host
  // owns (upper streets, river boards on the CPU) or a current half: no copy writes those bytes. On the
  // device's boards, its row (once per iteration), read under a shared lock on row_readers; without row syncs,
  // or after kRowSyncLimit rows, the whole half (then current: no lock).
  using ReadLock = std::shared_lock<std::shared_mutex>;
  ReadLock read_instance(unsigned half, NodeRef at) const {
    if (!dev || !(host_stale.load(std::memory_order_acquire) & half)) return {};
    if (at.node >= eng.tree->size()) return {};  // the accessor rejects it
    const TreeNode& N = eng.tree->node(at.node);
    if (N.kind != NodeKind::kDecision || N.street != Street::kRiver) return {};  // host rows (or rejected)
    if (at.board < 0 || at.board >= eng.layout.num_boards(Street::kRiver)) return {};
    if (!on_device(at.node, at.board)) return {};
    if constexpr (kRowSyncs) {
      ReadLock rd(row_readers);
      {
        std::lock_guard<std::mutex> lock(sync_mutex);
        if (!(host_stale.load(std::memory_order_relaxed) & half)) return {};
        const size_t h = half == kShardRegrets ? 0 : 1;
        const size_t bit = size_t(row_base[at.node]) + size_t(at.board);
        uint64_t& word = host_rows[h][bit >> 6];
        const uint64_t mask = uint64_t(1) << (bit & 63);
        if (word & mask) return rd;
        if (row_syncs[h] < kRowSyncLimit) {
          // Exactly the bytes the accessor reads (arena_average_strategy / arena_current_strategy). No other
          // thread reads them meanwhile: it would first see the bit, set under sync_mutex after the copy.
          const ArrayKind k = h ? ArrayKind::kCumStrategy : ArrayKind::kRegret;
          const ByteRange r{eng.layout.offset(k, at.node, at.board), eng.layout.node_bytes(k, at.node)};
          const_cast<Device&>(*dev).sync_rows_to_host(std::span<const ByteRange>(&r, 1));
          word |= mask;
          ++row_syncs[h];
          rows_marked = true;
          return rd;
        }
      }
      rd.unlock();  // the whole half next: it waits for the readers of copied rows, this one included
    }
    ensure_host_current(half);
    return {};
  }
  // Sends the halves the host wrote to the device (they are current on the host: set_average_strategy synced
  // before writing).
  void push_device_stale() {
    if (!dev || !device_stale) return;
    if constexpr (kHalfSyncs) {
      dev->sync_shards_to_device(ShardHalves(device_stale));
    } else {
      ensure_host_current();  // the whole-shard copy also sends the other half: make it current first
      dev->sync_shards_to_device();
    }
    device_stale = 0;
  }
  void iterate(int n) {
    if (dev) {
      push_device_stale();
      host_stale.store(kShardsAll, std::memory_order_release);
      forget_rows();
    }
    eng.iterate(n);
    if (dev) drain_parts();  // every GPU part of the iterations has completed
  }
  void set_device_eval(bool on) {
    device_eval = kDeviceEval && on && dev.has_value();
    eng.offload_eval = device_eval;
  }
  // An evaluation under the average profile (best response, values, average_cfv): on the device's boards by
  // the device (it holds their cumulative strategies; nothing is synced back), else on the CPU after the
  // cumulative half is synced back. Its device work is kept out of the training statistics.
  template <class F>
  auto evaluate(F&& f) {
    if (!device_eval) {
      ensure_host_current(kShardCumulative);  // the opponents play the average strategy
      return f();
    }
    push_device_stale();
    fold_timings(traversal_seq, true);  // the training traversals' records first
    const int64_t e0 = log.exec_ns(), s0 = log.submissions(), w0 = wait_ns.load(std::memory_order_relaxed);
    auto r = f();  // no training runs meanwhile: every wait in it is the evaluation's
    fold_timings(traversal_seq, true);  // waits for the evaluation's records
    eval_exec_ns += log.exec_ns() - e0;
    eval_submissions += log.submissions() - s0;
    eval_wait_ns += wait_ns.load(std::memory_order_relaxed) - w0;
    return r;
  }
  void host_wrote_arena(unsigned halves) {
    if (dev) device_stale |= halves;
  }

  // ---- Bucket-tied training (MC11b; gpusolver/solver_tied.hpp, core/tied_ops.hpp) ----
  // The engine's host operations on the arena, with the device's boards handled by what the device can do:
  //   zero-copy (Metal, HostDevice): the arena is the device's storage, so the host operations cover them;
  //   resident with the bucket-tied hooks (CudaDevice): the device expands, contracts and writes the average on
  //     its boards itself (gpu_device.hpp), the host does the rest; nothing crosses the bus but the tables;
  //   resident without hooks (ResidentHostDevice): the regret half is synced back before the host reads it and
  //     forward after the host wrote it (correct, slow).
  static constexpr bool kTiedHooks = requires(Device& d, std::span<const uint32_t> ids,
                                              std::span<const TiedNode> nodes, std::span<const float> table,
                                              std::span<double> out) {
    d.tied_set_buckets(0, ids, ids, uint32_t(), uint32_t());
    d.tied_write(0, nodes, table, true, 0.f);
    d.tied_contract(0, nodes, out);
    bool(d.tied_hooks_enabled());
  };
  struct Tied final : TiedAccess {
    Impl& m;
    gs::detail::TiedScratch s;
    // Hooks: the bucket map the device holds, the river decision nodes per player and their table offsets.
    const TiedBuckets* uploaded = nullptr;
    std::array<std::vector<TiedNode>, 2> nodes;
    std::array<std::vector<uint32_t>, 2> node_ids;  // tree node of each entry of nodes
    std::vector<float> table;
    std::vector<double> out;
    explicit Tied(Impl& mm) : m(mm) {}

    bool hooks() const {
      if constexpr (kTiedHooks)
        return m.dev.has_value() && m.dev->tied_hooks_enabled();
      else
        return false;
    }
    void set_root_reach(int q, std::span<const float> w) override { gs::detail::tied_set_root_reach(m.eng, q, w); }
    std::span<const float> root_cfv(int p) const override { return gs::detail::tied_root_cfv(m.eng, p); }
    void check() const override { gs::detail::tied_check(m.eng, "HybridSolver"); }
    // The device's copy of the river buckets of its boards (once per bucket map) and the node list.
    void prepare(const TiedTables& t, const TiedBuckets& ids) {
      if constexpr (kTiedHooks) {
        if (uploaded == &ids) return;
        gs::detail::CpuEngine& e = m.eng;
        const uint32_t B = t.num_buckets[size_t(street_index(Street::kRiver))];
        for (int p = 0; p < 2; ++p) {
          nodes[size_t(p)].clear();
          node_ids[size_t(p)].clear();
          uint64_t off = 0;
          for (uint32_t n = 0; n < uint32_t(e.tree->size()); ++n) {
            const TreeNode& N = e.tree->node(n);
            if (N.kind != NodeKind::kDecision || N.street != Street::kRiver || N.player != p) continue;
            TiedNode d;
            d.reg_off = e.reg_off[n];
            d.cum_off = e.cum_off[n];
            d.bs = e.strat_bs[n];
            d.table = off;
            d.k = N.num_children;
            d.st = uint32_t(e.layout.strategy_stride(p));
            d.buckets = B;
            nodes[size_t(p)].push_back(d);
            node_ids[size_t(p)].push_back(n);
            off += uint64_t(B) * N.num_children;
          }
          // Slots: the offloaded river boards, ascending.
          const int nh = e.nh[size_t(p)];
          std::vector<uint32_t> v, boards;
          for (int rb = 0; rb < e.layout.num_boards(Street::kRiver); ++rb)
            if (gs::detail::tied_on_device(e, rb)) {
              const uint32_t* r = ids.row(p, Street::kRiver, rb, nh);
              v.insert(v.end(), r, r + nh);
              boards.push_back(uint32_t(rb));
            }
          m.dev->tied_set_buckets(p, std::span<const uint32_t>(v), std::span<const uint32_t>(boards), uint32_t(nh),
                                  B);
        }
        uploaded = &ids;
      }
    }
    // The device's rows of player p's river nodes from T (regrets, or with `cum` the cumulative strategy).
    void device_write(int p, const TiedTables& t, const double* T, bool cum, float none) {
      if constexpr (kTiedHooks) {
        const auto& ns = nodes[size_t(p)];
        if (ns.empty()) return;
        table.resize(size_t(ns.back().table) + size_t(ns.back().buckets) * ns.back().k);
        for (size_t i = 0; i < ns.size(); ++i) {
          const size_t src = t.base[node_ids[size_t(p)][i]], len = size_t(ns[i].buckets) * ns[i].k;
          for (size_t j = 0; j < len; ++j) table[size_t(ns[i].table) + j] = float(T[src + j]);
        }
        m.dev->tied_write(p, std::span<const TiedNode>(ns), std::span<const float>(table), cum, none);
        m.host_stale.fetch_or(cum ? unsigned(kShardCumulative) : unsigned(kShardRegrets), std::memory_order_acq_rel);
        m.forget_rows();
      }
    }

    void expand(int q, const TiedTables& t, const double* R, const TiedBuckets& ids) override {
      if (hooks()) {
        m.push_device_stale();  // halves the host wrote before (it would overwrite the rows written below)
        prepare(t, ids);
        gs::detail::tied_expand(m.eng, s, q, t, R, ids, /*skip_device=*/true);
        device_write(q, t, R, false, 0.f);
        return;
      }
      if (m.dev) m.ensure_host_current(kShardRegrets);  // the host then writes q's rows; the rest stays current
      gs::detail::tied_expand(m.eng, s, q, t, R, ids, false);
      m.host_wrote_arena(kShardRegrets);
    }
    void traverse(int p) override {
      if (m.dev) {
        m.push_device_stale();
        m.host_stale.store(kShardsAll, std::memory_order_release);
        m.forget_rows();
      }
      gs::detail::tied_traverse(m.eng, p);
      if (m.dev) m.drain_parts();
    }
    void contract(int p, const TiedTables& t, const TiedBuckets& ids, double weight, double* acc) override {
      if (hooks()) {
        if constexpr (kTiedHooks) {
          prepare(t, ids);
          gs::detail::tied_contract(m.eng, s, p, t, ids, weight, acc, /*skip_device=*/true);
          const auto& ns = nodes[size_t(p)];
          if (ns.empty()) return;
          out.assign(size_t(ns.back().table) + size_t(ns.back().buckets) * ns.back().k, 0.0);
          m.dev->tied_contract(p, std::span<const TiedNode>(ns), std::span<double>(out));
          for (size_t i = 0; i < ns.size(); ++i) {  // after the host's boards: a fixed order
            double* dst = acc + t.base[node_ids[size_t(p)][i]];
            const size_t len = size_t(ns[i].buckets) * ns[i].k;
            for (size_t j = 0; j < len; ++j) dst[j] += weight * out[size_t(ns[i].table) + j];
          }
        }
        return;
      }
      if (m.dev) m.ensure_host_current(kShardRegrets);
      gs::detail::tied_contract(m.eng, s, p, t, ids, weight, acc, false);
    }
    void write_average(const TiedTables& t, const double* C, const TiedBuckets& ids) override {
      if (hooks()) {
        prepare(t, ids);
        gs::detail::tied_write_average(m.eng, s, t, C, ids, /*skip_device=*/true);
        for (int p = 0; p < 2; ++p) device_write(p, t, C, true, 1.f);
        return;
      }
      // Every cumulative row is rewritten here, so the host's copy becomes the current one; a device without
      // per-half syncs would move the regrets too, so they are made current first.
      if (m.dev && !kHalfSyncs) m.ensure_host_current(kShardsAll);
      gs::detail::tied_write_average(m.eng, s, t, C, ids, false);
      if (m.dev) {
        m.host_stale.fetch_and(~unsigned(kShardCumulative), std::memory_order_acq_rel);
        m.host_wrote_arena(kShardCumulative);
        m.forget_rows();
      }
    }
  };
  std::unique_ptr<Tied> tied;

  // Folds the timings of every traversal whose completions have all been recorded; with `wait`, first waits
  // for those of the traversals before `until`.
  void fold_timings(uint64_t until, bool wait) const;
  HybridStats stats() const;
  void reset_stats();
};

// ---------------------------------------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------------------------------------

template <class Device>
void HybridSolver<Device>::Impl::build_program(int p, RiverTables& T, uint32_t& max_rows) const {
  build_river_program(eng, p, lanes, T, max_rows);
}

template <class Device>
ShardMap HybridSolver<Device>::Impl::shard_map() const {
  // The river regrets and cumulative strategies of the offloaded boards: per river decision node and turn
  // board, the contiguous boards [first river board of t, gpu_end[t]).
  ShardMap m;
  const gs::detail::OffloadPlan& op = eng.oplan;
  const int nt = eng.layout.num_boards(Street::kTurn);
  for (uint32_t n = 0; n < uint32_t(eng.tree->size()); ++n) {
    const TreeNode& N = eng.tree->node(n);
    if (N.kind != NodeKind::kDecision || N.street != Street::kRiver) continue;
    for (int t = 0; t < nt; ++t) {
      const int c0 = eng.turn_rivers(t).first, g1 = op.gpu_end[size_t(t)];
      if (g1 <= c0) continue;
      m.ranges.push_back({eng.reg_off[n] + size_t(c0) * eng.strat_bs[n], size_t(g1 - c0) * eng.strat_bs[n]});
      m.ranges.push_back({eng.cum_off[n] + size_t(c0) * eng.cum_bs[n], size_t(g1 - c0) * eng.cum_bs[n]});
    }
  }
  impl::coalesce(m.ranges);
  for (const ByteRange& r : m.ranges) m.bytes += r.bytes;
  return m;
}

template <class Device>
void HybridSolver<Device>::Impl::plan_reach_rows() {
  // Part k of traverser p reads, per turn board t of the part and subtree root, the reach row of the root's
  // parent turn chance node at t (SubtreeProg::parent_off + t * parent_bs): num_hands(1 - p) floats.
  const gs::detail::OffloadPlan& op = eng.oplan;
  const int nt = eng.layout.num_boards(Street::kTurn);
  for (int p = 0; p < 2; ++p) {
    auto& per_part = reach_rows[size_t(p)];
    per_part.assign(size_t(parts), {});
    const size_t bytes = size_t(eng.nh[size_t(1 - p)]) * sizeof(float);
    for (int t = 0; t < nt; ++t) {
      const int k = op.part_of_turn[size_t(t)];
      if (k < 0) continue;
      for (int r = 0; r < eng.n_roots; ++r) {
        const uint32_t po = eng.owner[size_t(p)][uint32_t(eng.all_root_parent[size_t(r)])];
        per_part[size_t(k)].push_back({eng.scr_off[po] + size_t(t) * eng.scr_bs[po], bytes});
      }
    }
    for (auto& v : per_part) impl::coalesce(v);
  }
}

template <class Device>
size_t HybridSolver<Device>::Impl::resident_bytes(const RiverTables& T, int64_t gpu_boards, int max_parts) const {
  // Device memory of a resident-shard device (the allocations of CudaDevice, resident_layout.hpp) with
  // `gpu_boards` river boards offloaded in `max_parts` parts (at most). Per offloaded board: its river regrets and
  // cumulative strategies (every river decision node), and per subtree root an item and an output row (an upper
  // bound for CudaDevice, whose output rows are mapped host memory: about 4% of a board's bytes on S3). Fixed:
  // programs, terminal tables, the board index, per-part workspaces and counters, and the reach rows
  // (per traverser, every turn board x root, one output row's width each).
  size_t per_board =
      size_t(eng.n_roots) * (sizeof(RiverItem) + size_t(out_stride) * sizeof(float) +
                             (eng.pcs.on ? sizeof(ActiveItem) : 0));  // + the active list (MC15b)
  for (uint32_t n = 0; n < uint32_t(eng.tree->size()); ++n) {
    const TreeNode& N = eng.tree->node(n);
    if (N.kind == NodeKind::kDecision && N.street == Street::kRiver)
      per_board += eng.strat_bs[n] + eng.cum_bs[n];
  }
  size_t fixed = T.board_index.size() * sizeof(uint16_t);
  for (int p = 0; p < 2; ++p) {
    fixed += T.progs[size_t(p)].size() * sizeof(SubtreeProg) + T.decs[size_t(p)].size() * sizeof(DecOp) +
             T.child_rows[size_t(p)].size() * sizeof(uint32_t) + T.terms[size_t(p)].size() * sizeof(TermGroup);
    const RiverTerminalIndex& ix = eng.rix[size_t(p)];
    fixed += ix.concat_order().size() * sizeof(uint16_t) + ix.segments().size() * sizeof(uint16_t) +
             ix.lookups().size() * sizeof(TravLookup) + ix.same_hand().size() * sizeof(int16_t);
  }
  fixed += size_t(max_parts) * (size_t(n_tg) * ws_floats * sizeof(float) + 256);
  fixed += 2 * size_t(eng.layout.num_boards(Street::kTurn)) * size_t(eng.n_roots) * out_stride * sizeof(float);
  return fixed + size_t(gpu_boards) * per_board;
}

template <class Device>
void HybridSolver<Device>::Impl::fit_memory_budget(const DeviceLimits& lim, const RiverTables& T) {
  // gpu_fraction becomes the largest fraction <= the requested one whose resident_bytes() fit the budget:
  // gpu_memory_budget if set, at most the device's available memory. Deterministic for a given budget.
  size_t budget = opts.gpu_memory_budget;
  if (lim.memory_available && (budget == 0 || budget > lim.memory_available)) budget = lim.memory_available;
  mem_budget = budget;  // node locking's device copies count against it too
  if (budget == 0) return;
  const int max_parts = this->max_parts();
  const int nt = eng.layout.num_boards(Street::kTurn);
  // Device bytes at fraction f: CpuEngine::enable_offload's per-turn rounding and part count.
  auto bytes_at = [&](double f, int64_t* boards = nullptr) {
    int64_t g = 0;
    int turns = 0;
    for (int t = 0; t < nt; ++t) {
      const int len = eng.turn_rivers(t).second - eng.turn_rivers(t).first;
      const int n = std::clamp(int(std::lround(f * len)), 0, len);
      g += n;
      turns += n > 0;
    }
    if (boards) *boards = g;
    return resident_bytes(T, g, std::clamp(max_parts, 1, std::max(turns, 1)));
  };
  if (bytes_at(eng.oplan.fraction) <= budget) return;
  double lo = 0, hi = eng.oplan.fraction;  // bytes(lo) fit (or no board), bytes(hi) do not
  for (int i = 0; i < 64; ++i) {
    const double mid = 0.5 * (lo + hi);
    (bytes_at(mid) <= budget ? lo : hi) = mid;
  }
  int64_t boards = 0;
  bytes_at(lo, &boards);
  if (boards == 0) {
    auto mib = [](size_t b) {
      char buf[32];
      std::snprintf(buf, sizeof buf, "%.2f", double(b) / double(size_t(1) << 20));
      return std::string(buf);
    };
    throw std::runtime_error("HybridSolver: the GPU memory budget (" + mib(budget) +
                             " MiB) cannot hold one river board (" + mib(resident_bytes(T, 1, 1)) +
                             " MiB needed)");
  }
  eng.enable_offload(this, lo, max_parts);
  if (!eng.offload || resident_bytes(T, eng.oplan.gpu_boards, int(eng.oplan.part_begin.size()) - 1) > budget)
    throw std::logic_error("HybridSolver: memory budget fit failed");
}

template <class Device>
void HybridSolver<Device>::Impl::setup_gpu() {
  dev.emplace(log);
  const DeviceLimits lim = dev->limits();

  // Lanes: the threadgroup prefix array holds concat_stride + 1 entries of `lanes` floats (plus ~1.5 KB of
  // fixed threadgroup arrays). Automatic: the most lanes that fit (4 for ranges up to ~650 combos on a
  // 32 KB device, then 2, then 1).
  auto tg_bytes = [&](int p, int l) {
    return (size_t(eng.rix[size_t(p)].concat_stride() + 1) * size_t(l) * sizeof(float) + 15) / 16 * 16;
  };
  auto fits = [&](int l) {
    return tg_bytes(0, l) + 4096 <= lim.max_threadgroup_memory && tg_bytes(1, l) + 4096 <= lim.max_threadgroup_memory;
  };
  if (lanes == 0) lanes = fits(4) ? 4 : fits(2) ? 2 : 1;
  if (!fits(lanes))
    throw std::runtime_error("HybridSolver: threadgroup memory exceeds the device limit (use fewer gpu_lanes)");
  // Raked spots use the kernel variant with raked showdowns (docs/design/rake.md).
  const int max_threads = int(dev->load_kernel(lanes, eng.spot.raked));
  if (threads > max_threads)
    throw std::invalid_argument("HybridSolver: gpu_threads exceeds the kernel's limit (" +
                                std::to_string(max_threads) + ")");
  // Persistent threadgroups per part: the device's preference if it has one (CUDA: one wave of resident
  // blocks). Values do not depend on it.
  if constexpr (requires(Device& d) {
                  { d.default_threadgroups(threads, uint32_t()) } -> std::convertible_to<int>;
                }) {
    if (!opts.gpu_threadgroups) {
      const uint32_t cs = uint32_t(std::max(eng.rix[0].concat_stride(), eng.rix[1].concat_stride()));
      if (const int n = int(dev->default_threadgroups(threads, cs)); n > 0) n_tg = n;
    }
  }

  // Programs per traverser (independent of the board split).
  RiverTables T;
  uint32_t max_rows = 0;
  for (int p = 0; p < 2; ++p) build_program(p, T, max_rows);
  for (const TreeNode& N : eng.tree->nodes())
    if (N.kind == NodeKind::kDecision && N.street == Street::kRiver && N.num_children > kMaxActions)
      throw std::logic_error("HybridSolver: too many actions");
  out_stride = uint32_t(round_up(size_t(std::max(eng.nh[0], eng.nh[1])), 16));
  ws_floats = max_rows * uint32_t(eng.ss);

  // A device with its own memory holds the offloaded boards' storage: cap their share by its memory budget
  // (§5.2; may re-plan the offload with a smaller fraction).
  if (lim.resident) fit_memory_budget(lim, T);

  // The offloaded boards' river storage (Metal: the whole arena, zero-copy; resident devices: copies of the
  // shard ranges in device memory).
  dev->allocate_shards(eng.arena, shard_map());

  // Terminal tables (the engine's, over the unique river boards) and the river board -> table board map.
  for (int p = 0; p < 2; ++p) {
    T.terminals[size_t(p)] = &eng.rix[size_t(p)];
    T.threadgroup_bytes[size_t(p)] = tg_bytes(p, lanes);
  }
  T.board_index = eng.layout.river_board_index();

  // Items: (river board, turn board, root) in turn, board, root order.
  const gs::detail::OffloadPlan& op = eng.oplan;
  T.items.reserve(op.n_items);
  const int nt = eng.layout.num_boards(Street::kTurn);
  for (int t = 0; t < nt; ++t)
    for (int rb = eng.turn_rivers(t).first; rb < op.gpu_end[size_t(t)]; ++rb)
      for (int r = 0; r < eng.n_roots; ++r) T.items.push_back({uint32_t(rb), uint32_t(t), uint32_t(r), uint32_t(rb)});
  parts = int(op.part_begin.size()) - 1;
  T.lanes = lanes;
  T.threads = threads;
  T.threadgroups = n_tg;
  T.parts = parts;
  T.out_stride = out_stride;
  T.ws_floats = ws_floats;
  if (eng.pcs.on) {  // public chance sampling: the device's active list holds up to every item
    T.max_active = T.items.size();
    active.reserve(T.items.size());
    for (auto& per_part : pcs_reach) {
      per_part.assign(size_t(parts), {});
      for (auto& v : per_part) v.reserve(size_t(nt) * size_t(eng.n_roots));
    }
  }
  log.init(parts);
  dev->upload_tables(T);
  out = dev->out_rows();
  plan_reach_rows();
  plan_rows();
}

// ---------------------------------------------------------------------------------------------------------
// Per traversal
// ---------------------------------------------------------------------------------------------------------

template <class Device>
void HybridSolver<Device>::Impl::submit(int p, gs::detail::Mode mode) {
  using gs::detail::Mode;
  if (log.failed()) throw std::runtime_error("HybridSolver: a GPU command buffer failed; the solver is unusable");
  drain_parts();  // a sampled traversal's empty parts (no offload task waited for them)
  const int64_t t0 = impl::now_ns();
  // The timing slots of traversal traversal_seq - kRing are reused below.
  constexpr uint64_t kRing = CompletionLog::kRing;
  fold_timings(traversal_seq + 1 > kRing ? traversal_seq + 1 - kRing : 0, true);
  fold_timings(traversal_seq, false);
  const uint64_t ord = traversal_seq++;
  eval_trav[ord % kRing] = mode != Mode::kTrain;
  const gs::detail::OffloadPlan& op = eng.oplan;
  RiverParams prm;
  prm.n_trav = uint32_t(eng.nh[size_t(p)]);
  prm.n_opp = uint32_t(eng.nh[size_t(1 - p)]);
  prm.ss = uint32_t(eng.ss);
  prm.concat_stride = uint32_t(eng.rix[size_t(p)].concat_stride());
  prm.out_stride = out_stride;
  prm.ws_floats = ws_floats;
  prm.alpha = eng.df.alpha;
  prm.beta = eng.df.beta;
  prm.gamma = eng.df.gamma;
  prm.keep = eng.df.gamma != 0.f ? kCumAdd : kCumReset;
  if (mode == Mode::kTrain && eng.df.average == DiscountFactors::Average::kSkip) prm.keep = kCumSkip;
  if (mode == Mode::kTrain && eng.df.average == DiscountFactors::Average::kPair) prm.keep = kCumPair;
  prm.gamma_next = eng.df.gamma_next;
  prm.avg_keep = eng.df.keep;
  prm.avg_add = eng.df.add;
  prm.avg_add_next = eng.df.add_next;
  prm.root_scale = 1.0f / float(kNumCards - 4 - 4);
  prm.mode = mode == Mode::kTrain ? kRiverTrain : mode == Mode::kAverage ? kRiverAverage : kRiverBestResponse;
  // Public chance sampling: the draw's active list, parts and reach rows (only the drawn turns' rows).
  const bool sampled = mode == Mode::kTrain && eng.pcs_now;
  const std::vector<size_t>& begin = sampled ? eng.pcs.off_part_begin : op.part_begin;
  if (sampled) {
    if constexpr (kActiveItems) {
      active.clear();
      for (const auto& e : eng.pcs.off_items) active.push_back({e.item, e.d.alpha, e.d.beta, e.d.gamma});
      dev->set_active_items(std::span<const ActiveItem>(active));
    }
    prm.active = 1;
    auto& per_part = pcs_reach[size_t(p)];
    for (auto& v : per_part) v.clear();
    const size_t bytes = size_t(eng.nh[size_t(1 - p)]) * sizeof(float);
    for (const int32_t t : eng.pcs.turns) {
      const int k = eng.pcs.off_part_of_turn[size_t(t)];
      if (k < 0) continue;
      for (int r = 0; r < eng.n_roots; ++r) {
        const uint32_t po = eng.owner[size_t(p)][uint32_t(eng.all_root_parent[size_t(r)])];
        per_part[size_t(k)].push_back({eng.scr_off[po] + size_t(t) * eng.scr_bs[po], bytes});
      }
    }
    for (auto& v : per_part) impl::coalesce(v);
  }
  for (int k = 0; k < parts; ++k) {
    prm.item_begin = uint32_t(begin[size_t(k)]);
    prm.item_end = uint32_t(begin[size_t(k) + 1]);
    if (sampled && prm.item_begin == prm.item_end) parts_unwaited = true;
    const auto& reach = (sampled ? pcs_reach : reach_rows)[size_t(p)][size_t(k)];
    log.timing(k, ord).commit = double(dev->submit(k, p, prm, std::span<const ByteRange>(reach)));
  }
  if (mode == Mode::kTrain) submit_ns += impl::now_ns() - t0;
}

template <class Device>
void HybridSolver<Device>::Impl::settle() {
  // Counted as waiting for the GPU (Metal: until the last command buffer is scheduled, at most ~2 ms).
  const int64_t t0 = impl::now_ns();
  dev->settle();
  wait_ns.fetch_add(impl::now_ns() - t0, std::memory_order_relaxed);
}

template <class Device>
void HybridSolver<Device>::Impl::wait_part(int part) {
  if (dev->poll(part)) {
    std::atomic_thread_fence(std::memory_order_acquire);  // the device's completion is not a C++ atomic
    return;
  }
  const int64_t t0 = impl::now_ns();
  int spins = 0;
  while (!dev->poll(part)) {
    if (log.failed()) throw std::runtime_error("HybridSolver: a GPU command buffer failed; the solver is unusable");
    if (++spins < 64) {
      impl::spin_hint();
    } else {
      std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
  }
  std::atomic_thread_fence(std::memory_order_acquire);
  wait_ns.fetch_add(impl::now_ns() - t0, std::memory_order_relaxed);
}

template <class Device>
void HybridSolver<Device>::Impl::fold_timings(uint64_t until, bool wait) const {
  for (; folded < until; ++folded) {
    for (int k = 0; k < parts; ++k) {
      if (log.handled(k) > folded) continue;
      if (!wait) return;
      while (log.handled(k) <= folded) std::this_thread::yield();
    }
    if (eval_trav[folded % CompletionLog::kRing]) continue;  // an evaluation: not in the training statistics
    // GPU busy time of the traversal: the union of its parts' execution intervals (parts may overlap).
    std::array<std::pair<double, double>, 64> iv;
    const int n = std::min(parts, int(iv.size()));
    for (int k = 0; k < n; ++k) {
      const CompletionLog::PartTiming& t = log.timing(k, folded);
      iv[size_t(k)] = {t.start, t.end};
    }
    std::sort(iv.begin(), iv.begin() + n);
    double busy = 0, lo = iv[0].first, hi = iv[0].second;
    for (int k = 1; k < n; ++k) {
      if (iv[size_t(k)].first > hi) {
        busy += hi - lo;
        lo = iv[size_t(k)].first;
      }
      hi = std::max(hi, iv[size_t(k)].second);
    }
    busy += hi - lo;
    gpu_busy_ns += int64_t(busy * 1e9);
    // Latency from the first commit of the traversal (part 0) to its first GPU start.
    const int64_t lat = int64_t((iv[0].first - log.timing(0, folded).commit) * 1e9);
    start_lat_sum_ns += lat;
    start_lat_max_ns = std::max(start_lat_max_ns, lat);
  }
}

template <class Device>
HybridStats HybridSolver<Device>::Impl::stats() const {
  if (eng.offload) fold_timings(traversal_seq, true);
  HybridStats s;
  s.participants = eng.pool->num_threads();
  if (!eng.offload) return s;
  int64_t river = 0, offl = 0;
  for (const auto& w : eng.wstats) {
    river += w.river_ns;
    offl += w.offload_ns;
  }
  s.traversals = eng.offload_traversals - base_trav;
  s.river_wall_s = double(eng.river_wall_ns - base_wall) * 1e-9;
  s.cpu_river_s = double(river - base_cpu.river_ns) * 1e-9;
  s.cpu_offload_s = double(offl - base_cpu.offload_ns) * 1e-9;
  s.cpu_wait_s = double(wait_ns.load() - eval_wait_ns) * 1e-9;
  s.gpu_exec_s = double(log.exec_ns() - eval_exec_ns) * 1e-9;
  s.gpu_busy_s = double(gpu_busy_ns) * 1e-9;
  s.gpu_start_latency_sum_s = double(start_lat_sum_ns) * 1e-9;
  s.gpu_start_latency_max_s = double(start_lat_max_ns) * 1e-9;
  s.command_buffers = log.submissions() - eval_submissions;
  s.submit_s = double(submit_ns) * 1e-9;
  s.gpu_boards = eng.oplan.gpu_boards;
  s.total_boards = eng.oplan.total_boards;
  return s;
}

template <class Device>
void HybridSolver<Device>::Impl::reset_stats() {
  base_cpu = {};
  for (const auto& w : eng.wstats) {
    base_cpu.river_ns += w.river_ns;
    base_cpu.offload_ns += w.offload_ns;
  }
  base_wall = eng.river_wall_ns;
  base_trav = eng.offload_traversals;
  wait_ns = 0;
  if (eng.offload) fold_timings(traversal_seq, true);
  log.reset_counters();
  eval_exec_ns = 0;
  eval_submissions = 0;
  eval_wait_ns = 0;
  gpu_busy_ns = 0;
  start_lat_sum_ns = 0;
  start_lat_max_ns = 0;
  submit_ns = 0;
}

// ---------------------------------------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------------------------------------

template <class Device>
HybridSolver<Device>::HybridSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                                   HybridSolverOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(board), std::move(hands), opts)) {}

template <class Device>
HybridSolver<Device>::~HybridSolver() = default;

template <class Device>
int HybridSolver<Device>::num_threads() const {
  return impl_->eng.pool->num_threads();
}
template <class Device>
uint32_t HybridSolver<Device>::iterations() const {
  return impl_->eng.iteration;
}

template <class Device>
void HybridSolver<Device>::iterate(int n) {
  impl_->iterate(n);
}
template <class Device>
std::array<double, 2> HybridSolver<Device>::best_response_values() {
  return impl_->best_response_values();
}
template <class Device>
std::array<double, 2> HybridSolver<Device>::current_values() {
  return impl_->evaluate([this] { return impl_->eng.current_values(); });  // the average profile's values
}
template <class Device>
RootValues HybridSolver<Device>::root_values() {
  return impl_->evaluate([this] { return impl_->eng.root_values(); });
}
template <class Device>
void HybridSolver<Device>::set_num_threads(int n) {
  impl_->eng.set_num_threads(n);
}
template <class Device>
void HybridSolver<Device>::set_qos(ThreadQos qos) {
  impl_->eng.set_qos(qos);
}
template <class Device>
bool HybridSolver<Device>::average_cfv(int player, const CfvSink& sink) {
  return impl_->evaluate([&] {
    impl_->eng.average_cfv(player, sink);
    return true;
  });
}

template <class Device>
const ActionTree& HybridSolver<Device>::tree() const {
  return *impl_->eng.tree;
}
template <class Device>
const TreeLayout& HybridSolver<Device>::layout() const {
  return impl_->eng.layout;
}
template <class Device>
const std::vector<Hole>& HybridSolver<Device>::hands(int p) const {
  return impl_->eng.spot.hands[p];
}
template <class Device>
const std::vector<float>& HybridSolver<Device>::initial_weights(int p) const {
  return impl_->eng.spot.weights[p];
}
template <class Device>
double HybridSolver<Device>::num_combinations() const {
  return impl_->eng.spot.num_combinations;
}

template <class Device>
void HybridSolver<Device>::average_strategy(NodeRef at, float* out) const {
  impl_->eng.require_average();
  const auto lock = impl_->read_instance(kShardCumulative, at);  // that instance's cumulative strategy only
  const auto& e = impl_->eng;
  gs::detail::arena_average_strategy(e.layout, e.arena, num_hands(tree().node(at.node).player), at, out);
}
template <class Device>
void HybridSolver<Device>::current_strategy(NodeRef at, float* out) const {
  const auto lock = impl_->read_instance(kShardRegrets, at);  // that instance's regrets only
  const auto& e = impl_->eng;
  gs::detail::arena_current_strategy(e.layout, e.arena, num_hands(tree().node(at.node).player), at, out);
}
template <class Device>
void HybridSolver<Device>::set_average_strategy(NodeRef at, const float* strategy) {
  impl_->ensure_host_current(kShardCumulative);  // writes one instance's cumulative strategy
  auto& e = impl_->eng;
  gs::detail::arena_set_average_strategy(e.layout, e.arena, e.spot, at, strategy);
  impl_->host_wrote_arena(kShardCumulative);
}

template <class Device>
void HybridSolver<Device>::set_locks(const std::vector<NodeLock>& locks) {
  impl_->set_locks(locks);
}
template <class Device>
size_t HybridSolver<Device>::locked_rows() const {
  return impl_->eng.locks.rows();
}
template <class Device>
TiedAccess* HybridSolver<Device>::tied_access() {
  if (!impl_->tied) impl_->tied = std::make_unique<typename Impl::Tied>(*impl_);
  return impl_->tied.get();
}

template <class Device>
size_t HybridSolver<Device>::arena_bytes() const {
  return impl_->eng.arena.size();
}
template <class Device>
size_t HybridSolver<Device>::memory_bytes() const {
  return impl_->eng.memory_bytes() + gpu_host_buffer_bytes();
}

template <class Device>
Arena& HybridSolver<Device>::state_arena() {
  if (impl_->dev) {
    impl_->ensure_host_current();          // the host's copy is whole before the caller writes (part of) it
    impl_->host_wrote_arena(kShardsAll);  // sent to the device before its next traversal
  }
  return impl_->eng.arena;
}
template <class Device>
void HybridSolver<Device>::set_iterations(uint32_t t) {
  impl_->eng.average_missing = impl_->eng.average_ahead = false;  // the caller's state is taken as whole
  impl_->eng.iteration = t;  // iterate() derives the DCFR discounts (CPU and RiverParams) from it
  impl_->eng.pcs_rewind();   // PCS: the state counts as trained through iteration t - 1 (as CpuSolver's)
}
template <class Device>
bool HybridSolver<Device>::average_ahead() const {
  return impl_->eng.average_ahead;
}
template <class Device>
void HybridSolver<Device>::set_average_ahead(bool ahead) {
  impl_->eng.average_ahead = ahead;
}
template <class Device>
void HybridSolver<Device>::advance_iterations(uint32_t t) {
  impl_->eng.pcs_advance(t);  // a settling writes the device's boards between host_write_begin / _end
}

template <class Device>
const Arena& HybridSolver<Device>::arena() const {
  impl_->ensure_host_current();
  return impl_->eng.arena;
}
template <class Device>
bool HybridSolver<Device>::gpu_enabled() const {
  return impl_->eng.offload != nullptr;
}
template <class Device>
double HybridSolver<Device>::gpu_fraction() const {
  const auto& op = impl_->eng.oplan;
  return op.total_boards ? double(op.gpu_boards) / double(op.total_boards) : 0.0;
}
template <class Device>
void HybridSolver<Device>::set_gpu_evaluation(bool on) {
  impl_->set_device_eval(on);
}
template <class Device>
bool HybridSolver<Device>::gpu_evaluation() const {
  return impl_->device_eval;
}
template <class Device>
int HybridSolver<Device>::gpu_lanes() const {
  return impl_->eng.offload ? impl_->lanes : 0;
}
template <class Device>
HybridStats HybridSolver<Device>::stats() const {
  return impl_->stats();
}
template <class Device>
void HybridSolver<Device>::reset_stats() {
  impl_->reset_stats();
}
template <class Device>
size_t HybridSolver<Device>::gpu_buffer_bytes() const {
  return impl_->dev ? size_t(impl_->dev->buffer_bytes()) : 0;
}
template <class Device>
size_t HybridSolver<Device>::gpu_host_buffer_bytes() const {
  if (!impl_->dev) return 0;
  if constexpr (requires(const Device& d) {
                  { d.host_buffer_bytes() } -> std::convertible_to<size_t>;
                })
    return size_t(impl_->dev->host_buffer_bytes());
  else
    return size_t(impl_->dev->buffer_bytes());  // unified memory: the device's buffers are host memory
}
template <class Device>
std::string HybridSolver<Device>::gpu_device() const {
  return impl_->dev ? std::string(impl_->dev->name()) : std::string();
}

}  // namespace gs::hybrid
