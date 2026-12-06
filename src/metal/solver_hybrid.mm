#include "gpusolver/solver_hybrid.hpp"

#import <Metal/Metal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "core/cpu_engine.hpp"
#include "metal/context.h"
#include "metal/terminal_pipeline.h"  // host_time_seconds()

namespace gs {

namespace metal {

// Must match the structs in shaders/river_solve.metal.
struct RiverParams {
  uint32_t n_trav = 0, n_opp = 0;
  uint32_t ss = 0;
  uint32_t concat_stride = 0;
  uint32_t item_begin = 0, item_end = 0;
  uint32_t out_stride = 0;
  uint32_t ws_floats = 0;
  float alpha = 0, beta = 0, gamma = 0;
  uint32_t keep = 0;
  float root_scale = 0;
  uint32_t pad0 = 0, pad1 = 0, pad2 = 0;
};
struct SubtreeProg {
  uint32_t dec_begin = 0, dec_end = 0;
  uint32_t sd_begin = 0, sd_end = 0;
  uint32_t fd_begin = 0, fd_end = 0;
  uint32_t root_row = 0, out_row = 0;
  uint64_t parent_off = 0, parent_bs = 0;
};
struct DecOp {
  uint32_t opp = 0, k = 0, reach_row = 0, out_row = 0, child = 0, st = 0;
  float u = 0;
  uint32_t pad = 0;
  uint64_t reg_off = 0, cum_off = 0, bs = 0;
};
struct TermGroup {
  uint32_t in[4] = {};
  uint32_t out[4] = {};
  float pay[4] = {};
  float rk[4] = {};  // raked showdowns: SpotData::rake_pay (0 otherwise)
};
static_assert(sizeof(RiverParams) == 64);
static_assert(sizeof(SubtreeProg) == 48);
static_assert(sizeof(DecOp) == 56);
static_assert(sizeof(TermGroup) == 64);

}  // namespace metal

namespace {

constexpr MTLResourceOptions kBufferOptions = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
constexpr size_t kCounterSpacing = 256;  // bytes between per-part claim counters
constexpr int kTimingRing = 16;          // timings kept per part (by traversal ordinal)
constexpr int64_t kScheduleWaitNs = 2'000'000;  // submit(): longest wait for the buffers to be scheduled

int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

CpuSolverOptions engine_options(const HybridSolverOptions& o) {
  CpuSolverOptions c;
  c.use_isomorphism = o.use_isomorphism;
  c.dcfr = o.dcfr;
  c.num_threads = o.num_threads;
  c.qos = o.qos;
  c.batch_rows = o.batch_rows;
  c.river_segments = o.river_segments;
  return c;
}

}  // namespace

struct HybridSolver::Impl final : detail::RiverOffload {
  HybridSolverOptions opts;
  detail::CpuEngine eng;

  // ---- GPU (only when the offload is enabled) ----
  std::unique_ptr<metal::Context> ctx;
  id<MTLCommandQueue> queue = nil;
  id<MTLComputePipelineState> pso = nil;
  id<MTLBuffer> arena_buf = nil;
  std::array<id<MTLBuffer>, 2> progs{}, decs{}, childs{}, terms{};
  std::array<id<MTLBuffer>, 2> t_order{}, t_seg{}, t_lookups{}, t_same{};
  id<MTLBuffer> board_index = nil, items = nil, out = nil, ws = nil, counters = nil;
  id<MTLSharedEvent> event = nil;
  std::vector<MTLCommandBufferHandler> handlers;  // one per part, created once
  size_t gpu_bytes = 0;
  int lanes = 4, threads = 256, n_tg = 128, parts = 1;
  uint32_t out_stride = 0, ws_floats = 0;
  size_t ws_part_bytes = 0;
  std::array<uint32_t, 2> concat_stride{};
  std::array<NSUInteger, 2> tg_mem{};

  // Submission state. targets[k]: event value that completes part k of the current traversal (written by
  // the submitting participant before the team level ends, read after it by any participant).
  uint64_t seq = 0;
  std::vector<uint64_t> targets;
  id<MTLCommandBuffer> last_cb = nil;  // last buffer of the current traversal, until settle()
  std::atomic<uint64_t> submitted{0}, handled{0};
  std::atomic<bool> failed{false};
  // Timings per part and traversal ordinal (ring): host commit time, GPU start and end (handlers write
  // start / end, then publish them by incrementing part_handled[part]).
  struct PartTiming {
    double commit = 0, start = 0, end = 0;
  };
  std::vector<std::array<PartTiming, kTimingRing>> timing;  // [part][ordinal % ring]
  uint64_t traversal_seq = 0;                               // GPU traversals submitted
  std::unique_ptr<std::atomic<uint64_t>[]> part_handled;    // [part] handlers run so far

