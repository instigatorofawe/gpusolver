#include "cuda/cuda_device.hpp"

#include <cuda_runtime_api.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "cuda/kernels.h"
#include "cuda/launch.h"
#include "gpusolver/arena.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/thread_pool.hpp"
#include "hybrid/device_memory.hpp"
#include "hybrid/resident_layout.hpp"

namespace gs::cuda {

// The orchestration's PODs (hybrid/river_program.hpp) are the kernels' (cuda/kernels.h) byte for byte: tables
// are uploaded as raw bytes.
static_assert(sizeof(hybrid::RiverParams) == sizeof(GsRiverParams) && offsetof(hybrid::RiverParams, root_scale) ==
                                                                          offsetof(GsRiverParams, root_scale));
static_assert(sizeof(hybrid::SubtreeProg) == sizeof(GsSubtreeProg) &&
              offsetof(hybrid::SubtreeProg, parent_bs) == offsetof(GsSubtreeProg, parent_bs));
static_assert(sizeof(hybrid::DecOp) == sizeof(GsDecOp) && offsetof(hybrid::DecOp, bs) == offsetof(GsDecOp, bs));
static_assert(sizeof(hybrid::TermGroup) == sizeof(GsTermGroup) && offsetof(hybrid::TermGroup, rk) == offsetof(GsTermGroup, rk));
static_assert(sizeof(hybrid::RiverItem) == sizeof(GsRiverItem) && offsetof(hybrid::RiverItem, slot) == offsetof(GsRiverItem, slot));
static_assert(sizeof(TravLookup) == sizeof(GsTravLookup));
static_assert(offsetof(hybrid::RiverParams, avg_add_next) == offsetof(GsRiverParams, avg_add_next) &&
              offsetof(hybrid::DecOp, ast) == offsetof(GsDecOp, ast) && kMaxActions <= 16);
static_assert(std::is_trivially_copyable_v<hybrid::RiverParams> && std::is_trivially_copyable_v<TravLookup>);

namespace {

constexpr size_t kCounterBytes = 256;           // per part: the claim counter (own cache lines)
constexpr size_t kStageMax = size_t(64) << 20;  // pinned staging buffer of the shard syncs
constexpr size_t kSyncLanes = 4;                // its lanes (Impl::transfer_shards)
// Clock calibration (Impl::calibrate): renewed when older than kCalPeriod, retried after kCalRetry when the
// event did not complete within kCalMaxWait (the GPU busy with another context).
constexpr double kCalPeriod = 1.0, kCalRetry = 0.05, kCalMaxWait = 2e-3;

double host_seconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

[[noreturn]] void fail(cudaError_t e, const std::string& what) {
  throw std::runtime_error("HybridSolver (CUDA): " + what + ": " + cudaGetErrorName(e) + " (" + cudaGetErrorString(e) +
                           ")");
}
void check(cudaError_t e, const char* what) {
  if (e != cudaSuccess) fail(e, what);
}
std::string mib(size_t b) { return std::to_string((b + (size_t(1) << 20) - 1) >> 20) + " MiB"; }

// Device memory (nullptr for 0 bytes).
struct DevMem {
  std::byte* p = nullptr;
  size_t n = 0;
  DevMem() = default;
  DevMem(const DevMem&) = delete;
  DevMem& operator=(const DevMem&) = delete;
  ~DevMem() {
    if (p) cudaFree(p);
  }
  void release(size_t& total) {
    if (p) cudaFree(p);
    total -= n;
    p = nullptr;
    n = 0;
  }
  void alloc(size_t bytes, size_t& total) {
    if (!bytes) return;
    if (hybrid::DeviceMemoryLedger::process().take_allocation_failure())  // test hook
      fail(cudaErrorMemoryAllocation,
           "allocating " + mib(bytes) + " of device memory (test-induced failure)");
    if (const cudaError_t e = cudaMalloc(reinterpret_cast<void**>(&p), bytes)) {
      (void)cudaGetLastError();
      size_t free = 0, all = 0;
      cudaMemGetInfo(&free, &all);
      fail(e, "allocating " + mib(bytes) + " of device memory (" + mib(free) + " free)");
    }
    n = bytes;
    total += bytes;
  }
  template <class T>
  T* as() const {
    return reinterpret_cast<T*>(p);
  }
};

// Pinned host memory.
struct HostMem {
  std::byte* p = nullptr;
  size_t n = 0;
  HostMem() = default;
  HostMem(const HostMem&) = delete;
  HostMem& operator=(const HostMem&) = delete;
  ~HostMem() {
    if (p) cudaFreeHost(p);
  }
  void alloc(size_t bytes, size_t& total) {
    if (!bytes) return;
    check(cudaMallocHost(reinterpret_cast<void**>(&p), bytes), ("allocating " + mib(bytes) + " of pinned memory").c_str());
    n = bytes;
    total += bytes;
  }
};

// Test hook (CudaDevice::test_start_delay_us): a host function that holds the stream.
void CUDART_CB delay_stream(void* us) {
  std::this_thread::sleep_for(std::chrono::microseconds(reinterpret_cast<std::intptr_t>(us)));
}

}  // namespace

struct CudaDevice::Impl {
  hybrid::CompletionLog& log;
  DeviceInfo info;
  size_t memory_available = 0;
  // The process-wide setup gate (src/hybrid/device_memory.hpp): held from reading the free memory
  // (constructor) until the allocations are done (end of upload_tables), so concurrent setups split the free
  // memory in turn instead of all planning for the same bytes. `counted`: our device bytes in the ledger.
  std::unique_lock<std::mutex> gate;
  size_t counted = 0;
  int lanes = 4;
  bool raked = false;

  // Arena and layout.
  std::byte* host = nullptr;
  hybrid::ShardMap shards;
  hybrid::ResidentLayout lay;

