// PL8 (docs/design/pl8.md §5): the variant game on Omaha. G2 every terminal pays what gs::settle_pots pays on Omaha
// ranks (side pots, antes, rake, odd chips), G3 the ranks equal an independent oracle, G4 the dealer (one deck, class
// frequencies against the orbit sizes, weighted ranges), G6 training on the heads-up pot-limit tree (layout,
// deterministic mode, sensible strategies, a pot-limit blueprint on the placeholder buckets), G7 the 16,432-class
// infoset counts of every pot-limit golden case.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/variant_game.hpp"
#include "omaha_oracle.hpp"
#include "pl8_testing.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace v = gs::mccfr::variant;
using gs::mccfr::RngPurpose;
using gs::mccfr::RngStream;
using nlohmann::json;
using pl8test::Built;

namespace {

const int kStacks[] = {2333, 1517, 901, 4040, 677, 1999, 3001, 845, 1203, 2500};

std::vector<int> stacks(int n) { return std::vector<int>(kStacks, kStacks + n); }

v::GameSettings plo_settings(gs::Variant var, bool rake) {
  v::GameSettings s;
  s.variant = v::GameVariant::of(var);
  if (rake) {
    s.rake.rate = 0.05;
    s.rake.cap = 300;
    s.rake.no_flop_no_drop = true;
  }
  return s;
}

gs::mccfr::TrainerOptions det_options(uint64_t round = 4096) {
  gs::mccfr::TrainerOptions o = gs::mccfr::nlhe::default_options(true);
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = 11;
  o.iterations_per_round = round;
  o.batch = 256;
  o.epoch_iterations = 4 * round;
  return o;
}

}  // namespace

// G2: every preflop terminal and seat, Omaha ranks: utility = settle_pots' net, payoffs sum to minus the rake.
TEST(pl8_game_terminals_equal_settle_pots) {
  int checked = 0, side_pots = 0;
  for (gs::Variant var : {gs::Variant::kPlo4, gs::Variant::kPlo5}) {
    const std::string vname(gs::variant_name(var));
    for (int seats : {2, 3, 6}) {
      for (int ante : {0, 7}) {
        for (const json& pre : {pl8test::pot_rules(), pl8test::menu_rules()}) {
          const Built b = pl8test::build(pl8test::spot(vname, "pl", stacks(seats), pre, ante, true));
          const v::GameSettings st = plo_settings(var, true);
          const v::VariantGame g(*b.tree, st);
          for (uint64_t i = 0; i < 64; ++i) {
            RngStream rng(7, i, uint32_t(seats), RngPurpose::kValuePass);
            v::Deal d{};
            g.deal(rng, d);
            gs::CardMask used = 0;
            for (int s = 0; s < seats; ++s) {
              CHECK_EQ(int(d.hole[size_t(s)].k), gs::hole_cards(var));
              CHECK(!(used & d.hole[size_t(s)].mask()));
              used |= d.hole[size_t(s)].mask();
              CHECK_EQ(d.cls[size_t(s)], g.classes().of(d.hole[size_t(s)]));
            }
            for (int b2 = 0; b2 < 5; ++b2) {
              CHECK(!((used >> d.board[size_t(b2)]) & 1));
              used |= gs::card_bit(d.board[size_t(b2)]);
            }
            std::array<gs::HandRank, gs::kMaxSeats> ranks{};
            for (int s = 0; s < seats; ++s)
              ranks[size_t(s)] = gs::evaluate_omaha(d.hole[size_t(s)].cards(), std::span<const gs::Card>(d.board));
            for (const gs::mccfr::nlhe::Terminal& t : g.terminals()) {
              const gs::Settlement sp = gs::settle_pots(t.input, ranks, st.rake);
              double sum = 0;
              for (int s = 0; s < seats; ++s) {
                const double u = g.utility(uint32_t(t.node), s, d);
                CHECK_NEAR(u, sp.net[size_t(s)], 1e-9);
                sum += u;
              }
              CHECK_NEAR(sum, -sp.rake, 1e-9);
              side_pots += t.pots.count > 1;
              ++checked;
            }
          }
        }
      }
    }
  }
  std::printf("  %d terminal settlements, %d with side pots\n", checked, side_pots);
  CHECK(checked > 10000);
  CHECK(side_pots > 100);
}

