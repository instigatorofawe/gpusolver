#include "gpusolver/terminal_eval.hpp"

#include <omp/HandEvaluator.h>

#include <algorithm>
#include <cassert>
#include <stdexcept>

namespace gs {

namespace {

inline bool conflicts(const Hole& a, const Hole& b) { return (a.mask() & b.mask()) != 0; }

// SIMD lane vector of W floats (clang/GCC vector extension; lowers to NEON).
template <int W>
struct Lanes {
  using type = float __attribute__((ext_vector_type(W)));
};
template <>
struct Lanes<1> {
  using type = float;
};

inline constexpr int kMaxConcat = 3 * kNumCombos;

}  // namespace

RiverTerminalIndex::RiverTerminalIndex(std::vector<Hole> trav, std::vector<Hole> opp,
                                       std::vector<std::array<Card, 5>> boards)
    : trav_(std::move(trav)), opp_(std::move(opp)), boards_(std::move(boards)) {
  const int nt = n_trav(), no = n_opp(), nb = n_boards();
  if (nt > kNumCombos || no > kNumCombos) throw std::invalid_argument("too many hands");
  concat_stride_ = 3 * no;
  trav_rank_.assign(size_t(nb) * nt, 0);
  opp_rank_.assign(size_t(nb) * no, 0);
  n_valid_opp_.assign(nb, 0);
  n_valid_trav_.assign(nb, 0);
  concat_order_.assign(size_t(nb) * concat_stride_, 0);
  seg_.assign(size_t(nb) * kSegCount, 0);
  lookup_.assign(size_t(nb) * nt, TravLookup{});
  trav_sorted_.assign(size_t(nb) * nt, 0);

  same_hand_.assign(nt, -1);
  for (int i = 0; i < nt; ++i)
    for (int j = 0; j < no; ++j)
      if (trav_[i].mask() == opp_[j].mask()) same_hand_[i] = int16_t(j);

  static const omp::HandEvaluator eval;
  std::vector<uint16_t> sorted_opp, sorted_rank;
  std::array<std::vector<uint16_t>, kNumCards> card_lists;   // opp indices, rank-ascending
  std::array<std::vector<uint16_t>, kNumCards> card_ranks;

  for (int b = 0; b < nb; ++b) {
    const auto& bc = boards_[b];
    omp::Hand bh = omp::Hand::empty();
    CardMask bm = 0;
    for (Card c : bc) {
      bh += omp::Hand(c);
      bm |= card_bit(c);
    }
    auto rank_of_hole = [&](const Hole& h) -> uint16_t {
      if (h.mask() & bm) return 0;
      return eval.evaluate(bh + omp::Hand(h.c1) + omp::Hand(h.c2));  // always >= 4096
    };
    uint16_t* tr = &trav_rank_[size_t(b) * nt];
    uint16_t* orank = &opp_rank_[size_t(b) * no];
    for (int i = 0; i < nt; ++i) tr[i] = rank_of_hole(trav_[i]);
    for (int j = 0; j < no; ++j) orank[j] = rank_of_hole(opp_[j]);

    // Global segment: valid opponent hands, rank ascending.
    sorted_opp.clear();
    for (int j = 0; j < no; ++j)
      if (orank[j]) sorted_opp.push_back(uint16_t(j));
    std::stable_sort(sorted_opp.begin(), sorted_opp.end(),
                     [&](uint16_t a, uint16_t c) { return orank[a] < orank[c]; });
    const int nv = int(sorted_opp.size());
    n_valid_opp_[b] = uint16_t(nv);
    sorted_rank.resize(nv);
    for (int k = 0; k < nv; ++k) sorted_rank[k] = orank[sorted_opp[k]];

    for (auto& l : card_lists) l.clear();
    for (auto& l : card_ranks) l.clear();
    for (uint16_t j : sorted_opp) {
      for (Card c : {opp_[j].c1, opp_[j].c2}) {
        card_lists[c].push_back(j);
        card_ranks[c].push_back(orank[j]);
      }
    }

    uint16_t* order = &concat_order_[size_t(b) * concat_stride_];
    uint16_t* seg = &seg_[size_t(b) * kSegCount];
    int pos = 0;
    seg[0] = 0;
    for (int k = 0; k < nv; ++k) order[pos++] = sorted_opp[k];
    for (int c = 0; c < kNumCards; ++c) {
      seg[1 + c] = uint16_t(pos);
      for (uint16_t j : card_lists[c]) order[pos++] = j;
    }
    seg[kSegCount - 1] = uint16_t(pos);
    assert(pos == 3 * nv);

    TravLookup* lk = &lookup_[size_t(b) * nt];
    uint16_t* ts = &trav_sorted_[size_t(b) * nt];
    int ntv = 0;
    for (int i = 0; i < nt; ++i) {
      TravLookup& L = lk[i];
      L.c1 = trav_[i].c1;
      L.c2 = trav_[i].c2;
      const uint16_t r = tr[i];
      if (!r) continue;  // valid = 0
      L.valid = 1;
      ts[ntv++] = uint16_t(i);
      auto lo = [](const std::vector<uint16_t>& v, uint16_t x) {
        return uint16_t(std::lower_bound(v.begin(), v.end(), x) - v.begin());
      };
      auto hi = [](const std::vector<uint16_t>& v, uint16_t x) {
        return uint16_t(std::upper_bound(v.begin(), v.end(), x) - v.begin());
      };
      L.g_lt = lo(sorted_rank, r);
      L.g_le = hi(sorted_rank, r);
      L.c1_lt = uint16_t(seg[1 + L.c1] + lo(card_ranks[L.c1], r));
      L.c1_le = uint16_t(seg[1 + L.c1] + hi(card_ranks[L.c1], r));
      L.c2_lt = uint16_t(seg[1 + L.c2] + lo(card_ranks[L.c2], r));
      L.c2_le = uint16_t(seg[1 + L.c2] + hi(card_ranks[L.c2], r));
    }
    std::stable_sort(ts, ts + ntv, [&](uint16_t a, uint16_t c) { return tr[a] < tr[c]; });
    n_valid_trav_[b] = uint16_t(ntv);
  }
}

// ---------------------------------------------------------------------------
// Reference kernels
// ---------------------------------------------------------------------------

void showdown_naive(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  const auto& T = ix.trav_holes();
  const auto& O = ix.opp_holes();
  for (int i = 0; i < ix.n_trav(); ++i) {
    const uint16_t ri = ix.trav_rank(b, i);
    double v = 0;
    if (ri) {
      for (int j = 0; j < ix.n_opp(); ++j) {
        const uint16_t rj = ix.opp_rank(b, j);
        if (!rj || conflicts(T[i], O[j])) continue;
        v += (ri > rj) ? reach[j] : (ri < rj) ? -double(reach[j]) : 0.0;
      }
    }
    out[i] = float(payoff * v);
  }
}

void fold_naive(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  const auto& T = ix.trav_holes();
  const auto& O = ix.opp_holes();
  for (int i = 0; i < ix.n_trav(); ++i) {
    double v = 0;
    if (ix.trav_rank(b, i)) {
      for (int j = 0; j < ix.n_opp(); ++j)
        if (ix.opp_rank(b, j) && !conflicts(T[i], O[j])) v += reach[j];
    }
    out[i] = float(payoff * v);
  }
}

// ---------------------------------------------------------------------------
// Sweep (f64 running sums with per-card bins)
// ---------------------------------------------------------------------------

void showdown_sweep_f64(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  const int nt = ix.n_trav(), nv = ix.n_valid_opp(b), ntv = ix.n_valid_trav(b);
  const uint16_t* opp_sorted = &ix.concat_order()[size_t(b) * ix.concat_stride()];  // global segment
  const uint16_t* ts = &ix.trav_sorted()[size_t(b) * nt];
  const auto& O = ix.opp_holes();
  const auto& T = ix.trav_holes();
  std::fill(out, out + nt, 0.f);

  std::array<double, kNumCards> bins{};
  double sum = 0;
  int j = 0;
  for (int k = 0; k < ntv; ++k) {  // wins: ascending
    const int i = ts[k];
    const uint16_t r = ix.trav_rank(b, i);
    while (j < nv && ix.opp_rank(b, opp_sorted[j]) < r) {
      const int o = opp_sorted[j++];
      const double p = reach[o];
      if (p != 0) {
        sum += p;
        bins[O[o].c1] += p;
        bins[O[o].c2] += p;
      }
    }
    out[i] = float(payoff * (sum - bins[T[i].c1] - bins[T[i].c2]));
  }
  bins.fill(0);
  sum = 0;
  j = nv - 1;
  for (int k = ntv - 1; k >= 0; --k) {  // losses: descending
    const int i = ts[k];
    const uint16_t r = ix.trav_rank(b, i);
    while (j >= 0 && ix.opp_rank(b, opp_sorted[j]) > r) {
      const int o = opp_sorted[j--];
      const double p = reach[o];
      if (p != 0) {
        sum += p;
        bins[O[o].c1] += p;
        bins[O[o].c2] += p;
      }
    }
    out[i] -= float(payoff * (sum - bins[T[i].c1] - bins[T[i].c2]));
  }
}

void fold_bins_f64(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  const int nt = ix.n_trav(), nv = ix.n_valid_opp(b);
  const uint16_t* opp_sorted = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const auto& O = ix.opp_holes();
  const auto& T = ix.trav_holes();
  const auto& same = ix.same_hand();
  std::array<double, kNumCards> bins{};
  double sum = 0;
  for (int k = 0; k < nv; ++k) {
    const int o = opp_sorted[k];
    const double p = reach[o];
    if (p != 0) {
      sum += p;
      bins[O[o].c1] += p;
      bins[O[o].c2] += p;
    }
  }
  for (int i = 0; i < nt; ++i) {
    if (!ix.trav_rank(b, i)) {
      out[i] = 0.f;
      continue;
    }
    const double s = same[i] >= 0 ? reach[same[i]] : 0.0;
    out[i] = float(payoff * (sum - bins[T[i].c1] - bins[T[i].c2] + s));
  }
}

// ---------------------------------------------------------------------------
// Prefix-scan formulation, W terminals per pass
// ---------------------------------------------------------------------------

template <int W>
void showdown_scan(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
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
void fold_scan(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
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

template void showdown_scan<1>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*);
template void showdown_scan<4>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*);
template void showdown_scan<8>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*);
template void fold_scan<1>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*);
template void fold_scan<4>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*);
template void fold_scan<8>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*);

}  // namespace gs