  // Statistics. Handlers run on Metal's threads (atomics); per-traversal timings are folded in by
  // fold_timings() (submitting participant, or stats() between iterate calls).
  std::atomic<int64_t> gpu_exec_ns{0}, cbs{0};
  std::atomic<int64_t> wait_ns{0};
  mutable uint64_t folded = 0;  // traversals whose timings are folded in
  mutable int64_t gpu_busy_ns = 0, start_lat_sum_ns = 0, start_lat_max_ns = 0;
  int64_t submit_ns = 0;
  detail::CpuEngine::WorkerStats base_cpu{};  // engine counters at the last reset
  int64_t base_wall = 0, base_trav = 0;

  Impl(const ActionTree& t, std::vector<Card> board, std::array<PrivateHands, 2> hands, HybridSolverOptions o)
      : opts(o), eng(t, std::move(board), std::move(hands), engine_options(o), "HybridSolver") {
    const double f = opts.gpu_fraction < 0 ? kDefaultGpuFraction : opts.gpu_fraction;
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
    eng.enable_offload(this, f, opts.gpu_parts ? opts.gpu_parts : 4);
    if (eng.offload) setup_gpu();
  }

  ~Impl() override {
    // Handlers capture `this`: wait until every committed command buffer's handler has run.
    const uint64_t n = submitted.load(std::memory_order_acquire);
    while (handled.load(std::memory_order_acquire) < n) std::this_thread::yield();
  }

  void setup_gpu();
  void build_program(int p, std::vector<metal::SubtreeProg>& progs_out, std::vector<metal::DecOp>& decs_out,
                     std::vector<uint32_t>& child_out, std::vector<metal::TermGroup>& terms_out,
                     uint32_t& max_rows) const;

  // ---- RiverOffload ----
  void submit(int p) override;
  void settle() override;
  void wait_part(int part) override;
  const float* item_row(size_t item) const override {
    return static_cast<const float*>(out.contents) + item * out_stride;
  }

  // Folds the timings of every traversal whose handlers have all run; with `wait`, first waits for those
  // of the traversals before `until`.
  void fold_timings(uint64_t until, bool wait) const;
  HybridStats stats() const;
};

// ---------------------------------------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------------------------------------

void HybridSolver::Impl::build_program(int p, std::vector<metal::SubtreeProg>& P, std::vector<metal::DecOp>& D,
                                       std::vector<uint32_t>& C, std::vector<metal::TermGroup>& TG,
                                       uint32_t& max_rows) const {
  const ActionTree& tree = *eng.tree;
  const size_t n_nodes = tree.size();
  std::vector<uint32_t> own(n_nodes, UINT32_MAX), owner(n_nodes, UINT32_MAX), cfv(n_nodes, UINT32_MAX);
  std::vector<uint32_t> nodes, stack;
  for (int r = 0; r < eng.n_roots; ++r) {
    const uint32_t root = eng.all_root_node[size_t(r)];
    const int32_t parent = eng.all_root_parent[size_t(r)];
    if (parent < 0) throw std::logic_error("HybridSolver: river subtree without a parent chance node");
    nodes.clear();
    stack.assign(1, root);
    while (!stack.empty()) {
      const uint32_t n = stack.back();
      stack.pop_back();
      nodes.push_back(n);
      for (uint32_t c : tree.children(n)) stack.push_back(c);
    }
    std::sort(nodes.begin(), nodes.end());
    uint32_t rows = 0;
    for (uint32_t n : nodes) own[n] = rows++;
    // Reach rows: a child of the traverser's own decision node reads its parent's reach row.
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      const bool alias = n != root && tree.node(uint32_t(N.parent)).kind == NodeKind::kDecision &&
                         tree.node(uint32_t(N.parent)).player == p;
      owner[n] = alias ? owner[uint32_t(N.parent)] : own[n];
    }
    // cfv rows: a fold (or, with rake, a showdown) whose reach is in its own row gets a second row (those steps
    // read the reach of the same combo while writing, so they never run in place); everything else is in its
    // own row.
    const bool raked = eng.spot.raked;
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      const bool reads_same = N.kind == NodeKind::kFold || (raked && N.kind == NodeKind::kShowdown);
      cfv[n] = reads_same && owner[n] == own[n] ? rows++ : own[n];
    }
    const uint32_t zero = rows, junk = rows + 1;
    max_rows = std::max(max_rows, rows + 2);

