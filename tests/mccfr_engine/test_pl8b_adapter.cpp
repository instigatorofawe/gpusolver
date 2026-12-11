// PL8 second slice (docs/design/pl8.md §10.5): G10, PL9's Omaha tables behind the CardBucketing seam (dense bucket
// ids, equal to the table's street_buckets on random deals); G11, a reduced-table heads-up PLO4 blueprint trains
// through it.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

#include "gpusolver/abs/omaha_build.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/merged_index.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/omaha_table_buckets.hpp"
#include "mccfr_engine/variant_game.hpp"
#include "pl8_testing.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

namespace v = gs::mccfr::variant;
namespace ca = gs::cardabs;
using gs::Card;
using gs::cardabs::Street;
using nlohmann::json;

namespace {

std::array<Card, 3> the_flop() { return {*gs::parse_card("Jh"), *gs::parse_card("8h"), *gs::parse_card("4c")}; }

// One flop and its whole turn / river closure, small budgets, sampled flop runouts: seconds to build.
const std::shared_ptr<const ca::OmahaAbstraction>& reduced_table() {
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
    po.num_threads = 4;
    gs::ThreadPool pool(po);
    const auto t0 = std::chrono::steady_clock::now();
    auto r = std::make_shared<const ca::OmahaAbstraction>(ca::build_omaha_abstraction(cfg, &pool));
    std::printf("  reduced PLO4 table (1 flop closure): %.2f s, dense buckets %u / %u / %u, %s\n",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                r->num_dense_buckets(Street::kFlop), r->num_dense_buckets(Street::kTurn),
                r->num_dense_buckets(Street::kRiver), r->fingerprint().c_str());
    return r;
  }();
  return a;
}

// A random deal on the flop's closure: the flop in a random suit relabelling, a turn, a river, two disjoint hands.
struct RandomDeal {
  std::array<Card, 5> board{};
  std::array<gs::HoleCards, 2> hole{};
};
RandomDeal random_deal(std::mt19937_64& rng) {
  RandomDeal d;
  std::array<uint8_t, 4> perm{0, 1, 2, 3};
  std::shuffle(perm.begin(), perm.end(), rng);
  const auto f = the_flop();
  gs::CardMask used = 0;
  for (int i = 0; i < 3; ++i) {
    d.board[size_t(i)] = gs::make_card(gs::rank_of(f[size_t(i)]), perm[size_t(gs::suit_of(f[size_t(i)]))]);
    used |= gs::CardMask{1} << d.board[size_t(i)];
  }
  auto draw = [&] {
    for (;;) {
      const Card c = Card(rng() % 52);
      if (!((used >> c) & 1)) {
        used |= gs::CardMask{1} << c;
        return c;
      }
    }
  };
  d.board[3] = draw();
  d.board[4] = draw();
  for (auto& h : d.hole) {
    std::array<Card, 4> c{draw(), draw(), draw(), draw()};
    h = *gs::make_hole_cards(std::span<const Card>(c.data(), 4));
  }
  return d;
}

}  // namespace