  // Device memory.
  size_t bytes = 0, host_bytes = 0;  // cudaMalloc'd / cudaMallocHost'd
  DevMem strat;
  std::array<DevMem, 2> reach, progs, decs, childs, terms, t_order, t_seg, t_lookups, t_same;
  DevMem board_index, items, ws, counters;
  DevMem active;                 // the active list (public chance sampling; RiverTables::max_active entries)
  DevMem lock_table, lock_vals;  // node locking (E10): copy table (3 x u64 per row) and the locked values
  uint32_t lock_rows = 0;
  // Bucket-tied hooks (MC11b): per player, the bucket ids of the device's boards (slot-major), their CSR by
  // bucket (begin, members = slot * n_hands + h in ascending order), and per half the rows of the last node
  // list (GsTiedRow) with the regret rows' offsets per (node, slot); shared table / output buffers.
  struct Tied {
    DevMem ids, begin, members, nodes;
    std::array<DevMem, 2> rows;
    DevMem slot_off;
    std::vector<uint32_t> boards;
    uint32_t n_hands = 0, buckets = 0;
    std::array<uint64_t, 2> key{};  // node list of rows[half] (0: none)
    std::array<uint32_t, 2> n_rows{};
    uint64_t off_key = 0;
  };
  std::array<Tied, 2> tied;
  DevMem tied_table, tied_out;
  // Pinned host memory.
  HostMem out_host, stage;
  HostMem active_stage;  // set_active_items' copy, uploaded per part
  size_t active_n = 0, max_active = 0;
  std::array<HostMem, 2> reach_stage;
  float* out_dev = nullptr;  // the kernel's address of out_host (mapped pinned memory)
  std::vector<hybrid::ReachRow> rows;  // submit's scratch

  int threads = 256, n_tg = 128, parts = 1;
  uint32_t ws_floats = 0, out_stride = 0;
  std::array<uint32_t, 2> concat_stride{};

  // Streams and events. Event sets alternate by traversal parity (slot), so the completion thread can lag one
  // traversal behind before a set is re-recorded.
  std::vector<cudaStream_t> streams;
  std::array<cudaStream_t, kSyncLanes> copy_streams{};  // shard syncs, one per lane
  std::array<std::vector<cudaEvent_t>, 2> ev_start, ev_end;  // [slot][part]
  uint64_t traversals = 0;                                   // submitted (part 0 submits)
  // GPU -> host clock (calibrate(); the completion thread's, and upload_tables' before it starts): event
  // ev_cal[cal] completed at host time cal_host[cal]. Two events, so a failed renewal keeps the last good one.
  cudaStream_t cal_stream = nullptr;
  std::array<cudaEvent_t, 2> ev_cal{};
  std::array<double, 2> cal_host{};
  int cal = -1;
  double next_cal = 0;
  std::unique_ptr<std::atomic<uint64_t>[]> submitted, recorded;  // [part]
  std::atomic<bool> dead{false};

  // Completion thread.
  struct Pending {
    int part, slot;
    bool failed;
  };
  std::thread worker;
  std::mutex mu;
  std::condition_variable cv;
  std::vector<Pending> ring;  // FIFO, fixed capacity (at most two traversals pending): no allocation per submit
  size_t head = 0, count = 0;
  bool stop = false;

  explicit Impl(hybrid::CompletionLog& l) : log(l) {}

  ~Impl() {
    for (cudaStream_t s : streams)
      if (s) cudaStreamSynchronize(s);
    {
      std::lock_guard<std::mutex> lock(mu);
      stop = true;
    }
    cv.notify_all();
    if (worker.joinable()) worker.join();
    for (cudaStream_t s : streams)
      if (s) cudaStreamDestroy(s);
    for (cudaStream_t s : copy_streams)
      if (s) cudaStreamDestroy(s);
    if (cal_stream) {
      cudaStreamSynchronize(cal_stream);
      cudaStreamDestroy(cal_stream);
    }
    for (int sl = 0; sl < 2; ++sl) {
      for (cudaEvent_t e : ev_start[size_t(sl)])
        if (e) cudaEventDestroy(e);
      for (cudaEvent_t e : ev_end[size_t(sl)])
        if (e) cudaEventDestroy(e);
      if (ev_cal[size_t(sl)]) cudaEventDestroy(ev_cal[size_t(sl)]);
    }
    if (counted) hybrid::DeviceMemoryLedger::process().freed(counted);
  }

  // Pairs a GPU timestamp with the host clock: records an event on an otherwise empty stream and spins on
  // cudaEventQuery. The event completed after the last unsuccessful query began and before the successful
  // one returned (well under a microsecond apart when the GPU front end is free); its host time is the
  // midpoint. Gives up after max_wait_s (the event is still queued behind another context), keeping the
  // previous calibration. Allocates nothing.
  bool calibrate(double max_wait_s) {
    const int i = cal < 0 ? 0 : 1 - cal;
    const double t0 = host_seconds();
    double lo = t0;
    if (cudaEventRecord(ev_cal[size_t(i)], cal_stream) != cudaSuccess) return false;
    for (;;) {
      const double t = host_seconds();
      const cudaError_t e = cudaEventQuery(ev_cal[size_t(i)]);
      const double hi = host_seconds();
      if (e == cudaSuccess) {
        cal_host[size_t(i)] = 0.5 * (lo + hi);
        cal = i;
        return true;
      }
      if (e != cudaErrorNotReady || hi - t0 > max_wait_s) return false;
      lo = t;
    }
  }
  // Host time of a completed event, through the calibration (cudaEventElapsedTime is signed; the calibration
  // is renewed every kCalPeriod, so the float milliseconds stay sub-microsecond).
  bool host_time(cudaEvent_t ev, double& t) const {
    float ms = 0;
    if (cudaEventElapsedTime(&ms, ev_cal[size_t(cal)], ev) != cudaSuccess) return false;
    t = cal_host[size_t(cal)] + 1e-3 * double(ms);
    return true;
  }

