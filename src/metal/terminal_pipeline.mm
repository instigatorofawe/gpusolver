#include "metal/terminal_pipeline.h"

#import <Metal/Metal.h>
#include <mach/mach_time.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/arena.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/tree_layout.hpp"
#include "metal/context.h"
#include "metal/terminal_kernels.h"

namespace gs::metal {

namespace {

constexpr MTLResourceOptions kBufferOptions =
    MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
constexpr size_t kParamsAlign = 256;  // offset alignment for `constant` buffer bindings (safe on every GPU)
constexpr int kKinds = 2;             // 0 = fold, 1 = showdown

int kind_index(NodeKind k) { return k == NodeKind::kFold ? 0 : 1; }
unsigned kind_bit(int k) { return k == 0 ? kFoldTerminals : kShowdownTerminals; }

void require(bool ok, const std::string& what) {
  if (!ok) throw std::invalid_argument("TerminalPipeline: " + what);
}

inline void cpu_relax() { __builtin_arm_yield(); }

}  // namespace

double host_time_seconds() {
  static const double tick = [] {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return double(tb.numer) / double(tb.denom) * 1e-9;
  }();
  return double(mach_absolute_time()) * tick;
}

struct TerminalPipeline::Impl {
  // One in-flight submission. Reused round-robin (seq % max_in_flight) once its previous submission's
  // completed handler has run, so `done` and the event value are monotonic per slot.
  struct Slot {
    std::atomic<uint64_t> done{0};    // last seq whose completed handler stored its results
    std::atomic<uint64_t> exited{0};  // last seq whose completed handler no longer touches the slot
    uint64_t seq = 0;                 // last seq submitted on this slot
    int chunk = -1;
    unsigned kinds = 0;  // kinds the last submission actually evaluates (0: none, never conflicts)
    SubmissionTiming timing;
    id<MTLSharedEvent> event = nil;         // signaled with seq at the end of the command buffer
    MTLCommandBufferHandler handler = nil;  // created once: Block_copy of a heap block is a retain
  };

  struct Direction {  // static tables for one traverser
    id<MTLBuffer> order = nil, seg = nil, lookups = nil, same = nil;
    uint32_t n_trav = 0, n_opp = 0, concat_stride = 0;
    NSUInteger showdown_tg_mem = 0;
  };

  const TreeLayout& L;
  TerminalPipelineOptions opts;
  id<MTLDevice> dev = nil;
  id<MTLCommandQueue> queue = nil;
  id<MTLBuffer> scratch = nil;
  size_t scratch_base = 0;  // arena offset of the scratch region
  std::array<Direction, 2> dir;
  id<MTLBuffer> board_index = nil;
  id<MTLBuffer> payoff[kKinds][2] = {};
  id<MTLBuffer> params = nil;  // [traverser][chunk][kind], kParamsAlign apart
  id<MTLComputePipelineState> pso[kKinds] = {};
  int lanes[kKinds] = {}, threads[kKinds] = {};
  std::vector<std::array<const TerminalBatch*, kKinds>> batches;  // [chunk][kind]
  int num_chunks = 0;
  int ring = 0;  // > 0 if river scratch is pooled
  size_t table_bytes = 0;

  // kIndirect: commands [(traverser * num_chunks + chunk) * 2 + kind]; resources to declare per encoder.
  id<MTLIndirectCommandBuffer> icb = nil;
  std::vector<__unsafe_unretained id<MTLResource>> read_resources;  // owned by the members above

  int K = 0;
  std::unique_ptr<Slot[]> slots;
  uint64_t next_seq = 1;
  // First seq whose command buffer did not complete (0: none). A GPU failure is fatal for the pipeline.
  std::atomic<uint64_t> failed_seq{0};

  Impl(Context& ctx, const TreeLayout& layout, Arena& arena, const TerminalPipelineOptions& o,
       std::array<const RiverTerminalIndex*, 2> tables);

