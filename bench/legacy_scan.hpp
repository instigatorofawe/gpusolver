// The M5 first-pass CPU scan kernels (before the kernels-branch tuning), kept verbatim for A/B
// comparison in terminal_bench: SIMD lanes across terminals, but the reach of each lane is gathered with a
// scalar load per entry and outputs are scattered one lane at a time.
#pragma once

#include <array>

#include "gpusolver/terminal_eval.hpp"

namespace gs::legacy {

template <int W>
struct Lanes {
  using type = float __attribute__((ext_vector_type(W)));
};
template <>
struct Lanes<1> {
  using type = float;
};

inline constexpr int kMaxConcat = 3 * kNumCombos;

template <int W>
inline void showdown_scan(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                   float* const* out) {
  using V = typename Lanes<W>::type;
  alignas(64) thread_local static V P[kMaxConcat + 1];  // exclusive prefix over concat order

  const int nt = ix.n_trav(), nv = ix.n_valid_opp(b);
  const uint16_t* order = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const uint16_t* seg = &ix.segments()[size_t(b) * kSegCount];
  const TravLookup* lk = &ix.lookups()[size_t(b) * nt];
  const int len = seg[kSegCount - 1];

  V acc = V(0);
  for (int k = 0; k < len; ++k) {
    P[k] = acc;
    const int j = order[k];
    if constexpr (W == 1) {
      acc += reach[0][j];
    } else {
      V x;
      for (int w = 0; w < W; ++w) x[w] = reach[w][j];
      acc += x;
    }
  }
  P[len] = acc;

  V pay;
  if constexpr (W == 1) pay = payoff[0];
  else for (int w = 0; w < W; ++w) pay[w] = payoff[w];

  const V total = P[nv];
  for (int i = 0; i < nt; ++i) {
    const TravLookup L = lk[i];
    V v = V(0);
    if (L.valid) {
      const int s1 = seg[1 + L.c1], e1 = seg[2 + L.c1];
      const int s2 = seg[1 + L.c2], e2 = seg[2 + L.c2];
      const V win = P[L.g_lt] - (P[L.c1_lt] - P[s1]) - (P[L.c2_lt] - P[s2]);
      const V lose = (total - P[L.g_le]) - (P[e1] - P[L.c1_le]) - (P[e2] - P[L.c2_le]);
      v = pay * (win - lose);
    }
    if constexpr (W == 1) out[0][i] = v;
    else for (int w = 0; w < W; ++w) out[w][i] = v[w];
  }
}

template <int W>
inline void fold_scan(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
               float* const* out) {
  using V = typename Lanes<W>::type;
  std::array<V, kNumCards> csum;  // per-card opponent reach
  const int nt = ix.n_trav();
  const uint16_t* order = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const uint16_t* seg = &ix.segments()[size_t(b) * kSegCount];
  const TravLookup* lk = &ix.lookups()[size_t(b) * nt];
  const auto& same = ix.same_hand();

  auto gather = [&](int j) -> V {
    if constexpr (W == 1) {
      return reach[0][j];
    } else {
      V x;
      for (int w = 0; w < W; ++w) x[w] = reach[w][j];
      return x;
    }
  };

  V total2 = V(0);  // each valid opponent hand appears in exactly two card lists
  for (int c = 0; c < kNumCards; ++c) {
    V s = V(0);
    for (int k = seg[1 + c]; k < seg[2 + c]; ++k) s += gather(order[k]);
    csum[c] = s;
    total2 += s;
  }
  const V total = total2 * 0.5f;

  V pay;
  if constexpr (W == 1) pay = payoff[0];
  else for (int w = 0; w < W; ++w) pay[w] = payoff[w];

  for (int i = 0; i < nt; ++i) {
    const TravLookup L = lk[i];
    V v = V(0);
    if (L.valid) {
      const V s = same[i] >= 0 ? gather(same[i]) : V(0);
      v = pay * (total - csum[L.c1] - csum[L.c2] + s);
    }
    if constexpr (W == 1) out[0][i] = v;
    else for (int w = 0; w < W; ++w) out[w][i] = v[w];
  }
}

}  // namespace gs::legacy