// G3: the game's ranks equal the independent oracle (tests/omaha_oracle.hpp) on 2,000 deals of PLO4 / PLO5 / PLO6.
TEST(pl8_game_ranks_equal_oracle) {
  const gs::test::RankTranslator tr;
  CHECK(tr.ok());
  int compared = 0;
  for (gs::Variant var : {gs::Variant::kPlo4, gs::Variant::kPlo5, gs::Variant::kPlo6}) {
    const Built b =
        pl8test::build(pl8test::spot(std::string(gs::variant_name(var)), "pl", stacks(3), pl8test::pot_rules()));
    const v::VariantGame g(*b.tree, plo_settings(var, false));
    for (uint64_t i = 0; i < 700; ++i) {
      RngStream rng(3, i, 0, RngPurpose::kTraversal);
      v::Deal d{};
      g.deal(rng, d);
      for (int s = 0; s < 3; ++s) {
        const gs::HandRank want =
            tr.rank(gs::test::oracle_omaha_key(d.hole[size_t(s)].cards(), std::span<const gs::Card>(d.board)));
        CHECK_EQ(g.rank_of(d, s), want);
        ++compared;
      }
    }
  }
  CHECK_EQ(compared, 6300);
}

// G4: one deck at every seat count the deck allows; HU PLO4 class frequencies against the orbit sizes.
TEST(pl8_game_deal_one_deck_and_class_frequencies) {
  for (gs::Variant var : {gs::Variant::kPlo4, gs::Variant::kPlo5, gs::Variant::kPlo6}) {
    const int k = gs::hole_cards(var);
    const int max_seats = std::min(10, (52 - 5) / k);
    for (int n : {2, max_seats}) {
      std::vector<int> st(size_t(n), 2000);
      const Built b = pl8test::build(pl8test::spot(std::string(gs::variant_name(var)), "pl", st, pl8test::pot_rules()));
      const v::VariantGame g(*b.tree, plo_settings(var, false));
      int bad = 0;
      for (uint64_t i = 0; i < 20000; ++i) {
        RngStream rng(9, i, uint32_t(n), RngPurpose::kTraversal);
        v::Deal d{};
        g.deal(rng, d);
        gs::CardMask used = 0;
        int cards = 0;
        for (int s = 0; s < n; ++s) {
          used |= d.hole[size_t(s)].mask();
          cards += d.hole[size_t(s)].k;
          for (int j = 1; j < k; ++j) bad += !(d.hole[size_t(s)].c[size_t(j - 1)] < d.hole[size_t(s)].c[size_t(j)]);
        }
        for (gs::Card c : d.board) used |= gs::card_bit(c);
        bad += std::popcount(used) != cards + 5;
      }
      CHECK_EQ(bad, 0);
    }
    // More seats than one deck deals.
    if (var != gs::Variant::kPlo4) {
      bool threw = false;
      try {
        pl8test::build(pl8test::spot(std::string(gs::variant_name(var)), "pl", std::vector<int>(size_t(max_seats + 1), 2000),
                                     pl8test::pot_rules()));
      } catch (const std::exception&) {
        threw = true;
      }
      CHECK(threw);
    }
  }
  // Chi-square of the HU PLO4 preflop classes over 2^20 deals (2^21 hands) against members / C(52, 4).
  const Built b = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules()));
  const v::VariantGame g(*b.tree, plo_settings(gs::Variant::kPlo4, false));
  const v::PreflopClasses& pc = g.classes();
  std::vector<uint64_t> count(pc.count(), 0);
  const uint64_t deals = uint64_t(1) << 20;
  for (uint64_t i = 0; i < deals; ++i) {
    RngStream rng(17, i, 0, RngPurpose::kTraversal);
    v::Deal d{};
    g.deal(rng, d);
    ++count[d.cls[0]];
    ++count[d.cls[1]];
  }
  double chi2 = 0;
  const double total = double(2 * deals), hands = double(gs::binom52(52, 4));
  for (uint32_t c = 0; c < pc.count(); ++c) {
    const double e = total * double(pc.members(c)) / hands;
    chi2 += (double(count[c]) - e) * (double(count[c]) - e) / e;
  }
  const double df = double(pc.count() - 1), z = (chi2 - df) / std::sqrt(2 * df);
  std::printf("  PLO4 class chi-square %.0f on %.0f df (z %.2f)\n", chi2, df, z);
  CHECK(std::fabs(z) < 6);
}

