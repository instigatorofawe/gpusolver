// Blueprints at a chip unit other than 1 (docs/design/mc11c.md §10.9.6, mc10.md §2.3): a blueprint's postflop
// templates are the exact engine's trees in engine units (chips / chip_unit: the template's starting pot is the
// root's pot / chip_unit), while the preflop tree, the game's payoffs and every value are chips. Each test builds the
// same game twice, at chip unit 1 and at chip unit 10 (every amount a multiple of 10 chips, so the trees match after
// scaling: checked first), and requires the same chips from every layer that reads the templates:
//   * PreflopGame: paid_at at every node, the pruning thresholds, the utilities at every terminal (heads-up and
//     three-way postflop roots; the three-way ones also against gs::settle_pots from independently scaled chips);
//   * LBR's post_terminal_utility; the gs.sol/2 tree/v2 bytes (blueprint_tree_bytes);
//   * ES in deterministic mode (the same store bits), HuFlopsEvaluator at the uniform profile and at the trained
//     average, LBR on the trained average;
//   * the backend's node headers (pot, stacks, committed chips, the actions' amounts and labels) through gs::api, and
//     a save / open of the chip-unit-10 blueprint.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/hu_flops_eval.hpp"
#include "mccfr_engine/lbr.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
namespace nlhe = gs::mccfr::nlhe;
namespace rules = gs::mccfr::rules;

namespace {

json cu_read(const fs::path& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

const fs::path kCuExamples = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2";

std::array<gs::Card, 3> cu_cards3(const char* s) {
  const auto v = gs::parse_cards(s);
  return {(*v)[0], (*v)[1], (*v)[2]};
}

// The heads-up example's preflop rules at `stack` chips; one bet size a street (50% pot: every pot here is a multiple of
// 20 chips, so every bet is a whole number of 10-chip units), raise 3x, raise cap 1; antes of 10 each optionally.
json cu_hu_spot(int64_t stack, bool antes) {
  json s = cu_read(kCuExamples / "hu_100bb_blueprint.ispot")["spot"];
  for (json& seat : s["seats"]) seat["stack"] = stack;
  if (antes) s["game"]["ante"] = {{"mode", "each"}, {"amount", 10}};
  json& e = s["tree"]["postflop"][0]["tree"];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : e["sizes"][st]) {
      r["bet"] = "50";
      r["raise"] = "3x";
    }
  e["raise_cap"] = {1, 1, 1};
  return s;
}

// Three seats [SB, BB, BTN] on the 6-max rules with three-way flops (as test_mc14_blueprint.cpp's spot3): heads-up
// roots play one size a street (pot: a three-way pot need not be a multiple of 20 chips), three-way roots the coarse
// menu with a pot-size bet (raises all-in). Antes of 10 each.
json cu_spot3(std::array<int64_t, 3> stacks) {
  json hu = cu_read(kCuExamples / "hu_100bb_blueprint.ispot")["spot"]["tree"]["postflop"][0];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : hu["tree"]["sizes"][st]) {
      r["bet"] = "100";
      r["raise"] = "3x";
    }
  hu["tree"]["raise_cap"] = {1, 1, 1};
  hu["when"]["players"] = 2;
  json t3 = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"})
    t3["sizes"][st] = {{{"role", "OOP"}, {"bet", "100%"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "100%"}, {"raise", "a"}}};
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  s["game"]["ante"] = {{"mode", "each"}, {"amount", 10}};
  const std::vector<std::string> ids = {"SB", "BB", "BTN"};
  s["seats"] = json::array();
  for (int i = 0; i < 3; ++i) s["seats"].push_back({{"id", ids[size_t(i)]}, {"stack", stacks[size_t(i)]}});
  s["start"] = {{"street", "preflop"}};
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 3},
               {"preflop", cu_read(kCuExamples / "6max_100bb.ispot")["spot"]["tree"]["preflop"]},
               {"postflop", json::array({hu, {{"when", {{"players", 3}}}, {"tree", t3}}})}};
  return s;
}

