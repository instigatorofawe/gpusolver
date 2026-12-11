// The CUDA Omaha terminal kernel's fixed-point scale and gate K2's GPU-vs-CPU bound (PL4g, docs/design/pl4g.md
// §3.1, §3.3), on the host: used by the kernel's host model (tests/cuda/omaha_fixed_model.hpp) and by
// bench/plo_solve's --gpu-check. Header-only, no CUDA.
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

namespace gs::cuda {

// The kernel's scale for one task: S = 62 - L - e (m = largest live opponent reach = f 2^e, L = ceil(log2 n_opp)),
// with live(j) the task's liveness of opponent hand j. Returns false when every live reach is 0 (outputs are then
// payoff x 0). *sum_live gets the f64 sum of the live reach (for the CPU bound).
template <class Live>
bool omaha_fixed_scale(const float* reach, int n_opp, Live live, int* S, double* sum_live) {
  float m = 0;
  double sum = 0;
  for (int j = 0; j < n_opp; ++j)
    if (reach[j] > 0.f && live(j)) {
      m = std::max(m, reach[j]);
      sum += reach[j];
    }
  if (sum_live) *sum_live = sum;
  int e = 0;
  if (m > 0) std::frexp(double(m), &e);
  const int L = n_opp <= 1 ? 0 : int(std::bit_width(uint32_t(n_opp - 1)));
  *S = 62 - L - e;
  return m > 0;
}

// Gate K2's bound for one output (pl4g.md §3.3): one f32 ulp of the larger magnitude, the fixed-point term
// n_opp 2^-(S+1) and the CPU kernel's a-priori f64 term 3 2^K (n_opp + 2^K) 2^-53 sum_live, each times |payoff|
// (and |rake_pay| for the raked term).
inline double omaha_k2_bound(float gpu, float cpu, double payoff, double rake_pay, int n_opp, int k, int S,
                             double sum_live) {
  const float big = std::max(std::fabs(gpu), std::fabs(cpu));
  const double ulp = big > 0 ? double(std::nextafter(big, INFINITY) - big) : 0.0;
  const double fix = double(n_opp) * std::ldexp(1.0, -(S + 1));
  const double f64 = 3.0 * double(1 << k) * double(n_opp + (1 << k)) * std::ldexp(1.0, -53) * sum_live;
  return ulp + (std::fabs(payoff) + std::fabs(rake_pay)) * (fix + f64);
}

}  // namespace gs::cuda
