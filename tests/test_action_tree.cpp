// Action-tree tests. Expected trees / amounts in the "matches postflop-solver" tests were produced by
// running postflop-solver 9d1509f as a black box (see docs/design/m2.md, "Cross-check").
#include <map>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "test_framework.hpp"

using namespace gs;

// String equality with both values in the failure message (CHECK_EQ needs std::to_string).
#define CHECK_STR_EQ(a, b)                                                                \
  do {                                                                                    \
    const std::string gs_x_ = (a), gs_y_ = (b);                                           \
    if (gs_x_ != gs_y_)                                                                   \
      ::gs::test::report(__FILE__, __LINE__,                                              \
                         "CHECK_STR_EQ(" #a "): \"" + gs_x_ + "\" vs \"" + gs_y_ + "\""); \
  } while (0)

namespace {

TreeConfig make(Street st, int pot, int stack, std::array<const char*, 6> sizes, double add, double force,
                double merge) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse(sizes[0], sizes[1]));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse(sizes[2], sizes[3]));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse(sizes[4], sizes[5]));
  c.add_allin_threshold = add;
  c.force_allin_threshold = force;
  c.merging_threshold = merge;
  return c;
}

TreeConfig river(int pot, int stack, const char* bet, const char* raise, double add = 0, double force = 0,
                 double merge = 0) {
  return make(Street::kRiver, pot, stack, {"", "", "", "", bet, raise}, add, force, merge);
}

// Map from betting line to node id.
std::map<std::string, uint32_t> lines(const ActionTree& t) {
  std::map<std::string, uint32_t> m;
  for (uint32_t i = 0; i < t.size(); ++i) m[t.line(i)] = i;
  return m;
}

// Space-separated actions at a node, e.g. "F C R150 A200".
std::string actions(const ActionTree& t, const std::string& line) {
  const auto m = lines(t);
  auto it = m.find(line);
  if (it == m.end()) return "<missing>";
  std::string s;
  for (uint32_t c : t.children(it->second)) s += (s.empty() ? "" : " ") + to_string(t.node(c).action);
  return s;
}

// postflop-solver-comparable counts: an all-in runout chain counts as a single terminal.
struct PfsCounts {
  int decision = 0, chance = 0, terminal = 0;
};
PfsCounts pfs_counts(const ActionTree& t) {
  PfsCounts c;
  for (uint32_t i = 0; i < t.size(); ++i) {
    const TreeNode& n = t.node(i);
    if (n.kind == NodeKind::kDecision) ++c.decision;
    if (n.kind == NodeKind::kChance && !n.runout) ++c.chance;
    if (n.kind == NodeKind::kFold) ++c.terminal;
    if (n.kind == NodeKind::kShowdown && t.node(n.parent).kind == NodeKind::kDecision) ++c.terminal;
    if (n.kind == NodeKind::kChance && n.runout && t.node(n.parent).kind == NodeKind::kDecision) ++c.terminal;
  }
  return c;
}