// One unit's game: the compiled tree, its blueprint and a PreflopGame over synthetic buckets.
struct CuGame {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  nlhe::GameSettings settings;
  std::unique_ptr<nlhe::PreflopGame> game;
  CuGame(json spot, int64_t unit, std::vector<nlhe::GameSettings::Flop> flops = {}, double rake = 0,
         double prune_c = 1000) {
    spot["game"]["chip_unit"] = unit;
    const gs::spot::CheckResult r = gs::spot::check_preflop(spot.dump());
    if (const auto* e = r.first_error()) throw std::runtime_error(e->pointer + ": " + e->message);
    normalized = r.normalized_json;
    rules::CompileResult c = rules::compile_json(normalized);
    if (!c.ok) throw std::runtime_error("compile");
    tree = std::make_unique<rules::PreflopTree>(std::move(c.tree));
    settings.blueprint = std::make_shared<const nlhe::Blueprint>(*tree, normalized);
    settings.buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({5, 5, 5}));
    settings.flops = std::move(flops);
    settings.prune_c = prune_c;
    if (rake > 0) {
      settings.rake.rate = rake;
      settings.rake.cap = 60;
    }
    game = std::make_unique<nlhe::PreflopGame>(*tree, settings);
  }
  const nlhe::Blueprint& bp() const { return *settings.blueprint; }
};

// The precondition of every comparison: the two games are the same game. Preflop: the same tree, pots and chips.
// Postflop: the same roots (chips) and templates node for node, unit 10's commitments and amounts x 10 = unit 1's.
bool cu_same_game(const CuGame& a, const CuGame& b, int64_t u) {
  bool ok = a.tree->size() == b.tree->size() && a.bp().roots().size() == b.bp().roots().size();
  if (!ok)
    std::fprintf(stderr, "    preflop nodes %zu / %zu, roots %zu / %zu, public nodes %zu / %zu\n", a.tree->size(),
                 b.tree->size(), a.bp().roots().size(), b.bp().roots().size(), size_t(a.game->tree().size()),
                 size_t(b.game->tree().size()));
  for (int32_t id = 0; ok && id < int32_t(a.tree->size()); ++id) {
    ok = a.tree->pot(id) == b.tree->pot(id) && std::ranges::equal(a.tree->commit(id), b.tree->commit(id)) &&
         a.tree->node(id).kind == b.tree->node(id).kind;
    if (!ok) std::fprintf(stderr, "    preflop node %d (%s) differs\n", id, a.tree->path(id).c_str());
  }
  for (int r = 0; ok && r < int(a.bp().roots().size()); ++r) {
    const nlhe::PostflopRoot &x = a.bp().root(r), &y = b.bp().root(r);
    ok = x.pre == y.pre && x.players == y.players && x.pot == y.pot && x.eff == y.eff &&
         x.c_pre == y.c_pre && x.seat == y.seat && x.behind == y.behind && x.commit == y.commit;
    if (!ok) std::fprintf(stderr, "    root %d differs\n", r);
    const gs::spot::MultiwayTree &ta = a.bp().mw_tree_of(r), &tb = b.bp().mw_tree_of(r);
    ok = ok && ta.size() == tb.size() && ta.config().starting_pot == u * tb.config().starting_pot;
    if (!ok)
      std::fprintf(stderr, "    root %d (%s): template of %zu / %zu nodes, starting pot %d / %d\n", r,
                   a.tree->path(x.pre).c_str(), size_t(ta.size()), size_t(tb.size()), int(ta.config().starting_pot),
                   int(tb.config().starting_pot));
    for (uint32_t i = 0; ok && i < ta.size(); ++i) {
      const gs::spot::MwNode &p = ta.node(i), &q = tb.node(i);
      ok = p.kind == q.kind && p.street == q.street && p.player == q.player && p.parent == q.parent &&
           p.action.kind == q.action.kind && p.action.amount == u * q.action.amount && p.num_children == q.num_children &&
           p.folded == q.folded && ta.pot(i) == u * tb.pot(i);
      for (int k = 0; ok && k < x.players; ++k) ok = p.commit[size_t(k)] == u * q.commit[size_t(k)];
      if (!ok)
        std::fprintf(stderr, "    root %d (%s) template node %u: amount %d against %d x %lld\n", r,
                     a.tree->path(x.pre).c_str(), i, int(p.action.amount), int(q.action.amount), (long long)u);
    }
  }
  return ok && a.game->tree().size() == b.game->tree().size();
}

