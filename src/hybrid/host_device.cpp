#include "hybrid/host_device.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "gpusolver/arena.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/thread_pool.hpp"
#include "hybrid/device_memory.hpp"
#include "hybrid/hybrid_solver_impl.hpp"
#include "hybrid/resident_layout.hpp"

// Same rounding as CpuSolver (solver_cpu.cpp): no fused multiply-add in our own expressions.
#pragma clang fp contract(off)

namespace gs::hybrid {

namespace {

double seconds_now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Zero-filled, 64-byte aligned bytes.
struct Buffer {
  std::byte* p = nullptr;
  size_t n = 0;
  Buffer() = default;
  explicit Buffer(size_t bytes) : n(bytes) {
    p = static_cast<std::byte*>(::operator new(std::max<size_t>(bytes, 64), std::align_val_t(64)));
    std::memset(p, 0, std::max<size_t>(bytes, 64));
  }
  Buffer(Buffer&& o) noexcept : p(std::exchange(o.p, nullptr)), n(std::exchange(o.n, 0)) {}
  Buffer& operator=(Buffer&& o) noexcept {
    std::swap(p, o.p);
    std::swap(n, o.n);
    return *this;
  }
  ~Buffer() {
    if (p) ::operator delete(p, std::align_val_t(64));
  }
  float* f() const { return reinterpret_cast<float*>(p); }
};

inline float pos(float x) { return x > 0.f ? x : 0.f; }

}  // namespace

template <bool Resident>
struct BasicHostDevice<Resident>::Impl {
  struct Job {
    int part, p;
    RiverParams prm;
  };

  CompletionLog& log;
  bool raked = false;
  int lanes = 4, parts = 1;
  uint32_t out_stride = 0, ws_floats = 0;
  std::array<std::vector<SubtreeProg>, 2> progs;
  std::array<std::vector<DecOp>, 2> decs;
  std::array<std::vector<uint32_t>, 2> child_rows;
  std::array<std::vector<TermGroup>, 2> terms;
  std::array<const RiverTerminalIndex*, 2> ix{};
  std::vector<uint16_t> board_index;
  std::vector<RiverItem> items;
  std::vector<ActiveItem> active;  // the active list (sampled training traversals)
  size_t table_bytes = 0;

  std::byte* host = nullptr;  // the arena
  size_t arena_size = 0;
  ShardMap shards;
  // Resident: CudaDevice's layout (resident_layout.hpp): the packed strategy storage and per-traverser reach
  // rows, NaN wherever nothing was copied; the program runs on these with the layout's rebased tables.
  ResidentLayout lay;
  Buffer dev_strat;
  std::array<Buffer, 2> dev_reach;
  std::vector<ReachRow> reach_scratch;
  // Resident: per half (ShardHalves bit), the host's shard ranges are current (not poisoned); and the rows
  // sync_rows_to_host copied back since the last poisoning (poisoned again with the halves).
  unsigned host_has = kShardsAll;
  std::vector<ByteRange> host_rows;
  // Resident: locked rows (E10): packed-storage byte ranges and the locked values.
  std::vector<std::pair<size_t, size_t>> locked;  // (dev_off, bytes), values at the same running offset
  std::vector<std::byte> locked_vals;
  size_t locked_bytes = 0;  // their modelled device bytes (CudaDevice's table and values), in buffer_bytes()
  Buffer out_dev, out_host, ws;

  // Worker and completion.
  std::thread worker;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<Job> queue;
  bool stop = false;
  bool dead = false;  // a part failed (fail_after): nothing is signalled any more
  std::vector<uint64_t> targets;
  uint64_t seq = 0;
  std::atomic<uint64_t> signaled{0};

  // Resident: the process-wide setup gate and accounting (device_memory.hpp).
  std::unique_lock<std::mutex> gate;
  size_t memory_available = 0, counted = 0;

  explicit Impl(CompletionLog& l) : log(l) {
    if constexpr (Resident) {
      DeviceMemoryLedger& ledger = DeviceMemoryLedger::process();
      gate = ledger.setup();
      if (const size_t cap = memory_capacity.load()) {
        const size_t used = ledger.in_use();
        memory_available = cap > used ? cap - used : 1;  // 1: nothing left (0 would mean "no limit")
      }
    }
  }

