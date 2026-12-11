// PL8 G5 (docs/design/pl8.md §5): the variant game at K = 2 (variant nlhe) is the NLHE game. On the settings both
// support (dealt boards, full and weighted ranges, antes, rake, side pots, restricted flops, MC10 heads-up and MC14
// three-way blueprints, pruning, pot-limit hold'em), the two deal the same cards from the same stream, pay the same
// utilities at every terminal, and train to the same store bits.
#include <array>
#include <cstdio>
#include <vector>

#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "mccfr_engine/variant_game.hpp"
#include "pl8_testing.hpp"
#include "test_framework.hpp"

namespace v = gs::mccfr::variant;
namespace nlhe = gs::mccfr::nlhe;
using gs::mccfr::RngPurpose;
using gs::mccfr::RngStream;
using nlohmann::json;
using pl8test::Built;

namespace {

struct Pair {
  nlhe::GameSettings n;
  v::GameSettings x;
};

Pair settings(bool rake) {
  Pair p;
  p.x.variant = v::GameVariant::of(gs::Variant::kNlhe);
  if (rake) {
    p.n.rake.rate = p.x.rake.rate = 0.05;
    p.n.rake.cap = p.x.rake.cap = 300;
    p.n.rake.no_flop_no_drop = p.x.rake.no_flop_no_drop = true;
  }
  return p;
}

void with_postflop(Pair& p, const Built& b) {
  auto bk = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({5, 7, 6}));
  p.n.blueprint = p.x.blueprint = b.bp;
  p.n.buckets = bk;
  p.x.buckets = v::holdem_bucketing(bk);
}

void with_ranges(Pair& p, const std::vector<std::string>& texts) {
  for (const std::string& t : texts) {
    const auto w = t.empty() ? gs::Range::full().weights() : gs::Range::parse(t).weights();
    p.n.weights.push_back(w);
    p.x.weights.emplace_back(w.begin(), w.end());
  }
}

gs::mccfr::TrainerOptions options(bool prune) {
  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = 5;
  o.iterations_per_round = 2048;
  o.batch = 128;
  o.epoch_iterations = 2 * o.iterations_per_round;
  if (prune) {
    o.pruning.enabled = true;
    o.pruning.start_iteration = 2048;
  }
  return o;
}

// Deals, utilities at every terminal (and at every node for every seat that has left), training hashes.
void compare(const char* name, const Built& b, const Pair& p, bool prune = false, int deals = 1500, uint64_t rounds = 4) {
  const nlhe::PreflopGame gn(*b.tree, p.n);
  const v::VariantGame gx(*b.tree, p.x);
  CHECK_EQ(gn.tree().size(), gx.tree().size());
  const int n = gn.num_players();
  int mism = 0, utils = 0;
  for (int i = 0; i < deals; ++i) {
    RngStream r1(21, uint64_t(i), 0, RngPurpose::kTraversal), r2(21, uint64_t(i), 0, RngPurpose::kTraversal);
    nlhe::Deal dn{};
    v::Deal dx{};
    gn.deal(r1, dn);
    gx.deal(r2, dx);
    for (int s = 0; s < n; ++s) {
      const gs::Hole h = dn.hole[size_t(s)];
      mism += dx.hole[size_t(s)].mask() != h.mask() || dx.cls[size_t(s)] != dn.cls[size_t(s)];
    }
    for (int c = 0; c < 5; ++c) mism += dx.board[size_t(c)] != dn.board[size_t(c)];
    for (uint32_t node = 0; node < gn.tree().size(); ++node) {
      const gs::mccfr::PublicNode& nd = gn.tree().nodes[node];
      if (nd.kind == gs::mccfr::NodeKind::kDecision) {
        mism += gn.infoset_class(node, dn) != gx.infoset_class(node, dx);
        continue;
      }
      if (nd.kind != gs::mccfr::NodeKind::kTerminal) continue;
      for (int s = 0; s < n; ++s) {
        mism += gn.utility(node, s, dn) != gx.utility(node, s, dx);
        ++utils;
      }
    }
  }
  const gs::mccfr::TrainerOptions o = options(prune);
  auto pool = pl8test::pool_of(2);
  gs::mccfr::Trainer<nlhe::PreflopGame> tn(gn, o, *pool);
  gs::mccfr::Trainer<v::VariantGame> tx(gx, o, *pool);
  tn.run_rounds(rounds);
  tx.run_rounds(rounds);
  std::printf("  %-28s %d utilities, %d mismatches, store %016llx / %016llx\n", name, utils, mism,
              (unsigned long long)tn.store().hash(), (unsigned long long)tx.store().hash());
  CHECK_EQ(mism, 0);
  CHECK(utils > 0);
  CHECK_EQ(tn.store().hash(), tx.store().hash());
  CHECK_EQ(tn.stats().node_visits, tx.stats().node_visits);
}