// paid_at and the pruning thresholds at every public node, for every seat.
int cu_compare_paid_and_prune(const CuGame& a, const CuGame& b) {
  const int n = a.game->num_players();
  int bad = 0;
  for (uint32_t node = 0; node < a.game->tree().size(); ++node) {
    for (int s = 0; s < n; ++s)
      if (a.game->paid_at(node, s) != b.game->paid_at(node, s)) {
        if (bad < 5)
          std::fprintf(stderr, "    node %u seat %d: paid_at %.3f (unit 1), %.3f (unit 10)\n", node, s,
                       a.game->paid_at(node, s), b.game->paid_at(node, s));
        ++bad;
      }
    if (a.game->prune_threshold(node) != b.game->prune_threshold(node)) {
      if (bad < 5)
        std::fprintf(stderr, "    node %u: prune threshold %.3f (unit 1), %.3f (unit 10)\n", node,
                     double(a.game->prune_threshold(node)), double(b.game->prune_threshold(node)));
      ++bad;
    }
  }
  return bad;
}

// Whether two of the `live` seats tie at a showdown (a split pot's odd unit then differs between the units: 1 chip
// against 10, where the pot holds dead money).
bool cu_any_tie(uint32_t live, int seats, const nlhe::Deal& d) {
  std::array<gs::HandRank, gs::kMaxSeats> rank{};
  for (int s = 0; s < seats; ++s) {
    if (!((live >> s) & 1)) continue;
    std::array<gs::Card, 7> cards{d.hole[size_t(s)].c1, d.hole[size_t(s)].c2};
    std::copy(d.board.begin(), d.board.end(), cards.begin() + 2);
    rank[size_t(s)] = gs::evaluate_hand(std::span<const gs::Card>(cards.data(), 7));
  }
  for (int s = 0; s < seats; ++s)
    for (int o = s + 1; o < seats; ++o)
      if (((live >> s) & 1) && ((live >> o) & 1) && rank[size_t(s)] == rank[size_t(o)]) return true;
  return false;
}

struct CuCounts {
  int compared = 0, mismatches = 0, settle = 0, settle_mismatches = 0, lbr = 0, lbr_mismatches = 0, splits = 0;
};

