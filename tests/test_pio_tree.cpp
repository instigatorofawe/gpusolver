// E4b: PioSOLVER global tree options in TreeConfig / ActionTree (docs/design/spot_adapter.md §5).
//  * tree_pio_defaults_bit_identical: with the options at their defaults, trees are bit for bit the ones
//  built
//    before E4b (FNV-1a over every TreeNode field and the child list; hashes recorded on gui/w0-contracts).
//  * the other tests check each option against hand-built trees (golden node counts and action lists).
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "test_framework.hpp"

using namespace gs;

#define CHECK_STR_EQ(a, b)                                                                \
  do {                                                                                    \
    const std::string gs_x_ = (a), gs_y_ = (b);                                           \
    if (gs_x_ != gs_y_)                                                                   \
      ::gs::test::report(__FILE__, __LINE__,                                              \
                         "CHECK_STR_EQ(" #a "): \"" + gs_x_ + "\" vs \"" + gs_y_ + "\""); \
  } while (0)

namespace {

uint64_t tree_hash(const ActionTree& t) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t v) {
    for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xff)) * 1099511628211ull;
  };
  mix(t.size());
  for (const TreeNode& n : t.nodes()) {
    mix(uint64_t(n.kind));
    mix(uint64_t(n.street));
    mix(n.player);
    mix(n.num_children);
    mix(n.depth);
    mix(n.runout);
    mix(uint64_t(int64_t(n.parent)));
    mix(n.first_child);
    mix(uint64_t(n.action.kind));
    mix(uint64_t(int64_t(n.action.amount)));
    mix(uint64_t(int64_t(n.commit[0])));
    mix(uint64_t(int64_t(n.commit[1])));
  }
  for (uint32_t c : t.child_ids()) mix(c);
  return h;
}

TreeConfig cfg3(Street st, int pot, int stack, std::array<const char*, 6> s, double add = 1.5,
                double force = 0.15, double merge = 0.1) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse(s[0], s[1]));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse(s[2], s[3]));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse(s[4], s[5]));
  c.add_allin_threshold = add;
  c.force_allin_threshold = force;
  c.merging_threshold = merge;
  return c;
}

// Trees covering every pre-E4b builder path: S3 / S4 (bench), donk sizes, raise caps, per-size raise caps,
// geometric sizes, constants, all-in runouts, turn and river roots, no thresholds.
std::vector<TreeConfig> legacy_configs() {
  std::vector<TreeConfig> v;
  v.push_back(cfg3(Street::kFlop, 55, 975, {"33%", "", "75%", "3x", "75%", "3x"}));                     // S3
  v.push_back(cfg3(Street::kFlop, 55, 975, {"33%, 75%", "3x", "50%, 100%", "3x", "50%, 100%", "3x"}));  // S4
  {
    TreeConfig c =
        cfg3(Street::kFlop, 60, 300, {"25%, e", "2.5x, a", "50%", "60%", "e, 100%", "3x"}, 0.5, 0.2, 0);
    c.donk_sizes[1] = parse_bet_sizes("30%", false);
    c.donk_sizes[2] = parse_bet_sizes("", false);
    c.max_raises = {2, 1, -1};
    v.push_back(c);
  }
  v.push_back(cfg3(Street::kTurn, 100, 400, {"", "", "40c, 2e", "20c3r, 3x", "e50%", "30c2r, a"}, 0, 0, 0));
  v.push_back(cfg3(Street::kRiver, 200, 1000, {"", "", "", "", "33%, 67%, 150%", "2x, 4x"}, 2.0, 0.1, 0.25));
  {
    TreeConfig c = cfg3(Street::kFlop, 10, 95, {"50%", "2x", "70%", "2x", "100%", "2x"}, 0, 0, 0);
    c.sizes[0][1] = BetSizeOptions::parse("33%, 120%", "a");  // asymmetric sizes
    v.push_back(c);
  }
  return v;
}

std::map<std::string, uint32_t> lines(const ActionTree& t) {
  std::map<std::string, uint32_t> m;
  for (uint32_t i = 0; i < t.size(); ++i) m[t.line(i)] = i;
  return m;
}

std::string actions(const ActionTree& t, const std::string& line) {
  const auto m = lines(t);
  auto it = m.find(line);
  if (it == m.end()) return "<missing>";
  std::string s;
  for (uint32_t c : t.children(it->second)) s += (s.empty() ? "" : " ") + to_string(t.node(c).action);
  return s;
}