void check_structure(const ActionTree& t) {
  CHECK(t.size() > 0);
  CHECK(t.node(0).parent == -1 && t.node(0).depth == 0);
  CHECK(t.node(0).street == t.config().initial_street);
  size_t child_refs = 0;
  for (uint32_t i = 0; i < t.size(); ++i) {
    const TreeNode& n = t.node(i);
    if (i > 0) {  // ordering (street, group, depth)
      const TreeNode& p = t.node(i - 1);
      const auto kp = std::array<int, 3>{int(p.street), node_group(p.kind), p.depth};
      const auto kn = std::array<int, 3>{int(n.street), node_group(n.kind), n.depth};
      CHECK(kp <= kn);
    }
    if (n.parent >= 0) {
      const TreeNode& p = t.node(n.parent);
      CHECK_EQ(int(n.depth), int(p.depth) + 1);
      CHECK(n.commit[0] >= p.commit[0] && n.commit[1] >= p.commit[1]);
      CHECK(int(n.street) - int(p.street) == (p.kind == NodeKind::kChance ? 1 : 0));
    }
    for (uint32_t c : t.children(i)) CHECK_EQ(t.node(c).parent, int32_t(i));
    child_refs += n.num_children;
    switch (n.kind) {
      case NodeKind::kDecision:
        CHECK(n.num_children >= 1 && n.num_children <= kMaxActions);
        break;
      case NodeKind::kChance:
        CHECK_EQ(int(n.num_children), 1);
        CHECK(n.street != Street::kRiver);
        break;
      case NodeKind::kFold:
        CHECK_EQ(int(n.num_children), 0);
        CHECK_NEAR(t.payoff(i, 0), -t.payoff(i, 1), 0);
        CHECK(t.payoff(i, n.player) < 0);
        break;
      case NodeKind::kShowdown:
        CHECK_EQ(int(n.num_children), 0);
        CHECK(n.street == Street::kRiver);
        CHECK_EQ(n.commit[0], n.commit[1]);
        break;
    }
    if (n.runout) {  // runout chance nodes: both players all-in
      CHECK_EQ(n.commit[0], t.config().effective_stack);
      CHECK_EQ(n.commit[1], t.config().effective_stack);
    }
  }
  CHECK_EQ(child_refs, t.size() - 1);
}

}  // namespace

TEST(action_tree_river_hand_checked) {
  // Pot 100, stack 200, bets 50% / 100%, raise 3x, add all-in <= 1.5 pot, force all-in at SPR <= 0.15.
  const ActionTree t(river(100, 200, "50%, 100%", "3x", 1.5, 0.15, 0.1));
  check_structure(t);
  CHECK_EQ(t.count(NodeKind::kDecision), 10);
  CHECK_EQ(t.count(NodeKind::kFold), 8);
  CHECK_EQ(t.count(NodeKind::kShowdown), 9);
  CHECK_EQ(t.count(NodeKind::kChance), 0);
  CHECK_STR_EQ(actions(t, ""), std::string("X B50 B100"));  // all-in 200 > 1.5 x 100: not added
  CHECK_STR_EQ(actions(t, "X"), std::string("X B50 B100"));
  // 3x of 50 = 150 leaves 50 behind with pot 400 after the call: SPR 0.125 <= 0.15 -> forced all-in.
  CHECK_STR_EQ(actions(t, "X B50"), std::string("F C A200"));
  CHECK_STR_EQ(actions(t, "X B100"), std::string("F C A200"));  // 3x = 300 > stack
  CHECK_STR_EQ(actions(t, "X B50 A200"), std::string("F C"));
  const auto m = lines(t);
  const uint32_t f = m.at("X B50 F"), sd = m.at("X B50 A200 C"), xx = m.at("X X");
  CHECK(t.node(f).kind == NodeKind::kFold && t.node(f).player == 0);
  CHECK_NEAR(t.payoff(f, 0), -50.0, 0);  // OOP folds: loses its half of the starting pot
  CHECK_NEAR(t.payoff(f, 1), 50.0, 0);
  CHECK(t.node(sd).kind == NodeKind::kShowdown);
  CHECK_NEAR(t.payoff(sd, 0), 250.0, 0);  // 50 + 200 each
  CHECK_NEAR(t.payoff(xx, 1), 50.0, 0);
  CHECK_EQ(t.pot(sd), 500);
  const uint32_t ff = m.at("X B50 A200 F");  // IP folds after committing 50
  CHECK_NEAR(t.payoff(ff, 0), 100.0, 0);
  CHECK_EQ(t.node(ff).commit[0], 200);
  CHECK_EQ(t.node(ff).commit[1], 50);
}

