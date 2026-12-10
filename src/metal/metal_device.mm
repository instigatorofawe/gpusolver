#include "metal/metal_device.hpp"

#import <Metal/Metal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/arena.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "metal/context.h"
#include "metal/terminal_pipeline.h"  // host_time_seconds()

namespace gs::metal {

namespace {

constexpr MTLResourceOptions kBufferOptions = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
constexpr size_t kCounterSpacing = 256;         // bytes between per-part claim counters
constexpr int64_t kScheduleWaitNs = 2'000'000;  // settle(): longest wait for the buffers to be scheduled

int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

struct MetalDevice::Impl {
  hybrid::CompletionLog& log;
  std::unique_ptr<Context> ctx;
  id<MTLCommandQueue> queue = nil;
  id<MTLComputePipelineState> pso = nil;
  id<MTLBuffer> arena_buf = nil;
  std::array<id<MTLBuffer>, 2> progs{}, decs{}, childs{}, terms{};
  std::array<id<MTLBuffer>, 2> t_order{}, t_seg{}, t_lookups{}, t_same{};
  id<MTLBuffer> board_index = nil, items = nil, out = nil, ws = nil, counters = nil;
  id<MTLBuffer> active = nil;  // the active list (public chance sampling; 16 bytes when unused)
  size_t max_active = 0;
  id<MTLSharedEvent> event = nil;
  std::vector<MTLCommandBufferHandler> handlers;  // one per part, created once
  size_t bytes = 0;
  int threads = 256, n_tg = 128, parts = 1;
  size_t ws_part_bytes = 0;
  std::array<NSUInteger, 2> tg_mem{};

  // Submission state. targets[k]: event value that completes part k of the current traversal (written by
  // the submitting participant before the team level ends, read after it by any participant).
  uint64_t seq = 0;
  std::vector<uint64_t> targets;
  id<MTLCommandBuffer> last_cb = nil;  // last buffer of the current traversal, until settle()
  std::atomic<uint64_t> submitted{0}, handled{0};

  explicit Impl(hybrid::CompletionLog& l) : log(l) {}
  ~Impl() {
    // Handlers capture `this` and the log: wait until every committed command buffer's handler has run.
    const uint64_t n = submitted.load(std::memory_order_acquire);
    while (handled.load(std::memory_order_acquire) < n) std::this_thread::yield();
  }

