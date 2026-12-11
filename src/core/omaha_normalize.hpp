// The exact K-card engine's strategy normalization (internal to solver_omaha.cpp and solver_omaha_offload.cpp, so
// the depth-first walk, the river pass and PL4g's batched river pass share one copy of the arithmetic).
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>

namespace gs::omaha_detail {

// dst[a * dst_stride + i] = row-normalized src over actions: x = clamp ? max(src, 0) : src; x / sum_a x (summed in
// action order), or 1 / k where the sum is +0. detail::normalize_rows's arithmetic, with the denominators in a
// caller row (any hand count).
inline void normalize(const float* __restrict src, size_t src_stride, int k, int n, bool clamp, float* __restrict dst,
                      size_t dst_stride, float* __restrict denom) {
#pragma clang fp contract(off)
  const float uniform = 1.0f / float(k);
  for (int a = 0; a < k; ++a) {
    const float* __restrict s = src + size_t(a) * src_stride;
    float* __restrict d = dst + size_t(a) * dst_stride;
    for (int i = 0; i < n; ++i) {
      const float x = clamp ? (s[i] > 0.f ? s[i] : 0.f) : s[i];
      d[i] = x;
      denom[i] = a == 0 ? x : denom[i] + x;
    }
  }
  for (int a = 0; a < k; ++a) {
    float* __restrict d = dst + size_t(a) * dst_stride;
    for (int i = 0; i < n; ++i) d[i] = std::bit_cast<uint32_t>(denom[i]) == 0 ? uniform : d[i] / denom[i];
  }
}

}  // namespace gs::omaha_detail