TEST(action_tree_rounding_and_min_raise) {
  // 33% of 37 = 12.21 -> 12; 50% raise over 12: 12 + 0.5 * 61 = 42.5 -> 43 (half rounds up).
  const ActionTree t(river(37, 501, "33%", "50%"));
  CHECK_STR_EQ(actions(t, "X B12"), std::string("F C R43"));
  CHECK_STR_EQ(actions(t, "X B12 R43"), std::string("F C R105"));
  // Min bet is one chip; a raise must add at least the last raise increment.
  const ActionTree u(river(37, 501, "1%", "1.01x"));
  CHECK_STR_EQ(actions(u, ""), std::string("X B1"));
  CHECK_STR_EQ(actions(u, "X B1"), std::string("F C R2"));
  CHECK_STR_EQ(actions(u, "X B1 R2"), std::string("F C R3"));
  const ActionTree v(river(100, 100000, "50%", "10%"));
  CHECK_STR_EQ(actions(v, "X B50"), std::string("F C R100"));  // 50 + 20 -> min raise to 100
  // Duplicate amounts collapse.
  const ActionTree w(river(37, 501, "10%, 11%, 12%, 30%, 33%, 100%", ""));
  CHECK_STR_EQ(actions(w, ""), std::string("X B4 B11 B12 B37"));
}

TEST(action_tree_geometric) {
  // River pot 37, stack 501. 2e: (1 + 2f)^2 = (37 + 1002) / 37 -> f = 2.15 -> 80. Raise: 2 streets again
  // (raises so far = 0), then 1 street = all-in.
  const ActionTree t(river(37, 501, "2e", "2e"));
  CHECK_STR_EQ(actions(t, ""), std::string("X B80"));
  CHECK_STR_EQ(actions(t, "X B80"), std::string("F C R208"));
  CHECK_STR_EQ(actions(t, "X B80 R208"), std::string("F C A501"));
  const ActionTree e(river(37, 501, "e", "e"));  // river default is 1 street = all-in
  CHECK_STR_EQ(actions(e, ""), std::string("X A501"));
  const ActionTree c(river(37, 501, "2e50%", ""));  // capped at 50% pot
  CHECK_STR_EQ(actions(c, ""), std::string("X B19"));
  // Cap applies even when one street is left (would otherwise be all-in).
  const ActionTree k(river(77, 1234, "2e75%, 3e, 33.3%", "3e150%, 2.25x", 1.0, 0.3, 0.05));
  CHECK_STR_EQ(actions(k, "X B26 R59 R133"), std::string("F C R299 R648"));
  // Flop "e" = 3 streets, turn 2, river 1.
  const ActionTree f(make(Street::kFlop, 100, 1000, {"e", "e", "e", "", "e", ""}, 0, 0, 0));
  CHECK_STR_EQ(actions(f, ""), std::string("X B88"));
  CHECK_STR_EQ(actions(f, "X X / X"), std::string("X B179"));
  CHECK_STR_EQ(actions(f, "X X / X X / X"), std::string("X A1000"));
}

TEST(action_tree_add_allin_threshold) {
  // Bet: all-in added iff stack <= 1.5 x pot.
  CHECK_STR_EQ(actions(ActionTree(river(100, 150, "50%", "50%", 1.5)), ""), std::string("X B50 A150"));
  CHECK_STR_EQ(actions(ActionTree(river(100, 160, "50%", "50%", 1.5)), ""), std::string("X B50"));
  // Raise facing 50 (pot after call 200): added iff stack - 50 <= 1.5 x 200.
  CHECK_STR_EQ(actions(ActionTree(river(100, 350, "50%", "10%", 1.5)), "X B50"),
               std::string("F C R100 A350"));
  CHECK_STR_EQ(actions(ActionTree(river(100, 351, "50%", "10%", 1.5)), "X B50"), std::string("F C R100"));
  // The boundary is rounded to chips: 434 behind vs 1.5 x 289 = 433.5 -> 434: added.
  CHECK_STR_EQ(actions(ActionTree(river(213, 472, "", "2.5x, 100%", 1.5)), ""), std::string("X"));
  const ActionTree r(make(Street::kRiver, 213, 472, {"", "", "", "", "38c", "2.5x, 100%"}, 1.5, 0, 0));
  CHECK_STR_EQ(actions(r, "X B38"), std::string("F C R95 R327 A472"));
  // Empty raise list still gets the added all-in.
  CHECK_STR_EQ(actions(ActionTree(river(100, 150, "50%", "", 1.5)), "X B50"), std::string("F C A150"));
  // Threshold 0 disables.
  CHECK_STR_EQ(actions(ActionTree(river(100, 150, "50%", "", 0)), "X B50"), std::string("F C"));
}