  ~Impl() {
    {
      std::lock_guard<std::mutex> lock(mu);
      stop = true;
    }
    cv.notify_all();
    if (worker.joinable()) worker.join();
    if (counted) DeviceMemoryLedger::process().freed(counted);
  }

  void run() {
    for (;;) {
      Job j;
      {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return stop || !queue.empty(); });
        if (queue.empty()) return;  // stop, drained
        j = queue.front();
        queue.pop_front();
      }
      const bool ok = !dead && !should_fail();
      const double start = seconds_now();
      if (ok) {
        if (j.prm.active) {  // a sampled traversal: the active list's items with their factors
          for (uint32_t i = j.prm.item_begin; i < j.prm.item_end; ++i) {
            const ActiveItem& e = active[i];
            RiverParams q = j.prm;
            q.alpha = e.alpha;
            q.beta = e.beta;
            q.gamma = e.gamma;
            q.keep = e.gamma != 0.f;
            run_item(j.p, q, e.item);
            if constexpr (Resident) {  // "device to host" copy of the item's row
              const size_t row = size_t(out_stride) * sizeof(float);
              std::memcpy(out_host.p + e.item * row, out_dev.p + e.item * row, row);
            }
          }
        } else {
          for (uint32_t it = j.prm.item_begin; it < j.prm.item_end; ++it) run_item(j.p, j.prm, it);
          if constexpr (Resident) {  // "device to host" copy of the part's rows
            const size_t row = size_t(out_stride) * sizeof(float);
            std::memcpy(out_host.p + j.prm.item_begin * row, out_dev.p + j.prm.item_begin * row,
                        size_t(j.prm.item_end - j.prm.item_begin) * row);
          }
        }
      } else {
        dead = true;
      }
      const double end = seconds_now();
      if (ok) signaled.store(targets[size_t(j.part)], std::memory_order_release);
      log.record(j.part, start, end, ok);
    }
  }

  static bool should_fail() {
    std::atomic<int>& f = BasicHostDevice<Resident>::fail_after;
    int v = f.load();
    while (v >= 0 && !f.compare_exchange_weak(v, v - 1)) {
    }
    return v == 0;
  }

  // One item: CpuSolver's river_board() for one subtree on one board, as river_solve.metal does it.
  void run_item(int p, const RiverParams& prm, uint32_t item) {
    // As the kernels address it (cuda/kernels.h): reach rows at reach_base + parent_off + turn * parent_bs,
    // regrets / cumulative strategies at strat_base + reg_off + slot * bs, terminal tables by river board.
    const RiverItem I = Resident ? lay.items[item] : items[item];
    const uint32_t rb = I.river_board, turn = I.turn, slot = I.slot;
    const SubtreeProg& pg = (Resident ? lay.progs : progs)[size_t(p)][I.root];
    const DecOp* D = (Resident ? lay.decs : decs)[size_t(p)].data();
    const std::byte* reach_base = Resident ? dev_reach[size_t(p)].p : host;
    std::byte* strat_base = Resident ? dev_strat.p : host;
    const uint32_t* C = child_rows[size_t(p)].data();
    const size_t ss = prm.ss;
    const uint32_t no = prm.n_opp, nt = prm.n_trav;
    float* W = ws.f();
    auto row = [&](uint32_t r) { return W + size_t(r) * ss; };

    // 1. Root reach.
    {
      const float* src = reinterpret_cast<const float*>(reach_base + pg.parent_off + size_t(turn) * pg.parent_bs);
      float* dst = row(pg.root_row);
      for (uint32_t j = 0; j < no; ++j) dst[j] = src[j] * prm.root_scale;
    }
    // 2. Top-down: opponent nodes push sigma * reach into their children (training: regret matching;
    // evaluation: the cumulative strategy as it is).
    const bool train = prm.mode == kRiverTrain;
    // Compact averages (DecOp::ast): hand i's k weights as f32, summing to the return value.
    auto compact_row = [&](const DecOp& op, uint32_t i, float* x) {
      const auto* u =
          reinterpret_cast<const uint16_t*>(strat_base + op.cum_off + size_t(slot) * op.average_bytes());
      float s = 0.0f;
      for (uint32_t a = 0; a + 1 < op.k; ++a) {
        x[a] = float(u[a * op.ast + i]);
        s = s + x[a];
      }
      x[op.k - 1] = pos(65535.0f - s);
      return s + x[op.k - 1];
    };
    for (uint32_t d = pg.dec_begin; d < pg.dec_end; ++d) {
      const DecOp& op = D[d];
      if (!op.opp) continue;
      const float* R =
          reinterpret_cast<const float*>(strat_base + (train ? op.reg_off : op.cum_off) + size_t(slot) * op.bs);
      const float* reach = row(op.reach_row);
      if (!train && op.ast) {
        for (uint32_t j = 0; j < no; ++j) {
          float x[kMaxActions];
          const float Dn = compact_row(op, j, x);
          for (uint32_t a = 0; a < op.k; ++a) row(C[2 * (op.child + a)])[j] = x[a] / Dn * reach[j];
        }
        continue;
      }
      for (uint32_t j = 0; j < no; ++j) {
        float Dn = 0.0f;
        for (uint32_t a = 0; a < op.k; ++a) {
          const float x = train ? pos(R[a * op.st + j]) : R[a * op.st + j];
          Dn = a == 0 ? x : Dn + x;
        }
        const bool z = std::bit_cast<uint32_t>(Dn) == 0u;
        const float rj = reach[j];
        for (uint32_t a = 0; a < op.k; ++a) {
          const float x = train ? pos(R[a * op.st + j]) : R[a * op.st + j];
          row(C[2 * (op.child + a)])[j] = (z ? op.u : x / Dn) * rj;
        }
      }
    }
    // 3. Terminals of this board: the CPU's scans on the program's 4-lane groups.
    const int ub = int(board_index[rb]);
    const RiverTerminalIndex& tix = *ix[size_t(p)];
    for (uint32_t g = pg.sd_begin; g < pg.sd_end; ++g) {
      const TermGroup& t = terms[size_t(p)][g];
      const float* in[4];
      float* out[4];
      for (int l = 0; l < 4; ++l) {
        in[l] = row(t.in[l]);
        out[l] = row(t.out[l]);
      }
      if (raked) {
        showdown_scan_raked<4>(tix, ub, in, t.pay, t.rk, out);
      } else {
        showdown_scan<4>(tix, ub, in, t.pay, out);
      }
    }
    for (uint32_t g = pg.fd_begin; g < pg.fd_end; ++g) {
      const TermGroup& t = terms[size_t(p)][g];
      const float* in[4];
      float* out[4];
      for (int l = 0; l < 4; ++l) {
        in[l] = row(t.in[l]);
        out[l] = row(t.out[l]);
      }
      fold_scan<4>(tix, ub, in, t.pay, out);
    }
    // 4. Bottom-up.
    for (uint32_t d = pg.dec_end; d-- > pg.dec_begin;) {
      const DecOp& op = D[d];
      float* O = row(op.out_row);
      if (op.opp) {
        for (uint32_t i = 0; i < nt; ++i) {
          float o = row(C[2 * op.child + 1])[i];
          for (uint32_t a = 1; a < op.k; ++a) o = o + row(C[2 * (op.child + a) + 1])[i];
          O[i] = o;
        }
        continue;
      }
      if (prm.mode == kRiverBestResponse) {  // CpuSolver: O = (O > C).select(O, C) in action order
        for (uint32_t i = 0; i < nt; ++i) {
          float o = row(C[2 * op.child + 1])[i];
          for (uint32_t a = 1; a < op.k; ++a) {
            const float c = row(C[2 * (op.child + a) + 1])[i];
            o = o > c ? o : c;
          }
          O[i] = o;
        }
        continue;
      }
      if (prm.mode == kRiverAverage && op.ast) {
        for (uint32_t i = 0; i < nt; ++i) {
          float x[kMaxActions];
          const float Dn = compact_row(op, i, x);
          float o = 0.0f;
          for (uint32_t a = 0; a < op.k; ++a) {
            const float c = row(C[2 * (op.child + a) + 1])[i];
            o = a == 0 ? x[a] / Dn * c : o + x[a] / Dn * c;
          }
          O[i] = o;
        }
        continue;
      }
      if (prm.mode == kRiverAverage) {  // CpuSolver's trav_k<Train = false> on the cumulative strategy
        const float* Cm = reinterpret_cast<const float*>(strat_base + op.cum_off + size_t(slot) * op.bs);
        for (uint32_t i = 0; i < nt; ++i) {
          float Dn = 0.0f;
          for (uint32_t a = 0; a < op.k; ++a) Dn = a == 0 ? Cm[a * op.st + i] : Dn + Cm[a * op.st + i];
          const bool z = std::bit_cast<uint32_t>(Dn) == 0u;
          float o = 0.0f;
          for (uint32_t a = 0; a < op.k; ++a) {
            const float s = z ? op.u : Cm[a * op.st + i] / Dn;
            const float c = row(C[2 * (op.child + a) + 1])[i];
            o = a == 0 ? s * c : o + s * c;
          }
          O[i] = o;
        }
        continue;
      }
      float* R = reinterpret_cast<float*>(strat_base + op.reg_off + size_t(slot) * op.bs);
      float* Cm = reinterpret_cast<float*>(strat_base + op.cum_off + size_t(slot) * op.bs);
      auto* Cu = reinterpret_cast<uint16_t*>(strat_base + op.cum_off + size_t(slot) * op.average_bytes());
      const bool f32_cum = prm.keep != kCumSkip && !op.ast;
      const bool u16_cum = prm.keep != kCumSkip && op.ast;
      for (uint32_t i = 0; i < nt; ++i) {
        float s0[kMaxActions];  // u16_cum: this iteration's strategy
        float Dn = 0.0f;
        for (uint32_t a = 0; a < op.k; ++a) {
          const float x = pos(R[a * op.st + i]);
          Dn = a == 0 ? x : Dn + x;
        }
        const bool z = std::bit_cast<uint32_t>(Dn) == 0u;
        float o = 0.0f;
        for (uint32_t a = 0; a < op.k; ++a) {
          const float s = z ? op.u : pos(R[a * op.st + i]) / Dn;
          const float c = row(C[2 * (op.child + a) + 1])[i];
          o = a == 0 ? s * c : o + s * c;
        }
        O[i] = o;
        for (uint32_t a = 0; a < op.k; ++a) {
          const float r = R[a * op.st + i];
          const float s = z ? op.u : pos(r) / Dn;
          const float c = row(C[2 * (op.child + a) + 1])[i];
          if (u16_cum) s0[a] = s;
          if (f32_cum) {
            const float cv = Cm[a * op.st + i];
            Cm[a * op.st + i] = prm.gamma != 0.f ? cv * prm.gamma + s : s;
          }
          R[a * op.st + i] = (r * (std::signbit(r) ? prm.beta : prm.alpha) + c) - o;
        }
        if (u16_cum) {
          float N = 0.0f, next[kMaxActions];
          for (uint32_t a = 0; a < op.k; ++a) {
            next[a] = pos(R[a * op.st + i]);
            N = a == 0 ? next[a] : N + next[a];
          }
          const bool zn = std::bit_cast<uint32_t>(N) == 0u;
          for (uint32_t a = 0; a + 1 < op.k; ++a) {
            uint16_t& cv = Cu[a * op.ast + i];
            float v = float(cv) * prm.avg_keep + s0[a] * prm.avg_add;
            if (prm.keep == kCumPair) v = v + (zn ? op.u : next[a] / N) * prm.avg_add_next;
            cv = uint16_t(int32_t(v + 0.5f));
          }
        } else if (prm.keep == kCumPair) {  // the next iteration's strategy, from the regrets just written
          float N = 0.0f;
          for (uint32_t a = 0; a < op.k; ++a) N = a == 0 ? pos(R[a * op.st + i]) : N + pos(R[a * op.st + i]);
          const bool zn = std::bit_cast<uint32_t>(N) == 0u;
          for (uint32_t a = 0; a < op.k; ++a) {
            const float s = zn ? op.u : pos(R[a * op.st + i]) / N;
            float& cv = Cm[a * op.st + i];
            cv = prm.gamma_next != 0.f ? cv * prm.gamma_next + s : s;
          }
        }
      }
    }
    // 5. Root cfv out.
    float* dst = (Resident ? out_dev : out_host).f() + size_t(item) * prm.out_stride;
    std::memcpy(dst, row(pg.out_row), size_t(nt) * sizeof(float));
  }

  // Copies the segments of `halves` between the host arena and the packed storage; returns the bytes.
  size_t copy_halves(unsigned halves, bool to_host) {
    size_t bytes = 0;
    for (const ShardSegment& g : lay.segments) {
      if (!(g.half & halves)) continue;
      if (to_host) {
        std::memcpy(host + g.arena_off, dev_strat.p + g.dev_off, g.bytes);
      } else {
        std::memcpy(dev_strat.p + g.dev_off, host + g.arena_off, g.bytes);
      }
      bytes += g.bytes;
    }
    return bytes;
  }
  void poison_host_shards() {  // the device owns the shards from now on: NaN in the host's current halves
    for (const ShardSegment& g : lay.segments) {
      if (!(g.half & host_has)) continue;
      std::memset(host + g.arena_off, 0xFF, g.bytes);
    }
    for (const ByteRange& r : host_rows) std::memset(host + r.offset, 0xFF, r.bytes);
    host_rows.clear();
    host_has = 0;
  }
};