// G4: weighted ranges (hand-id weights): only weighted hands are dealt, in proportion to the weights, and PLO6 refuses.
TEST(pl8_game_weighted_ranges) {
  const Built b = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000, 10000}, pl8test::pot_rules()));
  v::GameSettings st = plo_settings(gs::Variant::kPlo4, false);
  const uint32_t n = gs::binom52(52, 4);
  const gs::Card as = *gs::parse_card("As"), ks = *gs::parse_card("Ks");
  st.weights.assign(3, std::vector<float>(n, 1.0f));
  std::vector<float>& w0 = st.weights[0];
  uint64_t n_as = 0, n_ks = 0;
  for (uint32_t id = 0; id < n; ++id) {
    const gs::CardMask m = gs::colex_hand(id, 4).mask();
    const bool has_as = (m >> as) & 1, has_ks = (m >> ks) & 1;
    w0[id] = has_as ? 2.0f : has_ks ? 1.0f : 0.0f;
    n_as += has_as;
    n_ks += !has_as && has_ks;
  }
  CHECK_EQ(n_as, uint64_t(20825));
  CHECK_EQ(n_ks, uint64_t(19600));
  const v::VariantGame g(*b.tree, st);
  CHECK(!g.full_ranges());
  CHECK(g.settings().weights.empty());  // released after construction (the alias tables deal)
  const int deals = 100000;
  int with_as = 0, bad = 0;
  for (int i = 0; i < deals; ++i) {
    RngStream rng(4, uint64_t(i), 0, RngPurpose::kTraversal);
    v::Deal d{};
    g.deal(rng, d);
    const gs::CardMask m = d.hole[0].mask();
    bad += !((m >> as) & 1) && !((m >> ks) & 1);
    with_as += (m >> as) & 1;
    gs::CardMask used = 0;
    for (int s = 0; s < 3; ++s) {
      bad += (used & d.hole[size_t(s)].mask()) != 0;
      used |= d.hole[size_t(s)].mask();
      bad += d.cls[size_t(s)] != g.classes().of(d.hole[size_t(s)]);
    }
  }
  const double p = 2.0 * 20825 / (2.0 * 20825 + 19600), se = std::sqrt(p * (1 - p) / deals);
  std::printf("  weighted: P(As) %.4f, expected %.4f +- %.4f\n", double(with_as) / deals, p, se);
  CHECK_EQ(bad, 0);
  CHECK(std::fabs(double(with_as) / deals - p) < 5 * se);

  // Ranges that cannot be dealt together: the exact K-card search names it (both seats hold only AsAhAdAc), before
  // any trial deal.
  {
    const Built b2 = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules()));
    v::GameSettings sq = plo_settings(gs::Variant::kPlo4, false);
    sq.weights.assign(2, std::vector<float>(n, 0.0f));
    uint32_t aces = 0;  // the four aces: cards 48..51
    for (uint32_t id = 0; id < n; ++id)
      if (gs::colex_hand(id, 4).mask() == (gs::CardMask(0xF) << 48)) aces = id;
    sq.weights[0][aces] = sq.weights[1][aces] = 1.0f;
    std::string why;
    try {
      const v::VariantGame bad(*b2.tree, std::move(sq));
    } catch (const std::invalid_argument& e) {
      why = e.what();
    }
    std::printf("  AsAhAdAc twice: \"%s\"\n", why.c_str());
    CHECK(why.find("cannot be dealt together") != std::string::npos);
  }

  // PLO6 refuses weighted ranges; full (all equal) weights are fine. Each game is built from its own moved settings
  // and releases the 2 x 81 MB of weights after construction.
  const Built b6 = pl8test::build(pl8test::spot("plo6", "pl", {10000, 10000}, pl8test::pot_rules()));
  v::GameSettings s6 = plo_settings(gs::Variant::kPlo6, false);
  s6.weights.assign(2, std::vector<float>(gs::binom52(52, 6), 1.0f));
  const v::VariantGame g6(*b6.tree, std::move(s6));
  CHECK(g6.full_ranges());
  CHECK(g6.settings().weights.empty());
  v::GameSettings w6 = plo_settings(gs::Variant::kPlo6, false);
  w6.weights.assign(2, std::vector<float>(gs::binom52(52, 6), 1.0f));
  w6.weights[1][5] = 0.5f;
  bool threw = false;
  try {
    const v::VariantGame bad6(*b6.tree, std::move(w6));
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// The constructor's refusals: a tree of another variant or limit, EQR leaves, a bucketing of another K.
TEST(pl8_game_refusals) {
  const Built b = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules()));
  auto refuses = [&](const pl8test::rules::PreflopTree& t, v::GameSettings s) {
    try {
      const v::VariantGame g(t, std::move(s));
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  CHECK(refuses(*b.tree, plo_settings(gs::Variant::kPlo5, false)));
  v::GameSettings nl = plo_settings(gs::Variant::kPlo4, false);
  nl.variant = v::GameVariant::of(gs::Variant::kPlo4, gs::BetLimit::kNoLimit);
  CHECK(refuses(*b.tree, nl));
  CHECK(!refuses(*b.tree, plo_settings(gs::Variant::kPlo4, false)));
  json eqr = pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules());
  eqr["tree"]["leaf_model"] = {{"kind", "eqr"}};
  const Built be = pl8test::build(eqr);
  CHECK(refuses(*be.tree, plo_settings(gs::Variant::kPlo4, false)));
  const Built bp = pl8test::build(
      pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules(), 0, false, json::array({pl8test::small_entry()})));
  v::GameSettings wrong = plo_settings(gs::Variant::kPlo4, false);
  wrong.blueprint = bp.bp;
  wrong.buckets = v::iso_mod_bucketing(5, {8, 8, 8});
  CHECK(refuses(*bp.tree, wrong));
}