TEST(action_tree_force_allin_threshold) {
  // Pot 100, threshold 0.2: forced iff stack - amt <= round(0.2 * (100 + 2 amt)).
  // S = 201: 128 -> 73 > round(71.2) = 71 (kept); 129 -> 72 <= round(71.6) = 72 (forced).
  CHECK_STR_EQ(actions(ActionTree(river(100, 201, "127c,128c,129c,130c", "", 0, 0.2)), ""),
               std::string("X B127 B128 A201"));
  CHECK_STR_EQ(actions(ActionTree(river(100, 203, "127c,128c,129c,130c,131c", "", 0, 0.2)), ""),
               std::string("X B127 B128 B129 B130 A203"));
  // 2015 / 1578 / 0.3: 608 leaves 970 > round(969.3) -> kept.
  CHECK_STR_EQ(actions(ActionTree(river(2015, 1578, "608c", "", 0, 0.3)), ""), std::string("X B608"));
  CHECK_STR_EQ(actions(ActionTree(river(2015, 1578, "609c", "", 0, 0.3)), ""), std::string("X A1578"));
  // Bets larger than the stack become all-in.
  CHECK_STR_EQ(actions(ActionTree(river(100, 100, "100%", "")), ""), std::string("X A100"));
  CHECK_STR_EQ(actions(ActionTree(river(100, 99, "150%, a", "")), ""), std::string("X A99"));
}

TEST(action_tree_merging) {
  // Pio merging with threshold 0.1: keep 100, drop 80? (2/1.8 = 1.11 kept), 75 dropped (1.8/1.75),
  // 30 dropped (1.33/1.3).
  CHECK_STR_EQ(actions(ActionTree(river(100, 1000, "30%, 33%, 75%, 80%, 100%", "", 0, 0, 0.1)), ""),
               std::string("X B33 B80 B100"));
  // All-in is merged like any size: 100 vs all-in 105 -> keep all-in only.
  CHECK_STR_EQ(actions(ActionTree(river(100, 105, "100%", "", 1.5, 0, 0.1)), ""), std::string("X A105"));
  CHECK_STR_EQ(actions(ActionTree(river(100, 125, "100%", "", 1.5, 0, 0.1)), ""), std::string("X B100 A125"));
  // Raises use the increment over the call relative to the pot after the call; exact ties merge.
  CHECK_STR_EQ(actions(ActionTree(river(100, 10000, "50%", "50%,60%,100%,2x,2.2x,3x", 0, 0, 0.1)), "X B50"),
               std::string("F C R110 R170 R250"));
  CHECK_STR_EQ(
      actions(ActionTree(river(100, 100000, "50%", "70%,100%,105%,120%,185%,195%", 0, 0, 0.1)), "B50"),
      std::string("F C R190 R290 R440"));
}

TEST(action_tree_constant_sizes_and_raise_caps) {
  const ActionTree t(river(100, 100000, "20c", "20c2r, 3x"));
  CHECK_STR_EQ(actions(t, "X B20"), std::string("F C R40 R60"));
  CHECK_STR_EQ(actions(t, "X B20 R40"), std::string("F C R60 R120"));
  CHECK_STR_EQ(actions(t, "X B20 R40 R60"), std::string("F C R180"));  // per-size cap of 2 raises reached
  // Extension: per-street raise cap.
  TreeConfig c = river(100, 1000, "50%", "3x");
  c.max_raises[2] = 1;
  const ActionTree u(c);
  CHECK_STR_EQ(actions(u, "X B50"), std::string("F C R150"));
  CHECK_STR_EQ(actions(u, "X B50 R150"), std::string("F C"));
  c.max_raises[2] = 0;
  CHECK_STR_EQ(actions(ActionTree(c), "X B50"), std::string("F C"));
}