  size_t params_offset(int trav, int chunk, int kind) const {
    return (size_t(trav * num_chunks + chunk) * kKinds + size_t(kind)) * kParamsAlign;
  }
  Slot& slot_of(uint64_t seq) { return slots[seq % uint64_t(K)]; }
  const Slot& slot_of(uint64_t seq) const { return slots[seq % uint64_t(K)]; }

  bool finished(const Slot& s, uint64_t seq) const {
    if (s.done.load(std::memory_order_acquire) >= seq) return true;
    if (opts.wait == WaitMode::kEventSpin && s.event.signaledValue >= seq) {
      // The event read is not a C++ atomic: order the caller's later loads of the cfv rows after it.
      std::atomic_thread_fence(std::memory_order_acquire);
      return true;
    }
    return false;
  }
  // Blocks until the completed handler of `seq` ran (the slot is then reusable and its timing valid).
  void wait_handler(Slot& s, uint64_t seq) {
    uint64_t cur = s.done.load(std::memory_order_acquire);
    while (cur < seq) {
      s.done.wait(cur, std::memory_order_acquire);
      cur = s.done.load(std::memory_order_acquire);
    }
  }
  void check_failure() const {
    if (const uint64_t f = failed_seq.load(std::memory_order_acquire))
      throw std::runtime_error("TerminalPipeline: command buffer " + std::to_string(f) +
                               " failed on the GPU; the pipeline is unusable");
  }
  // Kinds of `chunk` that have a batch (what a submission of `kinds` actually evaluates).
  unsigned effective_kinds(int chunk, unsigned kinds) const {
    unsigned e = 0;
    for (int k = 0; k < kKinds; ++k)
      if (batches[size_t(chunk)][size_t(k)] && (kinds & kind_bit(k))) e |= kind_bit(k);
    return e;
  }
  // Whether the slot's last submission touches scratch rows that (chunk, kinds) also touches: the same chunk
  // with a common kind (fold and showdown rows of a chunk are disjoint), or another chunk in the same
  // scratch-ring slot (pooled rows are reused whatever the kind).
  bool conflicts(const Slot& o, int chunk, unsigned kinds) const {
    if (!o.seq || !o.kinds || !kinds) return false;
    if (o.chunk == chunk) return (o.kinds & kinds) != 0;
    return ring > 0 && o.chunk % ring == chunk % ring;
  }
  void check_chunk(int chunk) const {
    if (chunk < 0 || chunk >= num_chunks)
      throw std::invalid_argument("TerminalPipeline: chunk " + std::to_string(chunk) + " out of range");
  }