// G10: dense ids, equal to the table's own lookups; uncovered boards throw.
TEST(pl8b_adapter_equals_street_buckets) {
  const auto& abs = reduced_table();
  const auto tb = v::table_bucketing(abs);
  CHECK_EQ(tb->hole_cards(), 4);
  CHECK(tb->fingerprint() == abs->fingerprint());
  CHECK(!tb->covers_all());
  const Street st[3] = {Street::kFlop, Street::kTurn, Street::kRiver};
  for (int s = 0; s < 3; ++s) CHECK_EQ(tb->buckets(s), abs->num_dense_buckets(st[s]));
  // One covered flop: B_f dense flop ids, not board classes x B_f.
  CHECK_EQ(tb->buckets(0), 8u);
  CHECK(abs->num_buckets(Street::kFlop) > tb->buckets(0));
  std::mt19937_64 rng(20261211);
  int64_t checked = 0, bad = 0;
  for (int i = 0; i < 3000; ++i) {
    const RandomDeal d = random_deal(rng);
    std::array<v::CardBucketing::BoardState, 3> bs;
    for (int s = 0; s < 3; ++s) tb->prepare(s, d.board.data(), bs[size_t(s)]);
    for (const auto& h : d.hole) {
      const auto sb = abs->street_buckets(h.cards(), d.board);
      for (int s = 0; s < 3; ++s) {
        const uint32_t got = tb->bucket(s, h, bs[size_t(s)]);
        const uint32_t want = abs->dense_bucket(st[s], sb[size_t(s)]);
        bad += got != want || got >= tb->buckets(s) || tb->bucket(s, h, d.board.data()) != got;
        ++checked;
      }
    }
  }
  std::printf("  %lld lookups, %lld mismatches\n", (long long)checked, (long long)bad);
  CHECK_EQ(checked, int64_t(18000));
  CHECK_EQ(bad, int64_t(0));
  // A flop the table does not cover.
  const std::array<Card, 3> other{*gs::parse_card("As"), *gs::parse_card("Kd"), *gs::parse_card("2c")};
  bool threw = false;
  try {
    v::CardBucketing::BoardState s;
    tb->prepare(0, other.data(), s);
  } catch (const std::out_of_range&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    v::table_bucketing(nullptr);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// G11: a heads-up PLO4 pot-limit blueprint on the reduced table, flops restricted to the covered one.
TEST(pl8b_adapter_reduced_table_blueprint) {
  const auto tb = v::table_bucketing(reduced_table());
  const pl8test::Built b = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules(), 0, true,
                                                        json::array({pl8test::small_entry()})));
  CHECK(b.bp && !b.bp->empty());
  v::GameSettings st;
  st.variant = v::GameVariant::of(gs::Variant::kPlo4);
  st.rake.rate = 0.05;
  st.rake.cap = 300;
  st.blueprint = b.bp;
  st.buckets = tb;
  st.flops = {{the_flop(), 1.0}};
  const v::VariantGame g(*b.tree, st);
  const gs::mccfr::StoreLayout lay = gs::mccfr::StoreLayout::of(g.tree());
  const auto& cnt = b.bp->counts();
  const uint64_t want = uint64_t(b.tree->counts().decisions) * 16432 + uint64_t(cnt.decisions[0]) * tb->buckets(0) +
                        uint64_t(cnt.decisions[1]) * tb->buckets(1) + uint64_t(cnt.decisions[2]) * tb->buckets(2);
  CHECK_EQ(lay.infosets, want);
  // Every postflop decision at its street's dense count; sampled buckets below it.
  for (uint32_t n = g.preflop_nodes(); n < g.tree().size(); ++n) {
    const auto& pn = g.tree().nodes[n];
    if (pn.kind != gs::mccfr::NodeKind::kDecision) continue;
    CHECK_EQ(pn.num_classes, tb->buckets(g.street_slot(n)));
  }
  v::Deal d{};
  for (uint64_t i = 0; i < 300; ++i) {
    gs::mccfr::RngStream rng(3, i, 0, gs::mccfr::RngPurpose::kTraversal);
    g.deal(rng, d);
    for (int s = 0; s < 2; ++s)
      for (int slot = 0; slot < 3; ++slot) CHECK(g.bucket_of(d, s, slot) < tb->buckets(slot));
  }
  gs::mccfr::TrainerOptions o = gs::mccfr::nlhe::default_options(true);
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = 5;
  o.iterations_per_round = 1024;
  o.batch = 256;
  o.epoch_iterations = 4096;
  auto p1 = pl8test::pool_of(1);
  auto p3 = pl8test::pool_of(3);
  gs::mccfr::Trainer<v::VariantGame> t1(g, o, *p1), t3(g, o, *p3);
  t1.run_rounds(4);
  t3.run_rounds(4);
  CHECK_EQ(t1.store().hash(), t3.store().hash());
  const auto stats = t1.stats();
  CHECK(stats.decision_visits > 0);
  std::printf("  reduced-table blueprint: %llu infosets, %llu decision visits, store hash %016llx\n",
              (unsigned long long)lay.infosets, (unsigned long long)stats.decision_visits,
              (unsigned long long)t1.store().hash());
}