  void run() {
    cudaSetDevice(0);
    for (;;) {
      Pending j;
      {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return stop || count > 0; });
        if (count == 0) return;  // stop, drained
        j = ring[head];
        head = (head + 1) % ring.size();
        --count;
      }
      double start = 0, end = 0;
      bool ok = false;
      if (!j.failed) {
        const size_t sl = size_t(j.slot), k = size_t(j.part);
        ok = cudaEventSynchronize(ev_end[sl][k]) == cudaSuccess;
        if (ok) {
          const double now = host_seconds();
          if (now >= next_cal) next_cal = now + (calibrate(kCalMaxWait) ? kCalPeriod : kCalRetry);
          if (!host_time(ev_start[sl][k], start) || !host_time(ev_end[sl][k], end)) start = end = 0;
        } else {
          dead.store(true, std::memory_order_release);
        }
      }
      log.record(j.part, start, end, ok);
      recorded[size_t(j.part)].fetch_add(1, std::memory_order_release);
    }
  }

  void push(int part, int slot, bool failed) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (count == ring.size()) throw std::logic_error("HybridSolver (CUDA): completion queue overflow");
      ring[(head + count++) % ring.size()] = {part, slot, failed};
    }
    cv.notify_one();
  }

  template <class T>
  void upload(DevMem& m, const std::vector<T>& v) {
    m.alloc(v.size() * sizeof(T), bytes);
    if (m.n) check(cudaMemcpy(m.p, v.data(), m.n, cudaMemcpyHostToDevice), "uploading tables");
  }

  // Strategy storage <-> arena through the pinned staging buffer, chunk by chunk (segments are contiguous in
  // device order). The staging buffer is split into kSyncLanes lanes that take every kSyncLanes-th chunk on
  // their own thread and stream, so one lane's PCIe copy overlaps the others' host scatter / gather. The host
  // side is the slow part (memcpy between pinned and pageable memory, DRAM-bound: S3's 2.6 GB took 187 ms
  // with 4 lanes, 14% of it waiting for PCIe, vs ~220 ms with one; mp_p4b_tuning.md). Disjoint byte ranges,
  // so the result does not depend on the order. Called outside iterate() (starts threads). Only the device
  // ranges of the chosen halves (ResidentLayout::half_ranges: one per river node for a single half). They
  // are packed into batches that fill one lane's staging chunk (a range longer than a chunk is cut), so a
  // batch is one synchronization however many node ranges it holds; the lane takes every lanes-th batch.
  struct Piece {
    size_t dev0, dev1, stage_off;  // device bytes [dev0, dev1) at stage_off in the lane's chunk
  };
  void transfer_lane(bool to_host, const std::vector<Piece>& pieces, const std::vector<size_t>& batch_begin,
                     int lane, int lanes, size_t chunk) {
    const std::vector<hybrid::ShardSegment>& seg = lay.segments;
    const cudaStream_t s = copy_streams[size_t(lane)];
    std::byte* buf = stage.p + size_t(lane) * chunk;
    for (size_t k = size_t(lane); k + 1 < batch_begin.size(); k += size_t(lanes)) {
      const size_t p0 = batch_begin[k], p1 = batch_begin[k + 1];
      if (to_host) {
        for (size_t i = p0; i < p1; ++i)
          check(cudaMemcpyAsync(buf + pieces[i].stage_off, strat.p + pieces[i].dev0,
                                pieces[i].dev1 - pieces[i].dev0, cudaMemcpyDeviceToHost, s),
                "copying shards");
        check(cudaStreamSynchronize(s), "copying shards");
      }
      for (size_t i = p0; i < p1; ++i) {
        const auto [c0, c1, off] = pieces[i];
        // First segment overlapping [c0, c1): the last one starting at or before c0.
        size_t j = size_t(std::upper_bound(seg.begin(), seg.end(), c0,
                                           [](size_t x, const hybrid::ShardSegment& g) { return x < g.dev_off; }) -
                          seg.begin());
        if (j > 0) --j;
        for (; j < seg.size() && seg[j].dev_off < c1; ++j) {
          const size_t a = std::max(seg[j].dev_off, c0), b = std::min(seg[j].dev_off + seg[j].bytes, c1);
          if (a >= b) continue;
          std::byte* arena = host + seg[j].arena_off + (a - seg[j].dev_off);
          if (to_host) {
            std::memcpy(arena, buf + off + (a - c0), b - a);
          } else {
            std::memcpy(buf + off + (a - c0), arena, b - a);
          }
        }
      }
      if (!to_host) {
        for (size_t i = p0; i < p1; ++i)
          check(cudaMemcpyAsync(strat.p + pieces[i].dev0, buf + pieces[i].stage_off,
                                pieces[i].dev1 - pieces[i].dev0, cudaMemcpyHostToDevice, s),
                "copying shards");
        check(cudaStreamSynchronize(s), "copying shards");
      }
    }
  }
  size_t transfer_shards(bool to_host, unsigned halves) {
    return transfer_ranges(to_host, lay.half_ranges(halves), kSyncLanes);
  }
  // Device ranges [r0, r1) (ascending, disjoint) <-> their arena bytes, in at most `max_lanes` lanes.
  size_t transfer_ranges(bool to_host, const std::vector<std::pair<size_t, size_t>>& ranges, size_t max_lanes) {
    // Lanes of at least 1 MiB each (the whole buffer for small storage), 4 KiB aligned.
    const int lanes = int(std::clamp<size_t>(stage.n >> 20, 1, max_lanes));
    const size_t chunk = lanes == 1 ? stage.n : stage.n / size_t(lanes) / 4096 * 4096;
    std::vector<Piece> pieces;
    std::vector<size_t> batch_begin{0};
    size_t fill = 0, total = 0;
    for (const auto& [r0, r1] : ranges) {
      total += r1 - r0;
      for (size_t c0 = r0; c0 < r1;) {
        if (fill == chunk) {
          batch_begin.push_back(pieces.size());
          fill = 0;
        }
        const size_t c1 = std::min(r1, c0 + (chunk - fill));
        pieces.push_back({c0, c1, fill});
        fill += c1 - c0;
        c0 = c1;
      }
    }
    if (pieces.empty()) return 0;
    batch_begin.push_back(pieces.size());
    std::array<std::exception_ptr, kSyncLanes> err{};
    std::array<std::thread, kSyncLanes> th;
    for (int l = 1; l < lanes; ++l)
      th[size_t(l)] = std::thread([&, l] {
        try {
          check(cudaSetDevice(0), "cudaSetDevice");
          transfer_lane(to_host, pieces, batch_begin, l, lanes, chunk);
        } catch (...) {
          err[size_t(l)] = std::current_exception();
        }
      });
    try {
      transfer_lane(to_host, pieces, batch_begin, 0, lanes, chunk);
    } catch (...) {
      err[0] = std::current_exception();
    }
    for (int l = 1; l < lanes; ++l) th[size_t(l)].join();
    for (const std::exception_ptr& e : err)
      if (e) std::rethrow_exception(e);
    return total;
  }
  // Row syncs (gpu_device.hpp): arena ranges -> device ranges through the segments (each range inside one),
  // copied back through lane 0 of the staging buffer on the calling thread (a strategy read's rows: a few KB).
  size_t transfer_rows(std::span<const hybrid::ByteRange> rows) {
    std::vector<std::pair<size_t, size_t>> dev;
    dev.reserve(rows.size());
    for (const hybrid::ByteRange& r : rows) {
      const hybrid::ShardSegment* g = lay.segment_of(r.offset, r.bytes);
      if (!g) throw std::logic_error("HybridSolver (CUDA): a synced row is not in the shards");
      const size_t d0 = g->dev_off + (r.offset - g->arena_off);
      dev.push_back({d0, d0 + r.bytes});
    }
    std::sort(dev.begin(), dev.end());
    size_t n = 0;  // merge touching or overlapping ranges
    for (const auto& d : dev) {
      if (n && d.first <= dev[n - 1].second) {
        dev[n - 1].second = std::max(dev[n - 1].second, d.second);
      } else {
        dev[n++] = d;
      }
    }
    dev.resize(n);
    return transfer_ranges(true, dev, 1);
  }
};

