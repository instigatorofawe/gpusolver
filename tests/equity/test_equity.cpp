// MC2t equity tables (docs/design/mc2t.md §6): colex addressing, deal counts, the three-way kernel against a
// brute-force reference on single boards, the committed heads-up table, and the committed golden subset of
// the large tables against OMPEval's EquityCalculator (and against the full tables when the cache has them).
#include <omp/CardRange.h>
#include <omp/EquityCalculator.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/equity/colex.hpp"
#include "gpusolver/equity/generate.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/thread_pool.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::equity;
namespace fs = std::filesystem;

namespace {

const fs::path kData = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";

int cls(const char* name) {
  for (int c = 0; c < kClasses; ++c)
    if (hand_class_name(c) == name) return c;
  return -1;
}

// OMPEval exact enumeration: hands and 12 x pot share of each player.
struct OmpCounts {
  uint64_t hands = 0;
  std::array<uint64_t, 3> twelfths{};
};
OmpCounts omp_run(const std::vector<int>& classes, uint64_t dead) {
  std::vector<omp::CardRange> ranges;
  for (int c : classes) ranges.emplace_back(hand_class_name(c));
  omp::EquityCalculator eq;
  OmpCounts out;
  if (!eq.start(ranges, 0, dead, true, 0, nullptr, 1e9, 1)) return out;
  eq.wait();
  const omp::EquityCalculator::Results r = eq.getResults();
  out.hands = r.hands;
  for (unsigned m = 1; m < (1u << classes.size()); ++m)
    for (size_t p = 0; p < classes.size(); ++p)
      if (m & (1u << p)) out.twelfths[p] += r.winsByPlayerMask[m] * uint64_t(12 / __builtin_popcount(m));
  return out;
}

// Combo-triple brute force on one board: S12 (12 x pot share of the class-a seat) and H2 (2 x heads-up
// points of a against b, c dead), summed over the disjoint (a, b, c) combo triples off the board.
std::pair<double, double> brute_s12_h2(const BoardEval& ev, int a, int b, int c) {
  const CardMask bm = ev.board_mask();
  std::array<int, 12> ca{}, cb{}, cc{};
  const int na = hand_class_combos(a, ca), nb = hand_class_combos(b, cb), nc = hand_class_combos(c, cc);
  double s12 = 0, h2 = 0;
  for (int x = 0; x < na; ++x) {
    const CardMask mx = combo_mask(ca[size_t(x)]);
    if (mx & bm) continue;
    const int rx = ev.rank(combo_hole(ca[size_t(x)]));
    for (int y = 0; y < nb; ++y) {
      const CardMask my = combo_mask(cb[size_t(y)]);
      if ((my & bm) || (my & mx)) continue;
      const int ry = ev.rank(combo_hole(cb[size_t(y)]));
      for (int z = 0; z < nc; ++z) {
        const CardMask mz = combo_mask(cc[size_t(z)]);
        if ((mz & bm) || (mz & mx) || (mz & my)) continue;
        const int rz = ev.rank(combo_hole(cc[size_t(z)]));
        const int best = std::max({rx, ry, rz});
        if (rx == best) s12 += 12 / (1 + (ry == best) + (rz == best));
        h2 += 2 * (rx > ry) + (rx == ry);
      }
    }
  }
  return {s12, h2};
}

}  // namespace

