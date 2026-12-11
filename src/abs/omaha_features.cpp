// Omaha card-abstraction features (include/gpusolver/abs/omaha_features.hpp; docs/design/pl9.md §3).
#include "gpusolver/abs/omaha_features.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <string>

#include "gpusolver/abs/kmeans.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/merged_index.hpp"
#include "gpusolver/omaha_eval.hpp"

namespace gs::cardabs::omaha {

namespace {

// Offset of the counters of s-card subsets: subsets of 1..s-1 cards come first.
uint32_t subset_offset(int s) {
  uint32_t off = 0;
  for (int j = 1; j < s; ++j) off += binom52(kNumCards, j);
  return off;
}

}  // namespace

uint32_t river_opponents(int k) { return binom52(kNumCards - 5 - k, k); }

RiverKernel::RiverKernel(int hole_cards) : k_(hole_cards) {
  if (!supported_hole_cards(hole_cards))
    throw std::invalid_argument("omaha features: hole cards must be 4 or 5, got " + std::to_string(hole_cards));
  m_ = (1 << k_) - 2;
  opp_ = river_opponents(k_);
  w_.assign(subset_offset(k_), 0);
  snap_.assign(size_t(kTops) * w_.size(), 0);
  rank_count_.assign(65536, 0);
}

namespace {

// Counter ids of the proper non-empty subsets of a hand (mask order 1 .. 2^K - 2).
void fill_ids(const HoleCards& h, int k, uint32_t* id) {
  std::array<uint32_t, 7> off{};
  for (int s = 1; s < k; ++s) off[size_t(s)] = subset_offset(s);
  const int m = (1 << k) - 2;
  for (int mask = 1; mask <= m; ++mask) {
    uint32_t col = 0;
    int j = 0;
    for (int b = 0; b < k; ++b)
      if ((mask >> b) & 1) col += binom52(h.c[size_t(b)], ++j);
    id[mask - 1] = off[size_t(j)] + col;
  }
}

// PLO4: fill_ids unrolled (mask order 1..14; singles at 0, pairs at 52, triples at 52 + 1,326).
inline void fill_ids4(const HoleCards& h, uint32_t* id) {
  const uint32_t c0 = h.c[0], c1 = h.c[1], c2 = h.c[2], c3 = h.c[3];
  const uint32_t p1 = binom52(int(c1), 2), p2 = binom52(int(c2), 2), p3 = binom52(int(c3), 2);
  const uint32_t t2 = 1378 + binom52(int(c2), 3), t3 = 1378 + binom52(int(c3), 3);
  id[0] = c0;
  id[1] = c1;
  id[2] = 52 + p1 + c0;
  id[3] = c2;
  id[4] = 52 + p2 + c0;
  id[5] = 52 + p2 + c1;
  id[6] = t2 + p1 + c0;
  id[7] = c3;
  id[8] = 52 + p3 + c0;
  id[9] = 52 + p3 + c1;
  id[10] = t3 + p1 + c0;
  id[11] = 52 + p3 + c2;
  id[12] = t3 + p2 + c0;
  id[13] = t3 + p2 + c1;
}

// Σ_{S} (-1)^{|S|} W(S) over the proper non-empty subsets, with the signs known at compile time.
template <int K>
inline int64_t signed_sum(const uint32_t* __restrict id, const uint32_t* __restrict w) {
  constexpr int M = (1 << K) - 2;
  int64_t d = 0;
  for (int j = 0; j < M; ++j) {
    const int64_t v = w[id[j]];
    d += (std::popcount(unsigned(j + 1)) & 1) ? -v : v;
  }
  return d;
}

template <int K>
void sweep(const uint32_t* sids, const std::vector<uint32_t>& group_start, const std::vector<uint32_t>& order,
           uint32_t* w, size_t wsize, uint32_t* snap, uint64_t* snap_processed, const std::vector<uint8_t>& snap_at,
           bool full, int kTopsN, uint32_t* lt, uint32_t* le) {
  constexpr int M = (1 << K) - 2;
  constexpr int self_sign = (K & 1) ? -1 : 1;
  uint64_t processed = 0;
  const uint32_t groups = uint32_t(group_start.size() - 1);
  for (uint32_t g = 0; g < groups; ++g) {
    if (full && snap_at[g]) {
      for (int x = 0; x < kTopsN; ++x)
        if ((snap_at[g] >> x) & 1) {
          std::copy(w, w + wsize, snap + size_t(x) * wsize);
          snap_processed[x] = processed;
        }
    }
    const uint32_t b = group_start[g], e = group_start[g + 1];
    for (uint32_t p = b; p < e; ++p)
      lt[order[p]] = uint32_t(int64_t(processed) + signed_sum<K>(sids + size_t(p) * M, w));
    for (uint32_t p = b; p < e; ++p) {
      const uint32_t* id = sids + size_t(p) * M;
      for (int j = 0; j < M; ++j) ++w[id[j]];
    }
    processed += e - b;
    for (uint32_t p = b; p < e; ++p)
      le[order[p]] = uint32_t(int64_t(processed) + signed_sum<K>(sids + size_t(p) * M, w) + self_sign);
  }
}

}  // namespace

int64_t RiverKernel::query(const uint32_t* ids, const uint32_t* w, uint64_t processed, int self) const {
  const int64_t d = int64_t(processed) + (k_ == 4 ? signed_sum<4>(ids, w) : signed_sum<5>(ids, w));
  return (k_ & 1) ? d - self : d + self;
}

void RiverKernel::run(std::span<const Card> board5, bool full) {
  if (board5.size() != 5) throw std::invalid_argument("RiverKernel: 5 board cards");
  CardMask bm = 0;
  for (const Card c : board5) {
    if (c >= kNumCards || (bm >> c) & 1) throw std::invalid_argument("RiverKernel: invalid board");
    bm |= CardMask{1} << c;
  }
  const HandSpace space(k_);
  const size_t n = space.live_count(bm);
  hands_.resize(n);
  colex_.resize(n);
  {
    size_t i = 0;
    space.for_each_live(bm, [&](HandIndex idx, const HoleCards& h) {
      hands_[i] = h;
      colex_[i++] = idx;
    });
  }
  rank_.resize(n);
  const OmahaBoardEval eval(board5);
  if (k_ == 4) {
    all_rank_.resize(space.size());
    eval.rank_all(space, all_rank_);
    for (size_t i = 0; i < n; ++i) rank_[i] = all_rank_[colex_[i]];
  } else {
    eval.rank_list(hands_, rank_);
  }

  // Counting sort by rank: groups ascending, hands within a group in colex order.
  std::vector<uint32_t>& cnt = rank_count_;
  for (size_t i = 0; i < n; ++i) ++cnt[rank_[i]];
  group_start_.clear();
  {
    uint32_t off = 0;
    for (uint32_t r = 0; r < 65536; ++r) {
      const uint32_t c = cnt[r];
      if (!c) continue;
      group_start_.push_back(off);
      cnt[r] = off;  // running position
      off += c;
    }
    group_start_.push_back(off);
  }
  num_groups_ = uint32_t(group_start_.size() - 1);
  order_.resize(n);
  group_.resize(n);
  for (size_t i = 0; i < n; ++i) order_[cnt[rank_[i]]++] = uint32_t(i);
  for (uint32_t g = 0; g < num_groups_; ++g)
    for (uint32_t p = group_start_[g]; p < group_start_[g + 1]; ++p) group_[order_[p]] = g;
  for (size_t i = 0; i < n; ++i) cnt[rank_[i]] = 0;

  // Subset ids in sweep order (sequential reads in the sweep).
  ids_.resize(n * size_t(m_));
  if (k_ == 4) {
    for (size_t p = 0; p < n; ++p) fill_ids4(hands_[order_[p]], ids_.data() + p * 14);
  } else {
    for (size_t p = 0; p < n; ++p) fill_ids(hands_[order_[p]], k_, ids_.data() + p * size_t(m_));
  }

  // Top-x groups (full mode).
  std::vector<uint8_t> snap_at(num_groups_, 0);
  if (full) {
    for (int x = 0; x < kTops; ++x) {
      const uint64_t need = (uint64_t(kTopPercent[size_t(x)]) * n + 99) / 100;
      uint32_t cum = 0;
      uint32_t g = num_groups_;
      while (g > 0 && cum < need) {
        --g;
        cum += group_start_[g + 1] - group_start_[g];
      }
      top_group_[size_t(x)] = g;
      top_size_[size_t(x)] = cum;
      snap_at[g] |= uint8_t(1u << x);
    }
  }

  // Sweep.
  std::fill(w_.begin(), w_.end(), 0u);
  lt_.resize(n);
  le_.resize(n);
  if (k_ == 4)
    sweep<4>(ids_.data(), group_start_, order_, w_.data(), w_.size(), snap_.data(), snap_processed_.data(), snap_at,
             full, kTops, lt_.data(), le_.data());
  else
    sweep<5>(ids_.data(), group_start_, order_, w_.data(), w_.size(), snap_.data(), snap_processed_.data(), snap_at,
             full, kTops, lt_.data(), le_.data());
  if (!full) return;
  const uint64_t processed = n;
  top_.resize(n * kTops);
  num_.resize(n * kTops);
  for (size_t p = 0; p < n; ++p) {
    const size_t i = order_[p];
    const uint32_t* id = ids_.data() + p * size_t(m_);
    const int64_t all = query(id, w_.data(), processed, 1);
    if (all != int64_t(opp_)) throw std::logic_error("RiverKernel: inclusion-exclusion self-check failed");
    for (int x = 0; x < kTops; ++x) {
      const uint32_t t = top_group_[size_t(x)];
      const int64_t ds = query(id, snap_.data() + size_t(x) * w_.size(), snap_processed_[size_t(x)],
                               group_[i] < t ? 1 : 0);
      top_[i * kTops + size_t(x)] = uint32_t(int64_t(opp_) - ds);
      num_[i * kTops + size_t(x)] = group_[i] >= t ? uint32_t(int64_t(lt_[i]) + le_[i] - 2 * ds) : 0u;
    }
  }
}

bool holds_nut_flush_card(const HoleCards& hole, std::span<const Card> board) {
  std::array<int, 4> count{};
  std::array<uint16_t, 4> ranks{};
  for (const Card c : board) {
    ++count[size_t(suit_of(c))];
    ranks[size_t(suit_of(c))] |= uint16_t(1u << rank_of(c));
  }
  const CardMask hm = hole.mask();
  for (int s = 0; s < 4; ++s) {
    if (count[size_t(s)] < 2) continue;
    for (int r = 12; r >= 0; --r) {
      if ((ranks[size_t(s)] >> r) & 1) continue;
      if ((hm >> make_card(r, s)) & 1) return true;
      break;
    }
  }
  return false;
}

BoardFeaturizer::BoardFeaturizer(const FeatureConfig& cfg) : cfg_(cfg), kernel_(cfg.hole_cards) {}

std::vector<std::array<Card, 2>> BoardFeaturizer::runouts(std::span<const Card> board, uint64_t board_class) const {
  CardMask bm = 0;
  for (const Card c : board) bm |= CardMask{1} << c;
  std::vector<Card> rest;
  for (int c = 0; c < kNumCards; ++c)
    if (!((bm >> c) & 1)) rest.push_back(Card(c));
  std::vector<std::array<Card, 2>> out;
  if (board.size() == 4) {
    for (const Card c : rest) out.push_back({c, kNoCard});
    return out;
  }
  if (board.size() != 3) throw std::invalid_argument("runouts: flop or turn board");
  for (size_t a = 0; a < rest.size(); ++a)
    for (size_t b = a + 1; b < rest.size(); ++b) out.push_back({rest[a], rest[b]});
  const uint32_t want = cfg_.flop_runouts;
  if (want == 0 || want >= out.size()) return out;
  // Partial Fisher-Yates with counter-based numbers (seed, board class), then ascending order.
  for (uint32_t j = 0; j < want; ++j) {
    const uint64_t r = counter_random(cfg_.seed, 0x504c39ull ^ (board_class << 8), j) % (out.size() - j);
    std::swap(out[j], out[j + size_t(r)]);
  }
  out.resize(want);
  std::sort(out.begin(), out.end());
  return out;
}

void BoardFeaturizer::run(Street street, uint64_t board_class, BoardPoints& out) {
  const int n = street == Street::kFlop ? 3 : street == Street::kTurn ? 4 : 5;
  const CanonicalResult cb = board_indexer(n).unindex(board_class);
  if (street == Street::kRiver)
    run_river(cb.canonical, cb.multiplicity, out);
  else
    run_runouts(cb.canonical, board_class, cb.multiplicity, out);
}

void BoardFeaturizer::run_river(std::span<const Card> board, uint32_t mult, BoardPoints& out) {
  const int k = cfg_.hole_cards;
  kernel_.run(board, true);
  const size_t n = kernel_.size();
  const MergedBoard mb = merged_indexer(k, 5).prepare(board);
  local_.resize(n);
  mb.rank_live(local_);
  const uint32_t classes = mb.size();
  struct Acc {
    uint64_t c = 0, hs2 = 0;
    std::array<uint64_t, kTops> top{}, num{}, blk{};
    uint32_t nut = 0;
  };
  std::vector<Acc> acc(classes);
  for (size_t i = 0; i < n; ++i) {
    Acc& a = acc[local_[i]];
    if (a.c == 0)
      a.nut = kernel_.nut(i);
    else if (a.nut != kernel_.nut(i))
      throw std::logic_error("omaha features: nut rank differs inside a merged class");
    ++a.c;
    a.hs2 += kernel_.hs2(i);
    for (int x = 0; x < kTops; ++x) {
      a.top[size_t(x)] += kernel_.top(i, x);
      a.num[size_t(x)] += kernel_.num(i, x);
      a.blk[size_t(x)] += kernel_.blk(i, x);
    }
  }
  const uint64_t opp = kernel_.opponents();
  out.classes = classes;
  out.dim = kRiverDim;
  out.points.assign(size_t(classes) * kRiverDim, 0);
  out.weight.assign(classes, 0);
  out.cell.assign(classes, 0);
  out.eq.assign(classes, 0);
  for (uint32_t l = 0; l < classes; ++l) {
    const Acc& a = acc[l];
    if (a.c == 0) throw std::logic_error("omaha features: a merged class without a live hand");
    uint16_t* p = out.points.data() + size_t(l) * kRiverDim;
    p[0] = fixed_ratio(a.hs2, 2 * a.c * opp);
    for (int x = 0; x < 3; ++x)  // T_50, T_20, T_5
      p[1 + x] = a.top[size_t(x)] == 0 ? uint16_t(32768) : fixed_ratio(a.num[size_t(x)], 2 * a.top[size_t(x)]);
    for (int x = 1; x < 4; ++x)  // T_20, T_5, T_1
      p[3 + x] = fixed_ratio(a.blk[size_t(x)], a.c * kernel_.top_size(x));
    p[7] = fixed_ratio(16 - std::min<uint32_t>(a.nut, 16), 16);
    out.weight[l] = uint32_t(a.c * mult);
    out.eq[l] = p[0];
    const int nutc = a.nut == 0 ? 0 : a.nut <= 2 ? 1 : a.nut <= 9 ? 2 : 3;
    const int blocker = 2 * a.blk[3] >= a.c * kernel_.top_size(3) ? 1 : 0;
    out.cell[l] = uint8_t(2 * nutc + blocker);
  }
}

void BoardFeaturizer::run_runouts(std::span<const Card> board, uint64_t board_class, uint32_t mult,
                                  BoardPoints& out) {
  const int k = cfg_.hole_cards;
  const int nb = int(board.size());
  CardMask bm = 0;
  for (const Card c : board) bm |= CardMask{1} << c;
  const HandSpace space(k);
  const size_t n = space.live_count(bm);
  live_.resize(n);
  pos_of_colex_.resize(space.size());
  {
    size_t i = 0;
    space.for_each_live(bm, [&](HandIndex idx, const HoleCards& h) {
      live_[i] = h;
      pos_of_colex_[idx] = uint32_t(i);
      ++i;
    });
  }
  hist_.assign(n * kRunoutDim, 0);
  hs2_sum_.assign(n, 0);
  samples_.assign(n, 0);
  const uint32_t opp = kernel_.opponents();
  std::array<Card, 5> b5{};
  std::copy(board.begin(), board.end(), b5.begin());
  for (const auto& ro : runouts(board, board_class)) {
    b5[size_t(nb)] = ro[0];
    if (nb == 3) b5[4] = ro[1];
    kernel_.run(b5, false);
    for (size_t i = 0; i < kernel_.size(); ++i) {
      const uint32_t p = pos_of_colex_[kernel_.colex(i)];
      uint16_t* h = hist_.data() + size_t(p) * kRunoutDim;
      const uint32_t hs2 = kernel_.hs2(i);
      ++h[eq_bin(hs2, opp)];
      ++h[kEqBins + nut_class(kernel_.nut(i))];
      hs2_sum_[p] += hs2;
      ++samples_[p];
    }
  }
  const MergedBoard mb = merged_indexer(k, nb).prepare(board);
  local_.resize(n);
  mb.rank_live(local_);
  const uint32_t classes = mb.size();
  std::vector<uint32_t> sum(size_t(classes) * kRunoutDim, 0);
  std::vector<uint64_t> c(classes, 0), hs2(classes, 0), samples(classes, 0);
  std::vector<int8_t> flag(classes, -1);
  for (size_t i = 0; i < n; ++i) {
    const uint32_t l = local_[i];
    const uint16_t* h = hist_.data() + i * kRunoutDim;
    uint32_t* s = sum.data() + size_t(l) * kRunoutDim;
    for (int d = 0; d < kRunoutDim; ++d) s[d] += h[d];
    ++c[l];
    hs2[l] += hs2_sum_[i];
    samples[l] += samples_[i];
    const int8_t f = holds_nut_flush_card(live_[i], board) ? 1 : 0;
    if (flag[l] < 0)
      flag[l] = f;
    else if (flag[l] != f)
      throw std::logic_error("omaha features: nut-flush-card flag differs inside a merged class");
  }
  out.classes = classes;
  out.dim = kRunoutDim;
  out.points.assign(size_t(classes) * kRunoutDim, 0);
  out.weight.assign(classes, 0);
  out.cell.assign(classes, 0);
  out.eq.assign(classes, 0);
  // A class whose hands touch every sampled runout (possible only with a small flop runout sample) takes the
  // board's pooled histogram (every hand's runouts summed): deterministic, and counted in `unsampled`.
  std::array<uint64_t, kRunoutDim> pooled{};
  uint64_t pooled_hs2 = 0, pooled_samples = 0;
  for (uint32_t l = 0; l < classes; ++l) {
    for (int d = 0; d < kRunoutDim; ++d) pooled[size_t(d)] += sum[size_t(l) * kRunoutDim + size_t(d)];
    pooled_hs2 += hs2[l];
    pooled_samples += samples[l];
  }
  if (pooled_samples == 0) throw std::logic_error("omaha features: a board without runout samples");
  out.unsampled = 0;
  for (uint32_t l = 0; l < classes; ++l) {
    if (c[l] == 0) throw std::logic_error("omaha features: a merged class without a live hand");
    std::array<uint64_t, kRunoutDim> own{};
    const uint64_t* s = own.data();
    uint64_t total = samples[l], hs2_l = hs2[l];
    if (total == 0) {
      s = pooled.data();
      total = pooled_samples;
      hs2_l = pooled_hs2;
      ++out.unsampled;
    } else {
      for (int d = 0; d < kRunoutDim; ++d) own[size_t(d)] = sum[size_t(l) * kRunoutDim + size_t(d)];
    }
    uint16_t* p = out.points.data() + size_t(l) * kRunoutDim;
    uint64_t cum = 0;
    for (int d = 0; d < kEqBins; ++d) {
      cum += s[d];
      p[d] = fixed_ratio(cum, total);
    }
    cum = 0;
    for (int d = 0; d < kNutClasses; ++d) {
      cum += s[kEqBins + d];
      p[kEqBins + d] = fixed_ratio(cum, total);
    }
    out.weight[l] = uint32_t(c[l] * mult);
    out.eq[l] = fixed_ratio(hs2_l, 2 * uint64_t(opp) * total);
    const uint64_t nuts0 = s[kEqBins];
    const int pc = nuts0 == 0 ? 0 : 8 * nuts0 < total ? 1 : 2 * nuts0 < total ? 2 : 3;
    out.cell[l] = uint8_t(2 * pc + flag[l]);
  }
}

}  // namespace gs::cardabs::omaha