  void encode_direct(id<MTLComputeCommandEncoder> enc, int chunk, int trav, unsigned kinds);
  void build_icb();
};

TerminalPipeline::Impl::Impl(Context& ctx, const TreeLayout& layout, Arena& arena,
                             const TerminalPipelineOptions& o,
                             std::array<const RiverTerminalIndex*, 2> tables)
    : L(layout), opts(o) {
  dev = ctx.device();
  queue = [dev newCommandQueue];
  if (!queue) throw std::runtime_error("TerminalPipeline: newCommandQueue failed");

  // ---- Options ----
  lanes[0] = opts.fold_lanes;
  lanes[1] = opts.showdown_lanes;
  threads[0] = opts.fold_threads;
  threads[1] = opts.showdown_threads;
  for (int k = 0; k < kKinds; ++k) {
    require(lanes[k] == 1 || lanes[k] == 2 || lanes[k] == 4, "lanes must be 1, 2 or 4");
    require(L.options().terminal_lanes % lanes[k] == 0, "lanes must divide LayoutOptions::terminal_lanes");
    // Both kernels load 52-54 per-card entries with one thread each, and use at most 32 simdgroups.
    require(threads[k] % 32 == 0 && threads[k] >= 64 && threads[k] <= 1024,
            "threads per threadgroup must be a multiple of 32 in [64, 1024]");
  }

  // ---- Arena: wrap the scratch region (page-aligned, page-sized) zero-copy ----
  require(arena.size() >= L.arena_bytes(), "arena smaller than layout.arena_bytes()");
  scratch_base = L.region_offset(ArrayKind::kScratch);
  const size_t sbytes = L.region_bytes(ArrayKind::kScratch);
  require(scratch_base % kArenaPageSize == 0 && sbytes % kArenaPageSize == 0 &&
              reinterpret_cast<uintptr_t>(arena.data()) % kArenaPageSize == 0,
          "scratch region is not page-aligned");
  require(sbytes <= dev.maxBufferLength, "scratch region exceeds the device's maxBufferLength");
  scratch = [dev newBufferWithBytesNoCopy:arena.data() + scratch_base
                                   length:sbytes
                                  options:kBufferOptions
                              deallocator:nil];
  if (!scratch) throw std::runtime_error("TerminalPipeline: newBufferWithBytesNoCopy failed");

  auto upload = [&](const void* data, size_t bytes) {
    id<MTLBuffer> b = bytes ? [dev newBufferWithBytes:data length:bytes options:kBufferOptions]
                            : [dev newBufferWithLength:16 options:kBufferOptions];
    if (!b) throw std::runtime_error("TerminalPipeline: buffer allocation failed");
    table_bytes += b.length;
    return b;
  };

  // ---- Static tables, one RiverTerminalIndex per traversal direction over the unique river boards ----
  const auto& unique = L.unique_river_boards();
  std::array<std::optional<RiverTerminalIndex>, 2> owned;
  for (int p = 0; p < 2; ++p) {
    if (!tables[p]) tables[p] = &owned[p].emplace(L.hands(p), L.hands(1 - p), unique);
    const RiverTerminalIndex& ix = *tables[p];
    require(size_t(ix.n_boards()) == unique.size(), "tables must cover layout.unique_river_boards()");
    for (size_t b = 0; b < unique.size(); ++b)
      require(ix.board(int(b)) == unique[b], "table board order differs");
    require(ix.trav_holes() == L.hands(p) && ix.opp_holes() == L.hands(1 - p),
            "tables[p] must have trav = hands(p), opp = hands(1 - p)");
    Direction& d = dir[p];
    d.order = upload(ix.concat_order().data(), ix.concat_order().size() * sizeof(uint16_t));
    d.seg = upload(ix.segments().data(), ix.segments().size() * sizeof(uint16_t));
    d.lookups = upload(ix.lookups().data(), ix.lookups().size() * sizeof(TravLookup));
    d.same = upload(ix.same_hand().data(), ix.same_hand().size() * sizeof(int16_t));
    d.n_trav = uint32_t(ix.n_trav());
    d.n_opp = uint32_t(ix.n_opp());
    d.concat_stride = uint32_t(ix.concat_stride());
    d.showdown_tg_mem = ((size_t(d.concat_stride) + 1) * size_t(lanes[1]) * sizeof(float) + 15) / 16 * 16;
    require(d.showdown_tg_mem <= dev.maxThreadgroupMemoryLength,
            "showdown threadgroup memory exceeds the device limit");
  }
  const std::vector<uint16_t> bidx = L.river_board_index();
  board_index = upload(bidx.data(), bidx.size() * sizeof(uint16_t));
  for (int k = 0; k < kKinds; ++k)
    for (int p = 0; p < 2; ++p) {
      const auto& pay = L.terminal_group(k == 0 ? NodeKind::kFold : NodeKind::kShowdown).payoff[p];
      payoff[k][p] = upload(pay.data(), pay.size() * sizeof(float));
    }

  // ---- Batches per chunk and their kernel parameters ----
  num_chunks = L.num_chunks(Street::kRiver);
  batches.assign(size_t(num_chunks), {nullptr, nullptr});
  for (const TerminalBatch& b : L.terminal_batches()) {
    require(b.chunk >= 0 && b.chunk < num_chunks, "batch chunk out of range");
    batches[size_t(b.chunk)][size_t(kind_index(b.kind))] = &b;
    require(b.n_terminals % uint32_t(lanes[kind_index(b.kind)]) == 0, "batch not padded to the kernel lanes");
    // Rows [0, n_terminals * n_boards) of row_stride floats; the kernels touch the first n_opp (reach) /
    // n_trav (out) floats of each.
    const size_t width = size_t(std::max(L.num_hands(0), L.num_hands(1)));
    require(width <= b.row_stride, "batch rows narrower than the hand counts");
    const size_t span = ((size_t(b.n_terminals) * b.n_boards - 1) * b.row_stride + width) * sizeof(float);
    for (size_t off : {b.reach_offset, b.out_offset})
      require(b.n_terminals && b.n_boards && off >= scratch_base && off - scratch_base <= sbytes &&
                  span <= sbytes - (off - scratch_base),
              "batch outside the scratch region");
  }
  ring = L.scratch_pooled(Street::kRiver) ? L.options().scratch_ring : 0;
  {
    std::vector<std::byte> pbytes(size_t(2) * size_t(num_chunks) * kKinds * kParamsAlign);
    for (int p = 0; p < 2; ++p)
      for (int c = 0; c < num_chunks; ++c)
        for (int k = 0; k < kKinds; ++k) {
          const TerminalBatch* b = batches[size_t(c)][size_t(k)];
          if (!b) continue;
          TerminalParams tp;
          tp.n_trav = dir[p].n_trav;
          tp.n_opp = dir[p].n_opp;
          tp.trav_stride = tp.opp_stride = b->row_stride;
          tp.concat_stride = dir[p].concat_stride;
          tp.n_boards = b->n_boards;
          tp.n_terminals = b->n_terminals;
          tp.board_offset = b->board_offset;
          std::memcpy(pbytes.data() + params_offset(p, c, k), &tp, sizeof(tp));
        }
    params = upload(pbytes.data(), pbytes.size());
  }

  // ---- Pipelines ----
  for (int k = 0; k < kKinds; ++k) {
    const std::string name =
        std::string(k == 0 ? "fold_scan_l" : "showdown_scan_l") + std::to_string(lanes[k]);
    if (opts.encode == EncodeMode::kIndirect) {
      id<MTLFunction> fn = [ctx.library() newFunctionWithName:@(name.c_str())];
      if (!fn) throw std::runtime_error("TerminalPipeline: kernel not found: " + name);
      MTLComputePipelineDescriptor* pd = [MTLComputePipelineDescriptor new];
      pd.computeFunction = fn;
      pd.supportIndirectCommandBuffers = YES;
      NSError* err = nil;
      pso[k] = [dev newComputePipelineStateWithDescriptor:pd
                                                  options:MTLPipelineOptionNone
                                               reflection:nil
                                                    error:&err];
      if (!pso[k]) throw std::runtime_error("TerminalPipeline: pipeline " + name + " failed");
    } else {
      pso[k] = ctx.pipeline(name);
    }
    require(NSUInteger(threads[k]) <= pso[k].maxTotalThreadsPerThreadgroup,
            "threads per threadgroup exceed the pipeline's limit for " + name);
  }
  if (opts.encode == EncodeMode::kIndirect) build_icb();

  // ---- Slots ----
  K = opts.max_in_flight > 0 ? opts.max_in_flight : std::min(ring > 0 ? ring : 3, std::max(1, num_chunks));
  require(ring == 0 || K <= ring, "max_in_flight exceeds LayoutOptions::scratch_ring");
  slots = std::make_unique<Slot[]>(size_t(K));
  std::atomic<uint64_t>* failed = &failed_seq;
  for (int k = 0; k < K; ++k) {
    Slot* s = &slots[size_t(k)];
    s->event = [dev newSharedEvent];
    if (!s->event) throw std::runtime_error("TerminalPipeline: newSharedEvent failed");
    s->handler = ^(id<MTLCommandBuffer> cb) {
      s->timing.gpu_start = cb.GPUStartTime;
      s->timing.gpu_end = cb.GPUEndTime;
      const uint64_t seq = s->seq;
      if (cb.status != MTLCommandBufferStatusCompleted) {
        uint64_t none = 0;
        failed->compare_exchange_strong(none, seq, std::memory_order_release, std::memory_order_relaxed);
      }
      s->done.store(seq, std::memory_order_release);
      s->done.notify_all();
      // Last access: the destructor frees the slots once it sees this (notify_all above may still be
      // touching `done` after a waiter saw the new value).
      s->exited.store(seq, std::memory_order_release);
    };
  }
}

void TerminalPipeline::Impl::encode_direct(id<MTLComputeCommandEncoder> enc, int chunk, int trav,
                                           unsigned kinds) {
  const Direction& d = dir[size_t(trav)];
  for (int k = 0; k < kKinds; ++k) {
    const TerminalBatch* b = batches[size_t(chunk)][size_t(k)];
    if (!b || !(kinds & kind_bit(k))) continue;
    [enc setComputePipelineState:pso[k]];
    [enc setBuffer:scratch offset:b->reach_offset - scratch_base atIndex:kTermReach];
    [enc setBuffer:scratch offset:b->out_offset - scratch_base atIndex:kTermOut];
    [enc setBuffer:payoff[k][trav] offset:0 atIndex:kTermPayoff];
    [enc setBuffer:d.order offset:0 atIndex:kTermConcatOrder];
    [enc setBuffer:d.seg offset:0 atIndex:kTermSegments];
    [enc setBuffer:d.lookups offset:0 atIndex:kTermLookups];
    [enc setBuffer:params offset:params_offset(trav, chunk, k) atIndex:kTermParams];
    if (k == 0) [enc setBuffer:d.same offset:0 atIndex:kTermSameHand];
    [enc setBuffer:board_index offset:0 atIndex:kTermBoardIndex];
    if (k == 1) [enc setThreadgroupMemoryLength:d.showdown_tg_mem atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(b->n_terminals / uint32_t(lanes[k]), b->n_boards, 1)
        threadsPerThreadgroup:MTLSizeMake(NSUInteger(threads[k]), 1, 1)];
  }
}

void TerminalPipeline::Impl::build_icb() {
  MTLIndirectCommandBufferDescriptor* desc = [MTLIndirectCommandBufferDescriptor new];
  desc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
  desc.inheritBuffers = NO;
  desc.inheritPipelineState = NO;
  desc.maxKernelBufferBindCount = kTermBoardIndex + 1;
  const NSUInteger n = NSUInteger(2 * num_chunks * kKinds);
  icb = [dev newIndirectCommandBufferWithDescriptor:desc
                                    maxCommandCount:std::max<NSUInteger>(n, 1)
                                            options:0];
  if (!icb) throw std::runtime_error("TerminalPipeline: newIndirectCommandBuffer failed");
  for (int p = 0; p < 2; ++p)
    for (int c = 0; c < num_chunks; ++c)
      for (int k = 0; k < kKinds; ++k) {
        id<MTLIndirectComputeCommand> cmd =
            [icb indirectComputeCommandAtIndex:NSUInteger((p * num_chunks + c) * kKinds + k)];
        const TerminalBatch* b = batches[size_t(c)][size_t(k)];
        if (!b) {
          [cmd reset];
          continue;
        }
        const Direction& d = dir[size_t(p)];
        [cmd setComputePipelineState:pso[k]];
        [cmd setKernelBuffer:scratch offset:b->reach_offset - scratch_base atIndex:kTermReach];
        [cmd setKernelBuffer:scratch offset:b->out_offset - scratch_base atIndex:kTermOut];
        [cmd setKernelBuffer:payoff[k][p] offset:0 atIndex:kTermPayoff];
        [cmd setKernelBuffer:d.order offset:0 atIndex:kTermConcatOrder];
        [cmd setKernelBuffer:d.seg offset:0 atIndex:kTermSegments];
        [cmd setKernelBuffer:d.lookups offset:0 atIndex:kTermLookups];
        [cmd setKernelBuffer:params offset:params_offset(p, c, k) atIndex:kTermParams];
        if (k == 0) [cmd setKernelBuffer:d.same offset:0 atIndex:kTermSameHand];
        [cmd setKernelBuffer:board_index offset:0 atIndex:kTermBoardIndex];
        if (k == 1) [cmd setThreadgroupMemoryLength:d.showdown_tg_mem atIndex:0];
        [cmd concurrentDispatchThreadgroups:MTLSizeMake(b->n_terminals / uint32_t(lanes[k]), b->n_boards, 1)
                      threadsPerThreadgroup:MTLSizeMake(NSUInteger(threads[k]), 1, 1)];
      }
  for (int p = 0; p < 2; ++p)
    for (id<MTLResource> r : {dir[p].order, dir[p].seg, dir[p].lookups, dir[p].same})
      read_resources.push_back(r);
  for (int k = 0; k < kKinds; ++k)
    for (int p = 0; p < 2; ++p) read_resources.push_back(payoff[k][p]);
  read_resources.push_back(params);
  read_resources.push_back(board_index);
}

// ---------------------------------------------------------------------------

TerminalPipeline::TerminalPipeline(Context& ctx, const TreeLayout& layout, Arena& arena,
                                   const TerminalPipelineOptions& opts,
                                   std::array<const RiverTerminalIndex*, 2> tables)
    : impl_(std::make_unique<Impl>(ctx, layout, arena, opts, tables)) {}

TerminalPipeline::~TerminalPipeline() {
  if (!impl_) return;
  for (int k = 0; k < impl_->K; ++k) {
    Impl::Slot& s = impl_->slots[size_t(k)];
    impl_->wait_handler(s, s.seq);
    while (s.exited.load(std::memory_order_acquire) < s.seq) std::this_thread::yield();
  }
}

void TerminalPipeline::acquire(int chunk, unsigned kinds) {
  Impl& m = *impl_;
  m.check_chunk(chunk);
  for (int k = 0; k < m.K; ++k) {
    const Impl::Slot& o = m.slots[size_t(k)];
    if (m.conflicts(o, chunk, kinds)) wait(TerminalTicket{o.seq});  // returns at once if already finished
  }
}

TerminalTicket TerminalPipeline::submit(int chunk, int traverser, unsigned kinds) {
  Impl& m = *impl_;
  m.check_chunk(chunk);
  if (traverser != 0 && traverser != 1)
    throw std::invalid_argument("TerminalPipeline::submit: traverser out of range");
  m.check_failure();
  const unsigned eff = m.effective_kinds(chunk, kinds);
  // Debugging aid, after the fact: the caller already wrote this chunk's reach rows, so a conflicting
  // submission still running means the GPU may have read or overwritten them (acquire() prevents this).
  // Checked before waiting for the reused slot, which may hold exactly that submission.
  for (int k = 0; k < m.K; ++k) {
    const Impl::Slot& o = m.slots[size_t(k)];
    if (m.conflicts(o, chunk, eff) && !m.finished(o, o.seq))
      throw std::logic_error("TerminalPipeline::submit: chunk " + std::to_string(chunk) +
                             " shares scratch rows with chunk " + std::to_string(o.chunk) +
                             ", still in flight (call acquire() before writing a chunk's rows)");
  }
  const uint64_t seq = m.next_seq;
  Impl::Slot& s = m.slot_of(seq);
  // The slot's previous submission must have finished (and its handler run) before the slot is reused.
  m.wait_handler(s, s.seq);
  m.check_failure();
  m.next_seq++;
  s.seq = seq;
  s.chunk = chunk;
  s.kinds = eff;
  s.timing = {};
  s.timing.submit_begin = host_time_seconds();

  if (!eff) {  // nothing to evaluate: complete immediately
    s.timing.submit_end = s.timing.gpu_start = s.timing.gpu_end = s.timing.submit_begin;
    s.done.store(seq, std::memory_order_release);
    s.exited.store(seq, std::memory_order_release);
    return TerminalTicket{seq};
  }
  @autoreleasepool {
    id<MTLCommandBuffer> cb = [m.queue commandBufferWithUnretainedReferences];
    id<MTLComputeCommandEncoder> enc =
        m.opts.concurrent_dispatch ? [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent]
                                   : [cb computeCommandEncoder];
    if (m.opts.encode == EncodeMode::kDirect) {
      m.encode_direct(enc, chunk, traverser, eff);
    } else {
      [enc useResource:m.scratch usage:MTLResourceUsageRead | MTLResourceUsageWrite];
      [enc useResources:m.read_resources.data() count:m.read_resources.size() usage:MTLResourceUsageRead];
      NSUInteger first = NSUInteger((traverser * m.num_chunks + chunk) * kKinds), count = 2;
      if (!(eff & kFoldTerminals))
        first += 1, count = 1;
      else if (!(eff & kShowdownTerminals))
        count = 1;
      [enc executeCommandsInBuffer:m.icb withRange:NSMakeRange(first, count)];
    }
    [enc endEncoding];
    [cb encodeSignalEvent:s.event value:seq];
    [cb addCompletedHandler:s.handler];
    [cb commit];
  }
  s.timing.submit_end = host_time_seconds();
  return TerminalTicket{seq};
}

bool TerminalPipeline::poll(TerminalTicket t) const {
  return !t || impl_->finished(impl_->slot_of(t.seq), t.seq);
}

void TerminalPipeline::wait(TerminalTicket t) {
  if (!t) return;
  Impl& m = *impl_;
  Impl::Slot& s = m.slot_of(t.seq);
  if (!m.finished(s, t.seq)) {
    const double deadline = host_time_seconds() + m.opts.spin_us * 1e-6;
    while (!m.finished(s, t.seq) && host_time_seconds() < deadline) cpu_relax();
    if (!m.finished(s, t.seq)) m.wait_handler(s, t.seq);
  }
  m.check_failure();
}

void TerminalPipeline::wait_all() {
  Impl& m = *impl_;
  for (int k = 0; k < m.K; ++k) {
    Impl::Slot& s = m.slots[size_t(k)];
    m.wait_handler(s, s.seq);
  }
  m.check_failure();
}

SubmissionTiming TerminalPipeline::timing(TerminalTicket t) {
  Impl& m = *impl_;
  Impl::Slot& s = m.slot_of(t.seq);
  if (!t || s.seq != t.seq) return SubmissionTiming{NAN, NAN, NAN, NAN};
  m.wait_handler(s, t.seq);  // the handler fills the GPU times shortly after the event fires
  return s.timing;
}

int TerminalPipeline::max_in_flight() const { return impl_->K; }
int TerminalPipeline::num_chunks() const { return impl_->num_chunks; }

int64_t TerminalPipeline::items(int chunk, unsigned kinds) const {
  impl_->check_chunk(chunk);
  int64_t n = 0;
  for (int k = 0; k < kKinds; ++k)
    if (const TerminalBatch* b = impl_->batches[size_t(chunk)][size_t(k)]; b && (kinds & kind_bit(k)))
      n += int64_t(b->n_terminals) * b->n_boards;
  return n;
}

int64_t TerminalPipeline::real_items(int chunk, unsigned kinds) const {
  impl_->check_chunk(chunk);
  int64_t n = 0;
  for (int k = 0; k < kKinds; ++k)
    if (const TerminalBatch* b = impl_->batches[size_t(chunk)][size_t(k)]; b && (kinds & kind_bit(k)))
      n += int64_t(b->n_real) * b->n_boards;
  return n;
}

size_t TerminalPipeline::table_bytes() const { return impl_->table_bytes; }
size_t TerminalPipeline::scratch_bytes() const { return impl_->scratch.length; }

}  // namespace gs::metal
