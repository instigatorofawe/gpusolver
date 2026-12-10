// MC14: the N-seat postflop tree builder (src/spot/multiway_tree.hpp; docs/design/mc14.md §2). Heads-up
// configurations build the exact engine's ActionTree node for node; three-way trees follow the rules of the
// header (effective all-ins, side pots, folds that do not end the hand, the reopening rule, runouts).
#include <algorithm>
#include <bit>
#include <cstdio>
#include <memory>
#include <random>
#include <set>
#include <string>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/tree_config.hpp"
#include "spot/multiway_tree.hpp"
#include "test_framework.hpp"

using gs::spot::MultiwayConfig;
using gs::spot::MultiwayTree;
using gs::spot::MwNode;

namespace {

// Node-for-node equality of two trees (ids, kinds, streets, players, actions, commitments, children, folds).
bool same_tree(const MultiwayTree& a, const MultiwayTree& b, int players, std::string* why) {
  if (a.size() != b.size()) {
    *why = "sizes " + std::to_string(a.size()) + " vs " + std::to_string(b.size());
    return false;
  }
  for (uint32_t i = 0; i < a.size(); ++i) {
    const MwNode &x = a.node(i), &y = b.node(i);
    bool ok = x.kind == y.kind && x.street == y.street && x.player == y.player && x.num_children == y.num_children &&
              x.depth == y.depth && x.runout == y.runout && x.parent == y.parent && x.action == y.action &&
              x.folded == y.folded;
    for (int p = 0; p < players; ++p) ok = ok && x.commit[size_t(p)] == y.commit[size_t(p)];
    const auto cx = a.children(i), cy = b.children(i);
    ok = ok && std::equal(cx.begin(), cx.end(), cy.begin(), cy.end());
    if (!ok) {
      *why = "node " + std::to_string(i) + " (" + a.line(i) + " vs " + b.line(i) + ")";
      return false;
    }
  }
  return true;
}

gs::TreeConfig config_b(int32_t pot, int32_t stack) {
  gs::TreeConfig tc;
  tc.starting_pot = pot;
  tc.effective_stack = stack;
  tc.sizes[0][0] = tc.sizes[0][1] = gs::BetSizeOptions::parse("33%, 75%", "3x");
  for (int s = 1; s < 3; ++s) tc.sizes[s][0] = tc.sizes[s][1] = gs::BetSizeOptions::parse("50%, 100%", "3x");
  tc.add_allin_threshold = 0;
  tc.force_allin_threshold = 0;
  tc.merging_threshold = 0;
  tc.max_raises = {2, 2, 2};
  tc.pio.allin_threshold = 0.67;
  tc.pio.add_allin = {{{true, true}, {true, true}, {true, true}}};
  tc.pio.cap_allin = true;
  return tc;
}

// The coarse three-way tree of preflop_scope.md §2.5: one bet size (50% pot), raises all-in only.
MultiwayConfig coarse3(int32_t pot, std::array<int32_t, 3> stacks) {
  MultiwayConfig c;
  c.players = 3;
  c.starting_pot = pot;
  for (int p = 0; p < 3; ++p) c.stack[size_t(p)] = stacks[size_t(p)];
  for (int s = 0; s < 3; ++s)
    for (int p = 0; p < 3; ++p) c.sizes[size_t(s)][size_t(p)] = gs::BetSizeOptions::parse("50%", "a");
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

}  // namespace

// The amounts function on heads-up quantities is gs::bet_amounts, on random inputs and size lists.
TEST(mc14_multiway_bet_amounts_equal_heads_up) {
  std::mt19937_64 rng(7);
  const std::vector<std::string> bets = {"33%", "50%, 100%", "e, a", "25%, 75%, 150%", "2e", "120c", "e80%"};
  const std::vector<std::string> raises = {"3x", "2.5x, a", "60%", "50c2r", "e"};
  int checked = 0;
  for (int k = 0; k < 4000; ++k) {
    gs::TreeConfig tc;
    tc.starting_pot = int32_t(10 + rng() % 400);
    tc.effective_stack = int32_t(20 + rng() % 3000);
    tc.add_allin_threshold = (rng() % 2) ? 1.5 : 0;
    tc.force_allin_threshold = (rng() % 2) ? 0.15 : 0;
    tc.merging_threshold = (rng() % 2) ? 0.1 : 0;
    if (rng() % 2) tc.pio.allin_threshold = 0.5 + 0.1 * double(rng() % 5);
    tc.pio.add_allin[0][0] = rng() % 2;
    tc.pio.min_bet = (rng() % 3 == 0) ? int32_t(rng() % 20) : 0;
    MultiwayConfig mc = MultiwayConfig::from_tree_config(tc);
    const int32_t stack = int32_t(1 + rng() % uint64_t(tc.effective_stack));
    const int32_t pot_start = tc.starting_pot + 2 * (tc.effective_stack - stack);
    const bool raise = rng() % 2;
    const int32_t prev = raise ? int32_t(1 + rng() % uint64_t(stack)) : 0;
    const int32_t last_raise = raise ? int32_t(1 + rng() % uint64_t(prev)) : 0;
    const int nr = raise ? int(rng() % 3) : 0;
    const auto sizes = gs::parse_bet_sizes(raise ? raises[rng() % raises.size()] : bets[rng() % bets.size()], raise);
    const gs::Street st = gs::Street(rng() % 3);
    const auto want = gs::bet_amounts(tc, st, pot_start, stack, prev, last_raise, nr, sizes, 0);
    const auto got = gs::spot::multiway_bet_amounts(mc, st, pot_start, stack, tc.effective_stack - stack,
                                                    tc.effective_stack, prev, last_raise, nr, sizes, 0);
    CHECK(want == got);
    ++checked;
  }
  CHECK(checked == 4000);
}

// The 2-player special case: config B (MC10's heads-up blueprint tree) and random heads-up configurations build the
// ActionTree node for node.
TEST(mc14_multiway_tree_heads_up_equals_action_tree) {
  std::string why;
  for (auto [pot, stack] : std::vector<std::pair<int32_t, int32_t>>{{200, 9900}, {600, 9700}, {2400, 8800}, {5280, 7360}, {550, 9750}}) {
    const gs::TreeConfig tc = config_b(pot, stack);
    const gs::ActionTree at(tc);
    const MultiwayTree mine(MultiwayConfig::from_tree_config(tc));
    const bool ok = same_tree(mine, MultiwayTree::from_action_tree(at), 2, &why);
    if (!ok) std::printf("  config B pot %d stack %d: %s\n", pot, stack, why.c_str());
    CHECK(ok);
  }
  std::mt19937_64 rng(11);
  const std::vector<std::string> bets = {"", "33%", "50%, 100%", "e, a", "25%, 75%", "2e", "120c", "60%"};
  const std::vector<std::string> raises = {"", "3x", "2.5x, a", "60%", "50c2r", "e"};
  int built = 0;
  for (int k = 0; k < 300; ++k) {
    gs::TreeConfig tc;
    tc.initial_street = gs::Street(rng() % 3);
    tc.starting_pot = int32_t(20 + rng() % 300);
    tc.effective_stack = int32_t(50 + rng() % 2000);
    for (int s = 0; s < 3; ++s)
      for (int p = 0; p < 2; ++p) {
        tc.sizes[s][p].bet = gs::parse_bet_sizes(bets[rng() % bets.size()], false);
        tc.sizes[s][p].raise = gs::parse_bet_sizes(raises[rng() % raises.size()], true);
      }
    if (rng() % 3 == 0) tc.donk_sizes[1] = gs::parse_bet_sizes("25%", false);
    if (rng() % 3 == 0) tc.donk_sizes[2] = std::vector<gs::BetSize>{};
    tc.add_allin_threshold = (rng() % 2) ? 1.5 : 0;
    tc.force_allin_threshold = (rng() % 2) ? 0.15 : 0;
    tc.merging_threshold = (rng() % 2) ? 0.1 : 0;
    const int cap = int(rng() % 4) - 1;
    tc.max_raises = {cap, cap, cap};
    tc.pio.cap_allin = cap >= 0 && rng() % 2;
    if (rng() % 2) tc.pio.allin_threshold = 0.67;
    for (int s = 0; s < 3; ++s)
      for (int p = 0; p < 2; ++p) tc.pio.add_allin[s][p] = rng() % 2;
    if (rng() % 4 == 0) tc.pio.min_bet = int32_t(1 + rng() % 10);
    std::unique_ptr<gs::ActionTree> at;
    try {
      at = std::make_unique<gs::ActionTree>(tc);
    } catch (const std::invalid_argument&) {
      bool threw = false;  // the builder refuses the same configurations (no legal action, too many actions)
      try {
        MultiwayTree t(MultiwayConfig::from_tree_config(tc));
      } catch (const std::invalid_argument&) {
        threw = true;
      }
      CHECK(threw);
      continue;
    }
    if (at->size() > 200000) continue;
    const MultiwayTree mine(MultiwayConfig::from_tree_config(tc));
    const bool ok = same_tree(mine, MultiwayTree::from_action_tree(*at), 2, &why);
    if (!ok) std::printf("  random config %d: %s\n", k, why.c_str());
    CHECK(ok);
    const auto cnt = gs::spot::count_multiway_nodes(MultiwayConfig::from_tree_config(tc), 1 << 30);
    CHECK(cnt.nodes == int64_t(mine.size()));
    ++built;
  }
  CHECK(built > 150);
}

// Three-way invariants on the coarse tree with equal and unequal stacks: every decision belongs to a live player
// with chips who still has to act, every action sequence closes properly, commitments never pass a stack, a fold
// that leaves two players does not end the hand, all-ins run out to river showdowns.
TEST(mc14_multiway_tree_three_way_invariants) {
  for (auto stacks : std::vector<std::array<int32_t, 3>>{{9750, 9750, 9750}, {1000, 9750, 9750}, {9750, 400, 3000}}) {
    const MultiwayConfig c = coarse3(750, stacks);
    const MultiwayTree t(c);
    CHECK(t.node(0).kind == gs::NodeKind::kDecision && t.node(0).player == 0);
    int folds_continuing = 0, showdowns = 0, runouts = 0;
    for (uint32_t i = 0; i < t.size(); ++i) {
      const MwNode& n = t.node(i);
      for (int p = 0; p < 3; ++p) CHECK(n.commit[size_t(p)] <= stacks[size_t(p)]);
      if (i > 0) CHECK((t.node(uint32_t(n.parent)).folded & ~n.folded) == 0);  // folds are never undone
      if (n.kind == gs::NodeKind::kDecision) {
        CHECK(!((n.folded >> n.player) & 1));
        CHECK(n.commit[n.player] < stacks[n.player]);  // an all-in player never acts
        CHECK(std::popcount(t.live(i)) >= 2);
        if (n.action.kind == gs::ActionKind::kFold) ++folds_continuing;
      }
      if (n.kind == gs::NodeKind::kFold) CHECK(std::popcount(t.live(i)) == 1);
      if (n.kind == gs::NodeKind::kShowdown) {
        ++showdowns;
        CHECK(n.street == gs::Street::kRiver);
        CHECK(std::popcount(t.live(i)) >= 2);
      }
      if (n.kind == gs::NodeKind::kChance && n.runout) ++runouts;
      // At a terminal or a chance node every live player with chips has matched the largest street commitment.
      if (n.kind == gs::NodeKind::kShowdown || n.kind == gs::NodeKind::kChance) {
        const auto sc = t.street_commit(i);
        int32_t mx = 0;
        for (int p = 0; p < 3; ++p) mx = std::max(mx, sc[size_t(p)]);
        for (int p = 0; p < 3; ++p)
          if (!((n.folded >> p) & 1) && n.commit[size_t(p)] < stacks[size_t(p)] && !n.runout) CHECK(sc[size_t(p)] == mx);
      }
    }
    CHECK(folds_continuing > 0);
    CHECK(showdowns > 0);
    CHECK(runouts > 0);
    const auto d = t.decisions();
    std::printf("  coarse 3-way, stacks %d/%d/%d: %zu nodes, decisions %lld/%lld/%lld, actions %lld\n", stacks[0],
                stacks[1], stacks[2], t.size(), (long long)d[0], (long long)d[1], (long long)d[2],
                (long long)(t.actions()[0] + t.actions()[1] + t.actions()[2]));
  }
}

// Hand-checked lines of a small three-way river tree (pot 300, stacks 1000 / 150 / 1000, bet 50%, raise all-in).
TEST(mc14_multiway_tree_three_way_lines) {
  MultiwayConfig c = coarse3(300, {1000, 150, 1000});
  c.initial_street = gs::Street::kRiver;
  const MultiwayTree t(c);
  std::set<std::string> lines;
  for (uint32_t i = 0; i < t.size(); ++i)
    if (t.is_terminal(i)) lines.insert(t.line(i));
  auto has = [&](const std::string& l) {
    const bool ok = lines.count(l) > 0;
    if (!ok) std::printf("  missing line: %s\n", l.c_str());
    return ok;
  };
  // Checks around; a 50% pot bet (150) is the short stack's all-in, so it calls all-in; the last player may
  // raise all-in (effective 1000, the first player covers) and the first may call or fold.
  CHECK(has("X X X"));
  CHECK(has("B150 C C"));
  CHECK(has("B150 F F"));
  CHECK(has("B150 C A1000 C"));
  CHECK(has("B150 C A1000 F"));
  CHECK(has("X X B150 F F"));
  // The short stack bets all-in: 150 is its whole stack (A150); the third player's raise is a full raise.
  CHECK(has("X A150 C C"));
  CHECK(has("X A150 A1000 C"));  // the short stack is all-in: only the first player answers the raise
  CHECK(has("X A150 A1000 F"));
  // After the short stack's all-in is called by one player and the other folds: the showdown ends the river.
  CHECK(has("X A150 F C"));
  // Nobody acts after the only other player with chips folds when a third is all-in.
  for (const std::string& l : lines) CHECK(l.find("F F F") == std::string::npos);
}

// Review nit: uncalled chips. River, stacks 1000 / 1000 / 100, pot 800: the first player bets 400 (capped at the
// second's stack), the second folds, the short stack calls all-in for 100: 300 of the bet are uncalled (settle_pots
// returns them), so the contested pot is 800 + 100 + 100 + 0 = 1000. Nothing is uncalled while a player who could
// match the bet is live, nor at fold terminals (the heads-up convention), nor anywhere heads-up.
TEST(mc14_multiway_tree_uncalled) {
  MultiwayConfig c = coarse3(800, {1000, 1000, 100});
  c.initial_street = gs::Street::kRiver;
  const MultiwayTree t(c);
  int found = 0;
  for (uint32_t i = 0; i < t.size(); ++i) {
    const std::string l = t.line(i);
    if (l == "B400 F C") {
      ++found;
      CHECK(t.node(i).kind == gs::NodeKind::kShowdown);
      CHECK(t.pot(i) == 1300 && t.uncalled(i) == 300);
    } else if (l == "B400 F") {  // the short stack to act: it can match 100 of the 400 at most
      ++found;
      CHECK(t.node(i).kind == gs::NodeKind::kDecision && t.uncalled(i) == 300);
    } else if (l == "B400 C C" || l == "B400" || l == "B400 F F" || l == "X X X") {
      ++found;
      CHECK(t.uncalled(i) == 0);
    }
  }
  CHECK(found == 6);
  MultiwayConfig h = coarse3(800, {1000, 1000, 0});
  h.players = 2;
  const MultiwayTree hu(h);
  for (uint32_t i = 0; i < hu.size(); ++i) CHECK(hu.uncalled(i) == 0);
}

// PL3: pot-limit in the N-seat builder. Heads-up it builds the pot-limit ActionTree node for node, and its amounts
// function equals gs::bet_amounts under pot-limit on random inputs.
TEST(pl3_multiway_pot_limit_heads_up_equals_action_tree) {
  std::mt19937_64 rng(23);
  const std::vector<std::string> bets = {"", "33%", "50%, pot", "e, a", "25%, 150%", "2e", "120c", "max"};
  const std::vector<std::string> raises = {"", "3x", "2.5x, a", "pot", "50c2r", "e", "200%, max"};
  for (int k = 0; k < 3000; ++k) {
    gs::TreeConfig tc;
    tc.limit = gs::BetLimit::kPotLimit;
    tc.starting_pot = int32_t(10 + rng() % 400);
    tc.effective_stack = int32_t(20 + rng() % 3000);
    tc.add_allin_threshold = (rng() % 2) ? 1.5 : 0;
    tc.force_allin_threshold = (rng() % 2) ? 0.15 : 0;
    tc.merging_threshold = (rng() % 2) ? 0.1 : 0;
    if (rng() % 2) tc.pio.allin_threshold = 0.5 + 0.1 * double(rng() % 5);
    tc.pio.add_allin[0][0] = rng() % 2;
    MultiwayConfig mc = MultiwayConfig::from_tree_config(tc);
    CHECK(mc.limit == gs::BetLimit::kPotLimit);
    const int32_t stack = int32_t(1 + rng() % uint64_t(tc.effective_stack));
    const int32_t pot_start = tc.starting_pot + 2 * (tc.effective_stack - stack);
    const bool raise = rng() % 2;
    const int32_t prev = raise ? int32_t(1 + rng() % uint64_t(stack)) : 0;
    const int32_t last_raise = raise ? int32_t(1 + rng() % uint64_t(prev)) : 0;
    const int nr = raise ? int(rng() % 3) : 0;
    const auto sizes = gs::parse_bet_sizes(raise ? raises[rng() % raises.size()] : bets[rng() % bets.size()], raise);
    const gs::Street st = gs::Street(rng() % 3);
    const auto want = gs::bet_amounts(tc, st, pot_start, stack, prev, last_raise, nr, sizes, 0);
    const auto got = gs::spot::multiway_bet_amounts(mc, st, pot_start, stack, tc.effective_stack - stack,
                                                    tc.effective_stack, prev, last_raise, nr, sizes, 0);
    CHECK(want == got);
    for (int32_t a : got) CHECK(a <= gs::max_bet_to(gs::BetLimit::kPotLimit, pot_start, stack, prev));
  }
  std::string why;
  int built = 0;
  for (int k = 0; k < 300; ++k) {
    gs::TreeConfig tc;
    tc.limit = gs::BetLimit::kPotLimit;
    tc.initial_street = gs::Street(rng() % 3);
    tc.starting_pot = int32_t(20 + rng() % 300);
    tc.effective_stack = int32_t(50 + rng() % 2000);
    for (int s = 0; s < 3; ++s)
      for (int p = 0; p < 2; ++p) {
        tc.sizes[s][p].bet = gs::parse_bet_sizes(bets[rng() % bets.size()], false);
        tc.sizes[s][p].raise = gs::parse_bet_sizes(raises[rng() % raises.size()], true);
      }
    tc.add_allin_threshold = (rng() % 2) ? 1.5 : 0;
    tc.force_allin_threshold = (rng() % 2) ? 0.15 : 0;
    tc.merging_threshold = (rng() % 2) ? 0.1 : 0;
    const int cap = int(rng() % 4) - 1;
    tc.max_raises = {cap, cap, cap};
    tc.pio.cap_allin = cap >= 0 && rng() % 2;
    for (int s = 0; s < 3; ++s)
      for (int p = 0; p < 2; ++p) tc.pio.add_allin[s][p] = rng() % 2;
    try {
      if (gs::count_tree_nodes(tc, 200000).exceeded) continue;
    } catch (const std::invalid_argument&) {
    }
    std::unique_ptr<gs::ActionTree> at;
    try {
      at = std::make_unique<gs::ActionTree>(tc);
    } catch (const std::invalid_argument&) {
      bool threw = false;
      try {
        MultiwayTree t(MultiwayConfig::from_tree_config(tc));
      } catch (const std::invalid_argument&) {
        threw = true;
      }
      CHECK(threw);
      continue;
    }
    const MultiwayTree mine(MultiwayConfig::from_tree_config(tc));
    const bool ok = same_tree(mine, MultiwayTree::from_action_tree(*at), 2, &why);
    if (!ok) std::printf("  pot-limit config %d: %s\n", k, why.c_str());
    CHECK(ok);
    ++built;
  }
  CHECK(built > 150);
}

namespace {
std::string mw_actions(const MultiwayTree& t, const std::string& line) {
  for (uint32_t i = 0; i < t.size(); ++i) {
    if (t.line(i) != line) continue;
    std::string s;
    for (uint32_t c : t.children(i)) s += (s.empty() ? "" : " ") + gs::to_string(t.node(c).action);
    return s;
  }
  return "<missing>";
}
}  // namespace

// Three-way pot-limit, by hand (river, pot 300, deep stacks, pot bets and pot raises): the maximum is the largest
// street bet plus the pot after calling it, every chip on the table counted (folded players' bets included).
TEST(pl3_multiway_three_way_pot_limit) {
  MultiwayConfig c = coarse3(300, {5000, 5000, 5000});
  c.initial_street = gs::Street::kRiver;
  c.limit = gs::BetLimit::kPotLimit;
  for (int s = 0; s < 3; ++s)
    for (int p = 0; p < 3; ++p) c.sizes[size_t(s)][size_t(p)] = gs::BetSizeOptions::parse("pot", "pot, max");
  const MultiwayTree t(c);
  for (const char* l : {"", "B300", "B300 C", "B300 F", "B300 R1200", "B300 R1200 R4200"})
    std::printf("  [%s] %s\n", l, mw_actions(t, l).c_str());
  CHECK(mw_actions(t, "") == "X B300");
  CHECK(mw_actions(t, "B300") == "F C R1200");              // 300 + (600 + 300)
  CHECK(mw_actions(t, "B300 C") == "F C R1500");            // 300 + (900 + 300)
  CHECK(mw_actions(t, "B300 F") == "F C R1200");            // the folded player's chips stay in: 300 + (600 + 300)
  CHECK(mw_actions(t, "B300 R1200") == "F C R4200");        // 1200 + (1800 + 1200)
  CHECK(mw_actions(t, "B300 R1200 R4200") == "F C A5000");  // 4200 + (6000 + 3900) > 5000: the all-in
  // Every bet of random three-way pot-limit trees is at most the maximum.
  std::mt19937_64 rng(29);
  const std::vector<std::string> lists = {"33%", "pot", "50%, max", "e", "a", "150%, 2e"};
  int checked = 0;
  for (int k = 0; k < 40; ++k) {
    MultiwayConfig r = coarse3(int32_t(50 + rng() % 500), {int32_t(100 + rng() % 4000), int32_t(100 + rng() % 4000),
                                                           int32_t(100 + rng() % 4000)});
    r.initial_street = gs::Street(1 + rng() % 2);
    r.limit = gs::BetLimit::kPotLimit;
    r.max_raises = {2, 2, 2};
    r.cap_allin = rng() % 2;
    r.add_allin_threshold = (rng() % 2) ? 1.5 : 0;
    r.force_allin_threshold = (rng() % 2) ? 0.15 : 0;
    for (int s = 0; s < 3; ++s)
      for (int p = 0; p < 3; ++p)
        r.sizes[size_t(s)][size_t(p)] =
            gs::BetSizeOptions::parse(lists[rng() % lists.size()], lists[rng() % lists.size()]);
    if (gs::spot::count_multiway_nodes(r, 300000).exceeded) continue;
    const MultiwayTree m(r);
    for (uint32_t i = 0; i < m.size(); ++i) {
      if (m.node(i).kind != gs::NodeKind::kDecision) continue;
      const auto sc = m.street_commit(i);
      int32_t mb = 0;
      for (int p = 0; p < 3; ++p) mb = std::max(mb, sc[size_t(p)]);
      const int64_t base = m.pot(i) - sc[m.node(i).player] - mb;
      for (uint32_t ch : m.children(i)) {
        const gs::Action& a = m.node(ch).action;
        if (a.kind != gs::ActionKind::kBet && a.kind != gs::ActionKind::kRaise && a.kind != gs::ActionKind::kAllIn)
          continue;
        const bool ok = a.amount <= base + 3 * int64_t(mb);
        if (!ok) std::printf("  3-way config %d: %s above %lld\n", k, m.line(ch).c_str(), (long long)(base + 3 * mb));
        CHECK(ok);
      }
    }
    ++checked;
  }
  CHECK(checked > 20);
}
