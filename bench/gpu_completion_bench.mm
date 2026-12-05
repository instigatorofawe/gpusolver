// M6: how fast does the CPU learn that a command buffer finished while the pool saturates every core?
// See docs/design/threading.md §5.2.
//
// A time-constraint ("real-time") feeder thread commits a small command buffer (one blit fill) every
// 250 us and then observes its completion in one of several ways, while the pool runs short
// parallel_for levels back to back on 0, 11 or 12 participants. Every command buffer also has a completion
// handler that timestamps itself, so the handler latency is measured in every mode. Reported, from the
// GPU's own end time (MTLCommandBuffer.GPUEndTime, host time base) to the moment the CPU saw completion:
//   handler   completion handler (runs on a Metal / GCD thread, not real-time)
//   observed  the feeder's own observation, by mode:
//     handler-flag  the feeder polls a flag the completion handler sets (the handler is on the path)
//     wait          [cb waitUntilCompleted] on the feeder
//     poll-status   the feeder polls cb.status, sleeping 5 us between polls (mach_wait_until)
//     event-poll    encodeSignalEvent at the end of the buffer; the feeder polls event.signaledValue
//     event-wait    encodeSignalEvent; the feeder blocks in [event waitUntilSignaledValue:timeoutMS:]
//     presubmit     as event-poll, but buffer i is committed one period early behind encodeWaitForEvent on a
//                   second shared event; at its slot the feeder releases it by setting that event's
//                   signaledValue from the CPU. "submit" / "total" then count from the release, not the
//                   commit, so submission latency is off the critical path.
// plus commit -> GPU start (does submission itself need a starved thread?) and the time spent inside
// [cb commit].
//
// Pool configurations: none, 11 and 12 participants at user-interactive QoS (the pool default), and 12 at
// user-initiated QoS (below Metal's own threads, which may then preempt the workers).
//
// Usage: gpu_completion_bench [--quick] [--rounds N]
#import <Metal/Metal.h>

#include <mach/mach_time.h>
#include <pthread/qos.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "gpusolver/thread_pool.hpp"
#include "metal/context.h"

namespace {

bool g_quick = false;
std::atomic<int> g_handler_qos{-1};  // qos_class_self() seen inside a completion handler

const char* qos_name(int q) {
  switch (q) {
    case QOS_CLASS_USER_INTERACTIVE:
      return "user-interactive";
    case QOS_CLASS_USER_INITIATED:
      return "user-initiated";
    case QOS_CLASS_DEFAULT:
      return "default";
    case QOS_CLASS_UTILITY:
      return "utility";
    case QOS_CLASS_BACKGROUND:
      return "background";
    case QOS_CLASS_UNSPECIFIED:
      return "unspecified";
    default:
      return "?";
  }
}

struct Timebase {
  mach_timebase_info_data_t tb{};
  Timebase() { mach_timebase_info(&tb); }
  double ticks_to_us(double ticks) const { return ticks * tb.numer / tb.denom / 1e3; }
  std::uint64_t us_to_ticks(double us) const { return std::uint64_t(us * 1e3 * tb.denom / tb.numer); }
  // CFTimeInterval host times (GPUStartTime / GPUEndTime) are mach_absolute_time in seconds.
  double secs_to_us(double s) const { return s * 1e6; }
  double now_us() const { return ticks_to_us(double(mach_absolute_time())); }
};
const Timebase g_tb;

struct Stats {
  std::vector<double> v;
  void add(double x) { v.push_back(x); }
  double pct(double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, std::size_t(p * double(v.size())))];
  }
};

enum Mode { kHandlerFlag, kWait, kPollStatus, kEventPoll, kEventWait, kPresubmit, kNumModes };
const char* kModeNames[] = {"handler-flag", "wait", "poll-status", "event-poll", "event-wait", "presubmit"};

struct Sample {
  double commit_us = 0, observed_us = 0;
};

// Busy pool: back-to-back levels of 2,000 items of ~0.4 us until stopped. Returns the number of levels.
long run_pool(gs::ThreadPool& pool, const std::atomic<bool>& stop) {
  long levels = 0;
  for (; !stop.load(std::memory_order_relaxed); ++levels) {
    pool.parallel_for(0, 2000, 0, [](std::size_t b, std::size_t e, int) {
      for (std::size_t i = b; i < e; ++i) {
        volatile double s = 0;
        for (int k = 0; k < 120; ++k) s = s + 1.0;
      }
    });
  }
  return levels;
}