    metal::SubtreeProg pg;
    pg.root_row = own[root];
    pg.out_row = cfv[root];
    const uint32_t po = eng.owner[size_t(p)][uint32_t(parent)];
    pg.parent_off = eng.scr_off[po];
    pg.parent_bs = eng.scr_bs[po];
    pg.dec_begin = uint32_t(D.size());
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      if (N.kind != NodeKind::kDecision) continue;
      metal::DecOp op;
      op.opp = N.player != p;
      op.k = uint32_t(N.num_children);
      op.reach_row = owner[n];
      op.out_row = own[n];
      op.child = uint32_t(C.size() / 2);
      op.st = uint32_t(eng.layout.strategy_stride(N.player));
      op.u = 1.0f / float(N.num_children);
      op.reg_off = eng.reg_off[n];
      op.cum_off = eng.cum_off[n];
      op.bs = eng.strat_bs[n];
      for (uint32_t c : tree.children(n)) {
        C.push_back(own[c]);
        C.push_back(cfv[c]);
      }
      D.push_back(op);
    }
    pg.dec_end = uint32_t(D.size());
    for (int kind = 0; kind < 2; ++kind) {
      const NodeKind nk = kind == 0 ? NodeKind::kShowdown : NodeKind::kFold;
      (kind == 0 ? pg.sd_begin : pg.fd_begin) = uint32_t(TG.size());
      std::vector<uint32_t> mine;
      for (uint32_t n : nodes)
        if (tree.node(n).kind == nk) mine.push_back(n);
      for (size_t i = 0; i < mine.size(); i += size_t(lanes)) {
        metal::TermGroup g;
        for (int l = 0; l < 4; ++l) {
          const bool real = l < lanes && i + size_t(l) < mine.size();
          const uint32_t n = real ? mine[i + size_t(l)] : 0;
          g.in[l] = real ? owner[n] : zero;
          g.out[l] = real ? cfv[n] : junk;
          g.pay[l] = real ? eng.spot.payoff[size_t(p)][n] : 0.f;
          g.rk[l] = real && raked && nk == NodeKind::kShowdown ? eng.spot.rake_pay[n] : 0.f;
          if (real && (nk == NodeKind::kFold || raked) && g.in[l] == g.out[l])
            throw std::logic_error("HybridSolver: terminal row aliasing");
        }
        TG.push_back(g);
      }
      (kind == 0 ? pg.sd_end : pg.fd_end) = uint32_t(TG.size());
    }
    P.push_back(pg);
  }
}

