#include <vector>

#include "metal/context.h"
#include "test_framework.hpp"

TEST(metal_vec_add_on_shared_memory) {
  gs::metal::Context ctx;
  const uint32_t n = 1000003;  // deliberately not a multiple of the threadgroup size
  id<MTLBuffer> a = ctx.shared_buffer(n * sizeof(float));
  id<MTLBuffer> b = ctx.shared_buffer(n * sizeof(float));
  id<MTLBuffer> c = ctx.shared_buffer(n * sizeof(float));
  auto* pa = static_cast<float*>(a.contents);
  auto* pb = static_cast<float*>(b.contents);
  for (uint32_t i = 0; i < n; ++i) {
    pa[i] = float(i);
    pb[i] = 0.5f * float(i);
  }

  id<MTLComputePipelineState> pso = ctx.pipeline("vec_add");
  id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setBuffer:a offset:0 atIndex:0];
  [enc setBuffer:b offset:0 atIndex:1];
  [enc setBuffer:c offset:0 atIndex:2];
  [enc setBytes:&n length:sizeof(n) atIndex:3];
  [enc dispatchThreads:MTLSizeMake(n, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(pso.maxTotalThreadsPerThreadgroup, 1, 1)];
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  CHECK(cb.status == MTLCommandBufferStatusCompleted);

  // Unified memory: read results directly, no blit/copy.
  const auto* pc = static_cast<const float*>(c.contents);
  int bad = 0;
  for (uint32_t i = 0; i < n; ++i) bad += pc[i] != 1.5f * float(i);
  CHECK_EQ(bad, 0);
}

// ---------------------------------------------------------------------------
// GPU terminal-evaluation kernels vs the naive CPU reference.
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>
#include <string>

#include "gpusolver/terminal_eval.hpp"

namespace {

std::vector<gs::Hole> random_holes(std::mt19937& rng, int n) {
  std::vector<gs::Hole> v;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b) v.push_back({gs::Card(b), gs::Card(a)});
  std::shuffle(v.begin(), v.end(), rng);
  v.resize(n);
  return v;
}

template <class T>
id<MTLBuffer> upload(gs::metal::Context& ctx, const std::vector<T>& v) {
  id<MTLBuffer> b = ctx.shared_buffer(std::max<size_t>(16, v.size() * sizeof(T)));
  std::memcpy(b.contents, v.data(), v.size() * sizeof(T));
  return b;
}

void check_gpu_terminal_kernel(bool fold, int lanes, int tg) {
  gs::metal::Context ctx;
  std::mt19937 rng(5 + lanes);
  std::vector<std::array<gs::Card, 5>> boards;
  for (int b = 0; b < 5; ++b) {
    std::array<gs::Card, 52> deck;
    for (int i = 0; i < 52; ++i) deck[i] = gs::Card(i);
    std::shuffle(deck.begin(), deck.end(), rng);
    boards.push_back({deck[0], deck[1], deck[2], deck[3], deck[4]});
  }
  gs::RiverTerminalIndex ix(random_holes(rng, 230), random_holes(rng, 310), boards);
  const int B = ix.n_boards(), nt = ix.n_trav(), no = ix.n_opp(), K = 8;

  std::uniform_real_distribution<float> u(0.f, 1.f);
  std::vector<float> reach(size_t(K) * B * no), pay(K);
  for (auto& x : reach) x = u(rng) < 0.2f ? 0.f : u(rng);
  for (auto& x : pay) x = 0.5f + u(rng);
  id<MTLBuffer> bR = upload(ctx, reach), bP = upload(ctx, pay);
  id<MTLBuffer> bO = ctx.shared_buffer(size_t(K) * B * nt * sizeof(float));
  id<MTLBuffer> bOrd = upload(ctx, ix.concat_order()), bSeg = upload(ctx, ix.segments());
  id<MTLBuffer> bLk = upload(ctx, ix.lookups()), bSame = upload(ctx, ix.same_hand());
  struct {
    uint32_t n_trav, n_opp, trav_stride, opp_stride, concat_stride, n_boards, n_terminals, board_offset, mode;
  } params{uint32_t(nt), uint32_t(no), uint32_t(nt), uint32_t(no), uint32_t(ix.concat_stride()), uint32_t(B),
           uint32_t(K), 0, 0};

  const std::string name = std::string(fold ? "fold_scan_l" : "showdown_scan_l") + std::to_string(lanes);
  id<MTLComputePipelineState> pso = ctx.pipeline(name);
  id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setBuffer:bR offset:0 atIndex:0];
  [enc setBuffer:bO offset:0 atIndex:1];
  [enc setBuffer:bP offset:0 atIndex:2];
  [enc setBuffer:bOrd offset:0 atIndex:3];
  [enc setBuffer:bSeg offset:0 atIndex:4];
  [enc setBuffer:bLk offset:0 atIndex:5];
  [enc setBytes:&params length:sizeof(params) atIndex:6];
  [enc setBuffer:bSame offset:0 atIndex:7];
  if (!fold)
    [enc setThreadgroupMemoryLength:((ix.concat_stride() + 1) * lanes * sizeof(float) + 15) / 16 * 16 atIndex:0];
  [enc dispatchThreadgroups:MTLSizeMake(K / lanes, B, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  CHECK(cb.status == MTLCommandBufferStatusCompleted);

  const float* out = static_cast<const float*>(bO.contents);
  std::vector<float> ref(nt);
  double worst = 0;
  for (int k = 0; k < K; ++k)
    for (int b = 0; b < B; ++b) {
      const float* r = &reach[(size_t(k) * B + b) * no];
      if (fold) gs::fold_naive(ix, b, r, pay[k], ref.data());
      else gs::showdown_naive(ix, b, r, pay[k], ref.data());
      double scale = 0;
      for (int j = 0; j < no; ++j) scale += r[j];
      scale *= pay[k];
      const float* o = out + (size_t(k) * B + b) * nt;
      for (int i = 0; i < nt; ++i) worst = std::max(worst, std::fabs(double(o[i]) - ref[i]) / scale);
    }
  CHECK(worst < 1e-5);
}

}  // namespace

TEST(metal_showdown_scan_matches_naive) {
  for (int lanes : {1, 2, 4})
    for (int tg : {64, 256, 512}) check_gpu_terminal_kernel(false, lanes, tg);
}

TEST(metal_fold_scan_matches_naive) {
  for (int lanes : {1, 2, 4})
    for (int tg : {64, 256}) check_gpu_terminal_kernel(true, lanes, tg);
}