CudaDevice::CudaDevice(hybrid::CompletionLog& log) : impl_(std::make_unique<Impl>(log)) {
  Impl& m = *impl_;
  if (device_count() == 0) throw std::runtime_error("HybridSolver: no CUDA device");
  m.gate = hybrid::DeviceMemoryLedger::process().setup();  // before reading the free memory
  check(device_info(0, &m.info), "querying device 0");
  m.memory_available = available_for_hybrid(m.info.free_bytes, m.info.total_bytes);
}

size_t CudaDevice::available_for_hybrid(size_t free_bytes, size_t total_bytes) {
  // Leave room for the CUDA context's own growth and other processes; deterministic budgets are the
  // caller's (HybridSolverOptions::gpu_memory_budget). 1 (not 0, "no limit") when nothing is left.
  if (const size_t cap = test_free_bytes.load()) {  // test hook: a smaller device, shared by our solvers
    const size_t used = hybrid::DeviceMemoryLedger::process().in_use();
    free_bytes = std::min(free_bytes, cap > used ? cap - used : 0);
  }
  const size_t reserve = memory_reserve(total_bytes);
  return free_bytes > reserve ? free_bytes - reserve : 1;
}

CudaDevice::~CudaDevice() = default;

std::string CudaDevice::name() const { return impl_->info.name; }

hybrid::DeviceLimits CudaDevice::limits() const {
  hybrid::DeviceLimits l;
  // The orchestration keeps 4 KiB of the per-block shared memory for the kernel's fixed arrays (1.5-2.5 KB).
  l.max_threadgroup_memory = impl_->info.max_smem_per_block;
  l.resident = true;
  l.memory_available = impl_->memory_available;
  return l;
}

int CudaDevice::load_kernel(int lanes, bool raked) {
  Impl& m = *impl_;
  m.lanes = lanes;
  m.raked = raked;
  int threads = 0;
  check(river_max_threads(lanes, raked, &threads), "querying the river kernel");
  return std::min(threads, 1024);
}

int CudaDevice::default_threadgroups(int threads, uint32_t concat_stride) const {
  const Impl& m = *impl_;
  int per_sm = 0;
  if (river_blocks_per_sm(m.lanes, m.raked, threads, concat_stride, &per_sm) != cudaSuccess) {
    (void)cudaGetLastError();
    return 0;
  }
  return per_sm * m.info.multiprocessors;
}

void CudaDevice::allocate_shards(Arena& arena, const hybrid::ShardMap& shards) {
  impl_->host = arena.data();
  impl_->shards = shards;
}