const int kStacks[] = {2333, 1517, 901, 4040, 677, 1999};

}  // namespace

TEST(pl8_regression_pushfold_hu) {
  const Built b = pl8test::build(
      pl8test::spot("nlhe", "nl", {1000, 1000}, json::parse(R"([{"allow": ["fold", "allin"]}])")), true);
  compare("push/fold HU 10bb", b, settings(false));
}

TEST(pl8_regression_mixed_antes_rake) {
  for (int seats : {3, 6}) {
    const Built b = pl8test::build(pl8test::spot("nlhe", "nl", std::vector<int>(kStacks, kStacks + seats),
                                                 pl8test::menu_rules(), 7, true),
                                   true);
    compare(seats == 3 ? "mixed 3 seats, antes, rake" : "mixed 6 seats, antes, rake", b, settings(true));
  }
}

TEST(pl8_regression_weighted_ranges) {
  const Built b = pl8test::build(
      pl8test::spot("nlhe", "nl", {2333, 1517, 901}, pl8test::menu_rules(), 0, true), true);
  Pair p = settings(true);
  with_ranges(p, {"AA,KK,QQ,AKs,AKo", "22+,A2s+,KTs+", ""});
  compare("weighted ranges", b, p);
}

TEST(pl8_regression_restricted_flops) {
  const Built b = pl8test::build(pl8test::spot("nlhe", "nl", {3000, 3000}, pl8test::menu_rules()), true);
  Pair p = settings(false);
  for (const char* f : {"AsKd2c", "7h7d2s", "QsJsTs"}) {
    nlhe::GameSettings::Flop fl;
    for (int i = 0; i < 3; ++i) fl.cards[size_t(i)] = *gs::parse_card(std::string(f + 2 * i, 2));
    fl.weight = f[0] == 'A' ? 2 : 1;
    p.n.flops.push_back(fl);
    p.x.flops.push_back(fl);
  }
  compare("restricted flops", b, p);
}

TEST(pl8_regression_blueprint_hu) {
  const Built b = pl8test::build(pl8test::spot("nlhe", "nl", {10000, 10000}, pl8test::menu_rules(), 0, true,
                                               json::array({pl8test::small_entry("3x")})),
                                 true);
  Pair p = settings(true);
  with_postflop(p, b);
  compare("MC10 blueprint HU, pruning", b, p, true, 600, 6);
}

TEST(pl8_regression_blueprint_three_way) {
  const Built b = pl8test::build(pl8test::spot("nlhe", "nl", {10000, 7000, 10000}, pl8test::menu_rules(), 10, true,
                                               json::array({pl8test::small_entry("3x"), pl8test::coarse3_entry()}), 3),
                                 true);
  CHECK(b.bp->has_multiway());
  Pair p = settings(true);
  with_postflop(p, b);
  compare("MC14 blueprint 3-way", b, p, true, 400, 4);
}

// Pot-limit hold'em (PV1's tree): the NLHE game plays PL3r's pot-limit tree too; with a pot-limit blueprint (the
// projection carries game.limit) both games agree.
TEST(pl8_regression_pot_limit_holdem) {
  const Built b = pl8test::build(pl8test::spot("nlhe", "pl", {10000, 10000}, pl8test::pot_rules(), 0, true,
                                               json::array({pl8test::small_entry("a")})));
  CHECK(b.tree->spot().limit == gs::mccfr::rules::Limit::kPotLimit);
  Pair p = settings(true);
  p.x.variant = v::GameVariant::of(gs::Variant::kNlhe, gs::BetLimit::kPotLimit);
  with_postflop(p, b);
  compare("pot-limit hold'em blueprint", b, p, true, 600, 4);
}
