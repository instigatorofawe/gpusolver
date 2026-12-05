// Hardware-probe and smoke-test kernels. Not used by the solver.
#include <metal_stdlib>
using namespace metal;

kernel void noop(device float* out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {}

kernel void vec_add(device const float* a [[buffer(0)]],
                    device const float* b [[buffer(1)]],
                    device float*       c [[buffer(2)]],
                    constant uint&      n [[buffer(3)]],
                    uint gid [[thread_position_in_grid]]) {
  if (gid < n) c[gid] = a[gid] + b[gid];
}

// STREAM-style triad: a = b + s*c, on float4 (16 B per element per stream).
kernel void triad_f4(device float4*       a [[buffer(0)]],
                     device const float4* b [[buffer(1)]],
                     device const float4* c [[buffer(2)]],
                     constant float&      s [[buffer(3)]],
                     constant uint&       n [[buffer(4)]],
                     uint gid [[thread_position_in_grid]]) {
  if (gid < n) a[gid] = b[gid] + s * c[gid];
}