void CudaDevice::upload_tables(const hybrid::RiverTables& T) {
  Impl& m = *impl_;
  check(cudaSetDevice(0), "cudaSetDevice");
  m.lay = hybrid::make_resident_layout(T, m.shards);
  m.threads = T.threads;
  m.n_tg = T.threadgroups;
  m.parts = T.parts;
  m.ws_floats = T.ws_floats;
  m.out_stride = T.out_stride;

  // Tables: the layout's rebased programs, decision ops and items; the rest as built.
  for (int p = 0; p < 2; ++p) {
    const size_t q = size_t(p);
    m.upload(m.progs[q], m.lay.progs[q]);
    m.upload(m.decs[q], m.lay.decs[q]);
    m.upload(m.childs[q], T.child_rows[q]);
    m.upload(m.terms[q], T.terms[q]);
    const RiverTerminalIndex& ix = *T.terminals[q];
    m.upload(m.t_order[q], ix.concat_order());
    m.upload(m.t_seg[q], ix.segments());
    m.upload(m.t_lookups[q], ix.lookups());
    m.upload(m.t_same[q], ix.same_hand());
    m.concat_stride[q] = uint32_t(ix.concat_stride());
  }
  m.upload(m.board_index, T.board_index);
  m.upload(m.items, m.lay.items);
  m.max_active = T.max_active;
  m.active.alloc(T.max_active * sizeof(hybrid::ActiveItem), m.bytes);
  m.active_stage.alloc(T.max_active * sizeof(hybrid::ActiveItem), m.host_bytes);

  // Outputs, workspaces (zero rows must stay zero: never written), counters, reach rows, shards.
  // The kernel writes the output rows into pinned host memory directly (mapped; zero-copy): the rows stream
  // over PCIe while the part runs instead of one device-to-host copy at its end, which on S3 was ~13 MB per
  // part and delayed the CPU's sums of the part (docs/design/mp_p4b_tuning.md). Pinned allocations are
  // mapped into the device's address space (unified addressing, every 64-bit platform CUDA supports).
  const size_t out_bytes = T.items.size() * size_t(T.out_stride) * sizeof(float);
  m.out_host.alloc(out_bytes, m.host_bytes);
  if (m.out_host.n) {
    void* d = nullptr;
    check(cudaHostGetDevicePointer(&d, m.out_host.p, 0), "mapping the output rows");
    m.out_dev = static_cast<float*>(d);
  }
  m.ws.alloc(size_t(m.parts) * size_t(m.n_tg) * m.ws_floats * sizeof(float), m.bytes);
  if (m.ws.n) check(cudaMemset(m.ws.p, 0, m.ws.n), "clearing workspaces");
  m.counters.alloc(size_t(m.parts) * kCounterBytes, m.bytes);
  for (int p = 0; p < 2; ++p) {
    m.reach[size_t(p)].alloc(m.lay.reach_bytes[size_t(p)], m.bytes);
    m.reach_stage[size_t(p)].alloc(m.lay.reach_bytes[size_t(p)], m.host_bytes);
    if (m.reach_stage[size_t(p)].n) std::memset(m.reach_stage[size_t(p)].p, 0, m.reach_stage[size_t(p)].n);
  }
  m.rows.reserve(m.lay.max_reach_rows());
  m.strat.alloc(m.lay.strat_bytes, m.bytes);
  m.stage.alloc(std::min(m.lay.strat_bytes, kStageMax), m.host_bytes);

  // Streams (non-blocking: no implicit sync with the legacy default stream) and events.
  for (cudaStream_t& s : m.copy_streams) check(cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking), "creating streams");
  m.streams.assign(size_t(m.parts), nullptr);
  for (cudaStream_t& s : m.streams) check(cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking), "creating streams");
  check(cudaStreamCreateWithFlags(&m.cal_stream, cudaStreamNonBlocking), "creating streams");
  for (int sl = 0; sl < 2; ++sl) {
    check(cudaEventCreate(&m.ev_cal[size_t(sl)]), "creating events");
    m.ev_start[size_t(sl)].assign(size_t(m.parts), nullptr);
    m.ev_end[size_t(sl)].assign(size_t(m.parts), nullptr);
    for (int k = 0; k < m.parts; ++k) {
      check(cudaEventCreate(&m.ev_start[size_t(sl)][size_t(k)]), "creating events");
      // Blocking sync: the completion thread sleeps in cudaEventSynchronize instead of spinning on a core
      // the CPU pool needs; poll() queries it without blocking.
      check(cudaEventCreateWithFlags(&m.ev_end[size_t(sl)][size_t(k)], cudaEventBlockingSync), "creating events");
    }
  }
  m.submitted = std::make_unique<std::atomic<uint64_t>[]>(size_t(m.parts));
  m.recorded = std::make_unique<std::atomic<uint64_t>[]>(size_t(m.parts));
  m.ring.assign(2 * size_t(m.parts) + 2, {});

  m.transfer_shards(false, hybrid::kShardsAll);  // the shards' initial contents
  if (!m.calibrate(0.1)) {  // the GPU is busy with another context: an upper bound
    check(cudaEventSynchronize(m.ev_cal[0]), "calibrating the GPU clock");
    m.cal_host[0] = host_seconds();
    m.cal = 0;
  }
  m.next_cal = host_seconds() + kCalPeriod;
  // The completion thread at the process's base priority whatever the solve's class: it mostly sleeps, and a
  // solve raised from Background to Max must not keep a feeder at nice 19 (Linux; thread_pool.hpp).
  m.worker = start_thread_at_base_priority([&m] { m.run(); });
  out_ = reinterpret_cast<const float*>(m.out_host.p);
  bytes_ = m.bytes;
  host_bytes_ = m.host_bytes;
  m.counted = m.bytes;
  hybrid::DeviceMemoryLedger::process().allocated(m.counted);
  m.gate.unlock();  // allocations done: the next setup reads a free figure that includes them
}