template <bool Resident>
BasicHostDevice<Resident>::BasicHostDevice(CompletionLog& log) : impl_(std::make_unique<Impl>(log)) {}

template <bool Resident>
BasicHostDevice<Resident>::~BasicHostDevice() = default;

template <bool Resident>
DeviceLimits BasicHostDevice<Resident>::limits() const {
  return {32768, Resident, impl_->memory_available};
}

template <bool Resident>
int BasicHostDevice<Resident>::load_kernel(int lanes, bool raked) {
  impl_->lanes = lanes;
  impl_->raked = raked;
  return 1024;
}

template <bool Resident>
void BasicHostDevice<Resident>::allocate_shards(Arena& arena, const ShardMap& shards) {
  Impl& m = *impl_;
  m.host = arena.data();
  m.arena_size = arena.size();
  m.shards = shards;  // Resident: copied into the packed storage by upload_tables (the layout needs the tables)
}

template <bool Resident>
void BasicHostDevice<Resident>::upload_tables(const RiverTables& T) {
  Impl& m = *impl_;
  m.progs = T.progs;
  m.decs = T.decs;
  m.child_rows = T.child_rows;
  m.terms = T.terms;
  m.ix = T.terminals;
  m.board_index = T.board_index;
  m.items = T.items;
  for (int p = 0; p < 2; ++p)
    m.table_bytes += m.progs[size_t(p)].size() * sizeof(SubtreeProg) + m.decs[size_t(p)].size() * sizeof(DecOp) +
                     m.child_rows[size_t(p)].size() * sizeof(uint32_t) + m.terms[size_t(p)].size() * sizeof(TermGroup);
  m.table_bytes += m.board_index.size() * sizeof(uint16_t) + m.items.size() * sizeof(RiverItem);
  m.active.reserve(T.max_active);
  m.table_bytes += T.max_active * sizeof(ActiveItem);
  m.out_stride = T.out_stride;
  m.ws_floats = T.ws_floats;
  m.parts = T.parts;
  const size_t out_bytes = m.items.size() * size_t(m.out_stride) * sizeof(float);
  m.out_host = Buffer(out_bytes);
  if constexpr (Resident) m.out_dev = Buffer(out_bytes);
  m.ws = Buffer(size_t(m.ws_floats) * sizeof(float));  // one threadgroup; the zero rows stay zero
  m.targets.assign(size_t(m.parts), 0);
  if constexpr (Resident) {
    if (DeviceMemoryLedger::process().take_allocation_failure())
      throw std::runtime_error("HybridSolver (host): test-induced device allocation failure");
    m.lay = make_resident_layout(T, m.shards);
    m.dev_strat = Buffer(m.lay.strat_bytes);
    std::memset(m.dev_strat.p, 0xFF, m.dev_strat.n);  // NaN until copied
    for (const ShardSegment& g : m.lay.segments) std::memcpy(m.dev_strat.p + g.dev_off, m.host + g.arena_off, g.bytes);
    for (int p = 0; p < 2; ++p) {
      m.dev_reach[size_t(p)] = Buffer(m.lay.reach_bytes[size_t(p)]);
      std::memset(m.dev_reach[size_t(p)].p, 0xFF, m.dev_reach[size_t(p)].n);
    }
    m.reach_scratch.reserve(m.lay.max_reach_rows());
  }
  // The completion thread at the process's base priority whatever the solve's class: it mostly sleeps, and a
  // solve raised from Background to Max must not keep a feeder at nice 19 (Linux; thread_pool.hpp).
  m.worker = start_thread_at_base_priority([&m] { m.run(); });
  if constexpr (Resident) {
    m.counted = buffer_bytes();
    DeviceMemoryLedger::process().allocated(m.counted);
    m.gate.unlock();  // allocations done: the next device's setup may read the free memory
  }
}