TEST(action_tree_streets_and_donk) {
  TreeConfig c = make(Street::kTurn, 100, 1000, {"", "", "100%", "", "100%", ""}, 0, 0, 0);
  c.donk_sizes[2] = parse_bet_sizes("25%", false);
  const ActionTree t(c);
  check_structure(t);
  // OOP called IP's turn bet: OOP's river lead uses the donk sizes.
  CHECK_STR_EQ(actions(t, "X B100 C /"), std::string("X B75"));
  CHECK_STR_EQ(actions(t, "X B100 C / X"), std::string("X B300"));
  // OOP bet and IP called, or checked through: regular sizes.
  CHECK_STR_EQ(actions(t, "B100 C /"), std::string("X B300"));
  CHECK_STR_EQ(actions(t, "X X /"), std::string("X B100"));
  const auto m = lines(t);
  const TreeNode& ch = t.node(m.at("X B100 C"));
  CHECK(ch.kind == NodeKind::kChance && ch.street == Street::kTurn && !ch.runout);
  CHECK(t.node(t.children(m.at("X B100 C"))[0]).street == Street::kRiver);
  // Counts (postflop-solver: 16 action nodes, 3 chance nodes, 17 terminals).
  const PfsCounts pc = pfs_counts(t);
  CHECK_EQ(pc.decision, 16);
  CHECK_EQ(pc.chance, 3);
  CHECK_EQ(pc.terminal, 17);
}

TEST(action_tree_allin_runouts) {
  // Flop pot 100, stack 100: any call of the shove ends in a runout chain flop chance -> turn chance ->
  // river showdown.
  const ActionTree t(make(Street::kFlop, 100, 100, {"a", "", "", "", "", ""}, 0, 0, 0));
  check_structure(t);
  const auto m = lines(t);
  const uint32_t c1 = m.at("X A100 C");
  CHECK(t.node(c1).kind == NodeKind::kChance && t.node(c1).runout && t.node(c1).street == Street::kFlop);
  const uint32_t c2 = t.children(c1)[0];
  CHECK(t.node(c2).kind == NodeKind::kChance && t.node(c2).runout && t.node(c2).street == Street::kTurn);
  const uint32_t sd = t.children(c2)[0];
  CHECK(t.node(sd).kind == NodeKind::kShowdown && t.node(sd).street == Street::kRiver);
  CHECK_NEAR(t.payoff(sd, 0), 150.0, 0);
  CHECK_STR_EQ(t.line(sd), std::string("X A100 C / /"));
  // Checked-through lines still reach the river normally (no bets available on turn/river).
  CHECK_STR_EQ(actions(t, "X X /"), std::string("X"));
  const PfsCounts pc = pfs_counts(t);  // postflop-solver: 8 action, 2 chance, 5 terminal
  CHECK_EQ(pc.decision, 8);
  CHECK_EQ(pc.chance, 2);
  CHECK_EQ(pc.terminal, 5);
  CHECK_EQ(t.count(Street::kRiver, NodeKind::kShowdown), 3);  // X X / X X / X X and two runouts
  // Turn all-in: a single turn-level runout chance node.
  const ActionTree u(make(Street::kTurn, 100, 50, {"", "", "a", "", "a", ""}, 0, 0, 0));
  const uint32_t r = lines(u).at("X A50 C");
  CHECK(u.node(r).runout && u.node(r).street == Street::kTurn);
  CHECK(u.node(u.children(r)[0]).kind == NodeKind::kShowdown);
}