double CudaDevice::submit(int k, int p, const hybrid::RiverParams& prm, std::span<const hybrid::ByteRange> reach) {
  Impl& m = *impl_;
  const size_t q = size_t(p), K = size_t(k);
  if (k == 0) ++m.traversals;
  const int slot = int(m.traversals & 1);
  const size_t sl = size_t(slot);
  // The event set of this slot was last used two traversals ago: wait until its records are taken (normally
  // long done; the previous traversal's parts all completed before this submit).
  if (k == 0)
    for (int j = 0; j < m.parts; ++j)
      while (m.recorded[size_t(j)].load(std::memory_order_acquire) + 1 < m.submitted[size_t(j)].load(std::memory_order_relaxed))
        std::this_thread::yield();
  if (m.dead.load(std::memory_order_acquire)) {
    m.submitted[K].fetch_add(1, std::memory_order_release);
    m.push(k, slot, true);
    return host_seconds();
  }
  double commit = 0;
  try {
    check(cudaSetDevice(0), "cudaSetDevice");
    const cudaStream_t s = m.streams[K];
    // The part's reach rows: gather (the arena is pageable), one copy of the part's turn range.
    uint32_t t0 = 0, t1 = 0;
    size_t uncovered = 0;
    const auto* act = prm.active ? reinterpret_cast<const hybrid::ActiveItem*>(m.active_stage.p) : nullptr;
    if (prm.active && prm.item_end > m.active_n)
      throw std::logic_error("HybridSolver (CUDA): a part's active entries exceed the active list");
    m.lay.reach_rows(p, prm.item_begin, prm.item_end, prm.n_opp, reach, m.rows, t0, t1, uncovered, act);
    if (uncovered)
      throw std::logic_error("HybridSolver (CUDA): the reach ranges do not cover a part's parent reach rows");
    std::byte* stage = m.reach_stage[q].p;
    for (const hybrid::ReachRow& r : m.rows) std::memcpy(stage + r.dev_off, m.host + r.arena_off, r.bytes);
    // The part's GPU work, [start event, end event]: reach copy, kernel (which writes the output rows to host
    // memory). Its host commit is the first enqueue (Metal: the command buffer's commit).
    commit = host_seconds();
    if (const int us = test_start_delay_us.load(std::memory_order_relaxed))
      check(cudaLaunchHostFunc(s, delay_stream, reinterpret_cast<void*>(std::intptr_t(us))), "test delay");
    check(cudaEventRecord(m.ev_start[sl][K], s), "recording an event");
    if (!m.rows.empty()) {
      const auto [b0, b1] = m.lay.reach_span(t0, t1);
      check(cudaMemcpyAsync(m.reach[q].p + b0, stage + b0, b1 - b0, cudaMemcpyHostToDevice, s), "copying reach rows");
    }
    if (prm.active && prm.item_end > prm.item_begin) {  // the part's active entries
      const size_t e0 = size_t(prm.item_begin) * sizeof(hybrid::ActiveItem),
                   e1 = size_t(prm.item_end) * sizeof(hybrid::ActiveItem);
      check(cudaMemcpyAsync(m.active.p + e0, m.active_stage.p + e0, e1 - e0, cudaMemcpyHostToDevice, s),
            "copying the active list");
    }
    GsRiverParams gp;
    std::memcpy(&gp, &prm, sizeof gp);
    GsRiverArgs a{};
    a.reach_base = reinterpret_cast<const char*>(m.reach[q].p);
    a.strat_base = reinterpret_cast<char*>(m.strat.p);
    a.progs = m.progs[q].as<GsSubtreeProg>();
    a.decs = m.decs[q].as<GsDecOp>();
    a.child_rows = m.childs[q].as<uint32_t>();
    a.terms = m.terms[q].as<GsTermGroup>();
    a.items = m.items.as<GsRiverItem>();
    a.out = m.out_dev;
    a.workspace = m.ws.as<float>() + K * size_t(m.n_tg) * m.ws_floats;
    a.counter = reinterpret_cast<uint32_t*>(m.counters.p + K * kCounterBytes);
    a.concat_order = m.t_order[q].as<uint16_t>();
    a.segments = m.t_seg[q].as<uint16_t>();
    a.lookups = m.t_lookups[q].as<GsTravLookup>();
    a.same_hand = m.t_same[q].as<int16_t>();
    a.board_index = m.board_index.as<uint16_t>();
    a.active = prm.active ? m.active.as<GsActiveItem>() : nullptr;
    check(launch_river_train(m.lanes, m.raked, m.threads, m.n_tg, gp, a, s), "launching river_train");
    check(cudaEventRecord(m.ev_end[sl][K], s), "recording an event");
  } catch (...) {
    // The device is unusable from now on: this submission is recorded as failed (the orchestration's next
    // wait or submit throws), and later submissions are not run.
    m.dead.store(true, std::memory_order_release);
    m.submitted[K].fetch_add(1, std::memory_order_release);
    m.push(k, slot, true);
    throw;
  }
  m.submitted[K].fetch_add(1, std::memory_order_release);
  m.push(k, slot, false);
  return commit;
}

void CudaDevice::set_active_items(std::span<const hybrid::ActiveItem> list) {
  // Every part of the previous traversal has completed (gpu_device.hpp), so no copy reads the staging now.
  Impl& m = *impl_;
  if (list.size() > m.max_active)
    throw std::logic_error("HybridSolver (CUDA): the active list exceeds max_active");
  if (!list.empty()) std::memcpy(m.active_stage.p, list.data(), list.size() * sizeof(hybrid::ActiveItem));
  m.active_n = list.size();
}

bool CudaDevice::poll(int part) const {
  const Impl& m = *impl_;
  if (m.dead.load(std::memory_order_acquire)) return false;
  const uint64_t n = m.submitted[size_t(part)].load(std::memory_order_acquire);
  const cudaError_t e = cudaEventQuery(m.ev_end[size_t(n & 1)][size_t(part)]);
  // An error other than "not ready" is a device failure: the completion thread records it.
  return e == cudaSuccess;
}

void CudaDevice::set_locked_rows(std::span<const hybrid::ByteRange> rows, std::span<const float> values,
                                 size_t budget) {
  Impl& m = *impl_;
  check(cudaSetDevice(0), "cudaSetDevice");
  // Strong guarantee (gpu_device.hpp): the new table and values are built and uploaded into buffers of their
  // own, then swapped in; any exception before that leaves the previous ones in effect.
  // Arena offset -> packed storage through the segments (a row lies inside one segment: one board of one node's
  // half).
  std::vector<uint64_t> table;
  table.reserve(rows.size() * 3);
  size_t v = 0;
  for (const hybrid::ByteRange& r : rows) {
    const hybrid::ShardSegment* g = m.lay.segment_of(r.offset, r.bytes);
    if (!g || r.offset % sizeof(float) || r.bytes % sizeof(float) || v + r.bytes / sizeof(float) > values.size())
      throw std::logic_error("HybridSolver (CUDA): a locked row is not in the shards");
    table.push_back((g->dev_off + (r.offset - g->arena_off)) / sizeof(float));
    table.push_back(v);
    table.push_back(r.bytes / sizeof(float));
    v += r.bytes / sizeof(float);
  }
  if (v != values.size()) throw std::logic_error("HybridSolver (CUDA): locked values do not match the rows");
  const size_t old = m.lock_table.n + m.lock_vals.n;
  const size_t need = table.size() * sizeof(uint64_t) + values.size() * sizeof(float);
  const size_t base = m.bytes - old;
  if (need > 0 && budget && base + need > budget)
    throw hybrid::DeviceOutOfMemory("HybridSolver (CUDA): the locked rows need " + mib(need) +
                                    " of device memory; the memory budget has " +
                                    mib(budget > base ? budget - base : 0) + " left");
  DevMem t, vals;
  size_t added = 0;
  try {
    t.alloc(table.size() * sizeof(uint64_t), added);
    vals.alloc(values.size() * sizeof(float), added);
  } catch (const std::runtime_error& e) {
    throw hybrid::DeviceOutOfMemory(std::string(e.what()) + " (locked rows)");
  }
  // On part 0's stream, where the copy kernel runs, and waited for: a cudaMemcpy from pageable memory may return
  // before its DMA has landed, and our streams are non-blocking (they do not wait for the legacy default stream),
  // so the copy kernel could read the tables before they arrive (E10 review: iteration-1 regrets of unlocked rows
  // differed from run to run on a full offload).
  const cudaStream_t s = m.streams[0];
  if (t.n) check(cudaMemcpyAsync(t.p, table.data(), t.n, cudaMemcpyHostToDevice, s), "uploading the locked rows");
  if (vals.n)
    check(cudaMemcpyAsync(vals.p, values.data(), vals.n, cudaMemcpyHostToDevice, s), "uploading the locked rows");
  check(cudaStreamSynchronize(s), "uploading the locked rows");
  // Commit (nothing below throws until the copy kernel).
  m.lock_table.release(m.bytes);
  m.lock_vals.release(m.bytes);
  std::swap(m.lock_table.p, t.p);
  std::swap(m.lock_table.n, t.n);
  std::swap(m.lock_vals.p, vals.p);
  std::swap(m.lock_vals.n, vals.n);
  m.bytes += added;
  m.lock_rows = uint32_t(rows.size());
  bytes_ = m.bytes;
  // The ledger (device_memory.hpp) holds every device byte we hold, the locked rows' too.
  if (added > old) hybrid::DeviceMemoryLedger::process().allocated(added - old);
  else if (old > added) hybrid::DeviceMemoryLedger::process().freed(old - added);
  m.counted = m.counted + added - old;
  apply_locked_rows();
}

