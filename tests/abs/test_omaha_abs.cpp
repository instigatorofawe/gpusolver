// PL9 Omaha card abstraction (docs/design/pl9.md §9): the river kernel and the runout histograms against brute
// force, the aggregation into merged classes, the u32-weight k-means and the budgets, a reduced build (thread-count
// independence, lookups, suit invariance, coverage), the gs.abs/1 file (round trip, identity, damage, refusals
// between the hold'em and the Omaha readers), the flop closure.
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/abs/features.hpp"
#include "gpusolver/abs/omaha_abstraction.hpp"
#include "gpusolver/abs/omaha_build.hpp"
#include "gpusolver/abs/omaha_features.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/merged_index.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/thread_pool.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::cardabs;
namespace om = gs::cardabs::omaha;

namespace {

std::vector<Card> cards(const std::string& t) {
  std::vector<Card> v;
  for (size_t i = 0; i + 1 < t.size(); i += 2) v.push_back(*parse_card(t.substr(i, 2)));
  return v;
}

CardMask mask_of(std::span<const Card> c) {
  CardMask m = 0;
  for (const Card x : c) m |= CardMask{1} << x;
  return m;
}

// Independent reference of one river board: every live hand's rank by evaluate_omaha (the from-scratch
// evaluator, not the pair table the kernel uses), then per hero an O(n) loop over all opponents.
struct BruteRiver {
  int k;
  std::vector<HoleCards> hands;
  std::vector<HandRank> rank;
  std::vector<HandRank> distinct;  // descending
  std::array<HandRank, 4> top_min{};
  std::array<uint32_t, 4> top_size{};

  BruteRiver(int k_, std::span<const Card> board) : k(k_) {
    HandSpace(k).for_each_live(mask_of(board), [&](HandIndex, const HoleCards& h) {
      hands.push_back(h);
      rank.push_back(evaluate_omaha(h.cards(), board));
    });
    std::vector<HandRank> sorted = rank;
    std::sort(sorted.rbegin(), sorted.rend());
    distinct = sorted;
    distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
    for (int x = 0; x < 4; ++x) {
      const size_t need = (size_t(om::kTopPercent[size_t(x)]) * hands.size() + 99) / 100;
      top_min[size_t(x)] = sorted[need - 1];
      top_size[size_t(x)] = uint32_t(std::count_if(rank.begin(), rank.end(), [&](HandRank r) { return r >= top_min[size_t(x)]; }));
    }
  }
  struct Hero {
    uint32_t lt = 0, le = 0, opp = 0, nut = 0;
    std::array<uint32_t, 4> top{}, num{}, blk{};
  };
  Hero hero(size_t i) const {
    Hero h;
    const CardMask hm = hands[i].mask();
    const HandRank r = rank[i];
    for (size_t j = 0; j < hands.size(); ++j) {
      if (hands[j].mask() & hm) continue;
      ++h.opp;
      h.lt += rank[j] < r;
      h.le += rank[j] <= r;
      for (int x = 0; x < 4; ++x)
        if (rank[j] >= top_min[size_t(x)]) {
          ++h.top[size_t(x)];
          h.num[size_t(x)] += rank[j] < r ? 2 : rank[j] == r ? 1 : 0;
        }
    }
    h.nut = uint32_t(std::find(distinct.begin(), distinct.end(), r) - distinct.begin());
    for (int x = 0; x < 4; ++x) h.blk[size_t(x)] = top_size[size_t(x)] - h.top[size_t(x)];
    return h;
  }
};

}  // namespace

TEST(omaha_abs_river_kernel_vs_brute_force) {
  std::mt19937_64 rng(91);
  std::vector<std::vector<Card>> boards = {cards("AsKsQs7s2s"), cards("AhAdAc7s7d"), cards("2c7d9hJsKc"),
                                           cards("Th9h8h7c2d"), cards("5c5d9s9hKs")};
  for (int r = 0; r < 2; ++r) {
    std::vector<Card> deck(52);
    for (int c = 0; c < 52; ++c) deck[size_t(c)] = Card(c);
    std::shuffle(deck.begin(), deck.end(), rng);
    boards.emplace_back(deck.begin(), deck.begin() + 5);
  }
  om::RiverKernel kern(4);
  int mismatches = 0, checked = 0;
  for (const auto& b : boards) {
    kern.run(b, true);
    const BruteRiver br(4, b);
    CHECK_EQ(kern.size(), br.hands.size());
    CHECK_EQ(kern.groups(), uint32_t(br.distinct.size()));
    for (int x = 0; x < 4; ++x) CHECK_EQ(kern.top_size(x), br.top_size[size_t(x)]);
    for (int s = 0; s < 30; ++s) {
      const size_t i = rng() % kern.size();
      CHECK(kern.hand(i) == br.hands[i]);
      const auto h = br.hero(i);
      bool ok = h.opp == kern.opponents() && h.lt == kern.lt(i) && h.le == kern.le(i) && h.nut == kern.nut(i);
      for (int x = 0; x < 4; ++x)
        ok = ok && h.top[size_t(x)] == kern.top(i, x) && h.num[size_t(x)] == kern.num(i, x) &&
             h.blk[size_t(x)] == kern.blk(i, x);
      mismatches += !ok;
      ++checked;
    }
  }
  CHECK_EQ(mismatches, 0);
  CHECK_EQ(checked, 210);
  // The lean mode gives the same hs2 and nut.
  om::RiverKernel lean(4);
  lean.run(boards[2], false);
  kern.run(boards[2], true);
  for (size_t i = 0; i < lean.size(); i += 997) {
    CHECK_EQ(lean.hs2(i), kern.hs2(i));
    CHECK_EQ(lean.nut(i), kern.nut(i));
  }
  // The library's brute force (the build's self-check) agrees.
  uint32_t opp = 0;
  CHECK_EQ(omaha_brute_force_hs2(kern.hand(5), boards[2], &opp), kern.hs2(5));
  CHECK_EQ(opp, kern.opponents());
  {
    const BruteRiver br(4, boards[1]);
    kern.run(boards[1], true);
    int lib_bad = 0;
    for (const size_t i : {size_t(0), size_t(777), kern.size() / 2, kern.size() - 1}) {
      const OmahaBruteRiver lib = omaha_brute_force_river(kern.hand(i), boards[1], true);
      const OmahaBruteRiver lean = omaha_brute_force_river(kern.hand(i), boards[1], false);
      const auto h = br.hero(i);
      bool ok = lib.hs2 == h.lt + h.le && lib.opponents == h.opp && lib.nut == h.nut && lean.nut == h.nut &&
                lean.hs2 == lib.hs2 && lean.opponents == lib.opponents;
      for (int x = 0; x < 4; ++x)
        ok = ok && lib.top_size[size_t(x)] == br.top_size[size_t(x)] && lib.top[size_t(x)] == h.top[size_t(x)] &&
             lib.num[size_t(x)] == h.num[size_t(x)] && lib.blk[size_t(x)] == h.blk[size_t(x)];
      lib_bad += !ok;
    }
    CHECK_EQ(lib_bad, 0);
  }
}

