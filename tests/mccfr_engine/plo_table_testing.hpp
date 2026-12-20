// One reduced PLO4 abstraction table (PL9) shared by the tests that need a real Omaha table behind the CardBucketing
// seam (PL8b adapter, PL10c harness, PL14 trainer): one flop and its whole turn / river closure, small budgets,
// sampled flop runouts. The turn / river assignment over the closure is the cost (seconds); it is built once per
// process and shared (const, thread-safe), so the suites pay it once instead of once per test.
#pragma once

#include <array>
#include <chrono>
#include <cstdio>
#include <memory>

#include "gpusolver/abs/omaha_build.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/omaha_table_buckets.hpp"

namespace plotable {

// Jh 8h 4h: the covered flop. Any suit relabelling of it (e.g. Js 8s 4s) is covered too (same board classes). A
// monotone flop has the fewest turn / river board classes in its closure (about 0.6x a two-tone flop's build time).
inline std::array<gs::Card, 3> the_flop() {
  return {*gs::parse_card("Jh"), *gs::parse_card("8h"), *gs::parse_card("4h")};
}

inline const std::shared_ptr<const gs::cardabs::OmahaAbstraction>& reduced_table() {
  namespace ca = gs::cardabs;
  static const std::shared_ptr<const ca::OmahaAbstraction> a = [] {
    ca::OmahaBuildConfig cfg;
    cfg.preset = "test";
    cfg.flop_buckets = 8;
    cfg.turn_buckets = 16;
    cfg.river_buckets = 24;
    cfg.flop_runouts = 24;
    cfg.max_iters = 20;
    cfg.fit_per_bucket = 64;
    cfg.check_samples = {0, 0, 0};
    cfg.flops = {the_flop()};
    gs::ThreadPoolOptions po;
    po.num_threads = 4;  // the build is bitwise the same for every thread count
    gs::ThreadPool pool(po);
    const auto t0 = std::chrono::steady_clock::now();
    auto r = std::make_shared<const ca::OmahaAbstraction>(ca::build_omaha_abstraction(cfg, &pool));
    std::printf("  reduced PLO4 table (1 flop closure): %.2f s, dense buckets %u / %u / %u, %s\n",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                r->num_dense_buckets(ca::Street::kFlop), r->num_dense_buckets(ca::Street::kTurn),
                r->num_dense_buckets(ca::Street::kRiver), r->fingerprint().c_str());
    return r;
  }();
  return a;
}

// The table behind the variant game's CardBucketing seam (shared like the table).
inline std::shared_ptr<const gs::mccfr::variant::TableBucketing> reduced_buckets() {
  static const std::shared_ptr<const gs::mccfr::variant::TableBucketing> b =
      gs::mccfr::variant::table_bucketing(reduced_table());
  return b;
}

}  // namespace plotable