void HybridSolver::Impl::setup_gpu() {
  ctx = std::make_unique<metal::Context>();
  id<MTLDevice> dev = ctx->device();
  queue = [dev newCommandQueue];
  if (!queue) throw std::runtime_error("HybridSolver: newCommandQueue failed");

  // Lanes: the threadgroup prefix array holds concat_stride + 1 entries of `lanes` floats (plus ~1.5 KB of
  // fixed threadgroup arrays). Automatic: the most lanes that fit (4 for ranges up to ~650 combos on a
  // 32 KB device, then 2, then 1).
  auto tg_bytes = [&](int p, int l) {
    return (NSUInteger(eng.rix[size_t(p)].concat_stride() + 1) * NSUInteger(l) * sizeof(float) + 15) / 16 * 16;
  };
  auto fits = [&](int l) {
    return tg_bytes(0, l) + 4096 <= dev.maxThreadgroupMemoryLength &&
           tg_bytes(1, l) + 4096 <= dev.maxThreadgroupMemoryLength;
  };
  if (lanes == 0) lanes = fits(4) ? 4 : fits(2) ? 2 : 1;
  if (!fits(lanes))
    throw std::runtime_error("HybridSolver: threadgroup memory exceeds the device limit (use fewer gpu_lanes)");
  // Raked spots use the kernel variant with raked showdowns (docs/design/rake.md).
  pso = ctx->pipeline((eng.spot.raked ? "river_train_rk_l" : "river_train_l") + std::to_string(lanes));
  if (NSUInteger(threads) > pso.maxTotalThreadsPerThreadgroup)
    throw std::invalid_argument("HybridSolver: gpu_threads exceeds the kernel's limit (" +
                                std::to_string(pso.maxTotalThreadsPerThreadgroup) + ")");

  // The whole arena, zero-copy: the kernel reads turn chance reach rows and reads / writes river regrets and
  // cumulative strategies in place.
  Arena& A = eng.arena;
  if (A.size() > dev.maxBufferLength)
    throw std::runtime_error("HybridSolver: arena (" + std::to_string(A.size()) +
                             " bytes) exceeds the device's maxBufferLength");
  arena_buf = [dev newBufferWithBytesNoCopy:A.data() length:A.size() options:kBufferOptions deallocator:nil];
  if (!arena_buf) throw std::runtime_error("HybridSolver: newBufferWithBytesNoCopy failed");

  auto upload = [&](const void* data, size_t bytes) {
    id<MTLBuffer> b = bytes ? [dev newBufferWithBytes:data length:bytes options:kBufferOptions]
                            : [dev newBufferWithLength:16 options:kBufferOptions];
    if (!b) throw std::runtime_error("HybridSolver: buffer allocation failed");
    gpu_bytes += b.length;
    return b;
  };
  auto zeroed = [&](size_t bytes) {
    id<MTLBuffer> b = [dev newBufferWithLength:std::max<size_t>(bytes, 16) options:kBufferOptions];
    if (!b) throw std::runtime_error("HybridSolver: buffer allocation failed");
    std::memset(b.contents, 0, b.length);
    gpu_bytes += b.length;
    return b;
  };

  // Programs per traverser.
  uint32_t max_rows = 0;
  for (int p = 0; p < 2; ++p) {
    std::vector<metal::SubtreeProg> P;
    std::vector<metal::DecOp> D;
    std::vector<uint32_t> C;
    std::vector<metal::TermGroup> TG;
    build_program(p, P, D, C, TG, max_rows);
    progs[p] = upload(P.data(), P.size() * sizeof(P[0]));
    decs[p] = upload(D.data(), D.size() * sizeof(D[0]));
    childs[p] = upload(C.data(), C.size() * sizeof(C[0]));
    terms[p] = upload(TG.data(), TG.size() * sizeof(TG[0]));
  }
  for (const TreeNode& N : eng.tree->nodes())
    if (N.kind == NodeKind::kDecision && N.street == Street::kRiver && N.num_children > kMaxActions)
      throw std::logic_error("HybridSolver: too many actions");

  // Terminal tables (the engine's, over the unique river boards) and the river board -> table board map.
  for (int p = 0; p < 2; ++p) {
    const RiverTerminalIndex& ix = eng.rix[size_t(p)];
    t_order[p] = upload(ix.concat_order().data(), ix.concat_order().size() * sizeof(uint16_t));
    t_seg[p] = upload(ix.segments().data(), ix.segments().size() * sizeof(uint16_t));
    t_lookups[p] = upload(ix.lookups().data(), ix.lookups().size() * sizeof(TravLookup));
    t_same[p] = upload(ix.same_hand().data(), ix.same_hand().size() * sizeof(int16_t));
    concat_stride[p] = uint32_t(ix.concat_stride());
    tg_mem[p] = tg_bytes(p, lanes);
  }
  {
    const std::vector<uint16_t> bidx = eng.layout.river_board_index();
    board_index = upload(bidx.data(), bidx.size() * sizeof(uint16_t));
  }

  // Items: (river board, turn board, root) in turn, board, root order.
  const detail::OffloadPlan& op = eng.oplan;
  {
    std::vector<uint32_t> it;
    it.reserve(op.n_items * 4);
    const int nt = eng.layout.num_boards(Street::kTurn);
    for (int t = 0; t < nt; ++t)
      for (int rb = eng.turn_rivers(t).first; rb < op.gpu_end[size_t(t)]; ++rb)
        for (int r = 0; r < eng.n_roots; ++r) it.insert(it.end(), {uint32_t(rb), uint32_t(t), uint32_t(r), 0u});
    items = upload(it.data(), it.size() * sizeof(uint32_t));
  }
  out_stride = uint32_t(round_up(size_t(std::max(eng.nh[0], eng.nh[1])), 16));
  out = zeroed(op.n_items * out_stride * sizeof(float));
  ws_floats = max_rows * uint32_t(eng.ss);
  parts = int(op.part_begin.size()) - 1;
  // One workspace per (part, threadgroup): the parts' command buffers do not depend on each other (untracked
  // buffers), so the GPU may run them concurrently. The zero rows must stay zero: never written.
  ws_part_bytes = round_up(size_t(n_tg) * ws_floats * sizeof(float), 256);
  ws = zeroed(size_t(parts) * ws_part_bytes);
  counters = zeroed(size_t(parts) * kCounterSpacing);
  event = [dev newSharedEvent];
  if (!event) throw std::runtime_error("HybridSolver: newSharedEvent failed");
  targets.assign(size_t(parts), 0);
  timing.assign(size_t(parts), {});
  part_handled = std::make_unique<std::atomic<uint64_t>[]>(size_t(parts));
  for (int k = 0; k < parts; ++k) {
    Impl* self = this;
    // A part's command buffers complete in submission order (one queue), so the handler's ordinal is the
    // traversal ordinal.
    handlers.push_back(^(id<MTLCommandBuffer> cb) {
      const double start = cb.GPUStartTime, end = cb.GPUEndTime;
      if (cb.status != MTLCommandBufferStatusCompleted) self->failed.store(true, std::memory_order_release);
      std::atomic<uint64_t>& h = self->part_handled[size_t(k)];
      PartTiming& t = self->timing[size_t(k)][h.load(std::memory_order_relaxed) % kTimingRing];
      t.start = start;
      t.end = end;
      self->gpu_exec_ns.fetch_add(int64_t((end - start) * 1e9), std::memory_order_relaxed);
      self->cbs.fetch_add(1, std::memory_order_relaxed);
      h.fetch_add(1, std::memory_order_release);              // publishes t
      self->handled.fetch_add(1, std::memory_order_release);  // last access to `self`
    });
  }
}

