// Hardware probe: measures the numbers that drive the solver's design on this
// machine.
//   1. Memory bandwidth: CPU (N threads) vs GPU vs both at once (CFR is mostly
//      streaming over regret/strategy arrays, so this is the roofline).
//   2. Metal dispatch overhead (round trip, per-dispatch inside one command buffer).
//   3. Showdown evaluation as dense GEMM: Accelerate sgemm vs MPS (fp32/fp16),
//      compared against the O(n) sorted-sweep algorithm on one CPU core.
//
// Usage: hw_probe [--quick]
#import <Accelerate/Accelerate.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <random>
#include <thread>
#include <vector>

#include "gpusolver/build_info.hpp"
#include "metal/context.h"

namespace {

using Clock = std::chrono::steady_clock;
double secs_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

bool g_quick = false;

// ---------------------------------------------------------------------------
// 1. Memory bandwidth
// ---------------------------------------------------------------------------
void cpu_triad(float* a, const float* b, const float* c, size_t n, int threads, float s) {
  std::vector<std::thread> pool;
  pool.reserve(threads);
  for (int t = 0; t < threads; ++t) {
    pool.emplace_back([=] {
      const size_t lo = n * t / threads, hi = n * (t + 1) / threads;
      for (size_t i = lo; i < hi; ++i) a[i] = b[i] + s * c[i];
    });
  }
  for (auto& th : pool) th.join();
}

void encode_triad(gs::metal::Context& ctx, id<MTLCommandBuffer> cb, id<MTLBuffer> a, id<MTLBuffer> b,
                  id<MTLBuffer> c, uint32_t n4, int reps) {
  id<MTLComputePipelineState> pso = ctx.pipeline("triad_f4");
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  const float s = 1.0001f;
  for (int r = 0; r < reps; ++r) {
    [enc setBuffer:a offset:0 atIndex:0];
    [enc setBuffer:b offset:0 atIndex:1];
    [enc setBuffer:c offset:0 atIndex:2];
    [enc setBytes:&s length:sizeof(s) atIndex:3];
    [enc setBytes:&n4 length:sizeof(n4) atIndex:4];
    [enc dispatchThreads:MTLSizeMake(n4, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  }
  [enc endEncoding];
}

void probe_bandwidth(gs::metal::Context& ctx) {
  const size_t n = (g_quick ? 16u : 64u) << 20;  // floats per array (64M -> 256 MiB)
  const double bytes = 3.0 * n * sizeof(float);   // 2 reads + 1 write (write-allocate not counted)
  id<MTLBuffer> A = ctx.shared_buffer(n * 4), B = ctx.shared_buffer(n * 4), C = ctx.shared_buffer(n * 4);
  auto* a = static_cast<float*>(A.contents);
  auto* b = static_cast<float*>(B.contents);
  auto* c = static_cast<float*>(C.contents);
  cpu_triad(b, a, a, n, 12, 0.f);  // first-touch all pages
  cpu_triad(c, a, a, n, 12, 0.f);
  cpu_triad(a, b, c, n, 12, 1.f);

  std::printf("\n== Memory bandwidth (STREAM triad, 3 x %zu MiB arrays in shared MTLBuffers) ==\n",
              n * 4 >> 20);
  for (int threads : {1, 2, 4, 8, 12}) {
    double best = 1e9;
    for (int r = 0; r < 5; ++r) {
      auto t0 = Clock::now();
      cpu_triad(a, b, c, n, threads, 1.0001f);
      best = std::min(best, secs_since(t0));
    }
    std::printf("  CPU %2d thread%s : %7.1f GB/s\n", threads, threads == 1 ? " " : "s", bytes / best / 1e9);
  }

  const uint32_t n4 = uint32_t(n / 4);
  double gbest = 1e9;
  for (int r = 0; r < 5; ++r) {
    const int reps = 10;
    id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
    encode_triad(ctx, cb, A, B, C, n4, reps);
    [cb commit];
    [cb waitUntilCompleted];
    gbest = std::min(gbest, (cb.GPUEndTime - cb.GPUStartTime) / reps);
  }
  std::printf("  GPU            : %7.1f GB/s\n", bytes / gbest / 1e9);

  // Both at once on disjoint arrays: does the CPU steal GPU bandwidth (shared memory controller)?
  id<MTLBuffer> A2 = ctx.shared_buffer(n * 4), B2 = ctx.shared_buffer(n * 4), C2 = ctx.shared_buffer(n * 4);
  auto* a2 = static_cast<float*>(A2.contents);
  auto* b2 = static_cast<float*>(B2.contents);
  auto* c2 = static_cast<float*>(C2.contents);
  cpu_triad(a2, a, a, n, 12, 0.f);
  cpu_triad(b2, a, a, n, 12, 0.f);
  cpu_triad(c2, a, a, n, 12, 0.f);
  const int greps = 40;
  id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
  encode_triad(ctx, cb, A, B, C, n4, greps);
  [cb commit];
  int cpu_reps = 0;
  auto t0 = Clock::now();
  while (cb.status != MTLCommandBufferStatusCompleted && cb.status != MTLCommandBufferStatusError) {
    cpu_triad(a2, b2, c2, n, 8, 1.0001f);
    ++cpu_reps;
  }
  const double cpu_t = secs_since(t0);
  [cb waitUntilCompleted];
  const double gpu_bw = bytes * greps / (cb.GPUEndTime - cb.GPUStartTime) / 1e9;
  const double cpu_bw = bytes * cpu_reps / cpu_t / 1e9;
  std::printf("  concurrent     : GPU %.1f GB/s + CPU(8 thr) %.1f GB/s = %.1f GB/s\n", gpu_bw, cpu_bw,
              gpu_bw + cpu_bw);
}

// ---------------------------------------------------------------------------
// 2. Dispatch overhead
// ---------------------------------------------------------------------------
void probe_dispatch(gs::metal::Context& ctx) {
  std::printf("\n== Metal dispatch overhead ==\n");
  id<MTLComputePipelineState> pso = ctx.pipeline("noop");
  id<MTLBuffer> dummy = ctx.shared_buffer(256);

  std::vector<double> rt;
  for (int i = 0; i < 200; ++i) {
    auto t0 = Clock::now();
    id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:dummy offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    rt.push_back(secs_since(t0));
  }
  std::sort(rt.begin(), rt.end());
  std::printf("  command buffer round trip (1 dispatch, commit+wait): median %.1f us, p90 %.1f us\n",
              rt[rt.size() / 2] * 1e6, rt[rt.size() * 9 / 10] * 1e6);

  for (int k : {100, 1000}) {
    auto t0 = Clock::now();
    id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];  // serial: each dispatch waits for the last
    [enc setComputePipelineState:pso];
    [enc setBuffer:dummy offset:0 atIndex:0];
    for (int i = 0; i < k; ++i)
      [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    const double enc_t = secs_since(t0);
    [cb commit];
    [cb waitUntilCompleted];
    std::printf("  %4d serial dispatches in 1 encoder: CPU encode %.2f us/dispatch, GPU %.2f us/dispatch\n", k,
                enc_t / k * 1e6, (cb.GPUEndTime - cb.GPUStartTime) / k * 1e6);
  }
}

// ---------------------------------------------------------------------------
// 2b. Dispatch granularity: the same total work issued as one dispatch per
//     "public node" (1024 hands each) vs a few big batched dispatches.
// ---------------------------------------------------------------------------
void probe_granularity(gs::metal::Context& ctx) {
  std::printf("\n== Dispatch granularity (triad over N nodes x 1024 hands, fp32) ==\n");
  id<MTLComputePipelineState> pso = ctx.pipeline("triad_f4");
  const float s = 1.0001f;
  for (uint32_t nodes : {1024u, 16384u}) {
    const uint32_t hands = 1024, node_n4 = hands / 4, total_n4 = nodes * node_n4;
    const size_t bytes = size_t(total_n4) * 16;
    id<MTLBuffer> A = ctx.shared_buffer(bytes), B = ctx.shared_buffer(bytes), C = ctx.shared_buffer(bytes);
    std::memset(B.contents, 0, bytes);
    std::memset(C.contents, 0, bytes);

    auto run = [&](const char* label, int per_dispatch_nodes, MTLDispatchType type) {
      double best_gpu = 1e9, best_enc = 1e9;
      for (int trial = 0; trial < 5; ++trial) {
        auto t0 = Clock::now();
        id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoderWithDispatchType:type];
        [enc setComputePipelineState:pso];
        [enc setBytes:&s length:sizeof(s) atIndex:3];
        const uint32_t n4 = per_dispatch_nodes * node_n4;
        [enc setBytes:&n4 length:sizeof(n4) atIndex:4];
        for (uint32_t first = 0; first < nodes; first += per_dispatch_nodes) {
          const NSUInteger off = NSUInteger(first) * node_n4 * 16;
          [enc setBuffer:A offset:off atIndex:0];
          [enc setBuffer:B offset:off atIndex:1];
          [enc setBuffer:C offset:off atIndex:2];
          [enc dispatchThreads:MTLSizeMake(n4, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        }
        [enc endEncoding];
        best_enc = std::min(best_enc, secs_since(t0));
        [cb commit];
        [cb waitUntilCompleted];
        best_gpu = std::min(best_gpu, cb.GPUEndTime - cb.GPUStartTime);
      }
      const int dispatches = int(nodes / per_dispatch_nodes);
      std::printf("  %5u nodes | %-34s | %6d dispatches | GPU %8.3f ms (%6.1f GB/s) | CPU encode %7.3f ms\n",
                  nodes, label, dispatches, best_gpu * 1e3, 3.0 * bytes / best_gpu / 1e9, best_enc * 1e3);
    };
    run("1 dispatch per node, serial", 1, MTLDispatchTypeSerial);
    run("1 dispatch per node, concurrent", 1, MTLDispatchTypeConcurrent);
    run("1 dispatch per 64 nodes, serial", 64, MTLDispatchTypeSerial);
    run("1 dispatch for all nodes", int(nodes), MTLDispatchTypeSerial);
  }
}

// ---------------------------------------------------------------------------
// 3. Showdown as GEMM vs O(n) sweep
// ---------------------------------------------------------------------------
// Sorted-sweep showdown: hands sorted ascending by rank; for each hand i,
//   v[i] = sum_{j weaker, card-disjoint} p[j] - sum_{j stronger, card-disjoint} p[j].
// Card removal via per-card running sums (inclusion-exclusion over 52 cards).
struct SweepHands {
  std::vector<uint8_t> c1, c2;
  std::vector<uint16_t> rank;  // ascending
};

void showdown_sweep(const SweepHands& h, const float* p, float* v) {
  const size_t n = h.rank.size();
  std::array<float, 52> card{};
  float total = 0.f;
  for (size_t i = 0; i < n;) {  // wins: ascending
    size_t j = i;
    while (j < n && h.rank[j] == h.rank[i]) ++j;
    for (size_t k = i; k < j; ++k) v[k] = total - card[h.c1[k]] - card[h.c2[k]];
    for (size_t k = i; k < j; ++k) {
      total += p[k];
      card[h.c1[k]] += p[k];
      card[h.c2[k]] += p[k];
    }
    i = j;
  }
  card.fill(0.f);
  total = 0.f;
  for (size_t i = n; i > 0;) {  // losses: descending
    size_t j = i;
    while (j > 0 && h.rank[j - 1] == h.rank[i - 1]) --j;
    for (size_t k = j; k < i; ++k) v[k] -= total - card[h.c1[k]] - card[h.c2[k]];
    for (size_t k = j; k < i; ++k) {
      total += p[k];
      card[h.c1[k]] += p[k];
      card[h.c2[k]] += p[k];
    }
    i = j;
  }
}

SweepHands random_hands(size_t n, std::mt19937& rng) {
  // Card-distinct combos from a 47-card deck (river board removed), random strengths.
  std::vector<std::pair<uint8_t, uint8_t>> all;
  for (uint8_t x = 0; x < 47; ++x)
    for (uint8_t y = x + 1; y < 47; ++y) all.push_back({x, y});
  std::shuffle(all.begin(), all.end(), rng);
  all.resize(std::min(n, all.size()));
  SweepHands h;
  std::vector<uint16_t> r(all.size());
  for (auto& x : r) x = uint16_t(rng() % 3000);
  std::sort(r.begin(), r.end());
  for (size_t i = 0; i < all.size(); ++i) {
    h.c1.push_back(all[i].first);
    h.c2.push_back(all[i].second);
    h.rank.push_back(r[i]);
  }
  return h;
}

double mps_gemm_seconds(gs::metal::Context& ctx, MPSDataType dt, int n, int k, int reps) {
  const size_t esz = dt == MPSDataTypeFloat16 ? 2 : 4;
  id<MTLBuffer> A = ctx.shared_buffer(size_t(n) * n * esz);
  id<MTLBuffer> B = ctx.shared_buffer(size_t(n) * k * esz);
  id<MTLBuffer> C = ctx.shared_buffer(size_t(n) * k * esz);
  std::memset(A.contents, 0, A.length);
  std::memset(B.contents, 0, B.length);
  MPSMatrix* mA = [[MPSMatrix alloc]
      initWithBuffer:A
          descriptor:[MPSMatrixDescriptor matrixDescriptorWithRows:n columns:n rowBytes:n * esz dataType:dt]];
  MPSMatrix* mB = [[MPSMatrix alloc]
      initWithBuffer:B
          descriptor:[MPSMatrixDescriptor matrixDescriptorWithRows:n columns:k rowBytes:k * esz dataType:dt]];
  MPSMatrix* mC = [[MPSMatrix alloc]
      initWithBuffer:C
          descriptor:[MPSMatrixDescriptor matrixDescriptorWithRows:n columns:k rowBytes:k * esz dataType:dt]];
  MPSMatrixMultiplication* mm = [[MPSMatrixMultiplication alloc] initWithDevice:ctx.device()
                                                                  transposeLeft:NO
                                                                 transposeRight:NO
                                                                     resultRows:n
                                                                  resultColumns:k
                                                                interiorColumns:n
                                                                          alpha:1.0
                                                                           beta:0.0];
  double best = 1e9;
  for (int trial = 0; trial < 3; ++trial) {
    id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
    for (int r = 0; r < reps; ++r) [mm encodeToCommandBuffer:cb leftMatrix:mA rightMatrix:mB resultMatrix:mC];
    [cb commit];
    [cb waitUntilCompleted];
    best = std::min(best, (cb.GPUEndTime - cb.GPUStartTime) / reps);
  }
  return best;
}

double accel_gemm_seconds(int n, int k, int reps) {
  std::vector<float> A(size_t(n) * n, 0.5f), B(size_t(n) * k, 0.25f), C(size_t(n) * k);
  double best = 1e9;
  for (int trial = 0; trial < 3; ++trial) {
    auto t0 = Clock::now();
    for (int r = 0; r < reps; ++r)
      cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, n, k, n, 1.f, A.data(), n, B.data(), k, 0.f,
                  C.data(), k);
    best = std::min(best, secs_since(t0) / reps);
  }
  return best;
}

void probe_showdown(gs::metal::Context& ctx) {
  std::printf("\n== Showdown evaluation: dense GEMM V[n x K] = S[n x n] * R[n x K] vs O(n) sweep ==\n");
  std::printf("  K = number of showdown terminals sharing one river board; cost reported per terminal.\n");
  std::printf("  %5s %5s | %12s %12s %12s | %12s %12s %12s %12s\n", "n", "K", "Accel GF/s", "MPS32 GF/s",
              "MPS16 GF/s", "Accel us/t", "MPS32 us/t", "MPS16 us/t", "sweep us/t");
  std::mt19937 rng(42);
  const std::vector<int> ns = g_quick ? std::vector<int>{1081} : std::vector<int>{256, 512, 1081};
  const std::vector<int> ks = g_quick ? std::vector<int>{128} : std::vector<int>{16, 64, 256, 1024};
  for (int n : ns) {
    // Sweep: time per terminal on one core.
    SweepHands h = random_hands(n, rng);
    std::vector<float> p(n), v(n);
    for (auto& x : p) x = float(rng() % 1000) / 1000.f;
    const int sweeps = 20000;
    auto t0 = Clock::now();
    for (int r = 0; r < sweeps; ++r) {
      p[r % n] += 1e-7f;  // defeat hoisting
      showdown_sweep(h, p.data(), v.data());
    }
    const double sweep_t = secs_since(t0) / sweeps;
    volatile float sink = v[0];
    (void)sink;

    for (int k : ks) {
      const double flops = 2.0 * n * n * k;
      const int reps = std::max(3, int(2e9 / flops));
      const double ta = accel_gemm_seconds(n, k, reps);
      const double t32 = mps_gemm_seconds(ctx, MPSDataTypeFloat32, n, k, reps);
      const double t16 = mps_gemm_seconds(ctx, MPSDataTypeFloat16, n, k, reps);
      std::printf("  %5d %5d | %12.0f %12.0f %12.0f | %12.3f %12.3f %12.3f %12.3f\n", n, k, flops / ta / 1e9,
                  flops / t32 / 1e9, flops / t16 / 1e9, ta / k * 1e6, t32 / k * 1e6, t16 / k * 1e6,
                  sweep_t * 1e6);
    }
  }
  std::printf("  (sweep is single-threaded scalar; multiply its throughput by ~#cores for a CPU bound.)\n");
}

}  // namespace

int main(int argc, char** argv) {
  @autoreleasepool {
    for (int i = 1; i < argc; ++i) g_quick |= std::strcmp(argv[i], "--quick") == 0;
    gs::metal::Context ctx;
    std::printf("%s\n%s\n", gs::build_info().c_str(), ctx.description().c_str());
    probe_bandwidth(ctx);
    probe_dispatch(ctx);
    probe_granularity(ctx);
    probe_showdown(ctx);
  }
  return 0;
}