TreeConfig river(int pot, int stack, const char* bet, const char* raise) {
  return cfg3(Street::kRiver, pot, stack, {"", "", "", "", bet, raise}, 0, 0, 0);
}

}  // namespace

TEST(tree_pio_defaults_bit_identical) {
  // Recorded with this test on gui/w0-contracts (bc40ca5), before E4b touched the builder.
  const uint64_t expected[] = {0x585dfcafaad21f84ull, 0x0805976997e9849full, 0x32e91f78f5edc50aull,
                               0x318daf64dabca096ull, 0x5961cad77cccf64eull, 0xa0984b0b1da3de2dull};
  const auto cfgs = legacy_configs();
  for (size_t i = 0; i < cfgs.size(); ++i) {
    const ActionTree t(cfgs[i]);
    const uint64_t h = tree_hash(t);
    if (h != expected[i]) {
      char buf[64];
      std::snprintf(buf, sizeof buf, "config %zu: 0x%016llxull", i, (unsigned long long)h);
      ::gs::test::report(__FILE__, __LINE__, buf);
    }
  }
}

TEST(tree_count_nodes_matches_builder) {
  // count_tree_nodes (the counting pass check_spot uses) visits exactly the nodes ActionTree builds.
  auto cfgs = legacy_configs();
  TreeConfig p = cfg3(Street::kFlop, 100, 1000, {"33%, 75%", "3x", "50%", "2.5x", "75%", "3x"}, 0, 0, 0);
  p.pio.allin_threshold = 0.6;
  p.pio.add_allin = {{{true, true}, {true, false}, {false, true}}};
  p.pio.dont_3bet = {true, false, true};
  p.pio.min_bet = 7;
  p.pio.after_raise = BetSizeOptions::parse("50%", "3x");
  p.max_raises = {2, 1, -1};
  cfgs.push_back(p);
  for (const TreeConfig& c : cfgs) {
    const ActionTree t(c);
    const TreeCount n = count_tree_nodes(c, 1'000'000);
    CHECK(!n.exceeded);
    CHECK_EQ(n.nodes, int64_t(t.size()));
    for (int s = 0; s < kNumStreets; ++s)
      CHECK_EQ(n.decisions[s], int64_t(t.count(Street(s), NodeKind::kDecision)));
    const TreeCount cut = count_tree_nodes(c, int64_t(t.size()) - 1);
    CHECK(cut.exceeded);
    CHECK_EQ(cut.nodes, int64_t(t.size()));
    CHECK(!count_tree_nodes(c, int64_t(t.size())).exceeded);
  }
  // Builder errors are thrown by the counting pass too.
  TreeConfig bad =
      river(100, 1000, "10%,20%,30%,40%,50%,60%,70%,80%,90%,100%,110%,120%,130%,140%,150%,160%", "");
  bool threw = false;
  try {
    count_tree_nodes(bad, 1'000'000);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(tree_pio_allin_threshold) {
  TreeConfig c = river(100, 200, "50%, 100%", "3x");
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B50 B100");
  c.pio.allin_threshold = 0.4;  // more than 80 chips in -> all-in
  const ActionTree t(c);
  CHECK_STR_EQ(actions(t, ""), "X B50 A200");
  CHECK_STR_EQ(actions(t, "B50"), "F C A200");  // 3x = 150 > 80
  c.pio.allin_threshold = 0.5;                  // exactly 100 is not "more than"
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B50 B100");

  // Counts chips put in on earlier streets: flop B100 C, turn pot 300, 100% = 300 -> 400 of 1000 in.
  TreeConfig f = cfg3(Street::kFlop, 100, 1000, {"100%", "", "100%", "", "", ""}, 0, 0, 0);
  CHECK_STR_EQ(actions(ActionTree(f), "X B100 C /"), "X B300");
  f.pio.allin_threshold = 0.35;
  CHECK_STR_EQ(actions(ActionTree(f), "X B100 C /"), "X A900");
  f.pio.allin_threshold = 0.45;
  CHECK_STR_EQ(actions(ActionTree(f), "X B100 C /"), "X B300");
}

TEST(tree_pio_add_allin) {
  TreeConfig c = river(100, 1000, "50%", "");
  c.pio.add_allin[2][0] = true;  // OOP only
  ActionTree t(c);
  CHECK_STR_EQ(actions(t, ""), "X B50 A1000");
  CHECK_STR_EQ(actions(t, "X"), "X B50");
  CHECK_STR_EQ(actions(t, "B50"), "F C");  // IP has no raise sizes, and the option is OOP's
  c.pio.add_allin[2][1] = true;
  CHECK_STR_EQ(actions(ActionTree(c), "B50"), "F C");  // no raise size -> no all-in raise
  c.pio.add_allin_max_pot = 5.0;                       // 1000 over the call is not < 5 x 100
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B50");
  c.pio.add_allin_max_pot = 10.01;
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B50 A1000");
  c.pio.add_allin_max_pot = 10.0;  // strictly less than
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B50");
  // Facing a bet: increment over the call vs the pot after the call.
  TreeConfig r = river(100, 1000, "50%", "3x");
  r.pio.add_allin[2] = {true, true};
  r.pio.add_allin_max_pot = 4.8;  // facing B50: all-in is 950 over the call, P' = 200 -> 4.75 < 4.8
  const ActionTree tr(r);
  CHECK_STR_EQ(actions(tr, "B50"), "F C R150 A1000");
  CHECK_STR_EQ(actions(tr, ""), "X B50");  // opening: 1000 / 100 = 10 >= 4.8
}

TEST(tree_pio_cap_modes_golden_counts) {
  // Hand-built: river, pot 100, stack 1000, bet 50%, raise 3x, one raise per street (Pio cap 2 bets).
  // OOP: X | B50. X -> IP: X (showdown) | B50 -> OOP: F | C | R150 -> IP: F | C.
  // B50 -> IP: F | C | R150 -> OOP: F | C.   6 decisions, 4 folds, 5 showdowns.
  TreeConfig c = river(100, 1000, "50%", "3x");
  c.max_raises[2] = 1;
  const ActionTree lim(c);
  CHECK_EQ(lim.count(NodeKind::kDecision), 6);
  CHECK_EQ(lim.count(NodeKind::kFold), 4);
  CHECK_EQ(lim.count(NodeKind::kShowdown), 5);
  CHECK_STR_EQ(actions(lim, "B50"), "F C R150");
  CHECK_STR_EQ(actions(lim, "B50 R150"), "F C");
  c.pio.cap_allin = true;  // NL mode: the last allowed bet is all-in, same shape
  const ActionTree nl(c);
  CHECK_EQ(nl.count(NodeKind::kDecision), 6);
  CHECK_EQ(nl.count(NodeKind::kFold), 4);
  CHECK_EQ(nl.count(NodeKind::kShowdown), 5);
  CHECK_STR_EQ(actions(nl, "B50"), "F C A1000");
  CHECK_STR_EQ(actions(nl, "X B50"), "F C A1000");
  c.max_raises[2] = 2;
  const ActionTree nl2(c);
  CHECK_STR_EQ(actions(nl2, "B50"), "F C R150");
  CHECK_STR_EQ(actions(nl2, "B50 R150"), "F C A1000");
  c.max_raises[2] = 0;  // Pio cap of one bet in NL mode: the opening bet is all-in
  const ActionTree nl0(c);
  CHECK_STR_EQ(actions(nl0, ""), "X A1000");
  CHECK_STR_EQ(actions(nl0, "A1000"), "F C");
  c.pio.cap_allin = false;
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B50");
  CHECK_STR_EQ(actions(ActionTree(c), "B50"), "F C");
}

TEST(tree_pio_dont_3bet) {
  TreeConfig c = river(100, 10000, "50%", "3x");
  c.max_raises[2] = 3;
  CHECK_STR_EQ(actions(ActionTree(c), "X B50 R150"), "F C R450");
  c.pio.dont_3bet[2] = true;
  const ActionTree t(c);
  CHECK_STR_EQ(actions(t, "X B50 R150"), "F C");           // check, bet, raise: no re-raise for IP
  CHECK_STR_EQ(actions(t, "B50 R150"), "F C R450");        // OOP's lead: unchanged
  CHECK_STR_EQ(actions(t, "B50 R150 R450"), "F C R1350");  // and deeper
  c.pio.dont_3bet[2] = false;
  c.pio.dont_3bet[1] = true;  // other streets only
  CHECK_STR_EQ(actions(ActionTree(c), "X B50 R150"), "F C R450");
  // Golden count: X B50 R150 loses IP's R450 subtree (R450 -> OOP F/C/R1350 -> IP F/C).
  TreeConfig a = river(100, 10000, "50%", "3x");
  a.max_raises[2] = 3;
  TreeConfig b = a;
  b.pio.dont_3bet[2] = true;
  CHECK_EQ(ActionTree(a).count(NodeKind::kDecision) - ActionTree(b).count(NodeKind::kDecision), 2);
  CHECK_EQ(ActionTree(a).count(NodeKind::kFold) - ActionTree(b).count(NodeKind::kFold), 2);
  CHECK_EQ(ActionTree(a).count(NodeKind::kShowdown) - ActionTree(b).count(NodeKind::kShowdown), 2);
}

TEST(tree_pio_force_flop) {
  TreeConfig c = cfg3(Street::kFlop, 100, 1000, {"50%", "", "50%", "", "", ""}, 0, 0, 0);
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B50");
  c.pio.force_flop = PioTreeOptions::ForceFlop::kOopBet;
  const ActionTree ob(c);
  CHECK_STR_EQ(actions(ob, ""), "B50");
  CHECK_STR_EQ(actions(ob, "B50 C /"), "X B100");             // turn unchanged
  CHECK_EQ(ob.count(Street::kFlop, NodeKind::kDecision), 2);  // root, IP facing B50
  c.pio.force_flop = PioTreeOptions::ForceFlop::kOopCheckIpBet;
  const ActionTree xb(c);
  CHECK_STR_EQ(actions(xb, ""), "X");
  CHECK_STR_EQ(actions(xb, "X"), "B50");
  CHECK_STR_EQ(actions(xb, "X B50 C /"), "X B100");
  CHECK_EQ(xb.count(Street::kFlop, NodeKind::kDecision), 3);  // root, IP after X, OOP facing B50
  // Not on a turn-rooted tree.
  TreeConfig t = cfg3(Street::kTurn, 100, 1000, {"", "", "50%", "", "50%", ""}, 0, 0, 0);
  t.pio.force_flop = PioTreeOptions::ForceFlop::kOopBet;
  CHECK_STR_EQ(actions(ActionTree(t), ""), "X B50");
  // A forced bet needs sizes.
  TreeConfig bad = cfg3(Street::kFlop, 100, 1000, {"", "", "50%", "", "", ""}, 0, 0, 0);
  bad.pio.force_flop = PioTreeOptions::ForceFlop::kOopBet;
  bool threw = false;
  try {
    ActionTree x(bad);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(tree_pio_min_bet) {
  TreeConfig c = river(100, 1000, "10%", "1.2x");
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B10");
  CHECK_STR_EQ(actions(ActionTree(c), "B10"), "F C R20");  // min raise = last raise
  c.pio.min_bet = 30;
  CHECK_STR_EQ(actions(ActionTree(c), ""), "X B30");
  CHECK_STR_EQ(actions(ActionTree(c), "B30"), "F C R60");  // 1.2x = 36 < 30 + max(30, 30)
  TreeConfig r = river(100, 1000, "50%", "1.2x");
  r.pio.min_bet = 80;
  CHECK_STR_EQ(actions(ActionTree(r), ""), "X B80");        // 50 -> 80
  CHECK_STR_EQ(actions(ActionTree(r), "B80"), "F C R160");  // raise increment >= 80
  r.pio.min_bet = 1000;
  CHECK_STR_EQ(actions(ActionTree(r), ""), "X A1000");
}

TEST(tree_pio_one_size_after_raise) {
  TreeConfig c = river(100, 10000, "33%, 75%", "2.5x, 4x");
  c.max_raises[2] = 2;
  CHECK_STR_EQ(actions(ActionTree(c), "B33 R132"), "F C R330 R528");
  c.pio.after_raise = BetSizeOptions::parse("", "3x");
  const ActionTree t(c);
  CHECK_STR_EQ(actions(t, ""), "X B33 B75");         // no raise yet
  CHECK_STR_EQ(actions(t, "B33"), "F C R83 R132");   // the first raise uses the regular sizes
  CHECK_STR_EQ(actions(t, "B33 R132"), "F C R396");  // after a raise: the replacement list
  // Across streets: a flop raise switches the turn bet sizes.
  TreeConfig f = cfg3(Street::kFlop, 100, 10000, {"50%", "3x", "33%, 75%", "", "", ""}, 0, 0, 0);
  f.max_raises[0] = 1;
  f.pio.after_raise = BetSizeOptions::parse("50%", "3x");
  const ActionTree ft(f);
  CHECK_STR_EQ(actions(ft, "X B50 C /"), "X B66 B150");
  CHECK_STR_EQ(actions(ft, "B50 R150 C /"), "X B200");
  // A street without regular sizes stays without (Pio: only where a regular size exists).
  CHECK_STR_EQ(actions(ft, "B50 R150 C / B200"), "F C");
}