// G6: training on the heads-up pot-limit PLO4 tree (plo_pot_2_100bb): the store layout of 16,432 classes, the same
// bits at 1 and 3 threads, and strategies that separate strong and weak hands.
TEST(pl8_game_hu_plo4_training) {
  const Built b = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules()));
  CHECK_EQ(b.tree->counts().decisions, int64_t(12));
  CHECK_EQ(b.tree->counts().actions, int64_t(33));
  const v::VariantGame g(*b.tree, plo_settings(gs::Variant::kPlo4, false));
  const gs::mccfr::StoreLayout lay = gs::mccfr::StoreLayout::of(g.tree());
  CHECK_EQ(lay.infosets, uint64_t(197184));
  CHECK_EQ(lay.infoset_actions, uint64_t(542256));
  std::printf("  HU PLO4 pot tree: %llu infosets, %llu infoset-actions, %llu bytes\n", (unsigned long long)lay.infosets,
              (unsigned long long)lay.infoset_actions, (unsigned long long)lay.bytes);

  const gs::mccfr::TrainerOptions o = det_options();
  auto p1 = pl8test::pool_of(1);
  auto p3 = pl8test::pool_of(3);
  gs::mccfr::Trainer<v::VariantGame> t1(g, o, *p1), t3(g, o, *p3);
  t1.run_rounds(4);
  t3.run_rounds(4);
  CHECK_EQ(t1.store().hash(), t3.store().hash());

  // 2^21 iterations, Hogwild on 4 threads: the SB's root raise frequency over the top 5% of hands (plo4_eq_v1)
  // against the bottom 30%, weighted by class size.
  gs::mccfr::TrainerOptions oh = o;
  oh.mode = gs::mccfr::Mode::kHogwild;
  oh.iterations_per_round = 16384;
  oh.epoch_iterations = 16384;
  auto p4 = pl8test::pool_of(4);
  gs::mccfr::Trainer<v::VariantGame> th(g, oh, *p4);
  th.run_rounds(128);
  const pl8test::rules::Node& root = b.tree->node(0);
  const auto edges = b.tree->edges(0);
  int raise = -1, fold = -1;
  for (size_t a = 0; a < edges.size(); ++a) {
    if (edges[a].kind == pl8test::rules::ActKind::kRaise || edges[a].kind == pl8test::rules::ActKind::kAllIn) raise = int(a);
    if (edges[a].kind == pl8test::rules::ActKind::kFold) fold = int(a);
  }
  CHECK(raise >= 0 && fold >= 0);
  const gs::PloRanking* rk = gs::default_plo_ranking(4);
  CHECK(rk != nullptr);
  const auto top = gs::plo_ranking_band(*rk, 0, 5), bottom = gs::plo_ranking_band(*rk, 70, 100);
  double top_r = 0, top_w = 0, bot_r = 0, bot_f = 0, bot_w = 0;
  std::vector<double> s(root.num_edges);
  for (uint32_t c = 0; c < g.classes().count(); ++c) {
    if (!top[c] && !bottom[c]) continue;
    th.average_strategy(0, c, s.data());
    const double w = g.classes().members(c);
    if (top[c]) {
      top_r += w * s[size_t(raise)];
      top_w += w;
    } else {
      bot_r += w * s[size_t(raise)];
      bot_f += w * s[size_t(fold)];
      bot_w += w;
    }
  }
  std::printf("  SB root after %llu iterations: raise top 5%% %.3f, bottom 30%% raise %.3f fold %.3f\n",
              (unsigned long long)th.iteration(), top_r / top_w, bot_r / bot_w, bot_f / bot_w);
  CHECK(top_r / top_w > bot_r / bot_w + 0.2);
}

