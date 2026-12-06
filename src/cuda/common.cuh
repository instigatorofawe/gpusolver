// Device helpers shared by the CUDA kernels (nvcc only). Metal -> CUDA mapping (docs/design/multiplatform.md
// §5.5):
//   vec<float, L>                      -> Lanes<L> (L floats; elementwise + - *, all IEEE, no FMA)
//   simd_prefix_inclusive_sum          -> warp_inclusive_scan (Hillis-Steele over __shfl_up_sync, fixed order)
//   simd_prefix_exclusive_sum          -> warp_exclusive_scan (the inclusive scan shifted up one lane)
//   simd_broadcast(x, l)               -> warp_broadcast (__shfl_sync)
//   simd_sum                           -> warp_sum (__shfl_xor_sync butterfly; every lane gets the same value)
//   threadgroup_barrier(any flags)     -> __syncthreads() (orders and publishes shared and global memory
//                                         accesses within the block, so mem_device needs no extra fence)
//   threadgroup memory [[threadgroup(0)]] -> extern __shared__ dynamic shared memory
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "cuda/kernels.h"

namespace gs::cuda::dev {

constexpr unsigned kFullMask = 0xffffffffu;
constexpr uint32_t kSegCount = GS_CUDA_SEG_COUNT;
constexpr uint32_t kMaxWarps = GS_CUDA_MAX_WARPS;

template <int L>
struct alignas(4 * L) Lanes {
  float v[L];
};

template <int L>
__device__ __forceinline__ Lanes<L> splat(float s) {
  Lanes<L> r;
#pragma unroll
  for (int l = 0; l < L; ++l) r.v[l] = s;
  return r;
}
template <int L>
__device__ __forceinline__ Lanes<L> operator+(Lanes<L> a, Lanes<L> b) {
#pragma unroll
  for (int l = 0; l < L; ++l) a.v[l] = a.v[l] + b.v[l];
  return a;
}
template <int L>
__device__ __forceinline__ Lanes<L> operator-(Lanes<L> a, Lanes<L> b) {
#pragma unroll
  for (int l = 0; l < L; ++l) a.v[l] = a.v[l] - b.v[l];
  return a;
}
template <int L>
__device__ __forceinline__ Lanes<L> operator*(Lanes<L> a, Lanes<L> b) {
#pragma unroll
  for (int l = 0; l < L; ++l) a.v[l] = a.v[l] * b.v[l];
  return a;
}
template <int L>
__device__ __forceinline__ Lanes<L> operator*(float s, Lanes<L> a) {
#pragma unroll
  for (int l = 0; l < L; ++l) a.v[l] = s * a.v[l];
  return a;
}
template <int L>
__device__ __forceinline__ Lanes<L>& operator+=(Lanes<L>& a, Lanes<L> b) {
  a = a + b;
  return a;
}

// ---- Warp collectives (every lane of the warp must call them) ----

template <int L>
__device__ __forceinline__ Lanes<L> shfl_up(Lanes<L> x, unsigned d) {
#pragma unroll
  for (int l = 0; l < L; ++l) x.v[l] = __shfl_up_sync(kFullMask, x.v[l], d);
  return x;
}
template <int L>
__device__ __forceinline__ Lanes<L> shfl_xor(Lanes<L> x, unsigned m) {
#pragma unroll
  for (int l = 0; l < L; ++l) x.v[l] = __shfl_xor_sync(kFullMask, x.v[l], m);
  return x;
}
template <int L>
__device__ __forceinline__ Lanes<L> warp_broadcast(Lanes<L> x, int src) {
#pragma unroll
  for (int l = 0; l < L; ++l) x.v[l] = __shfl_sync(kFullMask, x.v[l], src);
  return x;
}
// Inclusive prefix sum over the 32 lanes: lane i gets x_0 + ... + x_i (Hillis-Steele, steps 1, 2, 4, 8, 16).
template <int L>
__device__ __forceinline__ Lanes<L> warp_inclusive_scan(Lanes<L> x, uint32_t lane) {
#pragma unroll
  for (unsigned d = 1; d < 32; d <<= 1) {
    const Lanes<L> y = shfl_up(x, d);
    if (lane >= d) x = y + x;
  }
  return x;
}
// Exclusive prefix sum: lane 0 gets 0.
template <int L>
__device__ __forceinline__ Lanes<L> warp_exclusive_scan(Lanes<L> x, uint32_t lane) {
  const Lanes<L> e = shfl_up(warp_inclusive_scan(x, lane), 1);
  return lane == 0 ? splat<L>(0.f) : e;
}
// Sum over the 32 lanes, the same value in every lane (a + b == b + a in IEEE, so the butterfly is symmetric).
template <int L>
__device__ __forceinline__ Lanes<L> warp_sum(Lanes<L> x) {
#pragma unroll
  for (unsigned m = 16; m >= 1; m >>= 1) x = x + shfl_xor(x, m);
  return x;
}

__device__ __forceinline__ float pos(float x) { return x > 0.0f ? x : 0.0f; }
__device__ __forceinline__ bool is_pos_zero(float x) { return __float_as_uint(x) == 0u; }
__device__ __forceinline__ bool sign_bit(float x) { return (__float_as_uint(x) >> 31) != 0u; }

// The kernels' dynamic shared memory (one declaration for every instantiation).
extern __shared__ __align__(16) unsigned char g_dyn_smem[];

}  // namespace gs::cuda::dev

namespace gs::cuda::detail {

// Raises the kernel's dynamic shared memory limit to `bytes` when it exceeds the kernel's current limit (by
// default 48 KiB less the kernel's static shared memory, read with cudaFuncGetAttributes on first use).
// Caches that limit per kernel (`*limit`, one per instantiation, 0 before the first call).
cudaError_t allow_dynamic_smem(const void* kernel, size_t bytes, std::atomic<size_t>* limit);

inline bool valid_threads(int threads) { return threads >= 64 && threads <= 1024 && threads % 32 == 0; }
inline bool valid_lanes(int lanes) { return lanes == 1 || lanes == 2 || lanes == 4; }
inline size_t prefix_bytes(uint32_t concat_stride, int lanes) {
  return ((size_t(concat_stride) + 1) * size_t(lanes) * sizeof(float) + 15) / 16 * 16;
}

}  // namespace gs::cuda::detail