  id<MTLBuffer> upload(const void* data, size_t len) {
    id<MTLDevice> dev = ctx->device();
    id<MTLBuffer> b = len ? [dev newBufferWithBytes:data length:len options:kBufferOptions]
                          : [dev newBufferWithLength:16 options:kBufferOptions];
    if (!b) throw std::runtime_error("HybridSolver: buffer allocation failed");
    bytes += b.length;
    return b;
  }
  template <class T>
  id<MTLBuffer> upload(const std::vector<T>& v) {
    return upload(v.data(), v.size() * sizeof(T));
  }
  id<MTLBuffer> zeroed(size_t len) {
    id<MTLBuffer> b = [ctx->device() newBufferWithLength:std::max<size_t>(len, 16) options:kBufferOptions];
    if (!b) throw std::runtime_error("HybridSolver: buffer allocation failed");
    std::memset(b.contents, 0, b.length);
    bytes += b.length;
    return b;
  }
};

MetalDevice::MetalDevice(hybrid::CompletionLog& log) : impl_(std::make_unique<Impl>(log)) {
  Impl& m = *impl_;
  m.ctx = std::make_unique<Context>();
  m.queue = [m.ctx->device() newCommandQueue];
  if (!m.queue) throw std::runtime_error("HybridSolver: newCommandQueue failed");
}

MetalDevice::~MetalDevice() = default;

std::string MetalDevice::name() const { return std::string([impl_->ctx->device().name UTF8String]); }

hybrid::DeviceLimits MetalDevice::limits() const {
  hybrid::DeviceLimits l;
  l.max_threadgroup_memory = size_t(impl_->ctx->device().maxThreadgroupMemoryLength);
  return l;
}

int MetalDevice::load_kernel(int lanes, bool raked) {
  Impl& m = *impl_;
  m.pso = m.ctx->pipeline((raked ? "river_train_rk_l" : "river_train_l") + std::to_string(lanes));
  return int(m.pso.maxTotalThreadsPerThreadgroup);
}

void MetalDevice::allocate_shards(Arena& A, const hybrid::ShardMap&) {
  // The whole arena, zero-copy: the kernel reads turn chance reach rows and reads / writes river regrets and
  // cumulative strategies in place.
  Impl& m = *impl_;
  id<MTLDevice> dev = m.ctx->device();
  if (A.size() > dev.maxBufferLength)
    throw std::runtime_error("HybridSolver: arena (" + std::to_string(A.size()) +
                             " bytes) exceeds the device's maxBufferLength");
  m.arena_buf = [dev newBufferWithBytesNoCopy:A.data() length:A.size() options:kBufferOptions deallocator:nil];
  if (!m.arena_buf) throw std::runtime_error("HybridSolver: newBufferWithBytesNoCopy failed");
}

void MetalDevice::upload_tables(const hybrid::RiverTables& T) {
  Impl& m = *impl_;
  for (int p = 0; p < 2; ++p) {
    m.progs[size_t(p)] = m.upload(T.progs[size_t(p)]);
    m.decs[size_t(p)] = m.upload(T.decs[size_t(p)]);
    m.childs[size_t(p)] = m.upload(T.child_rows[size_t(p)]);
    m.terms[size_t(p)] = m.upload(T.terms[size_t(p)]);
  }
  for (int p = 0; p < 2; ++p) {
    const RiverTerminalIndex& ix = *T.terminals[size_t(p)];
    m.t_order[size_t(p)] = m.upload(ix.concat_order());
    m.t_seg[size_t(p)] = m.upload(ix.segments());
    m.t_lookups[size_t(p)] = m.upload(ix.lookups());
    m.t_same[size_t(p)] = m.upload(ix.same_hand());
    m.tg_mem[size_t(p)] = NSUInteger(T.threadgroup_bytes[size_t(p)]);
  }
  m.board_index = m.upload(T.board_index);
  m.items = m.upload(T.items);
  m.max_active = T.max_active;
  m.active = m.zeroed(T.max_active * sizeof(hybrid::ActiveItem));
  m.out = m.zeroed(T.items.size() * T.out_stride * sizeof(float));
  out_ = static_cast<const float*>(m.out.contents);
  m.threads = T.threads;
  m.n_tg = T.threadgroups;
  m.parts = T.parts;
  // One workspace per (part, threadgroup): the parts' command buffers do not depend on each other (untracked
  // buffers), so the GPU may run them concurrently. The zero rows must stay zero: never written.
  m.ws_part_bytes = round_up(size_t(m.n_tg) * T.ws_floats * sizeof(float), 256);
  m.ws = m.zeroed(size_t(m.parts) * m.ws_part_bytes);
  m.counters = m.zeroed(size_t(m.parts) * kCounterSpacing);
  m.event = [m.ctx->device() newSharedEvent];
  if (!m.event) throw std::runtime_error("HybridSolver: newSharedEvent failed");
  m.targets.assign(size_t(m.parts), 0);
  for (int k = 0; k < m.parts; ++k) {
    Impl* self = &m;
    // A part's command buffers complete in submission order (one queue), so the log's per-part order is the
    // traversal order.
    m.handlers.push_back(^(id<MTLCommandBuffer> cb) {
      // Pairs with submit()'s release before [cb commit]: Metal runs the handler after the commit, but through
      // its own (uninstrumented) machinery, so without this acquire neither the C++ memory model nor TSan sees
      // the log's init and the submitting thread's writes happen before the record (health1.md, T2).
      (void)self->submitted.load(std::memory_order_acquire);
      const double start = cb.GPUStartTime, end = cb.GPUEndTime;
      self->log.record(k, start, end, cb.status == MTLCommandBufferStatusCompleted);
      self->handled.fetch_add(1, std::memory_order_release);  // last access to `self`
    });
  }
  bytes_ = m.bytes;
}

double MetalDevice::submit(int k, int p, const hybrid::RiverParams& prm, std::span<const hybrid::ByteRange>) {
  Impl& m = *impl_;
  auto* cnt = static_cast<std::byte*>(m.counters.contents);
  @autoreleasepool {
    // The previous use of this counter completed (every part of the previous traversal was waited for).
    std::memset(cnt + size_t(k) * kCounterSpacing, 0, sizeof(uint32_t));
    id<MTLCommandBuffer> cb = [m.queue commandBufferWithUnretainedReferences];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:m.pso];
    [enc setBuffer:m.arena_buf offset:0 atIndex:0];
    [enc setBuffer:m.progs[size_t(p)] offset:0 atIndex:1];
    [enc setBuffer:m.decs[size_t(p)] offset:0 atIndex:2];
    [enc setBuffer:m.childs[size_t(p)] offset:0 atIndex:3];
    [enc setBuffer:m.terms[size_t(p)] offset:0 atIndex:4];
    [enc setBuffer:m.items offset:0 atIndex:5];
    [enc setBuffer:m.out offset:0 atIndex:6];
    [enc setBuffer:m.ws offset:size_t(k) * m.ws_part_bytes atIndex:7];
    [enc setBuffer:m.counters offset:size_t(k) * kCounterSpacing atIndex:8];
    [enc setBytes:&prm length:sizeof(prm) atIndex:9];
    [enc setBuffer:m.t_order[size_t(p)] offset:0 atIndex:10];
    [enc setBuffer:m.t_seg[size_t(p)] offset:0 atIndex:11];
    [enc setBuffer:m.t_lookups[size_t(p)] offset:0 atIndex:12];
    [enc setBuffer:m.t_same[size_t(p)] offset:0 atIndex:13];
    [enc setBuffer:m.board_index offset:0 atIndex:14];
    [enc setBuffer:m.active offset:0 atIndex:15];
    [enc setThreadgroupMemoryLength:m.tg_mem[size_t(p)] atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(NSUInteger(m.n_tg), 1, 1)
        threadsPerThreadgroup:MTLSizeMake(NSUInteger(m.threads), 1, 1)];
    [enc endEncoding];
    m.targets[size_t(k)] = ++m.seq;
    [cb encodeSignalEvent:m.event value:m.seq];
    [cb addCompletedHandler:m.handlers[size_t(k)]];
    const double commit = host_time_seconds();
    m.submitted.fetch_add(1, std::memory_order_release);
    [cb commit];
    m.last_cb = cb;
    return commit;
  }
}

void MetalDevice::set_active_items(std::span<const hybrid::ActiveItem> list) {
  // Every command buffer of the previous traversal has completed (gpu_device.hpp), so nothing reads it now.
  Impl& m = *impl_;
  if (list.size() > m.max_active) throw std::logic_error("HybridSolver: the active list exceeds max_active");
  if (!list.empty()) std::memcpy(m.active.contents, list.data(), list.size() * sizeof(hybrid::ActiveItem));
}

void MetalDevice::settle() {
  // Metal hands committed buffers to the GPU on its own (user-interactive) thread, which a busy pool
  // starves for milliseconds (threading.md §5.2: commit -> GPU start p99 up to 10 ms with 12 busy workers;
  // ~3.8 ms per traversal on S3 here). Free this core until the last buffer is scheduled (at most
  // kScheduleWaitNs).
  Impl& m = *impl_;
  const int64_t t0 = now_ns();
  while (m.last_cb.status < MTLCommandBufferStatusScheduled && now_ns() - t0 < kScheduleWaitNs)
    std::this_thread::sleep_for(std::chrono::microseconds(20));
  m.last_cb = nil;
}

bool MetalDevice::poll(int part) const { return impl_->event.signaledValue >= impl_->targets[size_t(part)]; }

}  // namespace gs::metal