// G6: a pot-limit PLO4 blueprint on the placeholder buckets (merged index mod B): the projected templates are
// pot-limit trees, postflop infosets are decisions x B, terminals settle as settle_pots, training runs.
TEST(pl8_game_plo4_blueprint_placeholder) {
  const Built b = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules(), 0, true,
                                               json::array({pl8test::small_entry("a")})));
  CHECK(b.bp && !b.bp->empty());
  // Every template's bets respect the pot limit: a bet or raise takes the actor's commitment since the flop root to at
  // most hi + pot + (hi - mine) (call, then raise by the pot after the call; `pot` counts every chip in). The entry's
  // raise is "a", which a no-limit tree would make an all-in far above the pot, and some raise sits at the maximum.
  int64_t checked_edges = 0, over = 0, at_max = 0;
  for (int r = 0; r < int(b.bp->roots().size()); ++r) {
    const gs::spot::MultiwayTree& mt = b.bp->mw_tree_of(r);
    const int64_t u = b.bp->chip_unit();
    for (uint32_t i = 0; i < mt.size(); ++i) {
      const gs::spot::MwNode& nd = mt.node(i);
      if (nd.kind != gs::NodeKind::kDecision) continue;
      const int64_t pot = b.bp->pot_chips(r, i);
      const int64_t hi = u * std::max(nd.commit[0], nd.commit[1]), mine = u * nd.commit[size_t(nd.player)];
      for (uint32_t c : mt.children(i)) {
        const int64_t after = u * mt.node(c).commit[size_t(nd.player)];
        if (after <= hi) continue;
        ++checked_edges;
        const int64_t max_to = hi + pot + (hi - mine);
        over += after > max_to;
        at_max += after == max_to;
      }
    }
  }
  CHECK(at_max > 0);
  CHECK(checked_edges > 0);
  CHECK_EQ(over, int64_t(0));

  v::GameSettings st = plo_settings(gs::Variant::kPlo4, true);
  st.blueprint = b.bp;
  st.buckets = v::merged_mod_bucketing(4, {16, 32, 32});
  const v::VariantGame g(*b.tree, st);
  CHECK(g.has_postflop());
  const gs::mccfr::StoreLayout lay = gs::mccfr::StoreLayout::of(g.tree());
  const auto& cnt = b.bp->counts();
  const uint64_t want = uint64_t(b.tree->counts().decisions) * 16432 + uint64_t(cnt.decisions[0]) * 16 +
                        uint64_t(cnt.decisions[1]) * 32 + uint64_t(cnt.decisions[2]) * 32;
  CHECK_EQ(lay.infosets, want);

  // Postflop terminals: utilities zero-sum up to the rake, folds pay what was put in.
  v::Deal d{};
  int terms = 0;
  for (uint64_t i = 0; i < 200; ++i) {
    RngStream rng(5, i, 0, RngPurpose::kTraversal);
    g.deal(rng, d);
    for (uint32_t node = g.preflop_nodes(); node < g.tree().size(); ++node) {
      if (g.tree().nodes[node].kind != gs::mccfr::NodeKind::kTerminal) continue;
      const double u0 = g.utility(node, 0, d), u1 = g.utility(node, 1, d);
      CHECK(u0 + u1 <= 1e-9);
      CHECK(u0 + u1 >= -300 - 1e-9);
      ++terms;
    }
    for (int s = 0; s < 2; ++s)
      for (int slot = 0; slot < 3; ++slot) CHECK(g.bucket_of(d, s, slot) < st.buckets->buckets(slot));
  }
  CHECK(terms > 0);
  gs::mccfr::TrainerOptions o = det_options(2048);
  o.pruning.enabled = true;
  o.pruning.start_iteration = 2048;
  auto p2 = pl8test::pool_of(2);
  gs::mccfr::Trainer<v::VariantGame> t(g, o, *p2);
  t.run_rounds(4);
  CHECK(t.stats().decision_visits > 0);
}

