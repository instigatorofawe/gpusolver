#include "gpusolver/omaha_terminal.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <string>

#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/thread_pool.hpp"

// No fused multiply-adds (as solver_omaha.cpp): the raked showdown's payoff x v + rake_pay x whole must round the
// same on every platform (arm64 and x86 with FMA would otherwise fuse it; hold'em's showdown_raked_f64 likewise).
#pragma clang fp contract(off)

namespace gs {

namespace {

// Global slot of a card subset of size s (1 <= s <= 5): sum of C(52, t) for t < s, plus its colex index.
uint32_t subset_offset(int s) {
  uint32_t o = 0;
  for (int t = 1; t < s; ++t) o += binom52(kNumCards, t);
  return o;
}

// Signs of the M = 2^K - 2 entries of a hand's id list (sizes 1..K-1, each size's C(K, s) entries in a row).
template <int K>
struct SubsetSigns {
  static constexpr int M = (1 << K) - 2;
  std::array<double, size_t(M)> s{};
  constexpr SubsetSigns() {
    int m = 0;
    int c = K;  // C(K, size)
    for (int size = 1; size < K; ++size) {
      for (int j = 0; j < c; ++j) s[size_t(m++)] = (size & 1) ? -1.0 : 1.0;
      c = c * (K - size) / (size + 1);
    }
  }
};

// Positions of the subsets of a K-card hand, in SubsetIndex order: for each size 1..K-1, lexicographic.
std::vector<std::vector<int>> subset_positions(int k) {
  std::vector<std::vector<int>> out;
  for (int size = 1; size < k; ++size) {
    std::vector<int> p(static_cast<size_t>(size));
    for (int i = 0; i < size; ++i) p[size_t(i)] = i;
    for (;;) {
      out.push_back(p);
      int i = size - 1;
      while (i >= 0 && p[size_t(i)] == k - size + i) --i;
      if (i < 0) break;
      ++p[size_t(i)];
      for (int j = i + 1; j < size; ++j) p[size_t(j)] = p[size_t(j - 1)] + 1;
    }
  }
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// SubsetIndex
// ---------------------------------------------------------------------------

SubsetIndex::SubsetIndex(const HandSet& h0, const HandSet& h1) {
  if (h0.k != h1.k || h0.k < 2 || h0.k > kMaxHandCards)
    throw std::invalid_argument("SubsetIndex: both hand sets need the same k in 2..6");
  k_ = h0.k;
  m_ = (1 << k_) - 2;
  const auto pos = subset_positions(k_);
  const uint32_t slots = subset_offset(k_);
  std::vector<uint32_t> map(slots, 0);
  bin_mask_.assign(1, 0);
  const std::array<const HandSet*, 2> hs = {&h0, &h1};
  for (int p = 0; p < 2; ++p) {
    const HandSet& h = *hs[p];
    ids_[p].resize(size_t(h.size()) * size_t(m_));
    for (int i = 0; i < h.size(); ++i) {
      uint32_t* out = ids_[p].data() + size_t(i) * size_t(m_);
      for (int m = 0; m < m_; ++m) {
        const auto& ps = pos[size_t(m)];
        HoleCards sub;
        sub.k = uint8_t(ps.size());
        CardMask mask = 0;
        for (size_t t = 0; t < ps.size(); ++t) {
          sub.c[t] = h.cards[size_t(i)].c[size_t(ps[t])];
          mask |= card_bit(sub.c[t]);
        }
        const uint32_t slot = subset_offset(sub.k) + colex_index(sub);
        uint32_t& id = map[slot];
        if (id == 0) {
          id = num_bins_++;
          bin_mask_.push_back(mask);
        }
        out[m] = id;
      }
    }
  }
  for (int p = 0; p < 2; ++p) {
    const HandSet& t = *hs[p];
    const HandSet& o = *hs[1 - p];
    same_[p].assign(size_t(t.size()), -1);
    // Both lists ascend by colex id: one merge.
    size_t j = 0;
    for (int i = 0; i < t.size(); ++i) {
      while (j < o.ids.size() && o.ids[j] < t.ids[size_t(i)]) ++j;
      if (j < o.ids.size() && o.ids[j] == t.ids[size_t(i)]) same_[p][size_t(i)] = int32_t(j);
    }
  }
}

uint32_t SubsetIndex::count_bins(const HandSet& h0, const HandSet& h1) {
  if (h0.k != h1.k || h0.k < 2 || h0.k > kMaxHandCards)
    throw std::invalid_argument("SubsetIndex: both hand sets need the same k in 2..6");
  const int k = h0.k;
  const auto pos = subset_positions(k);
  std::vector<uint8_t> seen(subset_offset(k), 0);
  uint32_t bins = 1;
  for (const HandSet* h : {&h0, &h1})
    for (const HoleCards& hand : h->cards)
      for (const auto& ps : pos) {
        HoleCards sub;
        sub.k = uint8_t(ps.size());
        for (size_t t = 0; t < ps.size(); ++t) sub.c[t] = hand.c[size_t(ps[t])];
        uint8_t& f = seen[subset_offset(sub.k) + colex_index(sub)];
        bins += f == 0;
        f = 1;
      }
  return bins;
}

size_t SubsetIndex::memory_bytes() const {
  return (ids_[0].size() + ids_[1].size()) * 4 + (same_[0].size() + same_[1].size()) * 4 + bin_mask_.size() * 8;
}

// ---------------------------------------------------------------------------
// OmahaRiverRanks
// ---------------------------------------------------------------------------

OmahaRiverRanks::OmahaRiverRanks(bool exactly_two, const HandSet& h0, const HandSet& h1,
                                 std::vector<std::array<Card, 5>> boards, ThreadPool* pool)
    : boards_(std::move(boards)) {
  if (h0.k != h1.k || h0.k < 2 || h0.k > kMaxHandCards)
    throw std::invalid_argument("OmahaRiverRanks: both hand sets need the same k in 2..6");
  if (!exactly_two && h0.k != 2) throw std::invalid_argument("OmahaRiverRanks: the hold'em rule needs k = 2");
  const size_t nb = boards_.size();
  const std::array<const HandSet*, 2> hs = {&h0, &h1};
  for (int p = 0; p < 2; ++p) {
    n_[p] = size_t(hs[p]->size());
    group_[p].assign(nb * n_[p], kBlocked);
  }
  masks_.resize(nb);
  groups_n_.assign(nb, 0);
  rank_.assign(nb * 256, 0);
  for (size_t b = 0; b < nb; ++b) {
    CardMask m = 0;
    for (Card c : boards_[b]) {
      if (c >= kNumCards || (m & card_bit(c))) throw std::invalid_argument("OmahaRiverRanks: bad board");
      m |= card_bit(c);
    }
    masks_[b] = m;
  }

  auto build = [&](size_t b, std::vector<HandRank>& r0, std::vector<HandRank>& r1, std::vector<uint64_t>& seen,
                   std::vector<uint8_t>& gmap) {
    const std::span<const Card> board(boards_[b].data(), 5);
    std::array<std::vector<HandRank>*, 2> rs = {&r0, &r1};
    if (exactly_two) {
      const OmahaBoardEval ev(board);
      for (int p = 0; p < 2; ++p) {
        rs[p]->resize(n_[p]);
        ev.rank_list(hs[p]->cards, *rs[p]);
      }
    } else {
      const BoardEval ev(board);
      for (int p = 0; p < 2; ++p) {
        rs[p]->resize(n_[p]);
        for (size_t i = 0; i < n_[p]; ++i) {
          const HoleCards& h = hs[p]->cards[i];
          (*rs[p])[i] = ev.rank_or_none(Hole{h.c[0], h.c[1]});
        }
      }
    }
    seen.assign(1024, 0);
    for (int p = 0; p < 2; ++p)
      for (size_t i = 0; i < n_[p]; ++i) {
        if (hs[p]->masks[i] & masks_[b]) continue;
        const HandRank r = (*rs[p])[i];
        seen[r >> 6] |= uint64_t{1} << (r & 63);
      }
    int g = 0;
    for (int w = 0; w < 1024; ++w) {
      uint64_t bits = seen[size_t(w)];
      while (bits) {
        const int t = std::countr_zero(bits);
        bits &= bits - 1;
        const HandRank r = HandRank(w * 64 + t);
        if (g >= 255)
          throw std::runtime_error("OmahaRiverRanks: more than 255 distinct ranks on one board");
        gmap[r] = uint8_t(g);
        rank_[b * 256 + size_t(g)] = r;
        ++g;
      }
    }
    groups_n_[b] = uint16_t(g);
    for (int p = 0; p < 2; ++p) {
      uint8_t* out = group_[p].data() + b * n_[p];
      for (size_t i = 0; i < n_[p]; ++i)
        out[i] = (hs[p]->masks[i] & masks_[b]) ? kBlocked : gmap[(*rs[p])[i]];
    }
  };

  if (pool && pool->num_threads() > 1 && nb > 1) {
    pool->parallel_for(0, nb, 1, [&](size_t b, int) {
      std::vector<HandRank> r0, r1;
      std::vector<uint64_t> seen;
      std::vector<uint8_t> gmap(65536);
      build(b, r0, r1, seen, gmap);
    });
  } else {
    std::vector<HandRank> r0, r1;
    std::vector<uint64_t> seen;
    std::vector<uint8_t> gmap(65536);
    for (size_t b = 0; b < nb; ++b) build(b, r0, r1, seen, gmap);
  }
}

size_t OmahaRiverRanks::memory_bytes() const {
  return group_[0].size() + group_[1].size() + rank_.size() * 2 + groups_n_.size() * 2 + masks_.size() * 8 +
         boards_.size() * 5;
}

// ---------------------------------------------------------------------------
// Kernels
// ---------------------------------------------------------------------------

void TerminalScratch::reserve(uint32_t num_bins, int n_trav, int n_opp) {
  if (bins.size() < num_bins) bins.resize(num_bins);
  if (run.size() < num_bins) run.resize(num_bins);
  if (all.size() < size_t(n_trav)) all.resize(size_t(n_trav));
  if (lt.size() < size_t(n_trav)) lt.resize(size_t(n_trav));
  if (ord_t.size() < size_t(n_trav)) ord_t.resize(size_t(n_trav));
  if (ord_o.size() < size_t(n_opp)) ord_o.resize(size_t(n_opp));
}

size_t TerminalScratch::bytes() const {
  return (bins.size() + run.size() + all.size() + lt.size()) * 8 + (ord_t.size() + ord_o.size()) * 4;
}

namespace {

template <int K>
inline constexpr SubsetSigns<K> kSigns{};

template <int K>
inline constexpr double kSameSign = (K & 1) ? -1.0 : 1.0;  // sign of the identical-hand term W(H)

template <int K>
inline void add_hand(double* __restrict bins, const uint32_t* __restrict id, double r) {
  for (int m = 0; m < SubsetSigns<K>::M; ++m) bins[id[m]] += r;
}

// total + sum_m sign_m bins[id_m]: the reach compatible with the hand, without the identical-hand term.
template <int K>
inline double query(const double* __restrict bins, const uint32_t* __restrict id, double total) {
  double acc = total;
  for (int m = 0; m < SubsetSigns<K>::M; ++m) acc += kSigns<K>.s[size_t(m)] * bins[id[m]];
  return acc;
}

template <int K>
void fold_impl(const SubsetIndex& ix, const HandSet& th, const HandSet& oh, int trav, CardMask board,
               const float* __restrict reach, double payoff, float* __restrict out, TerminalScratch& s) {
  constexpr int M = SubsetSigns<K>::M;
  const int nt = th.size(), no = oh.size();
  s.reserve(ix.num_bins(), nt, no);
  double* bins = s.bins.data();
  std::fill(bins, bins + ix.num_bins(), 0.0);
  double total = 0;
  const uint32_t* oid = ix.ids(1 - trav, 0);
  const CardMask* om = oh.masks.data();
  for (int j = 0; j < no; ++j) {
    if (om[j] & board) continue;
    const double r = reach[j];
    if (r == 0) continue;
    total += r;
    add_hand<K>(bins, oid + size_t(j) * M, r);
  }
  const uint32_t* tid = ix.ids(trav, 0);
  const CardMask* tm = th.masks.data();
  for (int i = 0; i < nt; ++i) {
    if (tm[i] & board) {
      out[i] = 0.f;
      continue;
    }
    double acc = query<K>(bins, tid + size_t(i) * M, total);
    const int32_t sj = ix.same_hand(trav, i);
    if (sj >= 0) acc += kSameSign<K> * double(reach[sj]);
    out[i] = float(payoff * acc);
  }
}

template <int K>
void showdown_impl(const SubsetIndex& ix, const OmahaRiverRanks& rk, int trav, int b, const float* __restrict reach,
                   double payoff, double rake_pay, float* __restrict out, TerminalScratch& s) {
  constexpr int M = SubsetSigns<K>::M;
  const int nt = rk.num_hands(trav), no = rk.num_hands(1 - trav);
  const uint8_t* __restrict gt = rk.groups(trav, b);
  const uint8_t* __restrict go = rk.groups(1 - trav, b);
  const int G = rk.num_groups(b);
  s.reserve(ix.num_bins(), nt, no);

  // Counting sort of both lists by group (stable: index order within a group).
  std::array<uint32_t, 257> bt{}, bo{};
  for (int i = 0; i < nt; ++i)
    if (gt[i] != OmahaRiverRanks::kBlocked) ++bt[size_t(gt[i]) + 1];
  for (int j = 0; j < no; ++j)
    if (go[j] != OmahaRiverRanks::kBlocked) ++bo[size_t(go[j]) + 1];
  for (int g = 0; g < G; ++g) {
    bt[size_t(g) + 1] += bt[size_t(g)];
    bo[size_t(g) + 1] += bo[size_t(g)];
  }
  {
    std::array<uint32_t, 256> ct{}, co{};
    for (int g = 0; g < G; ++g) {
      ct[size_t(g)] = bt[size_t(g)];
      co[size_t(g)] = bo[size_t(g)];
    }
    uint32_t* ot = s.ord_t.data();
    uint32_t* oo = s.ord_o.data();
    for (int i = 0; i < nt; ++i)
      if (gt[i] != OmahaRiverRanks::kBlocked) ot[ct[gt[i]]++] = uint32_t(i);
    for (int j = 0; j < no; ++j)
      if (go[j] != OmahaRiverRanks::kBlocked) oo[co[go[j]]++] = uint32_t(j);
  }
  const uint32_t* ot = s.ord_t.data();
  const uint32_t* oo = s.ord_o.data();
  const uint32_t* tid = ix.ids(trav, 0);
  const uint32_t* oid = ix.ids(1 - trav, 0);
  const uint32_t nbins = ix.num_bins();

  // Pass 1, in index order (sequential reads of the id lists): the whole compatible reach of every live traverser
  // hand.
  double* bins = s.bins.data();
  std::fill(bins, bins + nbins, 0.0);
  double total = 0;
  for (int j = 0; j < no; ++j) {
    if (go[j] == OmahaRiverRanks::kBlocked) continue;
    const double r = reach[j];
    if (r == 0) continue;
    total += r;
    add_hand<K>(bins, oid + size_t(j) * M, r);
  }
  double* all = s.all.data();
  for (int i = 0; i < nt; ++i) {
    if (gt[i] == OmahaRiverRanks::kBlocked) {
      out[i] = 0.f;
      continue;
    }
    all[i] = query<K>(bins, tid + size_t(i) * M, total);
  }

  // Pass 2: groups ascending; lt before adding the group's opponent hands, le after.
  double* run = s.run.data();
  std::fill(run, run + nbins, 0.0);
  double run_total = 0;
  double* lt = s.lt.data();
  for (int g = 0; g < G; ++g) {
    const uint32_t t0 = bt[size_t(g)], t1 = bt[size_t(g) + 1];
    for (uint32_t q = t0; q < t1; ++q) lt[q] = query<K>(run, tid + size_t(ot[q]) * M, run_total);
    for (uint32_t q = bo[size_t(g)]; q < bo[size_t(g) + 1]; ++q) {
      const uint32_t j = oo[q];
      const double r = reach[j];
      if (r == 0) continue;
      run_total += r;
      add_hand<K>(run, oid + size_t(j) * M, r);
    }
    for (uint32_t q = t0; q < t1; ++q) {
      const uint32_t i = ot[q];
      const double le = query<K>(run, tid + size_t(i) * M, run_total);
      const double v = (lt[q] + le) - all[i];
      if (rake_pay == 0) {
        out[i] = float(payoff * v);
      } else {
        // The rake term needs the whole compatible reach: add the identical hand's term the queries leave out.
        const int32_t sj = ix.same_hand(trav, int(i));
        const double whole = sj >= 0 ? all[i] + kSameSign<K> * double(reach[sj]) : all[i];
        out[i] = float(payoff * v + rake_pay * whole);
      }
    }
  }
}

}  // namespace

void k_fold(const SubsetIndex& ix, const HandSet& th, const HandSet& oh, int trav, CardMask board,
            const float* reach, double payoff, float* out, TerminalScratch& s) {
  switch (ix.k()) {
    case 2: return fold_impl<2>(ix, th, oh, trav, board, reach, payoff, out, s);
    case 3: return fold_impl<3>(ix, th, oh, trav, board, reach, payoff, out, s);
    case 4: return fold_impl<4>(ix, th, oh, trav, board, reach, payoff, out, s);
    case 5: return fold_impl<5>(ix, th, oh, trav, board, reach, payoff, out, s);
    case 6: return fold_impl<6>(ix, th, oh, trav, board, reach, payoff, out, s);
    default: throw std::logic_error("k_fold: bad k");
  }
}

void k_showdown(const SubsetIndex& ix, const OmahaRiverRanks& ranks, int trav, int b, const float* reach,
                double payoff, double rake_pay, float* out, TerminalScratch& s) {
  switch (ix.k()) {
    case 2: return showdown_impl<2>(ix, ranks, trav, b, reach, payoff, rake_pay, out, s);
    case 3: return showdown_impl<3>(ix, ranks, trav, b, reach, payoff, rake_pay, out, s);
    case 4: return showdown_impl<4>(ix, ranks, trav, b, reach, payoff, rake_pay, out, s);
    case 5: return showdown_impl<5>(ix, ranks, trav, b, reach, payoff, rake_pay, out, s);
    case 6: return showdown_impl<6>(ix, ranks, trav, b, reach, payoff, rake_pay, out, s);
    default: throw std::logic_error("k_showdown: bad k");
  }
}

}  // namespace gs
