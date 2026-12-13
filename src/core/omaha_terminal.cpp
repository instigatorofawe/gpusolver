#include "gpusolver/omaha_terminal.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <stdexcept>
#include <string>
#include <type_traits>

#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/thread_pool.hpp"

// No fused multiply-adds (as solver_omaha.cpp): the raked showdown's payoff x v + rake_pay x whole must round the
// same on every platform (arm64 and x86 with FMA would otherwise fuse it; hold'em's showdown_raked_f64 likewise).
#pragma clang fp contract(off)

namespace gs {

namespace {

// PL4k: process-unique serial numbers of SubsetIndex / OmahaRiverRanks objects (the showdown-order cache key).
uint64_t next_serial() {
  static std::atomic<uint64_t> n{0};
  return ++n;
}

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

SubsetIndex::SubsetIndex(const HandSet& h0, const HandSet& h1, bool with_ids16) {
  if (h0.k != h1.k || h0.k < 2 || h0.k > kMaxHandCards)
    throw std::invalid_argument("SubsetIndex: both hand sets need the same k in 2..6");
  serial_ = next_serial();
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
  // PL4k: u16 copies for k <= 4 (at most 52 + 1,326 + 22,100 bins + the zero bin), when asked for (k_terminals).
  has16_ = with_ids16 && k_ <= 4;
  if (has16_)
    for (int p = 0; p < 2; ++p) ids16_[p].assign(ids_[p].begin(), ids_[p].end());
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
  return (ids_[0].size() + ids_[1].size()) * 4 + (ids16_[0].size() + ids16_[1].size()) * 2 +
         (same_[0].size() + same_[1].size()) * 4 + bin_mask_.size() * 8;
}

// ---------------------------------------------------------------------------
// OmahaRiverRanks
// ---------------------------------------------------------------------------

namespace {

void compute_board_groups(size_t b, bool exactly_two, const std::array<const HandSet*, 2>& hs,
                          const std::array<size_t, 2>& n, const std::array<Card, 5>& board_arr, CardMask bmask,
                          std::array<std::vector<uint8_t>, 2>& group, std::vector<uint16_t>& groups_n,
                          std::vector<HandRank>& rank, std::vector<HandRank>& r0, std::vector<HandRank>& r1,
                          std::vector<uint64_t>& seen, std::vector<uint8_t>& gmap) {
  const std::span<const Card> board(board_arr.data(), 5);
  std::array<std::vector<HandRank>*, 2> rs = {&r0, &r1};
  if (exactly_two) {
    const OmahaBoardEval ev(board);
    for (int p = 0; p < 2; ++p) {
      rs[p]->resize(n[p]);
      ev.rank_list(hs[p]->cards, *rs[p]);
    }
  } else {
    const BoardEval ev(board);
    for (int p = 0; p < 2; ++p) {
      rs[p]->resize(n[p]);
      for (size_t i = 0; i < n[p]; ++i) {
        const HoleCards& h = hs[p]->cards[i];
        (*rs[p])[i] = ev.rank_or_none(Hole{h.c[0], h.c[1]});
      }
    }
  }
  seen.assign(1024, 0);
  for (int p = 0; p < 2; ++p)
    for (size_t i = 0; i < n[p]; ++i) {
      if (hs[p]->masks[i] & bmask) continue;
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
      rank[b * 256 + size_t(g)] = r;
      ++g;
    }
  }
  groups_n[b] = uint16_t(g);
  for (int p = 0; p < 2; ++p) {
    uint8_t* out = group[p].data() + b * n[p];
    for (size_t i = 0; i < n[p]; ++i)
      out[i] = (hs[p]->masks[i] & bmask) ? OmahaRiverRanks::kBlocked : gmap[(*rs[p])[i]];
  }
}

}  // namespace

OmahaRiverRanks::OmahaRiverRanks(bool exactly_two, const HandSet& h0, const HandSet& h1,
                                 std::vector<std::array<Card, 5>> boards, ThreadPool* pool)
    : serial_(next_serial()), boards_(std::move(boards)) {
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

  if (pool && pool->num_threads() > 1 && nb > 1) {
    pool->parallel_for(0, nb, 1, [&](size_t b, int) {
      std::vector<HandRank> r0, r1;
      std::vector<uint64_t> seen;
      std::vector<uint8_t> gmap(65536);
      compute_board_groups(b, exactly_two, hs, n_, boards_[b], masks_[b], group_, groups_n_, rank_, r0, r1, seen, gmap);
    });
  } else {
    std::vector<HandRank> r0, r1;
    std::vector<uint64_t> seen;
    std::vector<uint8_t> gmap(65536);
    for (size_t b = 0; b < nb; ++b)
      compute_board_groups(b, exactly_two, hs, n_, boards_[b], masks_[b], group_, groups_n_, rank_, r0, r1, seen, gmap);
  }
}

void OmahaRiverRanks::reset_board(int b, bool exactly_two, const HandSet& h0, const HandSet& h1,
                                  std::array<Card, 5> board5) {
  if (b < 0 || size_t(b) >= boards_.size()) throw std::out_of_range("OmahaRiverRanks::reset_board: bad board index");
  if (h0.k != h1.k || h0.k < 2 || h0.k > kMaxHandCards)
    throw std::invalid_argument("OmahaRiverRanks::reset_board: both hand sets need the same k in 2..6");
  if (!exactly_two && h0.k != 2)
    throw std::invalid_argument("OmahaRiverRanks::reset_board: the hold'em rule needs k = 2");
  if (size_t(h0.size()) != n_[0] || size_t(h1.size()) != n_[1])
    throw std::invalid_argument("OmahaRiverRanks::reset_board: hand count mismatch");
  CardMask m = 0;
  for (Card c : board5) {
    if (c >= kNumCards || (m & card_bit(c))) throw std::invalid_argument("OmahaRiverRanks::reset_board: bad board");
    m |= card_bit(c);
  }
  boards_[size_t(b)] = board5;
  masks_[size_t(b)] = m;
  serial_ = next_serial();
  // Thread-local scratch so repeated streaming reset_board calls perform zero heap allocations.
  thread_local std::vector<HandRank> r0, r1;
  thread_local std::vector<uint64_t> seen;
  thread_local std::vector<uint8_t> gmap;
  if (gmap.size() < 65536) gmap.resize(65536);
  const std::array<const HandSet*, 2> hs = {&h0, &h1};
  compute_board_groups(size_t(b), exactly_two, hs, n_, boards_[size_t(b)], masks_[size_t(b)], group_, groups_n_, rank_,
                       r0, r1, seen, gmap);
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
  size_t b = (bins.size() + run.size() + all.size() + lt.size()) * 8 + (ord_t.size() + ord_o.size()) * 4;
  b += (lbins.size() + lall.size() + llt.size()) * 8;
  for (int p = 0; p < 2; ++p)
    b += order.pos[p].size() * 4 + order.ids16[p].size() * 2 + order.ids32[p].size() * 4;
  return b;
}

int terminal_lane_cap(int k) { return k <= 4 ? 4 : 2; }

size_t TerminalScratch::batch_bytes(uint32_t num_bins, int k, int max_hands0, int max_hands1, int lanes,
                                    int sd_lanes, bool showdowns, bool copy_ids) {
  const size_t m = size_t((1 << k) - 2);
  const size_t n = size_t(std::max(max_hands0, max_hands1));
  size_t b = size_t(lanes) * num_bins * 8 + 2 * size_t(sd_lanes) * n * 8;
  if (showdowns) b += (size_t(max_hands0) + size_t(max_hands1)) * (4 + (copy_ids ? m * (k <= 4 ? 2 : 4) : 0));
  return b;
}

void TerminalScratch::reserve_batch(const SubsetIndex& ix, int max_hands0, int max_hands1, int lanes_, int sd_lanes_,
                                    bool showdowns) {
  lanes = std::max(lanes, std::clamp(lanes_, 1, 4));
  sd_lanes = std::max(sd_lanes, std::clamp(sd_lanes_, 1, 4));
  const size_t n = size_t(std::max(max_hands0, max_hands1));
  const size_t m = size_t(ix.per_hand());
  auto grow = [](auto& v, size_t size) {
    if (v.size() < size) v.resize(size);
  };
  grow(lbins, size_t(lanes) * ix.num_bins());
  grow(lall, size_t(sd_lanes) * n);
  grow(llt, size_t(sd_lanes) * n);
  if (showdowns) {
    const std::array<size_t, 2> np = {size_t(max_hands0), size_t(max_hands1)};
    for (int p = 0; p < 2; ++p) {
      grow(order.pos[size_t(p)], np[size_t(p)]);
      if (!copy_ids) continue;
      if (ix.has_ids16()) grow(order.ids16[size_t(p)], np[size_t(p)] * m);
      else grow(order.ids32[size_t(p)], np[size_t(p)] * m);
    }
  }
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

// ---------------------------------------------------------------------------
// PL4k: the batched kernel (docs/design/pl4k.md §2.4, §3). Every f64 sum keeps PL4's terms and order (index order
// for pass 1, groups ascending and index order within a group for pass 2, SubsetIndex order inside a query), so
// each output is bitwise k_fold's / k_showdown's. Lanes are independent sums side by side; a lane whose reach is
// 0 adds 0.0, which changes no sum of non-negative terms.
// ---------------------------------------------------------------------------

namespace {

template <int K>
using IdOf = std::conditional_t<(K <= 4), uint16_t, uint32_t>;

template <int K>
const IdOf<K>* index_ids(const SubsetIndex& ix, int p) {
  if constexpr (K <= 4) return ix.ids16(p, 0);
  else return ix.ids(p, 0);
}

template <int K>
const IdOf<K>* order_ids(const TerminalScratch::Order& o, int p) {
  if constexpr (K <= 4) return o.ids16[size_t(p)].data();
  else return o.ids32[size_t(p)].data();
}

// Subset ids of the q-th hand of a player's showdown order: the order's own copy (sequential reads) or the index's
// list through the order's positions (shared by every worker; prefetched kDist hands ahead).
template <int K, bool Copy>
struct OrderIds {
  static constexpr int M = SubsetSigns<K>::M;
  static constexpr uint32_t kDist = 12;
  const IdOf<K>* base;
  const uint32_t* pos;
  uint32_t end;
  const IdOf<K>* at(uint32_t q) const {
    if constexpr (Copy) return base + size_t(q) * M;
    else return base + size_t(pos[q]) * M;
  }
  void prefetch(uint32_t q) const {
    if constexpr (!Copy)
      if (q + kDist < end) __builtin_prefetch(base + size_t(pos[q + kDist]) * M);
  }
};

template <int K, bool Copy>
OrderIds<K, Copy> order_source(const SubsetIndex& ix, const TerminalScratch::Order& o, int p, uint32_t end) {
  if constexpr (Copy) return {order_ids<K>(o, p), o.pos[size_t(p)].data(), end};
  else return {index_ids<K>(ix, p), o.pos[size_t(p)].data(), end};
}

template <int K, int L, typename Id>
inline void lane_add(double* __restrict bins, const Id* __restrict id, const double* __restrict r) {
  for (int m = 0; m < SubsetSigns<K>::M; ++m) {
    double* __restrict b = bins + size_t(id[m]) * L;
    for (int l = 0; l < L; ++l) b[l] += r[l];
  }
}

// acc[l] = total[l] + sum_m sign_m bins[id_m][l]: query<K>'s sum per lane, same terms, same order.
template <int K, int L, typename Id>
inline void lane_query(const double* __restrict bins, const Id* __restrict id, const double* __restrict total,
                       double* __restrict acc) {
  double a[L];
  for (int l = 0; l < L; ++l) a[l] = total[l];
  for (int m = 0; m < SubsetSigns<K>::M; ++m) {
    const double sg = kSigns<K>.s[size_t(m)];
    const double* __restrict b = bins + size_t(id[m]) * L;
    for (int l = 0; l < L; ++l) a[l] += sg * b[l];
  }
  for (int l = 0; l < L; ++l) acc[l] = a[l];
}

// One output of a chunk: lane, task.
struct LaneTask {
  int lane;
  const TerminalTask* t;
};

struct Chunk {
  int L = 0, Ls = 0;  // lanes; the first Ls carry showdowns
  std::array<const float*, 4> reach{};
  std::array<LaneTask, 64> folds{}, sds{};
  int nf = 0, ns = 0;
};

// Builds the showdown order of both players on river board b (pl4k.md §3.3): live hands in group order (stable)
// and their subset ids copied in that order.
template <int K>
void build_order(const SubsetIndex& ix, const OmahaRiverRanks& rk, int b, bool copy_ids, TerminalScratch::Order& o) {
  constexpr int M = SubsetSigns<K>::M;
  const int G = rk.num_groups(b);
  for (int p = 0; p < 2; ++p) {
    const uint8_t* g = rk.groups(p, b);
    const int n = rk.num_hands(p);
    auto& bd = o.bounds[size_t(p)];
    bd.fill(0);
    for (int i = 0; i < n; ++i)
      if (g[i] != OmahaRiverRanks::kBlocked) ++bd[size_t(g[i]) + 1];
    for (int q = 0; q < G; ++q) bd[size_t(q) + 1] += bd[size_t(q)];
    std::array<uint32_t, 256> c{};
    for (int q = 0; q < G; ++q) c[size_t(q)] = bd[size_t(q)];
    uint32_t* pos = o.pos[size_t(p)].data();
    for (int i = 0; i < n; ++i)
      if (g[i] != OmahaRiverRanks::kBlocked) pos[c[g[i]]++] = uint32_t(i);
    if (!copy_ids) continue;
    const IdOf<K>* src = index_ids<K>(ix, p);
    IdOf<K>* dst;
    if constexpr (K <= 4) dst = o.ids16[size_t(p)].data();
    else dst = o.ids32[size_t(p)].data();
    const uint32_t live = bd[size_t(G)];
    for (uint32_t q = 0; q < live; ++q) {
      if (q + 12 < live) __builtin_prefetch(src + size_t(pos[q + 12]) * M);
      const IdOf<K>* s = src + size_t(pos[q]) * M;
      IdOf<K>* d = dst + size_t(q) * M;
      for (int m = 0; m < M; ++m) d[m] = s[m];
    }
  }
  o.serial = rk.serial();
  o.index_serial = ix.serial();
  o.board = b;
  o.copied = copy_ids;
}

// Pass 1 accumulation: every live opponent hand in index order into L lane bins and totals.
template <int K, int L, typename Live>
void accumulate(const IdOf<K>* __restrict oid, int no, Live live, const std::array<const float*, 4>& reach,
                double* __restrict bins, uint32_t nbins, double* __restrict total) {
  constexpr int M = SubsetSigns<K>::M;
  std::fill(bins, bins + size_t(nbins) * L, 0.0);
  for (int l = 0; l < L; ++l) total[l] = 0;
  for (int j = 0; j < no; ++j) {
    if (!live(j)) continue;
    double r[L];
    bool any = false;
    for (int l = 0; l < L; ++l) {
      r[l] = reach[size_t(l)][j];
      any |= r[l] != 0;
    }
    if (!any) continue;
    for (int l = 0; l < L; ++l) total[l] += r[l];
    lane_add<K, L>(bins, oid + size_t(j) * M, r);
  }
}

template <int K>
inline float fold_out(const LaneTask& f, const double* acc, int32_t sj) {
  double a = acc[f.lane];
  if (sj >= 0) a += kSameSign<K> * double(f.t->reach[sj]);
  return float(f.t->payoff * a);
}

// Pass 1 queries and the folds' outputs; showdown lanes' sums into lall (group order, stride Ls).
template <int K, int L, bool Copy>
void pass1(const SubsetIndex& ix, const HandSet& th, const HandSet& oh, const OmahaRiverRanks* rk, int trav, int b,
           CardMask board, const Chunk& c, TerminalScratch& s) {
  constexpr int M = SubsetSigns<K>::M;
  const int nt = th.size(), no = oh.size();
  const uint32_t nbins = ix.num_bins();
  double* bins = s.lbins.data();
  double total[L];
  if (rk) {
    const uint8_t* go = rk->groups(1 - trav, b);
    accumulate<K, L>(index_ids<K>(ix, 1 - trav), no, [go](int j) { return go[j] != OmahaRiverRanks::kBlocked; },
                     c.reach, bins, nbins, total);
  } else {
    const CardMask* om = oh.masks.data();
    accumulate<K, L>(index_ids<K>(ix, 1 - trav), no, [om, board](int j) { return !(om[j] & board); }, c.reach,
                     bins, nbins, total);
  }
  double acc[L];
  if (c.Ls > 0) {
    // Group order (the showdown order), so pass 2 reads lall sequentially.
    const TerminalScratch::Order& o = s.order;
    const uint32_t live = o.bounds[size_t(trav)][size_t(rk->num_groups(b))];
    const uint32_t* tpos = o.pos[size_t(trav)].data();
    const auto tid = order_source<K, Copy>(ix, o, trav, live);
    double* lall = s.lall.data();
    const int Ls = c.Ls;
    for (uint32_t q = 0; q < live; ++q) {
      tid.prefetch(q);
      lane_query<K, L>(bins, tid.at(q), total, acc);
      for (int l = 0; l < Ls; ++l) lall[size_t(q) * size_t(Ls) + size_t(l)] = acc[l];
      if (c.nf > 0) {
        const uint32_t i = tpos[q];
        const int32_t sj = ix.same_hand(trav, int(i));
        for (int f = 0; f < c.nf; ++f) c.folds[size_t(f)].t->out[i] = fold_out<K>(c.folds[size_t(f)], acc, sj);
      }
    }
    const uint8_t* gt = rk->groups(trav, b);
    for (int i = 0; i < nt; ++i) {
      if (gt[i] != OmahaRiverRanks::kBlocked) continue;
      for (int f = 0; f < c.nf; ++f) c.folds[size_t(f)].t->out[i] = 0.f;
      for (int f = 0; f < c.ns; ++f) c.sds[size_t(f)].t->out[i] = 0.f;
    }
  } else {
    const IdOf<K>* tid = index_ids<K>(ix, trav);
    const CardMask* tm = th.masks.data();
    for (int i = 0; i < nt; ++i) {
      if (tm[i] & board) {
        for (int f = 0; f < c.nf; ++f) c.folds[size_t(f)].t->out[i] = 0.f;
        continue;
      }
      lane_query<K, L>(bins, tid + size_t(i) * M, total, acc);
      const int32_t sj = ix.same_hand(trav, i);
      for (int f = 0; f < c.nf; ++f) c.folds[size_t(f)].t->out[i] = fold_out<K>(c.folds[size_t(f)], acc, sj);
    }
  }
}

// Pass 2: the showdown sweep over the cached order, Ls showdown lanes.
template <int K, int Ls, bool Copy>
void pass2(const SubsetIndex& ix, const OmahaRiverRanks& rk, int trav, int b, const Chunk& c, TerminalScratch& s) {
  const uint32_t nbins = ix.num_bins();
  const TerminalScratch::Order& o = s.order;
  const auto& tb = o.bounds[size_t(trav)];
  const auto& ob = o.bounds[size_t(1 - trav)];
  const uint32_t* tpos = o.pos[size_t(trav)].data();
  const uint32_t* opos = o.pos[size_t(1 - trav)].data();
  const int G = rk.num_groups(b);
  const auto tid = order_source<K, Copy>(ix, o, trav, tb[size_t(G)]);
  const auto oid = order_source<K, Copy>(ix, o, 1 - trav, ob[size_t(G)]);
  const double* lall = s.lall.data();
  double* llt = s.llt.data();
  double* run = s.lbins.data();
  std::fill(run, run + size_t(nbins) * Ls, 0.0);
  double run_total[Ls];
  for (int l = 0; l < Ls; ++l) run_total[l] = 0;
  double le[Ls];
  for (int g = 0; g < G; ++g) {
    const uint32_t t0 = tb[size_t(g)], t1 = tb[size_t(g) + 1];
    for (uint32_t q = t0; q < t1; ++q) {
      tid.prefetch(q);
      lane_query<K, Ls>(run, tid.at(q), run_total, llt + size_t(q) * Ls);
    }
    for (uint32_t q = ob[size_t(g)]; q < ob[size_t(g) + 1]; ++q) {
      oid.prefetch(q);
      const uint32_t j = opos[q];
      double r[Ls];
      bool any = false;
      for (int l = 0; l < Ls; ++l) {
        r[l] = c.reach[size_t(l)][j];
        any |= r[l] != 0;
      }
      if (!any) continue;
      for (int l = 0; l < Ls; ++l) run_total[l] += r[l];
      lane_add<K, Ls>(run, oid.at(q), r);
    }
    for (uint32_t q = t0; q < t1; ++q) {
      lane_query<K, Ls>(run, tid.at(q), run_total, le);
      const uint32_t i = tpos[q];
      for (int f = 0; f < c.ns; ++f) {
        const LaneTask& st = c.sds[size_t(f)];
        const int l = st.lane;
        const double all = lall[size_t(q) * Ls + size_t(l)];
        const double v = (llt[size_t(q) * Ls + size_t(l)] + le[l]) - all;
        if (st.t->rake_pay == 0) {
          st.t->out[i] = float(st.t->payoff * v);
        } else {
          const int32_t sj = ix.same_hand(trav, int(i));
          const double whole = sj >= 0 ? all + kSameSign<K> * double(st.t->reach[sj]) : all;
          st.t->out[i] = float(st.t->payoff * v + st.t->rake_pay * whole);
        }
      }
    }
  }
}

template <int K, bool Copy>
void run_chunk_t(const SubsetIndex& ix, const HandSet& th, const HandSet& oh, const OmahaRiverRanks* rk, int trav,
                 int b, CardMask board, const Chunk& c, TerminalScratch& s) {
  switch (c.L) {
    case 1: pass1<K, 1, Copy>(ix, th, oh, rk, trav, b, board, c, s); break;
    case 2: pass1<K, 2, Copy>(ix, th, oh, rk, trav, b, board, c, s); break;
    case 3: pass1<K, 3, Copy>(ix, th, oh, rk, trav, b, board, c, s); break;
    default: pass1<K, 4, Copy>(ix, th, oh, rk, trav, b, board, c, s); break;
  }
  switch (c.Ls) {
    case 0: break;
    case 1: pass2<K, 1, Copy>(ix, *rk, trav, b, c, s); break;
    case 2: pass2<K, 2, Copy>(ix, *rk, trav, b, c, s); break;
    case 3: pass2<K, 3, Copy>(ix, *rk, trav, b, c, s); break;
    default: pass2<K, 4, Copy>(ix, *rk, trav, b, c, s); break;
  }
}

template <int K>
void run_chunk(const SubsetIndex& ix, const HandSet& th, const HandSet& oh, const OmahaRiverRanks* rk, int trav, int b,
               CardMask board, const Chunk& c, TerminalScratch& s) {
  if (s.copy_ids) run_chunk_t<K, true>(ix, th, oh, rk, trav, b, board, c, s);
  else run_chunk_t<K, false>(ix, th, oh, rk, trav, b, board, c, s);
}

template <int K>
void terminals_impl(const SubsetIndex& ix, const HandSet& th, const HandSet& oh, const OmahaRiverRanks* rk, int trav,
                    int b, CardMask board, std::span<const TerminalTask> tasks, TerminalScratch& s) {
  // Distinct reach rows (lanes); a row carries a showdown if any of its tasks is one.
  constexpr int kMax = 64;
  std::array<const float*, kMax> rows{};
  std::array<bool, kMax> row_sd{};
  std::array<int, kMax> lane_of{};
  int nr = 0;
  bool any_sd = false;
  for (size_t t = 0; t < tasks.size(); ++t) {
    int r = 0;
    while (r < nr && rows[size_t(r)] != tasks[t].reach) ++r;
    if (r == nr) {
      rows[size_t(nr)] = tasks[t].reach;
      row_sd[size_t(nr)] = false;
      ++nr;
    }
    row_sd[size_t(r)] = row_sd[size_t(r)] || tasks[t].showdown;
    any_sd = any_sd || tasks[t].showdown;
    lane_of[t] = r;
  }
  if constexpr (K <= 4)
    if (!ix.has_ids16()) throw std::invalid_argument("k_terminals: k <= 4 needs a SubsetIndex with u16 ids");
  if (any_sd) {
    if (!rk || b < 0 || b >= rk->num_boards()) throw std::invalid_argument("k_terminals: a showdown needs river ranks");
    if (rk->board_mask(b) != board) throw std::invalid_argument("k_terminals: board mask is not the river board's");
  }
  // Scratch: reserve on first use (callers that reserve up front never allocate here).
  {
    const int n0 = trav == 0 ? th.size() : oh.size(), n1 = trav == 0 ? oh.size() : th.size();
    const size_t n = size_t(std::max(n0, n1));
    const size_t m = size_t(ix.per_hand());
    const auto& order_ids_p = [&](int p) -> size_t {
      return ix.has_ids16() ? s.order.ids16[size_t(p)].size() : s.order.ids32[size_t(p)].size();
    };
    const bool small = s.lanes == 0 || s.lbins.size() < size_t(s.lanes) * ix.num_bins() ||
                       s.lall.size() < size_t(s.sd_lanes) * n || s.llt.size() < size_t(s.sd_lanes) * n ||
                       (any_sd && (s.order.pos[0].size() < size_t(n0) || s.order.pos[1].size() < size_t(n1) ||
                                   (s.copy_ids && (order_ids_p(0) < size_t(n0) * m || order_ids_p(1) < size_t(n1) * m))));
    if (small) {
      s.reserve_batch(ix, std::max<int>(n0, int(s.order.pos[0].size())), std::max<int>(n1, int(s.order.pos[1].size())),
                      s.lanes > 0 ? s.lanes : 4, s.sd_lanes > 0 ? s.sd_lanes : 4, any_sd);
      s.order.serial = 0;  // resized: rebuild
    }
  }
  if (any_sd && (s.order.serial != rk->serial() || s.order.index_serial != ix.serial() || s.order.board != b ||
                 s.order.copied != s.copy_ids))
    build_order<K>(ix, *rk, b, s.copy_ids, s.order);

  const int lane_cap = std::min(s.lanes, terminal_lane_cap(ix.k()));
  const int sd_cap = std::min(s.sd_lanes, lane_cap);
  // Chunks: up to sd_cap showdown rows, then fold-only rows up to lane_cap.
  std::array<bool, kMax> done{};
  int left = nr;
  while (left > 0) {
    Chunk c;
    std::array<int, kMax> lane_in_chunk;
    lane_in_chunk.fill(-1);
    for (int r = 0; r < nr && c.Ls < sd_cap; ++r)
      if (!done[size_t(r)] && row_sd[size_t(r)]) {
        lane_in_chunk[size_t(r)] = c.L;
        c.reach[size_t(c.L++)] = rows[size_t(r)];
        ++c.Ls;
        done[size_t(r)] = true;
        --left;
      }
    for (int r = 0; r < nr && c.L < lane_cap; ++r)
      if (!done[size_t(r)] && !row_sd[size_t(r)]) {
        lane_in_chunk[size_t(r)] = c.L;
        c.reach[size_t(c.L++)] = rows[size_t(r)];
        done[size_t(r)] = true;
        --left;
      }
    if (c.L == 0) {  // only showdown rows left but sd_cap reached in an earlier pick: cannot happen
      throw std::logic_error("k_terminals: empty chunk");
    }
    for (size_t t = 0; t < tasks.size(); ++t) {
      const int l = lane_in_chunk[size_t(lane_of[t])];
      if (l < 0) continue;
      if (tasks[t].showdown) c.sds[size_t(c.ns++)] = {l, &tasks[t]};
      else c.folds[size_t(c.nf++)] = {l, &tasks[t]};
    }
    run_chunk<K>(ix, th, oh, any_sd ? rk : nullptr, trav, b, board, c, s);
  }
}

}  // namespace

void k_terminals(const SubsetIndex& ix, const HandSet& th, const HandSet& oh, const OmahaRiverRanks* ranks, int trav,
                 int b, CardMask board, std::span<const TerminalTask> tasks, TerminalScratch& s) {
  constexpr size_t kMax = 64;
  if (tasks.size() > kMax) {
    for (size_t t0 = 0; t0 < tasks.size(); t0 += kMax)
      k_terminals(ix, th, oh, ranks, trav, b, board, tasks.subspan(t0, std::min(kMax, tasks.size() - t0)), s);
    return;
  }
  if (tasks.empty()) return;
  switch (ix.k()) {
    case 2: return terminals_impl<2>(ix, th, oh, ranks, trav, b, board, tasks, s);
    case 3: return terminals_impl<3>(ix, th, oh, ranks, trav, b, board, tasks, s);
    case 4: return terminals_impl<4>(ix, th, oh, ranks, trav, b, board, tasks, s);
    case 5: return terminals_impl<5>(ix, th, oh, ranks, trav, b, board, tasks, s);
    case 6: return terminals_impl<6>(ix, th, oh, ranks, trav, b, board, tasks, s);
    default: throw std::logic_error("k_terminals: bad k");
  }
}

}  // namespace gs