// ---------------------------------------------------------------------------------------------------------
// Per traversal
// ---------------------------------------------------------------------------------------------------------

void HybridSolver::Impl::submit(int p) {
  if (failed.load(std::memory_order_acquire))
    throw std::runtime_error("HybridSolver: a GPU command buffer failed; the solver is unusable");
  const int64_t t0 = now_ns();
  // The timing slots of traversal traversal_seq - kTimingRing are reused below.
  fold_timings(traversal_seq + 1 > kTimingRing ? traversal_seq + 1 - kTimingRing : 0, true);
  fold_timings(traversal_seq, false);
  const uint64_t ord = traversal_seq++;
  const detail::OffloadPlan& op = eng.oplan;
  metal::RiverParams prm;
  prm.n_trav = uint32_t(eng.nh[size_t(p)]);
  prm.n_opp = uint32_t(eng.nh[size_t(1 - p)]);
  prm.ss = uint32_t(eng.ss);
  prm.concat_stride = concat_stride[size_t(p)];
  prm.out_stride = out_stride;
  prm.ws_floats = ws_floats;
  prm.alpha = eng.df.alpha;
  prm.beta = eng.df.beta;
  prm.gamma = eng.df.gamma;
  prm.keep = eng.df.gamma != 0.f;
  prm.root_scale = 1.0f / float(kNumCards - 4 - 4);
  auto* cnt = static_cast<std::byte*>(counters.contents);
  @autoreleasepool {
    for (int k = 0; k < parts; ++k) {
      prm.item_begin = uint32_t(op.part_begin[size_t(k)]);
      prm.item_end = uint32_t(op.part_begin[size_t(k) + 1]);
      // The previous use of this counter completed (every part of the previous traversal was waited for).
      std::memset(cnt + size_t(k) * kCounterSpacing, 0, sizeof(uint32_t));
      id<MTLCommandBuffer> cb = [queue commandBufferWithUnretainedReferences];
      id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
      [enc setComputePipelineState:pso];
      [enc setBuffer:arena_buf offset:0 atIndex:0];
      [enc setBuffer:progs[size_t(p)] offset:0 atIndex:1];
      [enc setBuffer:decs[size_t(p)] offset:0 atIndex:2];
      [enc setBuffer:childs[size_t(p)] offset:0 atIndex:3];
      [enc setBuffer:terms[size_t(p)] offset:0 atIndex:4];
      [enc setBuffer:items offset:0 atIndex:5];
      [enc setBuffer:out offset:0 atIndex:6];
      [enc setBuffer:ws offset:size_t(k) * ws_part_bytes atIndex:7];
      [enc setBuffer:counters offset:size_t(k) * kCounterSpacing atIndex:8];
      [enc setBytes:&prm length:sizeof(prm) atIndex:9];
      [enc setBuffer:t_order[size_t(p)] offset:0 atIndex:10];
      [enc setBuffer:t_seg[size_t(p)] offset:0 atIndex:11];
      [enc setBuffer:t_lookups[size_t(p)] offset:0 atIndex:12];
      [enc setBuffer:t_same[size_t(p)] offset:0 atIndex:13];
      [enc setBuffer:board_index offset:0 atIndex:14];
      [enc setThreadgroupMemoryLength:tg_mem[size_t(p)] atIndex:0];
      [enc dispatchThreadgroups:MTLSizeMake(NSUInteger(n_tg), 1, 1)
          threadsPerThreadgroup:MTLSizeMake(NSUInteger(threads), 1, 1)];
      [enc endEncoding];
      targets[size_t(k)] = ++seq;
      [cb encodeSignalEvent:event value:seq];
      [cb addCompletedHandler:handlers[size_t(k)]];
      timing[size_t(k)][ord % kTimingRing].commit = metal::host_time_seconds();
      submitted.fetch_add(1, std::memory_order_release);
      [cb commit];
      last_cb = cb;
    }
  }
  submit_ns += now_ns() - t0;
}