// G16: nlhe_mccfr refuses a reduced Omaha table (it covers only some boards; a blueprint deals every board) with
// kUnsupported, naming the reason; the build never starts training.
TEST(pl8b_adapter_reduced_table_refused_by_api) {
  const auto& abs = reduced_table();
  const gs::test::ScopedTempDir dir("gpusolver_pl8b_tests");  // this process's own, removed at the end
  const std::filesystem::path file = dir / "reduced_plo4.gsabs";
  abs->write_file(file);
  const std::string spot =
      pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules(), 0, false, json::array({pl8test::small_entry()}))
          .dump();
  const json opts = {{"abstraction", {{"fingerprint", abs->fingerprint()}, {"file_hint", file.string()}}}};
  gs::api::Status st;
  gs::api::Job* job = gs::api::job_create("nlhe_mccfr", st);
  CHECK(job != nullptr);
  if (!job) return;
  CHECK(job->build(spot, {"nlhe_mccfr", 1, gs::api::Performance::kBalanced, opts.dump()}).ok());
  gs::api::Progress p;
  const auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    p = job->progress(0);
    if (p.state == gs::api::JobState::kFailed || p.state == gs::api::JobState::kReady) break;
    if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(60)) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(p.state == gs::api::JobState::kFailed);
  CHECK(p.error.code == gs::api::Code::kUnsupported);
  CHECK(p.error.message.find("some boards") != std::string::npos);
  std::printf("  refused: %s\n", p.error.message.c_str());
  gs_api_job_release(job);

  // The estimate (pl8.md §10.10) reads the table's header as the build finds the file: the dense bucket counts
  // (8 / 16 / 24 here, not the hold'em default of 1,000 per street), the table's memory in the bytes, and a warning
  // that the build refuses a reduced table.
  const auto tb = v::table_bucketing(abs);
  const gs::api::EngineOptions eo{"nlhe_mccfr", 1, gs::api::Performance::kBalanced, opts.dump()};
  const gs::api::Estimate e = gs::api::estimate(spot, eo);
  CHECK(e.status.ok());
  const json d = json::parse(e.details_json);
  CHECK(d["postflop"]["buckets"] == json::array({8, 16, 24}));
  CHECK(d["postflop"]["table_bytes"] == tb->table_bytes());
  bool warned = false;
  for (const std::string& w : e.warnings) warned = warned || w.find("some boards") != std::string::npos;
  CHECK(warned);
  // The same spot on a placeholder with the same counts: the bytes differ by the table alone.
  const json syn = {{"abstraction", {{"fingerprint", "synthetic:merged:4:8,16,24"}}}};
  const gs::api::Estimate es =
      gs::api::estimate(spot, {"nlhe_mccfr", 1, gs::api::Performance::kBalanced, syn.dump()});
  CHECK(es.status.ok());
  CHECK_EQ(e.bytes - es.bytes, tb->table_bytes());
  // A fingerprint whose file is missing: a warning, the default counts.
  const json missing = {{"abstraction", {{"fingerprint", "sha256:" + std::string(64, 'a')}, {"file_hint", dir.path().string()}}}};
  const gs::api::Estimate em =
      gs::api::estimate(spot, {"nlhe_mccfr", 1, gs::api::Performance::kBalanced, missing.dump()});
  CHECK(em.status.ok());
  warned = false;
  for (const std::string& w : em.warnings) warned = warned || w.find("could not be read") != std::string::npos;
  CHECK(warned);
}

// The header-only sizes (pl8.md §10.10) equal the loaded table's, and a full-size header's flop counts every board
// class x B_f (112,320 at PLO4 / 64; here 1,755 x 8).
TEST(pl8b_adapter_table_header_info) {
  const auto& abs = reduced_table();
  const auto tb = v::table_bucketing(abs);
  std::string header;
  (void)abs->to_bytes(&header);
  const v::TableHeaderInfo hi = v::table_header_info(header);
  CHECK(hi.fingerprint == abs->fingerprint());
  CHECK_EQ(hi.hole_cards, 4);
  CHECK(!hi.covers_all);
  for (int s = 0; s < 3; ++s) CHECK_EQ(hi.dense[size_t(s)], tb->buckets(s));
  CHECK_EQ(hi.table_bytes, tb->table_bytes());
  CHECK(tb->table_bytes() > 2 * (abs->num_classes(Street::kFlop) + abs->num_classes(Street::kTurn) +
                                 abs->num_classes(Street::kRiver)));
  // The same header with every street covering every board: a full-size table's counts.
  json h = json::parse(header);
  const char* names[3] = {"flop", "turn", "river"};
  for (int s = 0; s < 3; ++s) {
    const gs::MergedIndexer& mi = gs::merged_indexer(4, 3 + s);
    json& st = h["identity"]["streets"][names[s]];
    st["coverage"] = "all";
    st["board_classes"] = mi.board_classes();
    st["classes"] = mi.total_classes();
  }
  const v::TableHeaderInfo full = v::table_header_info(h.dump());
  CHECK(full.covers_all);
  CHECK_EQ(uint64_t(full.dense[0]), gs::merged_indexer(4, 3).board_classes() * 8);
  CHECK_EQ(full.dense[0], 1755u * 8u);
  CHECK_EQ(full.dense[1], 16u);
  CHECK_EQ(full.dense[2], 24u);
  CHECK(full.table_bytes > 2 * gs::merged_indexer(4, 5).total_classes());
  bool threw = false;
  try {
    (void)v::table_header_info(R"({"schema":"gs.abs/1"})");
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}