// Every postflop terminal, `deals` deals each: the utilities of both games (equal, skipping showdowns with a tie,
// whose odd unit legitimately differs where the pot holds dead money); unit 10's against gs::settle_pots from the
// chips (preflop chips + 10 x the template's commitments, odd chip unit 10, every deal); unit 10's heads-up terminals
// against LBR's post_terminal_utility.
CuCounts cu_compare_terminals(const CuGame& a, const CuGame& b, int64_t u, int deals) {
  CuCounts c;
  const nlhe::PreflopGame &ga = *a.game, &gb = *b.game;
  const int n = ga.num_players();
  const auto dead = b.tree->dead();
  nlhe::Deal da{}, db{};
  for (uint32_t node = ga.preflop_nodes(); node < ga.tree().size(); ++node) {
    if (ga.tree().nodes[node].kind != gs::mccfr::NodeKind::kTerminal) continue;
    const auto [r, tnode] = b.bp().locate(node);
    const nlhe::PostflopRoot& root = b.bp().root(r);
    const gs::spot::MwNode& tn = b.bp().mw_tree_of(r).node(tnode);
    const nlhe::Terminal* t3 = gb.multiway_terminal(node);
    for (int k = 0; k < deals; ++k) {
      gs::mccfr::RngStream ra(29, node, uint32_t(k), gs::mccfr::RngPurpose::kTraversal);
      gs::mccfr::RngStream rb(29, node, uint32_t(k), gs::mccfr::RngPurpose::kTraversal);
      ga.deal(ra, da);
      gb.deal(rb, db);
      const bool tie = t3 ? std::popcount(uint32_t(t3->live)) >= 2 && cu_any_tie(uint32_t(t3->live), n, db)
                          : tn.kind == gs::NodeKind::kShowdown &&
                                cu_any_tie((1u << root.oop) | (1u << root.ip), n, db);
      c.splits += tie;
      for (int s = 0; s < n; ++s) {
        const double x = ga.utility(node, s, da), y = gb.utility(node, s, db);
        if (tie) continue;
        ++c.compared;
        if (x != y) {
          if (c.mismatches < 5)
            std::fprintf(stderr, "    node %u (%d players) seat %d: utility %.4f (unit 1), %.4f (unit 10)\n", node,
                         root.players, s, x, y);
          ++c.mismatches;
        }
      }
      {  // gs::settle_pots from the chips (preflop + u x the template's), every root
        gs::PotInput in;
        in.num_seats = n;
        in.saw_flop = true;
        in.players_saw_flop = root.players;
        in.odd_chip_unit = u;
        std::array<gs::HandRank, gs::kMaxSeats> ranks{};
        const auto pre = b.tree->commit(root.pre);
        for (int s = 0; s < n; ++s) {
          const int p = root.player_of(s);
          in.dead[size_t(s)] = dead[size_t(s)];
          in.committed[size_t(s)] = pre[size_t(s)] + (p >= 0 ? u * gs::Chips(tn.commit[size_t(p)]) : 0);
          if (p < 0 || ((tn.folded >> p) & 1)) in.folded |= 1u << s;
          std::array<gs::Card, 7> cards{db.hole[size_t(s)].c1, db.hole[size_t(s)].c2};
          std::copy(db.board.begin(), db.board.end(), cards.begin() + 2);
          ranks[size_t(s)] = gs::evaluate_hand(std::span<const gs::Card>(cards.data(), 7));
        }
        const gs::Settlement st =
            gs::settle_pots(in, std::span<const gs::HandRank>(ranks.data(), size_t(n)), b.settings.rake);
        for (int s = 0; s < n; ++s) {
          ++c.settle;
          if (std::abs(gb.utility(node, s, db) - st.net[size_t(s)]) > 1e-9) {
            if (c.settle_mismatches < 5)
              std::fprintf(stderr, "    node %u seat %d: utility %.4f, settle_pots %.4f\n", node, s,
                           gb.utility(node, s, db), st.net[size_t(s)]);
            ++c.settle_mismatches;
          }
        }
      }
      if (!t3) {
        for (int s = 0; s < n; ++s) {
          ++c.lbr;
          const double want = gb.utility(node, s, db);
          const double got = nlhe::post_terminal_utility(gb, r, b.bp().tree_of(r), tnode, s, db);
          if (std::abs(want - got) > 1e-9) {
            if (c.lbr_mismatches < 5)
              std::fprintf(stderr, "    node %u seat %d: utility %.4f, LBR's post_terminal_utility %.4f\n", node, s,
                           want, got);
            ++c.lbr_mismatches;
          }
        }
      }
    }
  }
  return c;
}

void cu_check_pair(const char* label, const CuGame& a, const CuGame& b, int deals) {
  const bool same = cu_same_game(a, b, 10);
  CHECK(same);
  if (!same) {
    std::fprintf(stderr, "  %s: the two units do not give the same game (pick other sizes)\n", label);
    return;
  }
  const int bad = cu_compare_paid_and_prune(a, b);
  const CuCounts c = cu_compare_terminals(a, b, 10, deals);
  const bool bytes = gs::mccfr_engine::blueprint_tree_bytes(*a.game) == gs::mccfr_engine::blueprint_tree_bytes(*b.game);
  std::printf("  %s: %zu public nodes, paid_at / prune mismatches %d; %d utilities compared, %d mismatches; settle_pots "
              "%d / %d mismatches (%d tie deals); LBR terminal %d / %d mismatches; tree/v2 bytes %s\n",
              label, a.game->tree().size(), bad, c.compared, c.mismatches, c.settle, c.settle_mismatches, c.splits,
              c.lbr, c.lbr_mismatches, bytes ? "equal" : "differ");
  CHECK_EQ(bad, 0);
  CHECK_EQ(c.mismatches, 0);
  CHECK_EQ(c.settle_mismatches, 0);
  CHECK_EQ(c.lbr_mismatches, 0);
  CHECK(bytes);
  CHECK(c.compared > 1000);
  CHECK(c.settle > 1000 && c.lbr > 1000);
}

}  // namespace