template <bool Resident>
double BasicHostDevice<Resident>::submit(int part, int p, const RiverParams& prm, std::span<const ByteRange> reach) {
  Impl& m = *impl_;
  if constexpr (Resident) {
    // A training part takes the shards over (the host's copies are stale from now on); an evaluation part only
    // reads the cumulative strategies, so the host's copies stay valid.
    if ((m.host_has || !m.host_rows.empty()) && prm.mode == kRiverTrain) m.poison_host_shards();
    // "Host to device", before the part is queued: the part's reach rows that `reach` covers (others stay NaN).
    uint32_t t0 = 0, t1 = 0;
    size_t uncovered = 0;
    m.lay.reach_rows(p, prm.item_begin, prm.item_end, prm.n_opp, reach, m.reach_scratch, t0, t1, uncovered,
                     prm.active ? m.active.data() : nullptr);
    for (const ReachRow& r : m.reach_scratch)
      std::memcpy(m.dev_reach[size_t(p)].p + r.dev_off, m.host + r.arena_off, r.bytes);
  }
  const double commit = seconds_now();
  {
    std::lock_guard<std::mutex> lock(m.mu);
    m.targets[size_t(part)] = ++m.seq;
    m.queue.push_back({part, p, prm});
  }
  m.cv.notify_one();
  return commit;
}