void bench(gs::metal::Context& ctx, int pool_threads, gs::ThreadQos pool_qos, Mode mode) {
  id<MTLDevice> dev = ctx.device();
  id<MTLCommandQueue> q = ctx.queue();
  id<MTLBuffer> buf = ctx.shared_buffer(4096);
  id<MTLSharedEvent> ev = [dev newSharedEvent];  // GPU -> CPU: buffer i done
  id<MTLSharedEvent> go = [dev newSharedEvent];  // CPU -> GPU: buffer i may start (presubmit)
  const int n = g_quick ? 150 : 400;
  std::vector<Sample> samples(static_cast<std::size_t>(n));
  std::vector<double> gpu_start(static_cast<std::size_t>(n)), gpu_end(static_cast<std::size_t>(n));
  std::vector<double> commit_call(static_cast<std::size_t>(n));  // time spent inside [cb commit]
  // Handler timestamps, written by Metal's completion thread.
  auto handler_t = std::make_unique<std::atomic<double>[]>(std::size_t(n));
  for (int i = 0; i < n; ++i) handler_t[std::size_t(i)].store(0);

  std::atomic<bool> stop{false};
  std::thread master;
  long levels = 0;
  double pool_secs = 0;
  if (pool_threads > 0) {
    master = std::thread([&] {
      gs::set_current_thread_qos(pool_qos);
      gs::ThreadPool p(gs::ThreadPoolOptions{.num_threads = pool_threads, .qos = pool_qos});
      const double t0 = g_tb.now_us();
      levels = run_pool(p, stop);
      pool_secs = (g_tb.now_us() - t0) * 1e-6;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));  // let the pool saturate the cores
  }

  bool rt_ok = true;
  std::thread feeder([&] {
    gs::set_current_thread_qos(gs::ThreadQos::kUserInteractive);
    rt_ok = gs::set_current_thread_time_constraint(250'000, 50'000, 100'000);
    const std::uint64_t poll = g_tb.us_to_ticks(5);
    // Encodes and commits buffer i. In presubmit mode it first waits for `go` to reach i + 1.
    auto make = [&](int i) {
      id<MTLCommandBuffer> cb = [q commandBufferWithUnretainedReferences];
      if (mode == kPresubmit) [cb encodeWaitForEvent:go value:std::uint64_t(i + 1)];
      id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
      [blit fillBuffer:buf range:NSMakeRange(0, 4096) value:std::uint8_t(i)];
      [blit endEncoding];
      if (mode == kEventPoll || mode == kEventWait || mode == kPresubmit)
        [cb encodeSignalEvent:ev value:std::uint64_t(i + 1)];
      std::atomic<double>* slot = &handler_t[std::size_t(i)];
      [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
        slot->store(g_tb.now_us(), std::memory_order_release);
        g_handler_qos.store(int(qos_class_self()), std::memory_order_relaxed);
      }];
      const double t = g_tb.now_us();
      [cb commit];
      commit_call[std::size_t(i)] = g_tb.now_us() - t;
      samples[std::size_t(i)].commit_us = t;
      return cb;
    };
    id<MTLCommandBuffer> pending = mode == kPresubmit ? make(0) : nil;
    std::uint64_t next = mach_absolute_time() + g_tb.us_to_ticks(250);
    for (int i = 0; i < n; ++i) {
      mach_wait_until(next);
      @autoreleasepool {
        id<MTLCommandBuffer> cb;
        Sample& s = samples[std::size_t(i)];
        if (mode == kPresubmit) {
          cb = pending;  // committed one period ago
          pending = i + 1 < n ? make(i + 1) : nil;
          s.commit_us = g_tb.now_us();  // "commit" = the CPU releases the buffer
          go.signaledValue = std::uint64_t(i + 1);
        } else {
          cb = make(i);
        }
        switch (mode) {
          case kHandlerFlag:
            while (handler_t[std::size_t(i)].load(std::memory_order_acquire) == 0)
              mach_wait_until(mach_absolute_time() + poll);
            break;
          case kWait:
            [cb waitUntilCompleted];
            break;
          case kPollStatus:
            while (cb.status < MTLCommandBufferStatusCompleted) mach_wait_until(mach_absolute_time() + poll);
            break;
          case kEventPoll:
          case kPresubmit:
            while (ev.signaledValue < std::uint64_t(i + 1)) mach_wait_until(mach_absolute_time() + poll);
            break;
          case kEventWait:
            [ev waitUntilSignaledValue:std::uint64_t(i + 1) timeoutMS:1000];
            break;
          default:
            break;
        }
        s.observed_us = g_tb.now_us();
        [cb waitUntilCompleted];  // GPU times are valid once completed
        gpu_start[std::size_t(i)] = g_tb.secs_to_us(cb.GPUStartTime);
        gpu_end[std::size_t(i)] = g_tb.secs_to_us(cb.GPUEndTime);
      }
      next += g_tb.us_to_ticks(250);
      if (next < mach_absolute_time()) next = mach_absolute_time() + g_tb.us_to_ticks(250);
    }
  });
  feeder.join();
  // Handlers of the last buffers may still be pending.
  for (int i = 0; i < n; ++i)
    while (handler_t[std::size_t(i)].load(std::memory_order_acquire) == 0) std::this_thread::yield();
  stop.store(true);
  if (master.joinable()) master.join();

  Stats submit, handler, observed, total, ccall;
  int over_1ms = 0;
  for (int i = 0; i < n; ++i) {
    const std::size_t k = std::size_t(i);
    if (gpu_end[k] <= 0) continue;
    submit.add(gpu_start[k] - samples[k].commit_us);
    ccall.add(commit_call[k]);
    handler.add(handler_t[k].load() - gpu_end[k]);
    observed.add(samples[k].observed_us - gpu_end[k]);
    total.add(samples[k].observed_us - samples[k].commit_us);
    over_1ms += samples[k].observed_us - samples[k].commit_us > 1000;
  }
  const char* qn = pool_threads == 0                             ? "-"
                   : pool_qos == gs::ThreadQos::kUserInteractive ? "UI"
                   : pool_qos == gs::ThreadQos::kUserInitiated   ? "UIn"
                   : pool_qos == gs::ThreadQos::kUtility         ? "Util"
                                                                 : "other";
  char rate[32] = "-";
  if (levels > 0) std::snprintf(rate, sizeof rate, "%.1f", pool_secs * 1e6 / double(levels));
  std::printf("  %4d %-5s %-13s %8.1f %8.1f %9.1f %9.1f %9.1f %9.1f %9.1f %9.1f %7.1f%% %9s %8.1f%s\n",
              pool_threads, qn, kModeNames[mode], submit.pct(0.5), submit.pct(0.99), handler.pct(0.5),
              handler.pct(0.99), observed.pct(0.5), observed.pct(0.99), total.pct(0.5), total.pct(0.99),
              100.0 * over_1ms / std::max<std::size_t>(1, total.v.size()), rate, ccall.pct(0.99),
              rt_ok ? "" : "  (time-constraint policy FAILED)");
}

}  // namespace

