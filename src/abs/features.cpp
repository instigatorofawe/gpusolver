// Card-abstraction features (include/gpusolver/abs/features.hpp; docs/design/mc9.md §2).
#include "gpusolver/abs/features.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <numeric>
#include <stdexcept>

#include "gpusolver/abs/control.hpp"
#include "gpusolver/abs/kmeans.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::cardabs {

namespace {

using Clock = std::chrono::steady_clock;
double seconds_since(Clock::time_point t0) {
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

template <class F>
void pfor(ThreadPool* pool, size_t n, size_t grain, F&& f) {
  if (n == 0) return;
  // UA7: a cancelled build skips the remaining chunks and throws here, on the calling thread, after the join.
  const BuildControl* ctl = current_control();
  throw_if_cancelled(ctl);
  if (!pool || pool->num_threads() <= 1) {
    for (size_t b = 0; b < n && !cancel_requested(ctl); b += grain) f(b, std::min(n, b + grain), 0);
  } else {
    pool->parallel_for(0, n, grain, [&](size_t b, size_t e, int w) {
      if (!cancel_requested(ctl)) f(b, e, w);
    });
  }
  throw_if_cancelled(ctl);
}

int workers_of(ThreadPool* pool) { return pool ? std::max(1, pool->num_threads()) : 1; }

// Progress every ~10% of a pass (the log), and the fraction of the pass for a build control (UA7).
struct Progress {
  const Log& log;
  std::string what;
  uint64_t total;
  std::atomic<uint64_t> done{0};
  std::atomic<int> next{1};
  const BuildControl* ctl = current_control();
  Progress(const Log& l, std::string w, uint64_t t) : log(l), what(std::move(w)), total(t) {}
  void add(uint64_t n) {
    if (!log && !ctl) return;
    const uint64_t d = done.fetch_add(n) + n;
    if (ctl && total) report_fraction(ctl, double(d) / double(total));
    if (!log) return;
    int k = next.load();
    while (k <= 9 && d * 10 >= total * uint64_t(k)) {
      if (next.compare_exchange_weak(k, k + 1)) {
        log(what + ": " + std::to_string(k * 10) + "%");
        k = next.load();
      }
    }
  }
};

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Board kernel

void board_strength(std::span<const Card> board5, std::span<const uint8_t> cluster_of_combo, int clusters,
                    BoardStrength& out) {
  if (board5.size() != 5) throw std::invalid_argument("board_strength: a 5-card board is required");
  const int C = cluster_of_combo.empty() ? 1 : clusters;
  if (C < 1 || C > 255) throw std::invalid_argument("board_strength: cluster count");
  const BoardEval be(board5);
  const CardMask bm = be.board_mask();
  std::array<HandRank, kLiveCombos> rank{};
  std::array<uint8_t, kLiveCombos> cl{};
  int n = 0;
  for (int ci = 0; ci < kNumCombos; ++ci) {
    const Hole h = combo_hole(ci);
    if (h.mask() & bm) continue;
    out.holes[size_t(n)] = h;
    rank[size_t(n)] = be.rank(h);
    cl[size_t(n)] = cluster_of_combo.empty() ? 0 : cluster_of_combo[size_t(ci)];
    ++n;
  }
  if (n != kLiveCombos) throw std::invalid_argument("board_strength: board cards must be distinct");
  out.live = n;
  out.clusters = C;
  out.num.assign(size_t(n) * C, 0);
  out.den.assign(size_t(n) * C, 0);

  std::array<uint16_t, kLiveCombos> order{};
  std::iota(order.begin(), order.end(), uint16_t(0));
  std::sort(order.begin(), order.end(),
            [&](uint16_t a, uint16_t b) { return rank[a] != rank[b] ? rank[a] < rank[b] : a < b; });

  // Counts per cluster, and per cluster and card (combos of the cluster holding that card).
  std::vector<uint32_t> tot(size_t(C), 0), totc(size_t(C) * 52, 0);
  std::vector<uint32_t> cum(size_t(C), 0), cumc(size_t(C) * 52, 0);
  std::vector<uint32_t> grp(size_t(C), 0), grpc(size_t(C) * 52, 0);
  for (int i = 0; i < n; ++i) {
    const int c = cl[size_t(i)];
    ++tot[size_t(c)];
    ++totc[size_t(c) * 52 + out.holes[size_t(i)].c1];
    ++totc[size_t(c) * 52 + out.holes[size_t(i)].c2];
  }
  for (int g0 = 0; g0 < n;) {
    int g1 = g0 + 1;
    while (g1 < n && rank[order[size_t(g1)]] == rank[order[size_t(g0)]]) ++g1;
    for (int j = g0; j < g1; ++j) {
      const int i = order[size_t(j)];
      const int c = cl[size_t(i)];
      ++grp[size_t(c)];
      ++grpc[size_t(c) * 52 + out.holes[size_t(i)].c1];
      ++grpc[size_t(c) * 52 + out.holes[size_t(i)].c2];
    }
    for (int j = g0; j < g1; ++j) {
      const int i = order[size_t(j)];
      const int hc = cl[size_t(i)];
      const Card a = out.holes[size_t(i)].c1, b = out.holes[size_t(i)].c2;
      uint32_t hs = 0;
      for (int c = 0; c < C; ++c) {
        const uint32_t self = c == hc ? 1u : 0u;
        const uint32_t lower = cum[size_t(c)] - cumc[size_t(c) * 52 + a] - cumc[size_t(c) * 52 + b];
        const uint32_t eq = grp[size_t(c)] - grpc[size_t(c) * 52 + a] - grpc[size_t(c) * 52 + b] + self;
        const uint32_t den = tot[size_t(c)] - totc[size_t(c) * 52 + a] - totc[size_t(c) * 52 + b] + self;
        const uint32_t num = 2 * lower + eq;
        out.num[size_t(i) * C + c] = num;
        out.den[size_t(i) * C + c] = den;
        hs += num;
      }
      out.hs2[size_t(i)] = uint16_t(hs);
    }
    for (int j = g0; j < g1; ++j) {
      const int i = order[size_t(j)];
      const int c = cl[size_t(i)];
      ++cum[size_t(c)];
      ++cumc[size_t(c) * 52 + out.holes[size_t(i)].c1];
      ++cumc[size_t(c) * 52 + out.holes[size_t(i)].c2];
      grp[size_t(c)] = 0;
      grpc[size_t(c) * 52 + out.holes[size_t(i)].c1] = 0;
      grpc[size_t(c) * 52 + out.holes[size_t(i)].c2] = 0;
    }
    g0 = g1;
  }
}

void hist_to_cdf(const uint32_t* hist, uint32_t scale, uint16_t* cdf) {
  uint32_t run = 0;
  for (int b = 0; b < kHistBins; ++b) {
    run += hist[b];
    cdf[b] = uint16_t(run * scale);
  }
}

void cdf_to_hist(const uint16_t* cdf, uint32_t scale, uint32_t* hist) {
  uint32_t prev = 0;
  for (int b = 0; b < kHistBins; ++b) {
    hist[b] = (uint32_t(cdf[b]) - prev) / scale;
    prev = cdf[b];
  }
}

// ---------------------------------------------------------------------------------------------------------
// Brute force

uint32_t brute_hs2(Hole h, std::span<const Card> board5) {
  uint32_t num = 0, den = 0;
  const std::vector<uint8_t> none;
  brute_ochs(h, board5, none, 1, &num, &den);
  return num;
}

void brute_ochs(Hole h, std::span<const Card> board5, std::span<const uint8_t> cluster_of_combo, int clusters,
                uint32_t* num, uint32_t* den) {
  const int C = cluster_of_combo.empty() ? 1 : clusters;
  for (int c = 0; c < C; ++c) num[c] = den[c] = 0;
  Card cards[7];
  for (int i = 0; i < 5; ++i) cards[2 + i] = board5[size_t(i)];
  cards[0] = h.c1;
  cards[1] = h.c2;
  const HandRank mine = evaluate_hand(std::span<const Card>(cards, 7));
  const CardMask dead = mask_of(std::vector<Card>(cards, cards + 7));
  for (int ci = 0; ci < kNumCombos; ++ci) {
    const Hole o = combo_hole(ci);
    if (o.mask() & dead) continue;
    cards[0] = o.c1;
    cards[1] = o.c2;
    const HandRank theirs = evaluate_hand(std::span<const Card>(cards, 7));
    const int c = cluster_of_combo.empty() ? 0 : cluster_of_combo[size_t(ci)];
    num[c] += mine > theirs ? 2 : mine == theirs ? 1 : 0;
    ++den[c];
  }
}

void brute_hist(Hole h, std::span<const Card> board, uint32_t* hist, uint32_t& hs_sum) {
  if (board.size() != 3 && board.size() != 4) throw std::invalid_argument("brute_hist: 3 or 4 board cards");
  for (int b = 0; b < kHistBins; ++b) hist[b] = 0;
  hs_sum = 0;
  CardMask used = h.mask();
  for (const Card c : board) used |= card_bit(c);
  Card b5[5];
  for (size_t i = 0; i < board.size(); ++i) b5[i] = board[i];
  auto one = [&] {
    const uint32_t v = brute_hs2(h, std::span<const Card>(b5, 5));
    ++hist[hs_bin(v)];
    hs_sum += v;
  };
  if (board.size() == 4) {
    for (Card r = 0; r < kNumCards; ++r) {
      if (used & card_bit(r)) continue;
      b5[4] = r;
      one();
    }
    return;
  }
  for (Card t = 0; t < kNumCards; ++t) {
    if (used & card_bit(t)) continue;
    for (Card r = Card(t + 1); r < kNumCards; ++r) {
      if (used & card_bit(r)) continue;
      b5[3] = t;
      b5[4] = r;
      one();
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// Pass A: river hand strength

RiverStrength river_strength(ThreadPool* pool, const Log& log) {
  const auto t0 = Clock::now();
  RiverStrength rs;
  rs.hs2.assign(kRiverClasses, 0);
  rs.weight.assign(kRiverClasses, 0);
  const int nw = workers_of(pool);
  std::vector<uint64_t> hist(size_t(nw) * 169 * kHistBins, 0);
  std::atomic<uint64_t> mismatches{0};
  const RoundIndexer& boards = river_unordered_indexer();
  const RoundIndexer& hands = river_hand_indexer();
  if (boards.total_classes() != kRiverBoardClasses || hands.total_classes() != kRiverClasses)
    throw std::runtime_error("river_strength: unexpected indexer sizes");
  Progress prog(log, "river hand strength", kRiverBoardClasses);
  pfor(pool, kRiverBoardClasses, 64, [&](size_t b, size_t e, int w) {
    BoardStrength bs;
    uint64_t* hw = hist.data() + size_t(w) * 169 * kHistBins;
    uint64_t bad = 0;
    for (size_t bi = b; bi < e; ++bi) {
      const CanonicalResult cr = boards.unindex(bi);
      const uint8_t m = uint8_t(cr.multiplicity);
      board_strength(cr.canonical, {}, 1, bs);
      Card c7[7];
      for (int i = 0; i < 5; ++i) c7[2 + i] = cr.canonical[size_t(i)];
      for (int i = 0; i < bs.live; ++i) {
        const Hole h = bs.holes[size_t(i)];
        c7[0] = h.c1;
        c7[1] = h.c2;
        const uint64_t idx = hands.index(std::span<const Card>(c7, 7));
        const uint16_t v = bs.hs2[size_t(i)];
        if (rs.weight[idx] != 0 && rs.hs2[idx] != v) ++bad;
        rs.hs2[idx] = v;
        rs.weight[idx] = uint8_t(rs.weight[idx] + m);
        hw[size_t(hand_class_of(h)) * kHistBins + size_t(hs_bin(v))] += m;
      }
    }
    mismatches += bad;
    prog.add(e - b);
  });
  if (mismatches.load() != 0)
    throw std::runtime_error("river_strength: " + std::to_string(mismatches.load()) +
                             " classes got different values from members of one orbit");
  uint64_t wsum = 0, zero = 0;
  for (uint64_t i = 0; i < kRiverClasses; ++i) {
    wsum += rs.weight[i];
    zero += rs.weight[i] == 0;
  }
  if (zero != 0 || wsum != kRawRiverHands)
    throw std::runtime_error("river_strength: " + std::to_string(zero) + " classes unreached, weight sum " +
                             std::to_string(wsum));
  rs.preflop_hist.assign(size_t(169) * kHistBins, 0);
  for (int w = 0; w < nw; ++w)
    for (size_t j = 0; j < rs.preflop_hist.size(); ++j)
      rs.preflop_hist[j] += hist[size_t(w) * 169 * kHistBins + j];
  rs.seconds = seconds_since(t0);
  return rs;
}

// ---------------------------------------------------------------------------------------------------------
// OCHS clusters

OchsClusters ochs_clusters(const std::vector<uint64_t>& preflop_hist, int k, uint64_t seed,
                           ThreadPool* pool) {
  if (preflop_hist.size() != size_t(169) * kHistBins)
    throw std::invalid_argument("ochs_clusters: histogram size");
  OchsClusters oc;
  oc.class_cdf.assign(size_t(169) * kHistBins, 0);
  std::vector<uint8_t> weight(169);
  for (int cls = 0; cls < 169; ++cls) {
    const uint64_t* h = preflop_hist.data() + size_t(cls) * kHistBins;
    uint64_t total = 0;
    for (int b = 0; b < kHistBins; ++b) total += h[b];
    if (total == 0) throw std::invalid_argument("ochs_clusters: empty class histogram");
    uint64_t run = 0;
    for (int b = 0; b < kHistBins; ++b) {
      run += h[b];
      oc.class_cdf[size_t(cls) * kHistBins + size_t(b)] = uint16_t((run * 65535 + total / 2) / total);
    }
    weight[size_t(cls)] = uint8_t(hand_class_size(cls));
  }
  KMeansConfig cfg;
  cfg.k = uint32_t(k);
  cfg.metric = Metric::kEmdL1;
  cfg.seed = seed;
  cfg.max_iters = 1000;
  cfg.init_sample = 0;
  const KMeansResult r = kmeans(oc.class_cdf, kHistBins, weight, cfg, pool);
  oc.k = r.k;
  oc.iterations = r.iterations;
  oc.converged = r.converged;
  oc.inertia = u128_string(r.inertia);
  oc.centres = r.centres;
  for (int cls = 0; cls < 169; ++cls) oc.cluster_of_class[size_t(cls)] = uint8_t(r.assignment[size_t(cls)]);
  oc.cluster_of_combo.assign(kNumCombos, 0);
  for (int ci = 0; ci < kNumCombos; ++ci)
    oc.cluster_of_combo[size_t(ci)] = oc.cluster_of_class[size_t(hand_class_of_combo(ci))];
  return oc;
}

// ---------------------------------------------------------------------------------------------------------
// Pass B: river OCHS features

std::vector<uint16_t> river_features(const OchsClusters& ochs, ThreadPool* pool, const Log& log) {
  const int C = int(ochs.k);
  if (C != kOchsClusters) throw std::invalid_argument("river_features: OCHS needs 8 clusters");
  std::vector<uint16_t> f(kRiverClasses * kOchsClusters, 0);
  const RoundIndexer& boards = river_unordered_indexer();
  const RoundIndexer& hands = river_hand_indexer();
  Progress prog(log, "river OCHS features", kRiverBoardClasses);
  pfor(pool, kRiverBoardClasses, 64, [&](size_t b, size_t e, int) {
    BoardStrength bs;
    for (size_t bi = b; bi < e; ++bi) {
      const CanonicalResult cr = boards.unindex(bi);
      board_strength(cr.canonical, ochs.cluster_of_combo, C, bs);
      Card c7[7];
      for (int i = 0; i < 5; ++i) c7[2 + i] = cr.canonical[size_t(i)];
      for (int i = 0; i < bs.live; ++i) {
        c7[0] = bs.holes[size_t(i)].c1;
        c7[1] = bs.holes[size_t(i)].c2;
        const uint64_t idx = hands.index(std::span<const Card>(c7, 7));
        uint16_t* row = f.data() + idx * kOchsClusters;
        for (int c = 0; c < C; ++c) row[c] = ochs_value(bs.num[size_t(i) * C + c], bs.den[size_t(i) * C + c]);
      }
    }
    prog.add(e - b);
  });
  return f;
}

// ---------------------------------------------------------------------------------------------------------
// Turn and flop histograms

uint32_t suit_orbit_size(Hole h, std::span<const Card> board) {
  std::array<uint8_t, 4> perm{0, 1, 2, 3};
  std::array<std::pair<CardMask, CardMask>, 24> img{};
  size_t n = 0;
  do {
    auto p = [&](Card c) { return card_bit(make_card(rank_of(c), perm[size_t(suit_of(c))])); };
    CardMask b = 0;
    for (const Card c : board) b |= p(c);
    img[n++] = {p(h.c1) | p(h.c2), b};
  } while (std::next_permutation(perm.begin(), perm.end()));
  std::sort(img.begin(), img.end());
  return uint32_t(std::unique(img.begin(), img.end()) - img.begin());
}

// The weights of a street's classes are orbit sizes from the indexer's unindex(); they must all be non-zero
// and sum to the street's raw hand count (as pass A checks for the river).
void check_weight_sum(const std::vector<uint8_t>& w, uint64_t raw, const char* what) {
  uint64_t sum = 0, zero = 0;
  for (const uint8_t x : w) {
    sum += x;
    zero += x == 0;
  }
  if (zero != 0 || sum != raw)
    throw std::runtime_error(std::string(what) + ": " + std::to_string(zero) +
                             " classes without weight, weight sum " + std::to_string(sum) + " (expected " +
                             std::to_string(raw) + ")");
}

HistFeatures turn_features(const std::vector<uint16_t>& river_hs2, ThreadPool* pool, const Log& log) {
  if (river_hs2.size() != kRiverClasses) throw std::invalid_argument("turn_features: river table size");
  const auto t0 = Clock::now();
  HistFeatures hf;
  hf.cdf.assign(kTurnClasses * kHistBins, 0);
  hf.weight.assign(kTurnClasses, 0);
  hf.hs_sum.assign(kTurnClasses, 0);
  const RoundIndexer& turn = turn_hand_indexer();
  const RoundIndexer& river = river_hand_indexer();
  Progress prog(log, "turn features", kTurnClasses);
  auto hs2_of = [&](const Card* c7) {
    return uint32_t(river_hs2[river.index(std::span<const Card>(c7, 7))]);
  };
  pfor(pool, kTurnClasses, 4096, [&](size_t b, size_t e, int) {
    uint32_t hist[kHistBins];
    for (size_t j = b; j < e; ++j) {
      const CanonicalResult cr = turn.unindex(j);
      hf.weight[j] = uint8_t(cr.multiplicity);
      uint32_t sum = 0;
      turn_hist(cr.canonical.data(), hs2_of, hist, sum);
      hist_to_cdf(hist, kTurnCdfScale, hf.cdf.data() + j * kHistBins);
      hf.hs_sum[j] = sum;
    }
    prog.add(e - b);
  });
  check_weight_sum(hf.weight, kRawTurnHands, "turn_features");
  hf.seconds = seconds_since(t0);
  return hf;
}

HistFeatures flop_features(const HistFeatures& turn_f, ThreadPool* pool, const Log& log) {
  if (turn_f.cdf.size() != kTurnClasses * kHistBins)
    throw std::invalid_argument("flop_features: turn table size");
  const auto t0 = Clock::now();
  HistFeatures hf;
  hf.cdf.assign(kFlopClasses * kHistBins, 0);
  hf.weight.assign(kFlopClasses, 0);
  hf.hs_sum.assign(kFlopClasses, 0);
  const RoundIndexer& flop = flop_hand_indexer();
  const RoundIndexer& turn = turn_hand_indexer();
  Progress prog(log, "flop features", kFlopClasses);
  auto turn_of = [&](const Card* c6, uint32_t* hist, uint32_t& sum) {
    const uint64_t idx = turn.index(std::span<const Card>(c6, 6));
    cdf_to_hist(turn_f.cdf.data() + idx * kHistBins, kTurnCdfScale, hist);
    sum = turn_f.hs_sum[idx];
  };
  pfor(pool, kFlopClasses, 1024, [&](size_t b, size_t e, int) {
    uint32_t hist[kHistBins];
    for (size_t j = b; j < e; ++j) {
      const CanonicalResult cr = flop.unindex(j);
      hf.weight[j] = uint8_t(cr.multiplicity);
      uint32_t sum = 0;
      flop_hist(cr.canonical.data(), turn_of, hist, sum);
      hist_to_cdf(hist, kFlopCdfScale, hf.cdf.data() + j * kHistBins);
      hf.hs_sum[j] = sum;
    }
    prog.add(e - b);
  });
  check_weight_sum(hf.weight, kRawFlopHands, "flop_features");
  hf.seconds = seconds_since(t0);
  return hf;
}

}  // namespace gs::cardabs