TEST(equity_colex_addressing) {
  // The portfolio's first slots: (AA AA AA) = 0, (AA AA AKs) = 1, (AA AKs AKs) = 2, (AKs AKs AKs) = 3.
  CHECK_EQ(colex_index(0, 0, 0), 0u);
  CHECK_EQ(colex_index(0, 0, 1), 1u);
  CHECK_EQ(colex_index(1, 0, 1), 2u);
  CHECK_EQ(colex_index(1, 1, 1), 3u);
  CHECK_EQ(colex_index(168, 168, 168), kClassTriples - 1);
  CHECK(hand_class_name(168) == "22");  // the last class is a pair (the diagonal), 32o is 167
  CHECK(hand_class_name(167) == "32o");
  // Dense, order-independent, and colex_triple inverts it; ascending triples in colex order.
  uint32_t expect = 0;
  bool ok = true;
  for (int c = 0; c < kClasses && ok; ++c)
    for (int b = 0; b <= c && ok; ++b)
      for (int a = 0; a <= b && ok; ++a) {
        ok = colex_index(a, b, c) == expect && colex_index(c, a, b) == expect &&
             colex_index(b, c, a) == expect && colex_triple(expect) == std::array<int, 3>{a, b, c};
        ++expect;
      }
  CHECK(ok);
  CHECK_EQ(expect, kClassTriples);
  // The generic form: k = 2 has C(170, 2) slots, k = 4 C(172, 4).
  CHECK_EQ(num_class_multisets(2), uint64_t(14'365));
  CHECK_EQ(num_class_multisets(4), uint64_t(35'208'615));
  CHECK_EQ(colex_index(std::array<int, 2>{168, 168}), uint64_t(14'364));
  CHECK_EQ(colex_index(std::array<int, 4>{168, 168, 168, 168}), num_class_multisets(4) - 1);
  CHECK((colex_tuple<4>(colex_index(std::array<int, 4>{7, 3, 99, 3})) == std::array<int, 4>{3, 3, 7, 99}));
  CHECK_EQ(num_orderings(std::array<int, 3>{1, 2, 3}), uint64_t(6));
  CHECK_EQ(num_orderings(std::array<int, 3>{2, 1, 2}), uint64_t(3));
  CHECK_EQ(num_orderings(std::array<int, 3>{4, 4, 4}), uint64_t(1));
  CHECK_EQ(num_orderings(std::array<int, 4>{4, 4, 5, 5}), uint64_t(6));
  // Heads-up triangles.
  CHECK_EQ(pair_index(0, 0), 0u);
  CHECK_EQ(pair_index(168, 168), kClassPairs - 1);
  CHECK_EQ(pair_index_strict(0, 1), 0u);
  CHECK_EQ(pair_index_strict(167, 168), kClassPairsStrict - 1);
  CHECK_EQ(pair_index(1, 1), 169u);
  CHECK_EQ(pair_index_strict(1, 2), 168u);
  CHECK_EQ(combo_pair_index(0, 1), 0u);
  CHECK_EQ(combo_pair_index(1324, 1325), kComboPairs - 1);
}

TEST(equity_deal_counts) {
  const std::vector<uint32_t> hu = hu_class_deals();
  uint64_t sum = 0;
  for (uint32_t v : hu) sum += v;
  CHECK_EQ(sum, kHuOrderedDeals);
  auto d2 = [&](const char* a, const char* b) { return hu[size_t(cls(a)) * kClasses + size_t(cls(b))]; };
  CHECK_EQ(d2("AA", "AA"), 6u);
  CHECK_EQ(d2("AKs", "AKs"), 12u);
  CHECK_EQ(d2("AKo", "AKo"), 84u);
  CHECK_EQ(d2("AKo", "QJo"), 144u);
  CHECK_EQ(d2("AA", "AKs"), 12u);
  CHECK_EQ(d2("AA", "KK"), 36u);

  const std::vector<uint32_t> n3 = threeway_class_deals_dense();
  auto d3 = [&](int a, int b, int c) {
    return n3[(size_t(a) * kClasses + size_t(b)) * kClasses + size_t(c)];
  };
  uint64_t ordered = 0;
  bool sym = true, possible = true;
  for (uint32_t idx = 0; idx < kClassTriples; ++idx) {
    const auto [a, b, c] = colex_triple(idx);
    const uint32_t n = d3(a, b, c);
    ordered += uint64_t(n) * num_orderings(std::array<int, 3>{a, b, c});
    sym = sym && n == d3(b, a, c) && n == d3(c, b, a) && n == d3(b, c, a);
    possible = possible && (n > 0) == class_triple_possible(a, b, c);
  }
  CHECK_EQ(ordered, kThreewayOrderedDeals);
  CHECK(sym);
  CHECK(possible);
  CHECK_EQ(d3(cls("AKs"), cls("AKs"), cls("AKs")), 24u);  // portfolio test: 4 suits choose 3, times 3!
  CHECK_EQ(d3(cls("AA"), cls("AA"), cls("AA")), 0u);
  CHECK_EQ(d3(cls("AA"), cls("AA"), cls("KQo")), 6u * 12u);  // the two aces pairs are complementary
  CHECK_EQ(d3(cls("AA"), cls("AKs"), cls("AKs")), 12u);
  // Brute force on a few random seatings.
  std::mt19937_64 rng(7);
  std::uniform_int_distribution<int> dc(0, kClasses - 1);
  for (int rep = 0; rep < 40; ++rep) {
    const int a = dc(rng), b = rep % 4 == 0 ? a : dc(rng), c = dc(rng);
    std::array<int, 12> ca{}, cb{}, cc{};
    const int na = hand_class_combos(a, ca), nb = hand_class_combos(b, cb), nc = hand_class_combos(c, cc);
    uint32_t n = 0;
    for (int x = 0; x < na; ++x)
      for (int y = 0; y < nb; ++y)
        for (int z = 0; z < nc; ++z) {
          const CardMask mx = combo_mask(ca[size_t(x)]), my = combo_mask(cb[size_t(y)]),
                         mz = combo_mask(cc[size_t(z)]);
          n += !(mx & my) && !(mx & mz) && !(my & mz);
        }
    CHECK_EQ(d3(a, b, c), n);
  }
}

// The per-board kernel against a combo-triple brute force: S12 and H2 of random class triples, exactly.
TEST(equity_threeway_kernel_vs_brute_force) {
  const std::vector<std::string> boards = {
      "AsKsQsJsTs",  // every live combo ties (royal flush on board)
      "AcAdAhAsKc",  // quads on board, ace kicker: everyone ties except a king
      "2c7d9hJsKc",  // dry
      "8h9hThJh2c",  // four to a straight flush
      "5c5d5h9s9c",  // full house on board
      "3s4s5s6d7d",  // straight on board
  };
  std::mt19937_64 rng(2026);
  std::uniform_int_distribution<int> dc(0, kClasses - 1);
  std::vector<std::string> all = boards;
  for (int r = 0; r < 2; ++r) {  // two random boards
    std::array<int, 52> deck;
    for (int i = 0; i < 52; ++i) deck[size_t(i)] = i;
    std::shuffle(deck.begin(), deck.end(), rng);
    std::string s;
    for (int i = 0; i < 5; ++i) s += card_string(Card(deck[size_t(i)]));
    all.push_back(s);
  }
  ThreewayAccumulator acc;
  for (const std::string& bs : all) {
    const std::vector<Card> board = *parse_cards(bs);
    acc.clear();
    acc.add_board(board, 1.0);
    const BoardEval ev(board);
    int bad = 0;
    for (int rep = 0; rep < 400; ++rep) {
      int a = dc(rng), b = dc(rng), c = dc(rng);
      if (rep % 5 == 0) b = a;  // repeated classes too
      if (rep % 7 == 0) c = b;
      const auto [s12, h2] = brute_s12_h2(ev, a, b, c);
      if (acc.s12(a, b, c) != s12 || (b >= a && acc.h2(a, b, c) != h2)) {
        if (bad++ < 3)
          std::cerr << "  board " << bs << " " << hand_class_name(a) << " " << hand_class_name(b) << " "
                    << hand_class_name(c) << ": kernel S12 " << acc.s12(a, b, c) << " H2 "
                    << (b >= a ? acc.h2(a, b, c) : -1.0) << ", brute force " << s12 << " " << h2 << "\n";
      }
    }
    CHECK_EQ(bad, 0);
  }
}

// The generator's board loop across flushes and the reduction over workers: the first 256 canonical boards
// (orbit size 4 each, total weight 1,024) on a 2-thread pool (flushes, then a merge) equal one accumulator
// fed the same boards serially, bit for bit, and the weighted brute force on class triples. Weights the f32
// bound cannot take are refused, and a large aggregated weight flushes on weight, not on the number of calls.
TEST(equity_threeway_reduction_and_flush) {
  constexpr uint64_t kBoards = 256;
  ThreadPoolOptions po;
  po.num_threads = 2;
  po.spin_ns = 0;
  ThreadPool pool(po);
  ThreewaySums par = accumulate_threeway(&pool, {}, kBoards);
  CHECK_EQ(par.stats.boards, kBoards);
  CHECK_EQ(par.stats.threads, 2);

  const RoundIndexer& ix = river_unordered_indexer();
  std::vector<std::vector<Card>> boards;
  std::vector<uint32_t> weights;
  uint64_t total_weight = 0;
  ThreewayAccumulator ser;
  for (uint64_t b = 0; b < kBoards; ++b) {
    const CanonicalResult cr = ix.unindex(b);
    boards.push_back(cr.canonical);
    weights.push_back(cr.multiplicity);
    total_weight += cr.multiplicity;
    ser.add_board(cr.canonical, double(cr.multiplicity));
  }
  CHECK_EQ(par.stats.board_weight, total_weight);
  CHECK(total_weight > 2 * ThreewayAccumulator::kMaxPendingWeight);  // the serial run flushed at least twice
  par.acc->flush();
  ser.flush();
  CHECK(par.acc->s12_data() == ser.s12_data());
  CHECK(par.acc->h2_data() == ser.h2_data());

  std::vector<BoardEval> evs;
  for (const std::vector<Card>& bd : boards) evs.emplace_back(bd);
  std::mt19937_64 rng(64);
  std::uniform_int_distribution<int> dc(0, kClasses - 1);
  int bad = 0;
  for (int rep = 0; rep < 12; ++rep) {
    const int a = dc(rng), b = rep % 4 == 0 ? a : dc(rng), c = rep % 3 == 0 ? b : dc(rng);
    double s12 = 0, h2 = 0;
    for (size_t k = 0; k < boards.size(); ++k) {
      const auto [s, h] = brute_s12_h2(evs[k], a, b, c);
      s12 += weights[k] * s;
      h2 += weights[k] * h;
    }
    if (ser.s12(a, b, c) != s12 || (b >= a && ser.h2(a, b, c) != h2)) ++bad;
  }
  CHECK_EQ(bad, 0);

  // Weights: integers in [1, kMaxPendingWeight] only.
  for (double w : {0.0, -1.0, 0.5, 24.5, double(ThreewayAccumulator::kMaxPendingWeight) + 1, std::nan("")}) {
    bool threw = false;
    try {
      ser.add_board(boards[0], w);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
  // Aggregated weights 384 + 384 + 7 on one board: two flushes on weight, still exact.
  ThreewayAccumulator agg;
  const std::vector<Card> board = *parse_cards("Kd9s6h3c2c");
  const BoardEval ev(board);
  for (double w : {384.0, 384.0, 7.0}) agg.add_board(board, w);
  bad = 0;
  for (int rep = 0; rep < 12; ++rep) {
    const int a = dc(rng), b = rep % 4 == 0 ? a : dc(rng), c = rep % 3 == 0 ? b : dc(rng);
    const auto [s, h] = brute_s12_h2(ev, a, b, c);
    if (agg.s12(a, b, c) != 775 * s || (b >= a && agg.h2(a, b, c) != 775 * h)) ++bad;
  }
  CHECK_EQ(bad, 0);
}

// The committed heads-up class table: its hash, its consistency, OMPEval on a few pairs, known values.
TEST(equity_hu_class_committed) {
  const fs::path p = kData / "hu_class.gseq";
  CHECK(sha256_file(p) == expected_sha256(TableKind::kHuClass));
  const HuClassTable hu = read_hu_class(p);
  const std::vector<uint32_t> d = hu_class_deals();
  bool ok = true;
  for (int i = 0; i < kClasses; ++i)
    for (int j = 0; j < kClasses; ++j) {
      ok = ok && hu.deals_of(i, j) == d[size_t(i) * kClasses + size_t(j)];
      ok = ok && std::fabs(hu.equity(i, j) + hu.equity(j, i) - 1.0) < 1e-15;
    }
  CHECK(ok);
  CHECK_EQ(hu.equity(cls("AA"), cls("AA")), 0.5);
  CHECK_NEAR(hu.equity(cls("AA"), cls("KK")), 0.8195, 1e-4);  // class average (82.4% with no shared suit)
  CHECK_NEAR(hu.equity(cls("AKo"), cls("22")), 0.4735, 1e-4);
  for (auto [a, b] :
       {std::pair{"AA", "KK"}, std::pair{"AKs", "QQ"}, std::pair{"72o", "32o"}, std::pair{"T9s", "T9s"}}) {
    const int i = std::min(cls(a), cls(b)), j = std::max(cls(a), cls(b));
    const OmpCounts o = omp_run({i, j}, 0);
    const uint32_t q = pair_index(i, j);
    CHECK_EQ(o.hands, uint64_t(hu.deals[q]) * kBoardsHu);
    CHECK_EQ(o.twelfths[0], 6 * uint64_t(hu.half_points[q]));
  }
}

// The committed golden subset of the three-way, E2 and combo tables: a few entries against OMPEval (exact
// counts); all of it against the full tables when the cache directory holds verified copies.
TEST(equity_golden_subset) {
  std::ifstream in(kData / "golden.txt");
  CHECK(bool(in));
  const HuClassTable hu = read_hu_class(kData / "hu_class.gseq");
  const std::vector<uint32_t> n3 = threeway_class_deals_dense();
  auto deals = [&](int a, int b, int c) {
    return uint64_t(n3[(size_t(a) * kClasses + size_t(b)) * kClasses + size_t(c)]);
  };
  struct T3 {
    uint32_t idx, deals;
    double s[3];
  };
  struct E2 {
    int i, j, k;
    double e;
  };
  struct C2 {
    int x, y;
    uint32_t h;
  };
  std::vector<T3> t3;
  std::vector<E2> e2;
  std::vector<C2> c2;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream ls(line);
    std::string kind;
    ls >> kind;
    if (kind == "threeway") {
      T3 t{};
      ls >> t.idx >> t.deals >> t.s[0] >> t.s[1] >> t.s[2];
      t3.push_back(t);
    } else if (kind == "e2") {
      E2 e{};
      ls >> e.i >> e.j >> e.k >> e.e;
      e2.push_back(e);
    } else if (kind == "hu_combo") {
      C2 c{};
      ls >> c.x >> c.y >> c.h;
      c2.push_back(c);
    }
  }
  CHECK_EQ(t3.size(), size_t(1000));
  CHECK_EQ(e2.size(), size_t(1000));
  CHECK_EQ(c2.size(), size_t(1000));
  // Every golden entry is consistent with the deal counts; shares sum to 1 (exact numerators).
  for (const T3& t : t3) {
    const auto [a, b, c] = colex_triple(t.idx);
    CHECK_EQ(uint64_t(t.deals), deals(a, b, c));
    if (t.deals == 0) continue;
    const double den = 12.0 * t.deals * double(kBoardsThreeway);
    double sum = 0;
    for (double s : t.s) sum += std::nearbyint(s * den);
    CHECK_EQ(sum, den);
  }
  // OMPEval on the first few possible entries of each kind.
  int done = 0;
  for (const T3& t : t3) {
    if (t.deals == 0 || done >= 4) continue;
    ++done;
    const auto [a, b, c] = colex_triple(t.idx);
    const OmpCounts o = omp_run({a, b, c}, 0);
    const double den = 12.0 * t.deals * double(kBoardsThreeway);
    CHECK_EQ(o.hands, uint64_t(t.deals) * kBoardsThreeway);
    for (int p = 0; p < 3; ++p) CHECK_EQ(o.twelfths[size_t(p)], uint64_t(std::nearbyint(t.s[p] * den)));
  }
  done = 0;
  for (const E2& e : e2) {
    if (!class_triple_possible(e.i, e.j, e.k) || done >= 2) continue;
    ++done;
    std::array<int, 12> ck{};
    const int nk = hand_class_combos(e.k, ck);
    uint64_t hands = 0, tw = 0;
    for (int m = 0; m < nk; ++m) {
      const OmpCounts o = omp_run({e.i, e.j}, combo_mask(ck[size_t(m)]));
      hands += o.hands;
      tw += o.twelfths[0];
    }
    const uint64_t n = deals(e.i, e.j, e.k);
    CHECK_EQ(hands, n * kBoardsThreeway);
    CHECK_EQ(tw, 6 * uint64_t(std::nearbyint(e.e * 2.0 * double(n) * double(kBoardsThreeway))));
  }
  // Combo entries: disjoint pairs, in range, and the first 20 against OMPEval (one combo per range).
  done = 0;
  for (const C2& c : c2) {
    CHECK(!(combo_mask(c.x) & combo_mask(c.y)));
    CHECK(c.h <= 2 * kBoardsHu);
    if (done++ >= 20) continue;
    const Hole hx = combo_hole(c.x), hy = combo_hole(c.y);
    omp::EquityCalculator eq;
    std::vector<omp::CardRange> r{omp::CardRange(card_string(hx.c1) + card_string(hx.c2)),
                                  omp::CardRange(card_string(hy.c1) + card_string(hy.c2))};
    CHECK(eq.start(r, 0, 0, true, 0, nullptr, 1e9, 1));
    eq.wait();
    const omp::EquityCalculator::Results res = eq.getResults();
    CHECK_EQ(res.hands, kBoardsHu);
    CHECK_EQ(2 * res.winsByPlayerMask[1] + res.winsByPlayerMask[3], uint64_t(c.h));
  }

  // Full tables in the cache (GPUSOLVER_EQUITY_DIR or the default directory), if present and verified.
  const fs::path dir = default_cache_dir();
  auto verified = [&](TableKind k) {
    const fs::path p = dir / table_file_name(k);
    return fs::exists(p) && sha256_file(p) == expected_sha256(k);
  };
  if (verified(TableKind::kThreeway) && verified(TableKind::kDeadClass) && verified(TableKind::kHuCombo)) {
    const ThreewayTable t = read_threeway(dir / table_file_name(TableKind::kThreeway));
    const DeadClassTable d = read_dead_class(dir / table_file_name(TableKind::kDeadClass));
    const HuComboTable hc = read_hu_combo(dir / table_file_name(TableKind::kHuCombo));
    size_t bad = 0;
    for (const T3& g : t3)
      bad += t.deals[g.idx] != g.deals || t.shares[g.idx][0] != g.s[0] || t.shares[g.idx][1] != g.s[1] ||
             t.shares[g.idx][2] != g.s[2];
    for (const E2& g : e2) bad += d.e2[size_t(pair_index_strict(g.i, g.j)) * kClasses + size_t(g.k)] != g.e;
    for (const C2& g : c2) bad += hc.half_points[combo_pair_index(g.x, g.y)] != g.h;
    CHECK_EQ(bad, size_t(0));
    CHECK(check_threeway_tables(t, d, hu).empty());
    CHECK(check_hu_tables(hu, hc).empty());
    std::cout << "  (full tables in " << dir.string() << " checked)\n";
  } else {
    std::cout << "  (no verified full tables in " << dir.string() << "; golden subset only)\n";
  }
}

// The cache: a verified file is used as is, a wrong one is refused (generate = false) or regenerated with its
// sibling (generate = true); readers refuse a file of another kind; GPUSOLVER_EQUITY_DIR moves the cache.
TEST(equity_ensure_table_cache) {
  gs::test::ScopedTempDir tmp("gs_equity_cache");
  const fs::path hu = tmp.path() / std::string(table_file_name(TableKind::kHuClass));
  fs::copy_file(kData / "hu_class.gseq", hu);
  EnsureOptions keep;
  keep.dir = tmp.path();
  keep.generate = false;
  CHECK(ensure_table(TableKind::kHuClass, keep) == hu);
  CHECK(!fs::exists(tmp.path() / std::string(table_file_name(TableKind::kHuCombo))));
  bool threw = false;
  try {
    (void)read_threeway(hu);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);

  // The three-way and E2 tables are never generated without the explicit opt-in (mc2t.md §9, user decision
  // 2026-12-07): even with generate = true the call throws at once, naming the command that generates them.
  for (const TableKind k : {TableKind::kThreeway, TableKind::kDeadClass}) {
    EnsureOptions no_opt_in = keep;
    no_opt_in.generate = true;
    std::string msg;
    try {
      (void)ensure_table(k, no_opt_in);
    } catch (const std::runtime_error& e) {
      msg = e.what();
    }
    CHECK(msg.find("gs_equity_tables generate") != std::string::npos);
    CHECK(!fs::exists(tmp.path() / std::string(table_file_name(k))));
  }

  {  // flip one payload byte
    std::fstream f(hu, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(100);
    f.put('\x7f');
  }
  threw = false;
  try {
    (void)ensure_table(TableKind::kHuClass, keep);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);

  // Two threads ask for the two heads-up tables at once: one generates (both files), the other waits and
  // finds them verified. A 4-thread pool (not all cores: ctest -j runs other tests beside this one).
  ThreadPoolOptions po;
  po.num_threads = 4;
  po.spin_ns = 0;
  ThreadPool pool(po);
  EnsureOptions regen = keep;
  regen.generate = true;
  regen.pool = &pool;
  std::mutex log_mu;
  std::vector<std::string> log;
  regen.log = [&](const std::string& s) {
    std::lock_guard<std::mutex> g(log_mu);
    log.push_back(s);
  };
  fs::path combo, cls_path;
  std::string err;
  {
    auto run = [&](TableKind k, fs::path& out) {
      try {
        out = ensure_table(k, regen);
      } catch (const std::exception& e) {
        std::lock_guard<std::mutex> g(log_mu);
        err = e.what();
      }
    };
    std::thread t1(run, TableKind::kHuCombo, std::ref(combo));
    std::thread t2(run, TableKind::kHuClass, std::ref(cls_path));
    t1.join();
    t2.join();
  }
  CHECK(err.empty());
  CHECK(combo == tmp.path() / std::string(table_file_name(TableKind::kHuCombo)));
  CHECK(cls_path == hu);
  CHECK(sha256_file(combo) == expected_sha256(TableKind::kHuCombo));
  CHECK(sha256_file(hu) == expected_sha256(TableKind::kHuClass));
  CHECK_EQ(std::count_if(log.begin(), log.end(),
                         [](const std::string& s) { return s.rfind("generating", 0) == 0; }),
           std::ptrdiff_t(1));
  for (const fs::directory_entry& e : fs::directory_iterator(tmp.path()))  // no temporary file left
    CHECK(e.path().filename().string().find(".tmp.") == std::string::npos);

  const char* old = std::getenv("GPUSOLVER_EQUITY_DIR");
  const std::string saved = old ? old : "";
  setenv("GPUSOLVER_EQUITY_DIR", tmp.path().c_str(), 1);
  CHECK(default_cache_dir() == tmp.path());
  if (old)
    setenv("GPUSOLVER_EQUITY_DIR", saved.c_str(), 1);
  else
    unsetenv("GPUSOLVER_EQUITY_DIR");
}