void HybridSolver::Impl::settle() {
  // Metal hands committed buffers to the GPU on its own (user-interactive) thread, which a busy pool
  // starves for milliseconds (threading.md §5.2: commit -> GPU start p99 up to 10 ms with 12 busy workers;
  // ~3.8 ms per traversal on S3 here). Free this core until the last buffer is scheduled (at most
  // kScheduleWaitNs); counted as waiting for the GPU.
  const int64_t t0 = now_ns();
  while (last_cb.status < MTLCommandBufferStatusScheduled && now_ns() - t0 < kScheduleWaitNs)
    std::this_thread::sleep_for(std::chrono::microseconds(20));
  last_cb = nil;
  wait_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
}

void HybridSolver::Impl::wait_part(int part) {
  const uint64_t target = targets[size_t(part)];
  if (event.signaledValue >= target) {
    std::atomic_thread_fence(std::memory_order_acquire);  // the event read is not a C++ atomic
    return;
  }
  const int64_t t0 = now_ns();
  int spins = 0;
  while (event.signaledValue < target) {
    if (failed.load(std::memory_order_acquire))
      throw std::runtime_error("HybridSolver: a GPU command buffer failed; the solver is unusable");
    if (++spins < 64) {
      __builtin_arm_yield();
    } else {
      std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
  }
  std::atomic_thread_fence(std::memory_order_acquire);
  wait_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
}

void HybridSolver::Impl::fold_timings(uint64_t until, bool wait) const {
  for (; folded < until; ++folded) {
    for (int k = 0; k < parts; ++k) {
      const std::atomic<uint64_t>& h = part_handled[size_t(k)];
      if (h.load(std::memory_order_acquire) > folded) continue;
      if (!wait) return;
      while (h.load(std::memory_order_acquire) <= folded) std::this_thread::yield();
    }
    // GPU busy time of the traversal: the union of its parts' execution intervals (parts may overlap).
    std::array<std::pair<double, double>, 64> iv;
    const int n = std::min(parts, int(iv.size()));
    for (int k = 0; k < n; ++k) {
      const PartTiming& t = timing[size_t(k)][folded % kTimingRing];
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
    const int64_t lat = int64_t((iv[0].first - timing[0][folded % kTimingRing].commit) * 1e9);
    start_lat_sum_ns += lat;
    start_lat_max_ns = std::max(start_lat_max_ns, lat);
  }
}

HybridStats HybridSolver::Impl::stats() const {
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
  s.cpu_wait_s = double(wait_ns.load()) * 1e-9;
  s.gpu_exec_s = double(gpu_exec_ns.load()) * 1e-9;
  s.gpu_busy_s = double(gpu_busy_ns) * 1e-9;
  s.gpu_start_latency_sum_s = double(start_lat_sum_ns) * 1e-9;
  s.gpu_start_latency_max_s = double(start_lat_max_ns) * 1e-9;
  s.command_buffers = cbs.load();
  s.submit_s = double(submit_ns) * 1e-9;
  s.gpu_boards = eng.oplan.gpu_boards;
  s.total_boards = eng.oplan.total_boards;
  return s;
}

// ---------------------------------------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------------------------------------

HybridSolver::HybridSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                           HybridSolverOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(board), std::move(hands), opts)) {}

