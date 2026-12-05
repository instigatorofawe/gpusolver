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
