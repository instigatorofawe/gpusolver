// Bucket-tied training (MC11b; gpusolver/solver_tied.hpp, docs/design/mc11b.md): CudaDevice's tied hooks
// (gpu_device.hpp) on the resident strategy storage. Expansion writes table entries into the rows of the
// device's river boards; contraction sums the rows per bucket in f64, one warp per (node, bucket) over the
// bucket's members in a fixed order with a fixed reduction tree, so the sums do not depend on the launch.
#include "cuda/common.cuh"
#include "cuda/launch.h"

namespace gs::cuda {

namespace {

constexpr uint32_t kNone = 0xFFFFFFFFu;  // kNoTiedBucket

__global__ void tied_write_kernel(const GsTiedRow* rows, const uint32_t* ids, uint32_t n_hands, const float* table,
                                  float none, float* strat) {
  const GsTiedRow r = rows[blockIdx.x];
  const uint32_t* id = ids + size_t(r.slot) * n_hands;
  float* row = strat + r.dev_off;
  for (uint32_t h = threadIdx.x; h < n_hands; h += blockDim.x) {
    const uint32_t b = id[h];
    const float* src = table + r.table + size_t(b) * r.k;
    for (uint32_t a = 0; a < r.k; ++a) row[size_t(a) * r.st + h] = b == kNone ? none : src[a];
  }
}

// One warp per (node, bucket); out[node.table + b * k + a] = sum over the bucket's members.
__global__ void tied_contract_kernel(const GsTiedNodeDev* nodes, uint32_t n_nodes, uint32_t buckets,
                                     const uint64_t* slot_off, uint32_t slots, const uint32_t* begin,
                                     const uint32_t* members, uint32_t n_hands, const float* strat, double* out) {
  const uint32_t warp = (blockIdx.x * blockDim.x + threadIdx.x) >> 5, lane = threadIdx.x & 31u;
  if (warp >= uint64_t(n_nodes) * buckets) return;
  const uint32_t i = warp / buckets, b = warp % buckets;
  const GsTiedNodeDev nd = nodes[i];
  const uint64_t* off = slot_off + size_t(i) * slots;
  const uint32_t m0 = begin[b], m1 = begin[b + 1];
  for (uint32_t a = 0; a < nd.k; ++a) {
    double s = 0;
    for (uint32_t j = m0 + lane; j < m1; j += 32) {
      const uint32_t m = members[j], slot = m / n_hands, h = m % n_hands;
      s += double(strat[off[slot] + size_t(a) * nd.st + h]);
    }
    for (int d = 16; d > 0; d >>= 1) s += __shfl_down_sync(0xFFFFFFFFu, s, d);
    if (lane == 0) out[nd.table + size_t(b) * nd.k + a] = s;
  }
}

}  // namespace

cudaError_t launch_tied_write(const GsTiedRow* rows, uint32_t n_rows, const uint32_t* ids, uint32_t n_hands,
                              const float* table, float none, float* strat, cudaStream_t stream) {
  if (n_rows == 0 || n_hands == 0) return cudaSuccess;
  tied_write_kernel<<<n_rows, 256, 0, stream>>>(rows, ids, n_hands, table, none, strat);
  return cudaGetLastError();
}

cudaError_t launch_tied_contract(const GsTiedNodeDev* nodes, uint32_t n_nodes, uint32_t buckets,
                                 const uint64_t* slot_off, uint32_t slots, const uint32_t* begin,
                                 const uint32_t* members, uint32_t n_hands, const float* strat, double* out,
                                 cudaStream_t stream) {
  const uint64_t warps = uint64_t(n_nodes) * buckets;
  if (warps == 0 || n_hands == 0) return cudaSuccess;
  if (warps > (uint64_t(1) << 31) / 32) return cudaErrorInvalidValue;
  constexpr uint32_t kThreads = 256;
  const uint64_t blocks = (warps * 32 + kThreads - 1) / kThreads;
  tied_contract_kernel<<<uint32_t(blocks), kThreads, 0, stream>>>(nodes, n_nodes, buckets, slot_off, slots, begin,
                                                                   members, n_hands, strat, out);
  return cudaGetLastError();
}

}  // namespace gs::cuda