HybridSolver::~HybridSolver() = default;

int HybridSolver::num_threads() const { return impl_->eng.pool->num_threads(); }
uint32_t HybridSolver::iterations() const { return impl_->eng.iteration; }

void HybridSolver::iterate(int n) { impl_->eng.iterate(n); }
std::array<double, 2> HybridSolver::best_response_values() { return impl_->eng.best_response_values(); }
std::array<double, 2> HybridSolver::current_values() { return impl_->eng.current_values(); }
RootValues HybridSolver::root_values() { return impl_->eng.root_values(); }
void HybridSolver::set_num_threads(int n) { impl_->eng.set_num_threads(n); }
void HybridSolver::set_qos(ThreadQos qos) { impl_->eng.set_qos(qos); }
bool HybridSolver::average_cfv(int player, const CfvSink& sink) {
  impl_->eng.average_cfv(player, sink);
  return true;
}

const ActionTree& HybridSolver::tree() const { return *impl_->eng.tree; }
const TreeLayout& HybridSolver::layout() const { return impl_->eng.layout; }
const std::vector<Hole>& HybridSolver::hands(int p) const { return impl_->eng.spot.hands[p]; }
const std::vector<float>& HybridSolver::initial_weights(int p) const { return impl_->eng.spot.weights[p]; }
double HybridSolver::num_combinations() const { return impl_->eng.spot.num_combinations; }

void HybridSolver::average_strategy(NodeRef at, float* out) const {
  const auto& e = impl_->eng;
  detail::arena_average_strategy(e.layout, e.arena, num_hands(tree().node(at.node).player), at, out);
}
void HybridSolver::current_strategy(NodeRef at, float* out) const {
  const auto& e = impl_->eng;
  detail::arena_current_strategy(e.layout, e.arena, num_hands(tree().node(at.node).player), at, out);
}
void HybridSolver::set_average_strategy(NodeRef at, const float* strategy) {
  auto& e = impl_->eng;
  detail::arena_set_average_strategy(e.layout, e.arena, e.spot, at, strategy);
}

size_t HybridSolver::arena_bytes() const { return impl_->eng.arena.size(); }
size_t HybridSolver::memory_bytes() const { return impl_->eng.memory_bytes() + impl_->gpu_bytes; }

const Arena& HybridSolver::arena() const { return impl_->eng.arena; }
bool HybridSolver::gpu_enabled() const { return impl_->eng.offload != nullptr; }
double HybridSolver::gpu_fraction() const {
  const auto& op = impl_->eng.oplan;
  return op.total_boards ? double(op.gpu_boards) / double(op.total_boards) : 0.0;
}
int HybridSolver::gpu_lanes() const { return impl_->eng.offload ? impl_->lanes : 0; }
HybridStats HybridSolver::stats() const { return impl_->stats(); }
void HybridSolver::reset_stats() {
  Impl& m = *impl_;
  m.base_cpu = {};
  for (const auto& w : m.eng.wstats) {
    m.base_cpu.river_ns += w.river_ns;
    m.base_cpu.offload_ns += w.offload_ns;
  }
  m.base_wall = m.eng.river_wall_ns;
  m.base_trav = m.eng.offload_traversals;
  m.wait_ns = 0;
  if (m.eng.offload) m.fold_timings(m.traversal_seq, true);
  m.gpu_exec_ns = 0;
  m.gpu_busy_ns = 0;
  m.start_lat_sum_ns = 0;
  m.start_lat_max_ns = 0;
  m.cbs = 0;
  m.submit_ns = 0;
}
size_t HybridSolver::gpu_buffer_bytes() const { return impl_->gpu_bytes; }

}  // namespace gs