template <bool Resident>
void BasicHostDevice<Resident>::set_active_items(std::span<const ActiveItem> list) {
  Impl& m = *impl_;
  if (list.size() > m.active.capacity())
    throw std::logic_error("HybridSolver (host): the active list exceeds RiverTables::max_active");
  std::lock_guard<std::mutex> lock(m.mu);  // the worker reads it after a later submit (under the same mutex)
  m.active.assign(list.begin(), list.end());
}

template <bool Resident>
bool BasicHostDevice<Resident>::poll(int part) const {
  return impl_->signaled.load(std::memory_order_acquire) >= impl_->targets[size_t(part)];
}

template <bool Resident>
const float* BasicHostDevice<Resident>::out_rows() const {
  return impl_->out_host.f();
}

template <bool Resident>
void BasicHostDevice<Resident>::sync_shards_to_host(ShardHalves halves) {
  shard_syncs_to_host.fetch_add(1);
  Impl& m = *impl_;
  if constexpr (Resident) {
    shard_bytes_to_host.fetch_add(int64_t(m.copy_halves(halves, true)));
    m.host_has |= halves;
  }
}

template <bool Resident>
void BasicHostDevice<Resident>::sync_shards_to_device(ShardHalves halves) {
  shard_syncs_to_device.fetch_add(1);
  Impl& m = *impl_;
  if constexpr (Resident) shard_bytes_to_device.fetch_add(int64_t(m.copy_halves(halves, false)));
}

