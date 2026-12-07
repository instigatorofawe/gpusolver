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
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/thread_pool.hpp"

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