TEST(action_tree_matches_postflop_solver_counts) {
  // Node counts of full trees diffed line-by-line against postflop-solver (all identical).
  struct Case {
    TreeConfig cfg;
    int decision, chance, terminal;
  };
  const Case cases[] = {
      // PLAN §3a "large" and "small" trees.
      {make(Street::kFlop, 55, 975, {"33%, 75%", "3x", "50%, 100%", "3x", "50%, 100%", "3x"}, 1.5, 0.15, 0.1),
       1176, 122, 1861},
      {make(Street::kFlop, 55, 975, {"33%", "", "75%", "3x", "75%", "3x"}, 1.5, 0.15, 0.1), 180, 24, 261},
      {make(Street::kFlop, 55, 975, {"e, 50%", "e", "e", "2.5x", "e, a", "e"}, 1.5, 0.15, 0.1), 338, 66, 409},
      {make(Street::kFlop, 200, 150, {"33%, 75%", "3x", "50%, 100%", "3x", "50%, 100%", "3x"}, 1.5, 0.15,
            0.1),
       32, 6, 37},
      {make(Street::kTurn, 40, 400, {"", "", "10c, 20c", "10c3r, 20c3r", "20c, 40c", "20c4r"}, 0, 0, 0), 668,
       29, 1217},
  };
  for (const Case& cs : cases) {
    const ActionTree t(cs.cfg);
    check_structure(t);
    const PfsCounts pc = pfs_counts(t);
    CHECK_EQ(pc.decision, cs.decision);
    CHECK_EQ(pc.chance, cs.chance);
    CHECK_EQ(pc.terminal, cs.terminal);
  }
  // Donk sizes on both later streets.
  TreeConfig d =
      make(Street::kFlop, 100, 900, {"50%", "3x", "60%, e, a", "2.5x", "60%, e, a", "2.5x"}, 1.5, 0.15, 0.1);
  d.donk_sizes[1] = parse_bet_sizes("50%", false);
  d.donk_sizes[2] = parse_bet_sizes("33%, a", false);
  const PfsCounts pd = pfs_counts(ActionTree(d));
  CHECK_EQ(pd.decision, 359);
  CHECK_EQ(pd.chance, 47);
  CHECK_EQ(pd.terminal, 527);
}

TEST(action_tree_large_template_breakdown) {
  const ActionTree t(
      make(Street::kFlop, 55, 975, {"33%, 75%", "3x", "50%, 100%", "3x", "50%, 100%", "3x"}, 1.5, 0.15, 0.1));
  CHECK_EQ(int(t.size()), 3231);
  CHECK_EQ(t.count(Street::kFlop, NodeKind::kDecision), 20);
  CHECK_EQ(t.count(Street::kTurn, NodeKind::kDecision), 186);
  CHECK_EQ(t.count(Street::kRiver, NodeKind::kDecision), 970);
  CHECK_EQ(t.count(Street::kRiver, NodeKind::kFold), 756);
  CHECK_EQ(t.count(Street::kRiver, NodeKind::kShowdown), 931);
  CHECK_EQ(t.max_depth(), 14);
}

TEST(action_tree_bet_amounts_helper) {
  TreeConfig c = river(100, 1000, "", "");
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  // Facing 50 with pot 100 at the street start: 50% -> 50 + 0.5 * 200 = 150, 3x -> 150 (duplicate), a.
  const auto v = bet_amounts(c, Street::kRiver, 100, 1000, 50, 50, 0, parse_bet_sizes("50%, 3x, a", true));
  CHECK_EQ(v.size(), 2u);
  CHECK_EQ(v[0], 150);
  CHECK_EQ(v[1], 1000);
  // Opening bet: 33% of 100 -> 33; 'x' sizes are ignored when not facing a bet.
  const auto w = bet_amounts(c, Street::kRiver, 100, 1000, 0, 0, 0, parse_bet_sizes("33%, 3x", true));
  CHECK_EQ(w.size(), 1u);
  CHECK_EQ(w[0], 33);
}

TEST(action_tree_rejects_bad_config) {
  TreeConfig c;
  bool threw = false;
  try {
    ActionTree t(c);  // pot and stack are 0
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}