void CudaDevice::apply_locked_rows() {
  Impl& m = *impl_;
  if (!m.lock_rows) return;
  locked_row_applies.fetch_add(1);
  check(cudaSetDevice(0), "cudaSetDevice");
  // Every part completed (the traversal's waits); the copy runs on part 0's stream and is waited for, so every
  // later submit on any stream reads the locked rows.
  const cudaStream_t s = m.streams[0];
  check(launch_copy_rows(m.lock_table.as<uint64_t>(), m.lock_rows, m.lock_vals.as<float>(), m.strat.as<float>(), s),
        "launching copy_rows");
  check(cudaStreamSynchronize(s), "rewriting locked rows");
}

// ---- Bucket-tied hooks (MC11b) ----

namespace {

// A node list's identity for the caches (FNV-1a over the fields the rows depend on; never 0).
uint64_t tied_key(std::span<const hybrid::TiedNode> nodes) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t v) {
    for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xFF)) * 1099511628211ull;
  };
  for (const hybrid::TiedNode& n : nodes) {
    mix(n.reg_off);
    mix(n.cum_off);
    mix(n.bs);
    mix(n.table);
    mix(uint64_t(n.k) << 32 | n.st);
  }
  return h | 1;
}

}  // namespace

// Grows a tied buffer to at least `bytes` (contents not kept), with the device byte count and the ledger.
static void tied_reserve(DevMem& d, size_t bytes, size_t& total, size_t& counted) {
  if (d.n >= bytes) return;
  const size_t old = d.n;
  d.release(total);
  hybrid::DeviceMemoryLedger::process().freed(old);
  counted -= old;
  d.alloc(bytes, total);
  hybrid::DeviceMemoryLedger::process().allocated(d.n);
  counted += d.n;
}

void CudaDevice::tied_set_buckets(int p, std::span<const uint32_t> ids, std::span<const uint32_t> boards,
                                  uint32_t n_hands, uint32_t buckets) {
  Impl& m = *impl_;
  check(cudaSetDevice(0), "cudaSetDevice");
  if (p < 0 || p > 1 || ids.size() != boards.size() * size_t(n_hands) || boards.size() != m.lay.slots ||
      boards.size() * size_t(n_hands) >= size_t(UINT32_MAX))
    throw std::logic_error("HybridSolver (CUDA): tied bucket ids do not match the device's boards");
  Impl::Tied& t = m.tied[size_t(p)];
  // CSR by bucket: members (slot * n_hands + h) ascending within each bucket.
  std::vector<uint32_t> begin(size_t(buckets) + 1, 0), members;
  for (const uint32_t b : ids)
    if (b != UINT32_MAX) {
      if (b >= buckets) throw std::logic_error("HybridSolver (CUDA): a tied bucket id is out of range");
      ++begin[size_t(b) + 1];
    }
  for (size_t b = 0; b < buckets; ++b) begin[b + 1] += begin[b];
  members.resize(begin[buckets]);
  {
    std::vector<uint32_t> fill(begin.begin(), begin.end() - 1);
    for (size_t j = 0; j < ids.size(); ++j)
      if (ids[j] != UINT32_MAX) members[fill[ids[j]]++] = uint32_t(j);
  }
  tied_reserve(t.ids, ids.size_bytes(), m.bytes, m.counted);
  tied_reserve(t.begin, begin.size() * sizeof(uint32_t), m.bytes, m.counted);
  tied_reserve(t.members, std::max<size_t>(1, members.size()) * sizeof(uint32_t), m.bytes, m.counted);
  bytes_ = m.bytes;
  const cudaStream_t s = m.streams[0];
  if (!ids.empty()) check(cudaMemcpyAsync(t.ids.p, ids.data(), ids.size_bytes(), cudaMemcpyHostToDevice, s), "tied ids");
  check(cudaMemcpyAsync(t.begin.p, begin.data(), begin.size() * sizeof(uint32_t), cudaMemcpyHostToDevice, s),
        "tied ids");
  if (!members.empty())
    check(cudaMemcpyAsync(t.members.p, members.data(), members.size() * sizeof(uint32_t), cudaMemcpyHostToDevice, s),
          "tied ids");
  check(cudaStreamSynchronize(s), "uploading tied bucket ids");
  t.boards.assign(boards.begin(), boards.end());
  t.n_hands = n_hands;
  t.buckets = buckets;
  t.key = {};
  t.off_key = 0;
}