TEST(omaha_abs_river_kernel_plo5_vs_brute_force) {
  const auto b = cards("KdQd9d4s4c");
  om::RiverKernel kern(5);
  kern.run(b, true);
  CHECK_EQ(kern.opponents(), 850668u);  // C(42, 5)
  const BruteRiver br(5, b);
  CHECK_EQ(kern.size(), br.hands.size());
  std::mt19937_64 rng(5);
  int bad = 0;
  for (int s = 0; s < 6; ++s) {
    const size_t i = rng() % kern.size();
    const auto h = br.hero(i);
    bool ok = h.opp == kern.opponents() && h.lt == kern.lt(i) && h.le == kern.le(i) && h.nut == kern.nut(i);
    for (int x = 0; x < 4; ++x)
      ok = ok && h.top[size_t(x)] == kern.top(i, x) && h.num[size_t(x)] == kern.num(i, x);
    bad += !ok;
  }
  CHECK_EQ(bad, 0);
}

namespace {

// Per-runout reference for one hand: rank_all on the runout board and an O(n) opponent loop.
struct RunoutRef {
  std::array<uint32_t, om::kRunoutDim> hist{};
  uint64_t hs2_sum = 0;
  uint32_t samples = 0;
};

RunoutRef runout_ref(int k, const HoleCards& h, std::span<const Card> board,
                     const std::vector<std::array<Card, 2>>& runouts) {
  RunoutRef r;
  const HandSpace space(k);
  std::vector<HandRank> ranks(space.size());
  for (const auto& ro : runouts) {
    std::vector<Card> b5(board.begin(), board.end());
    b5.push_back(ro[0]);
    if (board.size() == 3) b5.push_back(ro[1]);
    const CardMask bm = mask_of(b5);
    if (h.mask() & bm) continue;
    OmahaBoardEval(b5).rank_all(space, ranks);
    const HandRank mine = ranks[colex_index(h)];
    uint32_t hs2 = 0, opp = 0;
    std::set<HandRank> above;
    space.for_each_live(bm, [&](HandIndex idx, const HoleCards& o) {
      if (ranks[idx] > mine) above.insert(ranks[idx]);
      if (o.mask() & h.mask()) return;
      ++opp;
      hs2 += ranks[idx] < mine ? 2 : ranks[idx] == mine ? 1 : 0;
    });
    ++r.hist[size_t(om::eq_bin(hs2, opp))];
    ++r.hist[size_t(om::kEqBins + om::nut_class(uint32_t(above.size())))];
    r.hs2_sum += hs2;
    ++r.samples;
  }
  return r;
}

}  // namespace

TEST(omaha_abs_runout_histograms_vs_brute_force) {
  std::mt19937_64 rng(17);
  for (const Street s : {Street::kTurn, Street::kFlop}) {
    const int n = s == Street::kTurn ? 4 : 3;
    const auto raw = s == Street::kTurn ? cards("Kh9h4c2h") : cards("Jd8d3s");
    const uint64_t bc = board_indexer(n).index(raw);
    const auto cb = board_indexer(n).unindex(bc).canonical;
    om::FeatureConfig fc;
    fc.flop_runouts = 24;
    om::BoardFeaturizer bf(fc);
    om::BoardPoints bp;
    bf.run(s, bc, bp);
    const auto ro = bf.runouts(cb, bc);
    CHECK_EQ(ro.size(), size_t(s == Street::kTurn ? 48 : 24));
    CHECK(std::is_sorted(ro.begin(), ro.end()));
    CHECK(std::adjacent_find(ro.begin(), ro.end()) == ro.end());
    const HandSpace space(4);
    std::vector<HoleCards> live;
    space.for_each_live(mask_of(cb), [&](HandIndex, const HoleCards& h) { live.push_back(h); });
    int bad = 0;
    for (int j = 0; j < 5; ++j) {
      const size_t pos = rng() % live.size();
      const RunoutRef ref = runout_ref(4, live[pos], cb, ro);
      const auto hist = bf.hand_hist(pos);
      bool ok = ref.samples == bf.hand_samples(pos) && ref.hs2_sum == bf.hand_hs2_sum(pos);
      for (int d = 0; d < om::kRunoutDim; ++d) ok = ok && ref.hist[size_t(d)] == hist[size_t(d)];
      bad += !ok;
    }
    CHECK_EQ(bad, 0);
    if (s == Street::kTurn) CHECK_EQ(bf.hand_samples(0), 44u);
  }
}