template <bool Resident>
void BasicHostDevice<Resident>::sync_rows_to_host(std::span<const ByteRange> rows) {
  row_syncs_to_host.fetch_add(1);
  rows_to_host.fetch_add(int64_t(rows.size()));
  if constexpr (Resident) {
    Impl& m = *impl_;
    size_t bytes = 0;
    for (const ByteRange& r : rows) {
      const ShardSegment* g = m.lay.segment_of(r.offset, r.bytes);
      if (!g) throw std::logic_error("HybridSolver (host): a synced row is not in the shards");
      std::memcpy(m.host + r.offset, m.dev_strat.p + g->dev_off + (r.offset - g->arena_off), r.bytes);
      m.host_rows.push_back(r);
      bytes += r.bytes;
    }
    row_bytes_to_host.fetch_add(int64_t(bytes));
  }
}

template <bool Resident>
size_t BasicHostDevice<Resident>::buffer_bytes() const {
  const Impl& m = *impl_;
  return m.table_bytes + m.out_host.n + m.out_dev.n + m.ws.n +
         (Resident ? m.lay.strat_bytes + m.lay.reach_bytes[0] + m.lay.reach_bytes[1] + m.locked_bytes : 0);
}

template <bool Resident>
void BasicHostDevice<Resident>::set_locked_rows(std::span<const ByteRange> rows, std::span<const float> values,
                                                size_t budget) {
  if constexpr (Resident) {
    Impl& m = *impl_;
    // Built aside and swapped in (strong guarantee), as CudaDevice.
    std::vector<std::pair<size_t, size_t>> locked;
    std::vector<std::byte> locked_vals;
    // Arena offset -> packed storage through the segments (each row lies inside one segment: one board of one
    // node's half).
    size_t v = 0;
    for (const ByteRange& r : rows) {
      const ShardSegment* g = m.lay.segment_of(r.offset, r.bytes);
      if (!g || r.bytes % sizeof(float) || v + r.bytes / sizeof(float) > values.size())
        throw std::logic_error("HybridSolver (host): a locked row is not in the shards");
      locked.push_back({g->dev_off + (r.offset - g->arena_off), r.bytes});
      const std::byte* src = reinterpret_cast<const std::byte*>(values.data() + v);
      locked_vals.insert(locked_vals.end(), src, src + r.bytes);
      v += r.bytes / sizeof(float);
    }
    if (v != values.size()) throw std::logic_error("HybridSolver (host): locked values do not match the rows");
    // The modelled device memory: CudaDevice's table (3 x u64 per row) and values.
    const size_t old = m.locked_bytes;
    const size_t need = rows.empty() ? 0 : rows.size() * 3 * sizeof(uint64_t) + locked_vals.size();
    const size_t base = buffer_bytes() - old;
    if (need > 0) {
      if (budget && base + need > budget)
        throw DeviceOutOfMemory("HybridSolver (host): the locked rows need " + std::to_string(need) +
                                " bytes of device memory; the budget has " +
                                std::to_string(budget > base ? budget - base : 0) + " left");
      if (DeviceMemoryLedger::process().take_allocation_failure())
        throw DeviceOutOfMemory("HybridSolver (host): test-induced device allocation failure (locked rows)");
    }
    m.locked.swap(locked);
    m.locked_vals.swap(locked_vals);
    m.locked_bytes = need;
    if (need > old) DeviceMemoryLedger::process().allocated(need - old);
    else if (old > need) DeviceMemoryLedger::process().freed(old - need);
    m.counted = m.counted + need - old;
    apply_locked_rows();
  } else {
    (void)rows;
    (void)values;
    (void)budget;
  }
}

template <bool Resident>
void BasicHostDevice<Resident>::apply_locked_rows() {
  if constexpr (Resident) {
    Impl& m = *impl_;
    if (m.locked.empty()) return;
    locked_row_applies.fetch_add(1);
    size_t v = 0;
    for (const auto& [off, bytes] : m.locked) {
      std::memcpy(m.dev_strat.p + off, m.locked_vals.data() + v, bytes);
      v += bytes;
    }
  }
}

template class BasicHostDevice<false>;
template class BasicHostDevice<true>;
template class HybridSolver<BasicHostDevice<false>>;
template class HybridSolver<BasicHostDevice<true>>;

}  // namespace gs::hybrid