// G7: the PLO4 / PLO5 infoset counts of every pot-limit golden case of tests/fixtures/mccfr/tree_counts.json (whose own
// `infosets` count 169 classes). The expected numbers are pinned literals (decision nodes and actions of PL3r's
// goldens times the Burnside class counts of pl8_classes_burnside_counts), not products the test forms from the game's
// own numbers; the decision and action counts are recounted on the compiled tree, and every preflop decision of the
// game's public tree must carry the variant's class count.
TEST(pl8_game_infoset_goldens) {
  struct Golden {
    const char* name;
    uint64_t plo4_infosets, plo4_actions, plo5_infosets, plo5_actions;
  };
  static const Golden kGolden[] = {
      {"plo_pot_2_100bb", 197184ull, 542256ull, 1613508ull, 4437147ull},
      {"plo_pot_2_30bb", 164320ull, 443664ull, 1344590ull, 3630393ull},
      {"plo_pot_6_100bb", 15528240ull, 33455552ull, 127063755ull, 273758524ull},
      {"plo_pot_6_100bb_cap3", 47965008ull, 107991104ull, 392485821ull, 883664548ull},
      {"plo_pot_6_10bb", 4798144ull, 9908496ull, 39262028ull, 81078777ull},
      {"plo_pot_6_100bb_ante", 15495376ull, 33356960ull, 126794837ull, 272951770ull},
      {"plo_menu_2_100bb", 279344ull, 788736ull, 2285803ull, 6454032ull},
      {"plo_menu_6_100bb", 48014304ull, 104852592ull, 392889198ull, 857982879ull},
      {"plo_menu_6_100bb_cap3", 209918800ull, 481621920ull, 1717713725ull, 3940993290ull},
      // MC20a: capped_raises "rules" (docs/design/mc20a.md)
      {"plo_menu_6_100bb_capped_rules", 71002672ull, 155742496ull, 580997339ull, 1274402402ull},
      {"plo_pot_6_100bb_capped_rules", 15528240ull, 33455552ull, 127063755ull, 273758524ull},
      // MC21a: tree.edits (docs/design/mc21.md)
      {"plo_menu_6_100bb_edit_clamp", 108484064ull, 240712368ull, 887698318ull, 1969689891ull},
  };
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "fixtures" / "mccfr" / "tree_counts.json");
  std::stringstream ss;
  ss << f.rdbuf();
  const json golden = json::parse(ss.str());
  int cases = 0;
  for (const json& c : golden["cases"]) {
    if (!c.contains("game") || c["game"].value("limit", "") != "pl") continue;
    const std::string name = c["name"].get<std::string>();
    const Golden* gd = nullptr;
    for (const Golden& x : kGolden)
      if (name == x.name) gd = &x;
    CHECK(gd != nullptr);
    if (!gd) continue;
    for (gs::Variant var : {gs::Variant::kPlo4, gs::Variant::kPlo5}) {
      json sp = pl8test::case_spot(golden, c);
      sp["game"]["variant"] = std::string(gs::variant_name(var));
      const Built b = pl8test::build(sp);
      // The compiled tree's own decisions and actions (no game involved).
      uint64_t decisions = 0, actions = 0;
      for (int32_t id = 0; id < int32_t(b.tree->size()); ++id)
        if (b.tree->node(id).kind == gs::mccfr::rules::NodeKind::kDecision) {
          ++decisions;
          actions += b.tree->edges(id).size();
        }
      CHECK_EQ(decisions, c["expect"]["decision_nodes"].get<uint64_t>());
      CHECK_EQ(actions, c["expect"]["actions"].get<uint64_t>());
      const v::VariantGame g(*b.tree, plo_settings(var, false));
      const uint32_t want_classes = var == gs::Variant::kPlo4 ? 16432u : 134459u;
      uint64_t bad_classes = 0;
      for (const gs::mccfr::PublicNode& nd : g.tree().nodes)
        if (nd.kind == gs::mccfr::NodeKind::kDecision) bad_classes += nd.num_classes != want_classes;
      CHECK_EQ(bad_classes, uint64_t(0));
      const gs::mccfr::StoreLayout lay = gs::mccfr::StoreLayout::of(g.tree());
      const bool p4 = var == gs::Variant::kPlo4;
      CHECK_EQ(lay.infosets, p4 ? gd->plo4_infosets : gd->plo5_infosets);
      CHECK_EQ(lay.infoset_actions, p4 ? gd->plo4_actions : gd->plo5_actions);
      std::printf("  %-24s %s %12llu infosets %13llu infoset-actions %14llu bytes\n", name.c_str(), p4 ? "PLO4" : "PLO5",
                  (unsigned long long)lay.infosets, (unsigned long long)lay.infoset_actions,
                  (unsigned long long)lay.bytes);
    }
    ++cases;
  }
  CHECK_EQ(cases, 12);  // PL3r's 9, MC20a's 2, MC21a's 1
}