TEST(omaha_abs_class_aggregation) {
  // Turn: the class rows equal the mixture recomputed from the per-hand histograms grouped by the merged
  // index computed from scratch (MergedIndexer::index, not rank_live).
  {
    const uint64_t bc = board_indexer(4).index(cards("QsQd8s3c"));
    const auto cbr = board_indexer(4).unindex(bc);
    const auto& cb = cbr.canonical;
    om::BoardFeaturizer bf(om::FeatureConfig{});
    om::BoardPoints bp;
    bf.run(Street::kTurn, bc, bp);
    const MergedIndexer& mi = merged_indexer(4, 4);
    CHECK_EQ(bp.classes, mi.classes_on_board(bc));
    std::vector<std::array<uint64_t, om::kRunoutDim>> sum(bp.classes);
    std::vector<uint64_t> cnt(bp.classes, 0), hs(bp.classes, 0), smp(bp.classes, 0);
    size_t pos = 0;
    HandSpace(4).for_each_live(mask_of(cb), [&](HandIndex, const HoleCards& h) {
      const uint64_t l = mi.index(h.cards(), cb) - mi.board_offset(bc);
      for (int d = 0; d < om::kRunoutDim; ++d) sum[l][size_t(d)] += bf.hand_hist(pos)[size_t(d)];
      ++cnt[l];
      hs[l] += bf.hand_hs2_sum(pos);
      smp[l] += bf.hand_samples(pos);
      ++pos;
    });
    uint64_t wsum = 0;
    int bad = 0;
    for (uint32_t l = 0; l < bp.classes; ++l) {
      CHECK(cnt[l] > 0);
      wsum += bp.weight[l];
      if (bp.weight[l] != cnt[l] * cbr.multiplicity) ++bad;
      uint64_t cum = 0;
      for (int d = 0; d < om::kEqBins; ++d) {
        cum += sum[l][size_t(d)];
        if (bp.points[size_t(l) * om::kRunoutDim + size_t(d)] != om::fixed_ratio(cum, smp[l])) ++bad;
      }
      if (bp.eq[l] != om::fixed_ratio(hs[l], 2 * uint64_t(om::river_opponents(4)) * smp[l])) ++bad;
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(wsum, uint64_t(pos) * cbr.multiplicity);
    CHECK_EQ(pos, size_t(194580));
  }
  // River: rows from the kernel's per-hand values.
  {
    const uint64_t bc = board_indexer(5).index(cards("Ac9c5c4d2h"));
    const auto cbr = board_indexer(5).unindex(bc);
    const auto& cb = cbr.canonical;
    om::BoardFeaturizer bf(om::FeatureConfig{});
    om::BoardPoints bp;
    bf.run(Street::kRiver, bc, bp);
    om::RiverKernel kern(4);
    kern.run(cb, true);
    const MergedIndexer& mi = merged_indexer(4, 5);
    std::vector<uint64_t> c(bp.classes, 0), hs(bp.classes, 0), blk1(bp.classes, 0);
    std::vector<int64_t> nut(bp.classes, -1);
    int bad = 0;
    for (size_t i = 0; i < kern.size(); ++i) {
      const uint64_t l = mi.index(kern.hand(i).cards(), cb) - mi.board_offset(bc);
      ++c[l];
      hs[l] += kern.hs2(i);
      blk1[l] += kern.blk(i, 3);
      if (nut[l] >= 0 && nut[l] != int64_t(kern.nut(i))) ++bad;  // nut rank is a class invariant
      nut[l] = kern.nut(i);
    }
    for (uint32_t l = 0; l < bp.classes; ++l) {
      if (bp.points[size_t(l) * 8] != om::fixed_ratio(hs[l], 2 * c[l] * kern.opponents())) ++bad;
      if (bp.points[size_t(l) * 8 + 7] != om::fixed_ratio(16 - std::min<uint64_t>(uint64_t(nut[l]), 16), 16)) ++bad;
      const int nutc = nut[l] == 0 ? 0 : nut[l] <= 2 ? 1 : nut[l] <= 9 ? 2 : 3;
      if (bp.cell[l] != 2 * nutc + (2 * blk1[l] >= c[l] * kern.top_size(3) ? 1 : 0)) ++bad;
    }
    CHECK_EQ(bad, 0);
  }
}

TEST(omaha_abs_nut_flush_card) {
  CHECK(om::holds_nut_flush_card(*parse_hole_cards("AsKd7c2h"), cards("Ks9s3d")));   // As: nut card of spades
  CHECK(!om::holds_nut_flush_card(*parse_hole_cards("QsKd7c2h"), cards("Ks9s3d")));  // Qs is not the highest
  CHECK(om::holds_nut_flush_card(*parse_hole_cards("QsKd7c2h"), cards("As9sKs")));  // Qs: highest missing
  CHECK(!om::holds_nut_flush_card(*parse_hole_cards("AhKd7c2c"), cards("Ks9h3d")));  // no two-card suit
}

TEST(omaha_abs_kmeans_determinism_and_fixed_point) {
  for (const uint32_t dim : {8u, 48u}) {
    std::mt19937_64 rng(dim);
    const size_t n = 12000;
    std::vector<uint16_t> pts(n * dim);
    std::vector<uint32_t> w(n);
    for (size_t i = 0; i < n; ++i) {
      const uint32_t cl = uint32_t(rng() % 9);
      for (uint32_t d = 0; d < dim; ++d) pts[i * dim + d] = uint16_t(std::min<uint64_t>(65535, cl * 5000 + rng() % 9000 + d * (dim == 48 ? 100 : 0)));
      w[i] = uint32_t(1 + rng() % 6000);
    }
    OmahaKMeansConfig kc;
    kc.k = 23;
    kc.metric = dim == 8 ? Metric::kL2 : Metric::kEmdL1;
    kc.seed = 7;
    kc.max_iters = 400;
    kc.init_sample = 5000;
    const KMeansResult r1 = omaha_kmeans(pts, dim, w, kc, nullptr);
    for (const int t : {2, 4}) {
      ThreadPoolOptions po;
      po.num_threads = t;
      ThreadPool pool(po);
      const KMeansResult rt = omaha_kmeans(pts, dim, w, kc, &pool);
      CHECK(rt.centres == r1.centres);
      CHECK(rt.assignment == r1.assignment);
      CHECK(rt.mass == r1.mass);
      CHECK(rt.inertia == r1.inertia);
      CHECK_EQ(rt.iterations, r1.iterations);
    }
    CHECK(r1.converged);
    // Fixed point: nearest centre (ties lowest) and rounded weighted means.
    int bad = 0;
    std::vector<std::vector<uint64_t>> sum(kc.k, std::vector<uint64_t>(dim + 1, 0));
    for (size_t i = 0; i < n; ++i) {
      uint64_t best = ~uint64_t(0);
      uint32_t a = 0;
      for (uint32_t c = 0; c < kc.k; ++c) {
        const uint64_t v = metric_value(kc.metric, &pts[i * dim], &r1.centres[size_t(c) * dim], dim);
        if (v < best) {
          best = v;
          a = c;
        }
      }
      bad += a != r1.assignment[i];
      for (uint32_t d = 0; d < dim; ++d) sum[a][d] += uint64_t(w[i]) * pts[i * dim + d];
      sum[a][dim] += w[i];
    }
    for (uint32_t c = 0; c < kc.k; ++c) {
      const uint64_t m = sum[c][dim];
      CHECK(m > 0);
      CHECK_EQ(m, r1.mass[c]);
      for (uint32_t d = 0; d < dim && m; ++d) bad += r1.centres[size_t(c) * dim + d] != uint16_t((sum[c][d] + m / 2) / m);
    }
    CHECK_EQ(bad, 0);
  }
  // Duplicates: more centres than distinct points leave empty clusters, reported.
  std::vector<uint16_t> pts(8 * 8, 0);
  for (size_t i = 0; i < 8; ++i)
    for (size_t d = 0; d < 8; ++d) pts[i * 8 + d] = uint16_t((i % 3) * 1000);
  const std::vector<uint32_t> w(8, 1);
  OmahaKMeansConfig kc;
  kc.k = 5;
  const KMeansResult r = omaha_kmeans(pts, 8, w, kc, nullptr);
  CHECK(r.empty >= 2);
  bool threw = false;
  try {
    kc.k = 9;
    omaha_kmeans(pts, 8, w, kc, nullptr);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(omaha_abs_split_budget) {
  {
    const auto k = omaha_split_budget(64, {100, 0, 50, 50, 0, 0, 1, 799}, {1000, 0, 500, 500, 0, 0, 3, 9000});
    uint32_t s = 0;
    for (const uint32_t v : k) s += v;
    CHECK_EQ(s, 64u);
    CHECK_EQ(k[1], 0u);
    CHECK_EQ(k[6], 1u);  // the minimum 1 for a tiny cell
    CHECK(k[7] > k[0] && k[0] >= k[2]);
  }
  {
    // Caps: a cell with 2 points gets at most 2; the excess goes elsewhere; total = min(B, points).
    const auto k = omaha_split_budget(20, {1000, 1, 0, 0, 0, 0, 0, 0}, {2, 50, 0, 0, 0, 0, 0, 0});
    CHECK_EQ(k[0], 2u);
    CHECK_EQ(k[1], 18u);
    const auto k2 = omaha_split_budget(20, {5, 5, 0, 0, 0, 0, 0, 0}, {3, 4, 0, 0, 0, 0, 0, 0});
    CHECK_EQ(k2[0] + k2[1], 7u);
  }
  bool threw = false;
  try {
    omaha_split_budget(2, {1, 1, 1, 0, 0, 0, 0, 0}, {1, 1, 1, 0, 0, 0, 0, 0});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(omaha_abs_flop_closure) {
  const std::array<Card, 3> f{*parse_card("Ks"), *parse_card("9s"), *parse_card("3d")};
  const auto cl = omaha_flop_closure(std::span<const std::array<Card, 3>>(&f, 1));
  CHECK_EQ(cl[0].size(), size_t(1));
  CHECK(cl[1].size() <= 49 && cl[1].size() > 10);
  CHECK(cl[2].size() <= 1176 && cl[2].size() > 100);
  // Every raw turn and river of the flop, in any suit relabelling, is covered.
  std::mt19937_64 rng(3);
  for (int j = 0; j < 200; ++j) {
    std::array<uint8_t, 4> perm{0, 1, 2, 3};
    std::shuffle(perm.begin(), perm.end(), rng);
    std::vector<Card> b;
    for (const Card c : f) b.push_back(make_card(rank_of(c), perm[size_t(suit_of(c))]));
    while (b.size() < 5) {
      const Card c = Card(rng() % 52);
      if (std::find(b.begin(), b.end(), c) == b.end()) b.push_back(c);
    }
    CHECK(std::binary_search(cl[1].begin(), cl[1].end(), board_indexer(4).index(std::span<const Card>(b.data(), 4))));
    CHECK(std::binary_search(cl[2].begin(), cl[2].end(), board_indexer(5).index(b)));
  }
}

namespace {

// A reduced build: one flop (24 sampled runouts), three of its turns, eight of its rivers (two per turn of the
// first two turns, four more), small budgets.
struct Small {
  std::vector<Card> flop = cards("Jh8h4c");
  std::vector<Card> turns = cards("2h9dKs");  // turn cards
  std::vector<std::array<Card, 2>> rivers;    // (turn, river)
  OmahaBuildConfig cfg;
  Small() {
    rivers = {{*parse_card("2h"), *parse_card("Ah")}, {*parse_card("2h"), *parse_card("5s")},
              {*parse_card("9d"), *parse_card("Tc")}, {*parse_card("9d"), *parse_card("9c")},
              {*parse_card("Ks"), *parse_card("Qh")}, {*parse_card("Ks"), *parse_card("3d")},
              {*parse_card("2h"), *parse_card("7h")}, {*parse_card("9d"), *parse_card("2c")}};
    cfg.preset = "test";
    cfg.flop_buckets = 8;
    cfg.turn_buckets = 16;
    cfg.river_buckets = 24;
    cfg.flop_runouts = 24;
    cfg.max_iters = 30;
    cfg.check_samples = {0, 1, 4};
    cfg.boards[0] = {board_indexer(3).index(flop)};
    for (const Card t : turns) {
      std::vector<Card> b = flop;
      b.push_back(t);
      cfg.boards[1].push_back(board_indexer(4).index(b));
    }
    for (const auto& tr : rivers) {
      std::vector<Card> b = flop;
      b.push_back(tr[0]);
      b.push_back(tr[1]);
      cfg.boards[2].push_back(board_indexer(5).index(b));
    }
  }
};

const OmahaAbstraction& small_abs() {
  static const OmahaAbstraction a = build_omaha_abstraction(Small().cfg, nullptr);
  return a;
}

}  // namespace

TEST(omaha_abs_small_build_threads_and_lookups) {
  const Small sm;
  const OmahaAbstraction& a = small_abs();
  {
    ThreadPoolOptions po;
    po.num_threads = 3;
    ThreadPool pool(po);
    const OmahaAbstraction b = build_omaha_abstraction(sm.cfg, &pool);
    CHECK(a.fingerprint() == b.fingerprint());
    CHECK(a.to_bytes() == b.to_bytes());
  }
  // Pinned (the same on macOS / arm64 and Linux / x86-64; docs/design/pl9.md §8 G4).
  const std::string pinned = "sha256:66338f6ba8924fd9ee304ad953df18ddcf6416083d64850cf84d5d55599e8b9a";
  if (a.fingerprint() != pinned) std::cerr << "  reduced build fingerprint " << a.fingerprint() << "\n";
  CHECK(a.fingerprint() == pinned);
  CHECK_EQ(a.hole_cards(), 4);
  CHECK(a.board_local(Street::kFlop));
  CHECK_EQ(a.num_buckets(Street::kFlop), 1755u * 8u);
  CHECK(a.num_buckets(Street::kTurn) <= 16u);
  CHECK(a.num_buckets(Street::kRiver) <= 24u);
  CHECK_EQ(a.covered_boards(Street::kRiver), uint64_t(8));
  std::mt19937_64 rng(11);
  int bad = 0;
  // street_buckets on every (flop, turn, river) path of the coverage, random hands and suit relabellings.
  for (const auto& tr : sm.rivers) {
    std::vector<Card> b5 = sm.flop;
    b5.push_back(tr[0]);
    b5.push_back(tr[1]);
    for (int j = 0; j < 40; ++j) {
      CardMask dead = mask_of(b5);
      std::vector<Card> h;
      while (h.size() < 4) {
        const Card c = Card(rng() % 52);
        if (!((dead >> c) & 1)) {
          dead |= CardMask{1} << c;
          h.push_back(c);
        }
      }
      const auto sb = a.street_buckets(h, b5);
      const uint32_t flop_class = uint32_t(board_indexer(3).index(std::span<const Card>(b5.data(), 3)));
      bad += sb[0] / 8 != flop_class;  // board-local ids
      bad += sb[1] >= a.num_buckets(Street::kTurn) || sb[2] >= a.num_buckets(Street::kRiver);
      std::array<uint8_t, 4> perm{0, 1, 2, 3};
      std::shuffle(perm.begin(), perm.end(), rng);
      std::vector<Card> pb, ph;
      for (const Card c : b5) pb.push_back(make_card(rank_of(c), perm[size_t(suit_of(c))]));
      for (const Card c : h) ph.push_back(make_card(rank_of(c), perm[size_t(suit_of(c))]));
      std::shuffle(ph.begin(), ph.end(), rng);
      bad += a.street_buckets(ph, pb) != sb;
      // Prepared lookups equal the one-shot form.
      const OmahaBoard ob = a.prepare(std::span<const Card>(b5.data(), 4));
      bad += a.bucket(ob, *make_hole_cards(h)) != sb[1];
      bad += a.street_buckets(a.prepare_deal(b5), *make_hole_cards(h)) != sb;
    }
  }
  CHECK_EQ(bad, 0);
  // board_buckets = per-hand lookups, on every street.
  for (size_t n = 3; n <= 5; ++n) {
    std::vector<Card> b = sm.flop;
    b.push_back(sm.rivers[0][0]);
    b.push_back(sm.rivers[0][1]);
    b.resize(n);
    const HandSpace space(4);
    std::vector<uint32_t> all(space.live_count(mask_of(b)));
    a.board_buckets(b, all);
    size_t i = 0;
    int diff = 0;
    space.for_each_live(mask_of(b), [&](HandIndex, const HoleCards& h) { diff += a.bucket(h.cards(), b) != all[i++]; });
    CHECK_EQ(diff, 0);
    bool threw = false;
    try {
      std::vector<uint32_t> small(all.size() - 1);
      a.board_buckets(b, small);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
  // Coverage: an uncovered board is refused; covers() says so.
  const auto other = cards("AsKdQc");
  CHECK(!a.covers(other));
  CHECK(a.covers(sm.flop));
  bool threw = false;
  try {
    a.prepare(other);
  } catch (const std::out_of_range&) {
    threw = true;
  }
  CHECK(threw);
  // Every bucket of the global streets is used; statistics are sane.
  for (const Street s : {Street::kTurn, Street::kRiver}) {
    CHECK_EQ(a.nonempty_buckets(s), a.num_buckets(s));
    for (uint32_t k = 0; k < a.num_buckets(s); ++k) {
      const double e = a.mean_equity(s, k);
      CHECK(e >= 0.0 && e <= 1.0);
    }
  }
  const uint32_t fb = uint32_t(board_indexer(3).index(sm.flop)) * 8;
  CHECK(a.mean_equity(Street::kFlop, fb) >= 0.0);
  // Dense ids: the covered flop buckets only (one flop: 8); global streets unchanged.
  CHECK_EQ(a.num_dense_buckets(Street::kFlop), 8u);
  CHECK_EQ(a.num_dense_buckets(Street::kTurn), a.num_buckets(Street::kTurn));
  CHECK_EQ(a.dense_bucket(Street::kFlop, fb + 5), 5u);
  CHECK_EQ(a.dense_bucket(Street::kTurn, 3), 3u);
  {
    const OmahaBoard ob = a.prepare(sm.flop);
    int dbad = 0;
    HandSpace(4).for_each_live(mask_of(sm.flop), [&](HandIndex, const HoleCards& h) {
      const uint32_t d = a.dense_bucket(ob, h);
      dbad += d >= 8u || d != a.dense_bucket(Street::kFlop, a.bucket(ob, h));
    });
    CHECK_EQ(dbad, 0);
    bool threw = false;
    try {
      a.dense_bucket(Street::kFlop, fb + 8);  // the next flop class: not covered
    } catch (const std::out_of_range&) {
      threw = true;
    }
    CHECK(threw);
  }
}

TEST(omaha_abs_table_is_the_nearest_centre_of_recomputed_features) {
  // Every covered board of every street: each table entry is the nearest centre, within its class's cell, of the
  // features recomputed from the file's feature configuration (the river and turn tables come from a fit on every
  // board here; the build below fits on one board and assigns the others, cells without a fit point included).
  const Small sm;
  const OmahaAbstraction& a = small_abs();
  auto check_all = [](const OmahaAbstraction& x) {
    uint64_t classes = 0, mis = 0;
    for (const Street s : kStreets)
      for (const uint64_t bc : x.parts().streets[size_t(slot(s))].coverage) {
        const OmahaAssignmentCheck c = omaha_check_assignment(x, s, bc);
        classes += c.classes;
        mis += c.mismatches;
      }
    return std::pair{classes, mis};
  };
  const auto [classes, mis] = check_all(a);
  CHECK_EQ(mis, uint64_t(0));
  CHECK_EQ(classes, a.num_classes(Street::kFlop) + a.num_classes(Street::kTurn) + a.num_classes(Street::kRiver));
  const std::string cl = a.parts().clustering_json;
  CHECK(cl.find("\"fit_all\":false") == std::string::npos);
  CHECK(a.parts().checks_json.find("\"assignment\"") != std::string::npos);
  {
    OmahaBuildConfig cfg = sm.cfg;
    cfg.fit_per_bucket = 1;  // fit on one board: the streaming assignment of the others
    cfg.check_samples = {0, 0, 1};
    const OmahaAbstraction b = build_omaha_abstraction(cfg, nullptr);
    CHECK(b.parts().clustering_json.find("\"fit_all\":true") == std::string::npos);
    CHECK_EQ(check_all(b).second, uint64_t(0));
  }
  // A damaged entry of the first covered board (still in range, so the reader and the range checks accept it)
  // is caught, on every street.
  for (const Street s : kStreets) {
    OmahaAbstractionParts p = a.parts();
    auto& sp = p.streets[size_t(slot(s))];
    const uint32_t bound = sp.board_local ? sp.buckets_per_board : sp.buckets;
    const size_t at = merged_indexer(4, int(s) + 2).classes_on_board(sp.coverage[0]) / 2;
    sp.table[at] = uint16_t((sp.table[at] + 1) % bound);
    const OmahaAbstraction d(std::move(p));
    CHECK_EQ(omaha_check_assignment(d, s, d.parts().streets[size_t(slot(s))].coverage[0]).mismatches, uint64_t(1));
  }
  // A shifted slice (the second board's entries where the first board's belong) is caught.
  {
    OmahaAbstractionParts p = a.parts();
    auto& t = p.streets[2].table;
    const uint32_t first = merged_indexer(4, 5).classes_on_board(p.streets[2].coverage[0]);
    std::rotate(t.begin(), t.begin() + first, t.end());
    const OmahaAbstraction d(std::move(p));
    CHECK(omaha_check_assignment(d, Street::kRiver, d.parts().streets[2].coverage[0]).mismatches > uint64_t(0));
  }
  bool threw = false;
  try {
    omaha_check_assignment(a, Street::kFlop, board_indexer(3).index(cards("AsKdQc")));
  } catch (const std::out_of_range&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(omaha_abs_plo5_needs_reduced_coverage) {
  OmahaBuildConfig cfg = omaha_preset_config("plo4-bringup");
  cfg.hole_cards = 5;
  bool threw = false;
  try {
    build_omaha_abstraction(cfg, nullptr);
  } catch (const std::invalid_argument& e) {
    threw = std::string(e.what()).find("PLO5") != std::string::npos;
  }
  CHECK(threw);
  cfg.hole_cards = 6;
  cfg.flops = {{*parse_card("Ah"), *parse_card("Kd"), *parse_card("7c")}};
  threw = false;
  try {
    build_omaha_abstraction(cfg, nullptr);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(omaha_abs_format_round_trip_and_refusals) {
  const OmahaAbstraction& a = small_abs();
  std::string header;
  const std::string bytes = a.to_bytes(&header);
  CHECK(bytes == a.to_bytes());  // reproducible
  CHECK(header.find("\"id_space\":\"merged\"") != std::string::npos);
  CHECK(header.find("\"numbering_version\":1") != std::string::npos);
  CHECK(header.find("\"hole_cards\":4") != std::string::npos);
  CHECK(gsabs_indexer_name(header) == "merged");
  const OmahaAbstraction b = OmahaAbstraction::from_bytes(bytes);
  CHECK(b.fingerprint() == a.fingerprint());
  for (const Street s : kStreets) {
    const auto& pa = a.parts().streets[size_t(slot(s))];
    const auto& pb = b.parts().streets[size_t(slot(s))];
    CHECK(pa.table == pb.table);
    CHECK(pa.centroids == pb.centroids);
    CHECK(pa.coverage == pb.coverage);
    CHECK_EQ(pa.cells.size(), pb.cells.size());
    CHECK_EQ(pa.stats.size(), pb.stats.size());
    for (size_t i = 0; i < pa.stats.size(); ++i) CHECK(pa.stats[i].mass == pb.stats[i].mass && pa.stats[i].eq_sum == pb.stats[i].eq_sum);
  }
  // Provenance changes the bytes, not the fingerprint; unverified reads agree.
  {
    OmahaAbstraction c = OmahaAbstraction::from_bytes(bytes);
    c.set_provenance_json(R"({"tool":"test"})");
    CHECK(c.to_bytes() != bytes);
    ReadOptions ro;
    ro.verify = false;
    CHECK(OmahaAbstraction::from_bytes(c.to_bytes(), ro).fingerprint() == a.fingerprint());
  }
  // Damage.
  auto refused = [&](std::string d, bool verify = true) {
    ReadOptions ro;
    ro.verify = verify;
    try {
      OmahaAbstraction::from_bytes(d, ro);
    } catch (const FormatError&) {
      return true;
    }
    return false;
  };
  {
    std::string d = bytes;
    d[d.size() - 7] = char(d[d.size() - 7] ^ 0x5A);
    CHECK(refused(d));
    std::string v = bytes;
    v[6] = 2;
    CHECK(refused(v, false));
    CHECK(refused(bytes.substr(0, bytes.size() / 2), false));
  }
  // The hold'em reader refuses an Omaha file, naming the right class; and the Omaha reader a hold'em file.
  try {
    ReadOptions ro;
    ro.require_full_size = false;
    Abstraction::from_bytes(bytes, ro);
    CHECK(false);
  } catch (const FormatError& e) {
    CHECK(std::string(e.what()).find("OmahaAbstraction") != std::string::npos);
  }
  {
    AbstractionParts p;
    p.full_size = false;
    for (int s = 0; s < 3; ++s) {
      auto& sp = p.streets[size_t(s)];
      sp.buckets = 3;
      sp.table.assign(100, 1);
      sp.centroid_dim = s == 2 ? 8 : 48;
      sp.centroids.assign(size_t(sp.buckets) * sp.centroid_dim, 1);
      sp.stats.assign(3, {1, 1});
    }
    p.ochs_k = 8;
    p.ochs_centres.assign(8 * 48, 1);
    const std::string hb = Abstraction(std::move(p)).to_bytes();
    try {
      OmahaAbstraction::from_bytes(hb);
      CHECK(false);
    } catch (const FormatError& e) {
      CHECK(std::string(e.what()).find("hold'em") != std::string::npos);
    }
  }
  // Invalid parts are refused at construction.
  {
    OmahaAbstractionParts p = a.parts();
    p.streets[2].coverage = {p.streets[2].coverage[1], p.streets[2].coverage[0]};
    bool threw = false;
    try {
      OmahaAbstraction x(std::move(p));
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    OmahaAbstractionParts q = a.parts();
    q.streets[1].table.push_back(0);
    threw = false;
    try {
      OmahaAbstraction x(std::move(q));
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    OmahaAbstractionParts r = a.parts();
    r.streets[2].table[0] = uint16_t(r.streets[2].buckets);
    threw = false;
    try {
      OmahaAbstraction x(std::move(r));
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
  // A changed table changes the fingerprint; load() by fingerprint from a directory.
  {
    OmahaAbstractionParts p = a.parts();
    p.streets[2].table[0] = uint16_t((p.streets[2].table[0] + 1) % p.streets[2].buckets);
    CHECK(OmahaAbstraction(std::move(p)).fingerprint() != a.fingerprint());
    gs::test::ScopedTempDir dir("omaha_abs");
    a.write_file(dir.path() / a.file_name());
    const OmahaAbstraction l = OmahaAbstraction::load(a.fingerprint(), dir.path());
    CHECK(l.fingerprint() == a.fingerprint());
    CHECK(!l.header_json().empty());
    // The header alone (plo-info): the same JSON, no table decoded; hold'em files and junk are refused.
    CHECK(OmahaAbstraction::read_header_json(dir.path() / a.file_name()) == header);
    {
      AbstractionParts hp;
      hp.full_size = false;
      for (int s = 0; s < 3; ++s) {
        auto& sp = hp.streets[size_t(s)];
        sp.buckets = 3;
        sp.table.assign(100, 1);
        sp.centroid_dim = s == 2 ? 8 : 48;
        sp.centroids.assign(size_t(sp.buckets) * sp.centroid_dim, 1);
        sp.stats.assign(3, {1, 1});
      }
      hp.ochs_k = 8;
      hp.ochs_centres.assign(8 * 48, 1);
      Abstraction(std::move(hp)).write_file(dir.path() / "holdem.gsabs");
      bool refused = false;
      try {
        OmahaAbstraction::read_header_json(dir.path() / "holdem.gsabs");
      } catch (const FormatError& e) {
        refused = std::string(e.what()).find("hold'em") != std::string::npos;
      }
      CHECK(refused);
      const std::string cut = bytes.substr(0, 40);
      {
        std::ofstream f(dir.path() / "cut.gsabs", std::ios::binary);
        f.write(cut.data(), std::streamsize(cut.size()));
      }
      refused = false;
      try {
        OmahaAbstraction::read_header_json(dir.path() / "cut.gsabs");
      } catch (const FormatError&) {
        refused = true;
      }
      CHECK(refused);
    }
  }
}

TEST(omaha_abs_unsampled_classes_take_the_pooled_histogram) {
  // Two sampled flop runouts: hands touching both get no sample; their classes take the board's pooled histogram.
  const uint64_t bc = board_indexer(3).index(cards("Td6c2s"));
  om::FeatureConfig fc;
  fc.flop_runouts = 2;
  om::BoardFeaturizer bf(fc);
  om::BoardPoints bp;
  bf.run(Street::kFlop, bc, bp);
  CHECK(bp.unsampled > 0);
  std::array<uint64_t, om::kRunoutDim> pooled{};
  uint64_t total = 0;
  const auto cb = board_indexer(3).unindex(bc).canonical;
  const size_t live = HandSpace(4).live_count(mask_of(cb));
  for (size_t i = 0; i < live; ++i) {
    for (int d = 0; d < om::kRunoutDim; ++d) pooled[size_t(d)] += bf.hand_hist(i)[size_t(d)];
    total += bf.hand_samples(i);
  }
  std::array<uint16_t, om::kRunoutDim> want{};
  uint64_t cum = 0;
  for (int d = 0; d < om::kEqBins; ++d) want[size_t(d)] = om::fixed_ratio(cum += pooled[size_t(d)], total);
  cum = 0;
  for (int d = 0; d < om::kNutClasses; ++d)
    want[size_t(om::kEqBins + d)] = om::fixed_ratio(cum += pooled[size_t(om::kEqBins + d)], total);
  uint32_t pooled_rows = 0;
  for (uint32_t l = 0; l < bp.classes; ++l)
    pooled_rows += std::equal(want.begin(), want.end(), bp.points.begin() + ptrdiff_t(size_t(l) * om::kRunoutDim));
  CHECK(pooled_rows >= bp.unsampled);
}
