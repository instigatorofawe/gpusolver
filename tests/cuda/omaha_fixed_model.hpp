// Host model of the CUDA Omaha terminal kernel (PL4g, docs/design/pl4g.md §3.1, gate K1) and the GPU-vs-CPU bound
// of §3.3 (gate K2). The model computes the kernel's integer arithmetic in the CPU kernel's O(n 2^K) form (subset
// bins, rank-group sweep), so its outputs must equal the device's bit for bit; it is test code, not a backend.
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/omaha_terminal.hpp"

namespace gs::test {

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

// One task of the kernel on the host: out[i] for every traverser hand.
inline void omaha_fixed_terminal(const SubsetIndex& ix, const HandSet& th, const HandSet& oh,
                                 const OmahaRiverRanks* rk, int trav, const OmahaTerminalTask& t, const float* reach,
                                 float* out) {
  using u64 = uint64_t;
  const int nt = th.size(), no = oh.size(), M = ix.per_hand(), K = ix.k();
  const bool sd = t.kind == kOmahaShowdown;
  const uint8_t* gt = sd ? rk->groups(trav, int(t.river)) : nullptr;
  const uint8_t* go = sd ? rk->groups(1 - trav, int(t.river)) : nullptr;
  auto live_o = [&](int j) { return sd ? go[j] != OmahaRiverRanks::kBlocked : (oh.masks[size_t(j)] & t.board) == 0; };
  auto live_t = [&](int i) { return sd ? gt[i] != OmahaRiverRanks::kBlocked : (th.masks[size_t(i)] & t.board) == 0; };
  int S = 0;
  const bool any = omaha_fixed_scale(reach, no, live_o, &S, nullptr);
  const double scale = std::ldexp(1.0, S);
  std::vector<u64> q(size_t(no), 0);
  if (any)
    for (int j = 0; j < no; ++j)
      if (live_o(j)) q[size_t(j)] = u64(std::llrint(double(reach[j]) * scale));
  std::vector<bool> neg(size_t(ix.num_bins()), false);
  for (uint32_t b = 1; b < ix.num_bins(); ++b) neg[b] = (std::popcount(ix.bin_mask(b)) & 1) != 0;
  auto query = [&](const std::vector<u64>& bins, int i) {
    u64 acc = 0;
    const uint32_t* id = ix.ids(trav, i);
    for (int m = 0; m < M; ++m) acc = neg[id[m]] ? acc - bins[id[m]] : acc + bins[id[m]];
    return acc;
  };
  auto same_q = [&](int i) -> u64 {
    const int32_t sj = ix.same_hand(trav, i);
    if (sj < 0) return 0;
    return (K & 1) ? u64(0) - q[size_t(sj)] : q[size_t(sj)];
  };
  auto fin = [&](long long v, long long whole) {
    const double x = std::ldexp(double(v), -S);
    if (t.rake_pay == 0) return float(t.payoff * x);
    const double a = t.payoff * x;
    const double b = t.rake_pay * std::ldexp(double(whole), -S);
    return float(a + b);
  };
  std::vector<u64> bins(size_t(ix.num_bins()), 0);
  if (!sd) {
    u64 total = 0;
    for (int j = 0; j < no; ++j) {
      if (!q[size_t(j)]) continue;
      total += q[size_t(j)];
      const uint32_t* id = ix.ids(1 - trav, j);
      for (int m = 0; m < M; ++m) bins[id[m]] += q[size_t(j)];
    }
    for (int i = 0; i < nt; ++i)
      out[i] = live_t(i) ? fin((long long)(total + query(bins, i) + same_q(i)), 0) : 0.f;
    return;
  }
  const int G = rk->num_groups(int(t.river));
  std::vector<std::vector<int>> tg(static_cast<size_t>(G)), og(static_cast<size_t>(G));
  for (int i = 0; i < nt; ++i)
    if (gt[i] != OmahaRiverRanks::kBlocked) tg[gt[i]].push_back(i);
  for (int j = 0; j < no; ++j)
    if (go[j] != OmahaRiverRanks::kBlocked) og[go[j]].push_back(j);
  std::vector<u64> D(size_t(nt), 0);
  u64 run = 0;
  for (int g = 0; g < G; ++g) {
    for (int i : tg[size_t(g)]) D[size_t(i)] = query(bins, i) + run;
    for (int j : og[size_t(g)]) {
      if (!q[size_t(j)]) continue;
      run += q[size_t(j)];
      const uint32_t* id = ix.ids(1 - trav, j);
      for (int m = 0; m < M; ++m) bins[id[m]] += q[size_t(j)];
    }
    for (int i : tg[size_t(g)]) D[size_t(i)] += query(bins, i) + run;
  }
  for (int i = 0; i < nt; ++i) {
    if (gt[i] == OmahaRiverRanks::kBlocked) {
      out[i] = 0.f;
      continue;
    }
    const u64 all = query(bins, i) + run;
    out[i] = fin((long long)(D[size_t(i)] - all), (long long)(all + same_q(i)));
  }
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

}  // namespace gs::test