void CudaDevice::tied_write(int p, std::span<const hybrid::TiedNode> nodes, std::span<const float> table, bool cum,
                            float none) {
  Impl& m = *impl_;
  check(cudaSetDevice(0), "cudaSetDevice");
  Impl::Tied& t = m.tied[size_t(p)];
  if (nodes.empty() || t.boards.empty()) return;
  tied_writes.fetch_add(1);
  const cudaStream_t s = m.streams[0];
  const size_t h = cum ? 1 : 0;
  const uint64_t key = tied_key(nodes);
  if (t.key[h] != key) {
    std::vector<GsTiedRow> rows;
    rows.reserve(nodes.size() * t.boards.size());
    for (const hybrid::TiedNode& n : nodes)
      for (uint32_t slot = 0; slot < uint32_t(t.boards.size()); ++slot) {
        const size_t off = (cum ? n.cum_off : n.reg_off) + size_t(t.boards[slot]) * n.bs;
        const hybrid::ShardSegment* g = m.lay.segment_of(off, n.bs);
        if (!g) throw std::logic_error("HybridSolver (CUDA): a tied row is not in the shards");
        GsTiedRow r;
        r.dev_off = (g->dev_off + (off - g->arena_off)) / sizeof(float);
        r.table = n.table;
        r.k = n.k;
        r.st = n.st;
        r.slot = slot;
        rows.push_back(r);
      }
    tied_reserve(t.rows[h], rows.size() * sizeof(GsTiedRow), m.bytes, m.counted);
    bytes_ = m.bytes;
    check(cudaMemcpyAsync(t.rows[h].p, rows.data(), rows.size() * sizeof(GsTiedRow), cudaMemcpyHostToDevice, s),
          "tied rows");
    t.n_rows[h] = uint32_t(rows.size());
    t.key[h] = key;
  }
  tied_reserve(m.tied_table, table.size_bytes(), m.bytes, m.counted);
  bytes_ = m.bytes;
  check(cudaMemcpyAsync(m.tied_table.p, table.data(), table.size_bytes(), cudaMemcpyHostToDevice, s), "tied table");
  check(launch_tied_write(t.rows[h].as<GsTiedRow>(), t.n_rows[h], t.ids.as<uint32_t>(), t.n_hands,
                          m.tied_table.as<float>(), none, m.strat.as<float>(), s),
        "launching tied_write");
  check(cudaStreamSynchronize(s), "writing tied rows");
}

void CudaDevice::tied_contract(int p, std::span<const hybrid::TiedNode> nodes, std::span<double> out) {
  Impl& m = *impl_;
  check(cudaSetDevice(0), "cudaSetDevice");
  Impl::Tied& t = m.tied[size_t(p)];
  std::fill(out.begin(), out.end(), 0.0);
  if (nodes.empty() || t.boards.empty()) return;
  tied_contracts.fetch_add(1);
  const cudaStream_t s = m.streams[0];
  const uint32_t B = nodes.front().buckets;
  for (const hybrid::TiedNode& n : nodes)
    if (n.buckets != B || B != t.buckets) throw std::logic_error("HybridSolver (CUDA): tied bucket counts differ");
  const uint64_t key = tied_key(nodes);
  if (t.off_key != key) {
    const size_t slots = t.boards.size();
    std::vector<uint64_t> offs(nodes.size() * slots);
    std::vector<GsTiedNodeDev> nd(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
      nd[i].table = nodes[i].table;
      nd[i].k = nodes[i].k;
      nd[i].st = nodes[i].st;
      for (size_t slot = 0; slot < slots; ++slot) {
        const size_t off = nodes[i].reg_off + size_t(t.boards[slot]) * nodes[i].bs;
        const hybrid::ShardSegment* g = m.lay.segment_of(off, nodes[i].bs);
        if (!g) throw std::logic_error("HybridSolver (CUDA): a tied row is not in the shards");
        offs[i * slots + slot] = (g->dev_off + (off - g->arena_off)) / sizeof(float);
      }
    }
    tied_reserve(t.slot_off, offs.size() * sizeof(uint64_t), m.bytes, m.counted);
    tied_reserve(t.nodes, nd.size() * sizeof(GsTiedNodeDev), m.bytes, m.counted);
    bytes_ = m.bytes;
    check(cudaMemcpyAsync(t.slot_off.p, offs.data(), offs.size() * sizeof(uint64_t), cudaMemcpyHostToDevice, s),
          "tied offsets");
    check(cudaMemcpyAsync(t.nodes.p, nd.data(), nd.size() * sizeof(GsTiedNodeDev), cudaMemcpyHostToDevice, s),
          "tied offsets");
    t.off_key = key;
  }
  tied_reserve(m.tied_out, out.size_bytes(), m.bytes, m.counted);
  bytes_ = m.bytes;
  check(launch_tied_contract(t.nodes.as<GsTiedNodeDev>(), uint32_t(nodes.size()), B, t.slot_off.as<uint64_t>(),
                             uint32_t(t.boards.size()), t.begin.as<uint32_t>(), t.members.as<uint32_t>(), t.n_hands,
                             m.strat.as<float>(), m.tied_out.as<double>(), s),
        "launching tied_contract");
  check(cudaMemcpyAsync(out.data(), m.tied_out.p, out.size_bytes(), cudaMemcpyDeviceToHost, s), "tied sums");
  check(cudaStreamSynchronize(s), "contracting tied rows");
}

void CudaDevice::sync_shards_to_host(hybrid::ShardHalves halves) {
  shard_syncs_to_host.fetch_add(1);
  check(cudaSetDevice(0), "cudaSetDevice");
  shard_bytes_to_host.fetch_add(int64_t(impl_->transfer_shards(true, halves)));
}

void CudaDevice::sync_rows_to_host(std::span<const hybrid::ByteRange> rows) {
  row_syncs_to_host.fetch_add(1);
  rows_to_host.fetch_add(int64_t(rows.size()));
  check(cudaSetDevice(0), "cudaSetDevice");
  row_bytes_to_host.fetch_add(int64_t(impl_->transfer_rows(rows)));
}

void CudaDevice::sync_shards_to_device(hybrid::ShardHalves halves) {
  shard_syncs_to_device.fetch_add(1);
  check(cudaSetDevice(0), "cudaSetDevice");
  shard_bytes_to_device.fetch_add(int64_t(impl_->transfer_shards(false, halves)));
}

}  // namespace gs::cuda