// The game's terms: paid_at, pruning thresholds, utilities at every postflop terminal (heads-up with antes, with and
// without rake; three-way roots with side pots), LBR's terminal payoffs and the tree/v2 bytes.
TEST(chip_unit_game_terms_match_unit_1) {
  for (const double rake : {0.0, 0.05}) {
    const json spot = cu_hu_spot(2000, /*antes=*/true);
    const CuGame a(spot, 1, {}, rake, 0.01), b(spot, 10, {}, rake, 0.01);
    cu_check_pair(rake > 0 ? "heads-up 20 bb, antes, rake 5% cap 60" : "heads-up 20 bb, antes", a, b, 4);
  }
  {
    const json spot = cu_spot3({3010, 1210, 5010});
    const CuGame a(spot, 1, {}, 0, 0.01), b(spot, 10, {}, 0, 0.01);
    int three = 0;
    for (const auto& r : b.bp().roots()) three += r.players == 3;
    CHECK(three > 0);
    cu_check_pair("three seats 30 / 12 / 50 bb behind the antes", a, b, 3);
  }
}

// ES (deterministic, pruning on) trains the same bits at both units; HuFlopsEvaluator gives the same values
// at the uniform profile and at the trained average; LBR on the trained average gives the same result. 5 bb:
// the evaluator's cost is its river nodes (95 here, 239 at 8 bb).
TEST(chip_unit_es_evaluator_lbr_match_unit_1) {
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const json spot = cu_hu_spot(500, false);
  const std::vector<nlhe::GameSettings::Flop> flops{{cu_cards3("Kd7h2c"), 1.0}};
  const CuGame a(spot, 1, flops, 0, 0.01), b(spot, 10, flops, 0, 0.01);
  const bool same = cu_same_game(a, b, 10);
  CHECK(same);
  if (!same) return;
  const nlhe::HuFlopsEvaluator ea(*a.game, &pool), eb(*b.game, &pool);
  nlhe::FlopsEvalOptions eo;
  eo.pr_best_response = true;
  eo.ir_sweeps = 1;
  // Uniform: every preflop and postflop row 1 / k.
  const std::vector<double> uni = gs::pushfold::uniform_profile(*a.tree, 169);
  std::vector<float> rows;
  for (uint32_t i = a.game->preflop_nodes(); i < a.game->tree().size(); ++i) {
    const auto& nd = a.game->tree().nodes[i];
    if (nd.kind == gs::mccfr::NodeKind::kDecision)
      rows.insert(rows.end(), size_t(nd.num_classes) * nd.num_children, 1.f / float(nd.num_children));
  }
  const nlhe::TablePolicy ua(*a.game, rows), ub(*b.game, rows);
  auto compare = [](const char* what, const nlhe::FlopsEval& x, const nlhe::FlopsEval& y) {
    double worst = 0;
    for (int s = 0; s < 2; ++s)
      for (const double d : {x.value[size_t(s)] - y.value[size_t(s)], x.br_pr[size_t(s)] - y.br_pr[size_t(s)],
                             x.br_ir[size_t(s)] - y.br_ir[size_t(s)]})
        worst = std::max(worst, std::fabs(d));
    std::printf("  %s: values %.6f / %.6f chips (unit 1), %.6f / %.6f (unit 10); NashConv PR %.4f / %.4f, IR %.4f / "
                "%.4f; worst difference %.3g\n",
                what, x.value[0], x.value[1], y.value[0], y.value[1], x.nash_conv_pr(), y.nash_conv_pr(),
                x.nash_conv_ir(), y.nash_conv_ir(), worst);
    CHECK(worst <= 1e-9);
  };
  compare("uniform profile", ea.evaluate(nlhe::Policy{uni, &ua}, eo), eb.evaluate(nlhe::Policy{uni, &ub}, eo));

  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  o.mode = gs::mccfr::Mode::kDeterministic;
  o.seed = 7;
  o.iterations_per_round = 1024;
  o.batch = 128;
  o.epoch_iterations = 2 * 1024;
  o.pruning.enabled = true;
  o.pruning.start_iteration = 1024;
  o.pruning.probability = 0.95;
  nlhe::Engine xa(rules::PreflopTree(*a.tree), a.settings, nullptr, o, 2);
  nlhe::Engine xb(rules::PreflopTree(*b.tree), b.settings, nullptr, o, 2);
  xa.run_rounds(4);
  xb.run_rounds(4);
  std::printf("  ES 4 rounds of 1,024: store hash %016llx (unit 1), %016llx (unit 10); pruned actions %llu / %llu\n",
              (unsigned long long)xa.store_hash(), (unsigned long long)xb.store_hash(),
              (unsigned long long)xa.stats().pruned_actions, (unsigned long long)xb.stats().pruned_actions);
  CHECK_EQ(xa.store_hash(), xb.store_hash());
  CHECK(xa.stats().pruned_actions > 0);
  const std::vector<double> pa = xa.average_profile(), pb = xb.average_profile();
  const nlhe::TablePolicy ta = nlhe::TablePolicy::of_engine(xa), tb = nlhe::TablePolicy::of_engine(xb);
  // The two averages are the same numbers (preflop profile and postflop rows), so both games evaluate the
  // unit-1 one: the trained average at both units and the games alone (whatever ES did), in one comparison.
  CHECK(pa == pb);
  CHECK(ta.rows() == tb.rows());
  compare("ES average after 4 rounds (unit 1's) in both games", ea.evaluate(nlhe::Policy{pa, &ta}, eo),
          eb.evaluate(nlhe::Policy{pa, &ta}, eo));

  nlhe::LbrOptions lo;
  lo.deals = 400;
  lo.seed = 3;
  const nlhe::LbrResult la = nlhe::local_best_response(*a.game, nlhe::Policy{pa, &ta}, lo, &pool);
  const nlhe::LbrResult lb = nlhe::local_best_response(*b.game, nlhe::Policy{pa, &ta}, lo, &pool);
  std::printf("  LBR (%lld deals): %.6f / %.6f chips (unit 1), %.6f / %.6f (unit 10)\n", (long long)la.deals,
              la.value[0], la.value[1], lb.value[0], lb.value[1]);
  CHECK_EQ(la.deals, lb.deals);
  for (int s = 0; s < 2; ++s) CHECK(std::fabs(la.value[size_t(s)] - lb.value[size_t(s)]) <= 1e-9);
  CHECK(la.actions == lb.actions);
}