int main(int argc, char** argv) {
  int rounds = 1;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--quick"))
      g_quick = true;
    else if (!std::strcmp(argv[i], "--rounds") && i + 1 < argc)
      rounds = std::max(1, std::atoi(argv[++i]));
  }
  @autoreleasepool {
    gs::metal::Context ctx;
    const int all = gs::cpu_topology().logical_cpus;
    std::printf(
        "GPU completion latency seen by a real-time feeder, us (p50 / p99). submit = commit -> GPU start; "
        "handler / observed = GPU end -> completion handler / feeder sees it; total = commit -> feeder sees "
        "it.\n");
    std::printf("  pool QoS: UI = user-interactive (the pool default), UIn = user-initiated, Util = utility. "
                ">1ms = share of "
                "buffers whose total exceeded 1 ms. level us = pool time per 2,000-item level. commit99 = "
                "p99 time inside [cb commit].\n");
    std::printf("  %4s %-5s %-13s %8s %8s %9s %9s %9s %9s %9s %9s %8s %9s %8s\n", "pool", "QoS", "mode",
                "submit", "p99", "handler", "p99", "observed", "p99", "total", "p99", ">1ms", "level us",
                "commit99");
    struct Cfg {
      int threads;
      gs::ThreadQos qos;
    };
    const Cfg cfgs[] = {{0, gs::ThreadQos::kUserInteractive},
                        {all - 1, gs::ThreadQos::kUserInteractive},
                        {all, gs::ThreadQos::kUserInteractive},
                        {all, gs::ThreadQos::kUserInitiated},
                        {all, gs::ThreadQos::kUtility}};
    for (int r = 0; r < rounds; ++r)
      for (const Cfg& c : cfgs)
        for (int m = 0; m < kNumModes; ++m) bench(ctx, c.threads, c.qos, Mode(m));
    std::printf("  completion handlers ran at QoS %s\n", qos_name(g_handler_qos.load()));
  }
  return 0;
}
