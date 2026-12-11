// gs_core_link_check (docs/design/mc1.md): links gs_poker and gs_platform only, never gpusolver_core, and
// touches each of their translation units. If a shared-core source ever calls into the heads-up engine, this
// program stops linking. It also checks a few values, so it fails loudly rather than silently.
#include <atomic>
#include <cstdio>
#include <string>

#include "gpusolver/arena.hpp"
#include "gpusolver/build_info.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/merged_index.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/plo_equity.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "gpusolver/plo_taxonomy.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/variant.hpp"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "gs_core_link_check: FAILED: %s\n", what);
    ++g_failures;
  }
}

}  // namespace

int main() {
  // gs_poker: range.cpp, plus the header-only cards / combos / hand classes.
  const gs::Range r = gs::Range::parse("AA,AKs");
  expect(r.num_combos() == 10, "Range::parse(\"AA,AKs\") has 10 combos");
  const auto cards = gs::parse_cards("AsAh");
  expect(cards && cards->size() == 2, "parse_cards(\"AsAh\")");
  if (cards && cards->size() == 2) {
    const int combo = gs::combo_index((*cards)[0], (*cards)[1]);
    expect(gs::hand_class_name(gs::hand_class_of_combo(combo)) == "AA", "AsAh is in class AA");
  }

  // gs_poker (MC2): hand_eval.cpp (OMPEval), hand_indexer.cpp, showdown.cpp.
  const auto royal = gs::parse_cards("AsKsQsJsTs2d3c");
  expect(royal && gs::rank_category(gs::evaluate_hand(*royal)) == gs::RankCategory::kStraightFlush,
         "evaluate_hand(royal flush) is a straight flush");
  expect(gs::flop_hand_indexer().total_classes() == 1286792, "flop hand indexer has 1,286,792 classes");
  gs::PotInput pot;
  pot.num_seats = 3;
  pot.committed = {50, 100, 100};
  const gs::HandRank ranks[3] = {9000, 5000, 6000};
  const gs::Settlement st = gs::settle_pots(pot, ranks, gs::RakeRule{});
  expect(st.won[0] == 150 && st.won[2] == 100, "settle_pots: main pot 150 to seat 0, side pot 100 to seat 2");

  // gs_poker (PL1): hand_space.cpp, omaha_eval.cpp (OMPEval), the header-only variant table.
  const gs::HandSpace plo4 = gs::HandSpace::of(gs::Variant::kPlo4);
  expect(plo4.size() == 270725, "PLO4 hand space has 270,725 hands");
  const auto quads_board = gs::parse_cards("KsKhKdKc2c");
  const auto pocket = gs::parse_hole_cards("3s3h9d8c");
  if (quads_board && pocket) {
    const gs::OmahaBoardEval ob(*quads_board);
    expect(gs::rank_category(ob.rank(*pocket)) == gs::RankCategory::kFullHouse &&
               ob.rank(*pocket) == gs::evaluate_omaha(pocket->cards(), *quads_board),
           "Omaha: a pocket pair on board quads is a full house");
  }

  // gs_poker (PL2): plo_range.cpp, plo_ranking.cpp (+ its data), plo_taxonomy.cpp, plo_equity.cpp.
  const gs::PloRangeExpr aa = gs::PloRangeExpr::parse("AA$ds", 4);
  expect(aa.normalized() == "AA**:$ds", "PLO range AA$ds normalizes to AA**:$ds");
  expect(gs::preflop_class_count(4) == 16432, "16,432 PLO4 preflop classes");
  expect(gs::plo_rankings().size() <= 1, "rankings table");
  const auto flop = gs::parse_cards("AhKh2c");
  const auto aakk = gs::parse_hole_cards("AsAdKsKd");
  const auto qjt9 = gs::parse_hole_cards("QhJhTc9c");
  if (flop && aakk && qjt9) {
    const gs::OmahaBoardClassifier cls(*flop);
    expect(cls.classify(*aakk).made == uint8_t(gs::PloMade::kTopSet), "AsAdKsKd on AhKh2c is top set");
    const gs::HoleCards hs[2] = {*aakk, *qjt9};
    const auto eq = gs::exact_equity(gs::Variant::kPlo4, hs, std::vector<gs::Card>(flop->begin(), flop->end()));
    expect(eq.boards == 820 && eq.share[0] + eq.share[1] == eq.denominator, "exact equity over 820 runouts");
  }

  // gs_poker (PL1m): merged_index.cpp.
  expect(gs::merged_indexer(4, 3).total_classes() == 150111949, "150,111,949 merged PLO4 flop classes");

  // gs_platform: thread_pool.cpp, arena.cpp, build_info.cpp, platform_<os>.cpp.
  gs::ThreadPoolOptions opts;
  opts.num_threads = 2;
  gs::ThreadPool pool(opts);
  std::atomic<int> sum{0};
  pool.parallel_for(0, 100, 1, [&](std::size_t i, int) { sum.fetch_add(static_cast<int>(i)); });
  expect(sum.load() == 4950, "parallel_for over 0..99");
  gs::Arena arena(1);
  expect(arena.data() != nullptr && arena.size() == gs::kArenaPageSize, "Arena(1) is one page");
  expect(!gs::build_info().empty(), "build_info()");
  expect(gs::platform::physical_memory_bytes() > 0, "physical_memory_bytes()");
  expect(gs::default_thread_count() >= 1, "default_thread_count()");

  if (g_failures == 0) std::printf("gs_core_link_check: ok (%s)\n", gs::build_info().c_str());
  return g_failures == 0 ? 0 : 1;
}