// Class and bucket ranges on blueprints (heads-up and three-way): every preflop decision has the variant's class
// count and every postflop decision its street's bucket count (never the preflop count), and on sampled deals every
// decision's infoset class is below its node's count, for every seat that could act there.
TEST(pl8_game_class_ranges) {
  const Built hu = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules(), 0, true,
                                                json::array({pl8test::small_entry("a")})));
  const Built three = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000, 10000}, pl8test::pot_rules(), 0, true,
                                                   json::array({pl8test::small_entry("a"), pl8test::coarse3_entry()}),
                                                   3));
  CHECK(three.bp->has_multiway());
  for (const Built* b : {&hu, &three}) {
    v::GameSettings st = plo_settings(gs::Variant::kPlo4, true);
    st.blueprint = b->bp;
    st.buckets = v::merged_mod_bucketing(4, {16, 32, 48});
    const v::VariantGame g(*b->tree, st);
    uint64_t pre = 0, post[3] = {0, 0, 0}, bad_count = 0;
    for (uint32_t node = 0; node < g.tree().size(); ++node) {
      const gs::mccfr::PublicNode& nd = g.tree().nodes[node];
      if (nd.kind != gs::mccfr::NodeKind::kDecision) continue;
      const int slot = g.street_slot(node);
      if (slot < 0) {
        ++pre;
        bad_count += nd.num_classes != 16432u;
      } else {
        ++post[slot];
        bad_count += nd.num_classes != st.buckets->buckets(slot);
      }
    }
    CHECK_EQ(bad_count, uint64_t(0));
    CHECK(pre > 0 && post[0] > 0 && post[1] > 0 && post[2] > 0);
    uint64_t over = 0, checked = 0;
    for (uint64_t i = 0; i < 64; ++i) {
      RngStream rng(9, i, 0, RngPurpose::kTraversal);
      v::Deal d{};
      g.deal(rng, d);
      for (uint32_t node = 0; node < g.tree().size(); ++node) {
        const gs::mccfr::PublicNode& nd = g.tree().nodes[node];
        if (nd.kind != gs::mccfr::NodeKind::kDecision) continue;
        over += g.infoset_class(node, d) >= nd.num_classes;
        ++checked;
      }
    }
    std::printf("  %d seats: %llu preflop / %llu, %llu, %llu postflop decisions, %llu classes checked\n",
                g.num_players(), (unsigned long long)pre, (unsigned long long)post[0], (unsigned long long)post[1],
                (unsigned long long)post[2], (unsigned long long)checked);
    CHECK_EQ(over, uint64_t(0));
  }
}