// Through gs::api: a blueprint job at each unit (deterministic, the same options), the headers of a postflop line
// (pot, stacks, committed chips, each action's chips, pot fraction and label) equal; the chip-unit-10 blueprint
// saves and opens (its tree/v2 is checked against the rebuilt game) and browses the same headers.
namespace {

using namespace gs::api;

template <class T, void (*Release)(T*)>
struct CuRef {
  T* p = nullptr;
  explicit CuRef(T* x = nullptr) : p(x) {}
  CuRef(const CuRef&) = delete;
  ~CuRef() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using CuJob = CuRef<Job, gs_api_job_release>;
using CuSol = CuRef<Solution, gs_api_solution_release>;

Progress cu_wait(Job& j, JobState s, double seconds = 300) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

bool cu_train(CuJob& job, const std::string& spot, uint32_t rounds) {
  const std::string opts =
      R"({"mode":"deterministic","traversals_per_iteration":1024,"batch":128,"seed":5,)"
      R"("abstraction":{"fingerprint":"synthetic:mod:6,6,6"},"buckets":{"flop":6,"turn":6,"river":6},)"
      R"("value_deals":256,"metric_deals":256,"showdown":"dealt"})";
  Status cs;
  job.p = job_create("nlhe_mccfr", cs);
  if (!job) return false;
  EngineOptions eo{"nlhe_mccfr", 2, Performance::kBalanced, opts};
  if (!job->build(spot, eo).ok()) return false;
  if (cu_wait(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = rounds;
  job->go(t);
  return cu_wait(*job.p, JobState::kFinished).state == JobState::kFinished;
}

NodeHeader cu_header(Solution& s, const std::string& path) {
  NodeQuery q;
  q.path = path;
  q.fields = kStrategy;
  q.with_line = false;
  const NavResult r = s.navigate(q);
  if (!r.status.ok()) std::fprintf(stderr, "  navigate %s: %s\n", path.c_str(), r.status.message.c_str());
  CHECK(r.status.ok());
  return r.node.header;
}

// Headers equal in chips; the path tokens of postflop bets are the template's (engine units), so they may differ.
int cu_compare_headers(const NodeHeader& x, const NodeHeader& y, const std::string& where) {
  int bad = 0;
  auto miss = [&](const std::string& what, const std::string& a, const std::string& b) {
    if (bad++ < 8) std::fprintf(stderr, "    %s: %s %s (unit 1) vs %s (unit 10)\n", where.c_str(), what.c_str(),
                                a.c_str(), b.c_str());
  };
  auto v = [](const I64Vec& a) {
    std::string s;
    for (const int64_t x : a) s += std::to_string(x) + " ";
    return s;
  };
  if (x.kind != y.kind || x.street != y.street || x.actor != y.actor) miss("kind / street / actor", "", "");
  if (x.pot != y.pot) miss("pot", std::to_string(x.pot), std::to_string(y.pot));
  if (x.stacks != y.stacks) miss("stacks", v(x.stacks), v(y.stacks));
  if (x.committed != y.committed) miss("committed", v(x.committed), v(y.committed));
  if (x.actions.size() != y.actions.size()) {
    miss("actions", std::to_string(x.actions.size()), std::to_string(y.actions.size()));
    return bad;
  }
  for (size_t a = 0; a < x.actions.size(); ++a) {
    const Action &p = x.actions[a], &q = y.actions[a];
    if (p.kind != q.kind || p.seat != q.seat || p.street_to != q.street_to || p.total_commit != q.total_commit ||
        p.label != q.label || p.bucket != q.bucket || std::fabs(p.pot_fraction - q.pot_fraction) > 1e-12)
      miss("action " + std::to_string(a),
           p.label + " to " + std::to_string(p.street_to) + " total " + std::to_string(p.total_commit) + " f " +
               std::to_string(p.pot_fraction),
           q.label + " to " + std::to_string(q.street_to) + " total " + std::to_string(q.total_commit) + " f " +
               std::to_string(q.pot_fraction));
  }
  return bad;
}

// Walks every postflop node below a flop node down to `depth` steps (the turn 3d, the river 4c), comparing the
// headers of the two solutions.
struct CuWalk {
  Solution *a, *b;
  int nodes = 0, bad = 0, bets = 0;
  void go(const std::string& pa, const std::string& pb, int depth, int dealt = 0) {
    const NodeHeader x = cu_header(*a, pa), y = cu_header(*b, pb);
    ++nodes;
    bad += cu_compare_headers(x, y, pa);
    if (depth == 0 || x.actions.size() != y.actions.size()) return;
    if (x.kind == NodeKind::kChance) {
      const char* card = dealt == 0 ? "/D3d" : "/D4c";
      go(pa + card, pb + card, depth - 1, dealt + 1);
      return;
    }
    if (x.kind != NodeKind::kDecision) return;
    for (size_t i = 0; i < x.actions.size(); ++i) {
      bets += x.actions[i].kind == ActionKind::kBet || x.actions[i].kind == ActionKind::kRaise;
      go(pa + "/" + x.actions[i].token, pb + "/" + y.actions[i].token, depth - 1, dealt);
    }
  }
};

fs::path cu_scratch(const std::string& name) {
  const fs::path d = fs::temp_directory_path() / "gpusolver_chip_unit_tests";
  fs::create_directories(d);
  return d / name;
}

}  // namespace

TEST(chip_unit_api_headers_match_unit_1) {
  json spot = cu_hu_spot(2000, false);
  spot["game"]["chip_unit"] = 1;
  const std::string s1 = spot.dump();
  spot["game"]["chip_unit"] = 10;
  const std::string s10 = spot.dump();
  CuJob j1, j10;
  CHECK(cu_train(j1, s1, 2));
  CHECK(cu_train(j10, s10, 2));
  if (!j1 || !j10) return;
  CuSol a(j1->solution()), b(j10->solution());
  CHECK(bool(a) && bool(b));
  if (!a || !b) return;
  // A raised pot (the SB raises to 300, the BB calls) and the limped pot, each through flop, turn and river actions.
  int nodes = 0, bad = 0, bets = 0;
  for (const std::string root : {"R300/C/DQsJh2h", "C/X/DQsJh2h"}) {
    CuWalk w{a.p, b.p};
    w.go(root, root, 7);
    nodes += w.nodes;
    bad += w.bad;
    bets += w.bets;
  }
  std::printf("  live: %d postflop headers compared (%d bet / raise actions), %d mismatches\n", nodes, bets, bad);
  CHECK(nodes > 100 && bets > 10);
  CHECK_EQ(bad, 0);

  // The chip-unit-10 blueprint saves and opens; the opened file browses the same headers.
  const fs::path file = cu_scratch("unit10.gsol");
  const auto sr = j10->save(file.string(), SaveMode::kStandard);
  if (!sr.status.ok()) std::fprintf(stderr, "  save: %s\n", sr.status.message.c_str());
  CHECK(sr.status.ok());
  Status st;
  CuSol f(solution_open(file.string(), kLoadBrowseOnly, st));
  if (!f) std::fprintf(stderr, "  open: %s\n", st.message.c_str());
  CHECK(bool(f));
  if (!f) return;
  CuWalk w{a.p, f.p};
  w.go("R300/C/DQsJh2h", "R300/C/DQsJh2h", 5);
  std::printf("  saved chip-unit-10 file: %d headers compared, %d mismatches\n", w.nodes, w.bad);
  CHECK_EQ(w.bad, 0);

  // A tree/v2 that differs from the rebuilt blueprint tree (as one saved before the chip-unit fix does:
  // engine units in its postflop records) is refused, and with chip_unit != 1 the message names the likely
  // cause. The last 4 bytes of the section are the last postflop record's last commitment.
  {
    const gs::solfile::FileInfo info =
        gs::solfile::read_container(file.string(), [](const std::string&) { return true; });
    const gs::solfile::SectionRef* tv = info.find("tree/v2");
    CHECK(tv != nullptr);
    if (!tv) return;
    std::fstream io(file, std::ios::in | std::ios::out | std::ios::binary);
    const std::streamoff at = std::streamoff(info.data_start + tv->offset + tv->length - 4);
    char c = 0;
    io.seekg(at);
    io.read(&c, 1);
    c = char(c ^ 1);
    io.seekp(at);
    io.write(&c, 1);
    io.close();
    Status bad_st;
    CuSol g(solution_open(file.string(), kLoadBrowseOnly, bad_st));
    std::printf("  altered tree/v2: %s\n", bad_st.message.c_str());
    CHECK(!g);
    CHECK(bad_st.message.find("tree/v2 differs") != std::string::npos);
    CHECK(bad_st.message.find("chip_unit 10") != std::string::npos);
  }
  std::error_code ec;
  fs::remove(file, ec);
}
