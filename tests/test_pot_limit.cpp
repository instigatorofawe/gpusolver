// PL3: pot-limit betting in TreeConfig / ActionTree (docs/design/pl3.md; plo_scope.md §2.3, plo.md §5, PV1).
//
//  * Property: on random configurations every bet / raise of a pot-limit tree is at most the pot-limit maximum
//    pot_start + 3 prev, an all-in only where the stack is at most that, and the counting builder, the edit
//    builder and the N-seat builder agree with it.
//  * PV1: a pot-limit tree equals the no-limit tree of the same configuration whenever no amount of the no-limit
//    tree exceeds the pot limit (in particular with explicit sizes of at most the pot and the all-in rules off).
//  * Hand-checked goldens: a river ladder, the engines scout's B56 R243 case (plo_scope.md §2.3), the
//    SPR 1 / 4 / 13 geometry of called pot bets (§2.1), cap mode "max", a short stack, add_size edits.
#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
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

TreeConfig make(Street st, int pot, int stack, BetLimit limit, std::array<const char*, 6> sizes, double add = 0,
                double force = 0, double merge = 0) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.limit = limit;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse(sizes[0], sizes[1]));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse(sizes[2], sizes[3]));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse(sizes[4], sizes[5]));
  c.add_allin_threshold = add;
  c.force_allin_threshold = force;
  c.merging_threshold = merge;
  return c;
}

TreeConfig river(int pot, int stack, BetLimit limit, const char* bet, const char* raise, double add = 0,
                 double force = 0, double merge = 0) {
  return make(Street::kRiver, pot, stack, limit, {"", "", "", "", bet, raise}, add, force, merge);
}

// Space-separated actions at the node of a betting line ("<missing>" if no node has that line).
std::string actions(const ActionTree& t, const std::string& line) {
  for (uint32_t i = 0; i < t.size(); ++i) {
    if (t.line(i) != line) continue;
    std::string s;
    for (uint32_t c : t.children(i)) s += (s.empty() ? "" : " ") + to_string(t.node(c).action);
    return s;
  }
  return "<missing>";
}
bool has_line(const ActionTree& t, const std::string& line) {
  for (uint32_t i = 0; i < t.size(); ++i)
    if (t.line(i) == line) return true;
  return false;
}

// Per node: the common commitment at its street's first node (parents precede children in id order).
std::vector<int32_t> street_starts(const ActionTree& t) {
  std::vector<int32_t> ss(t.size(), 0);
  for (uint32_t i = 1; i < t.size(); ++i) {
    const TreeNode& n = t.node(i);
    const TreeNode& p = t.node(uint32_t(n.parent));
    ss[i] = p.kind == NodeKind::kChance ? n.commit[0] : ss[size_t(n.parent)];
  }
  return ss;
}

// Every bet / raise / all-in edge of `t` checked against the pot-limit rules (plo.md §5.1): amount <= pot_start +
// 3 prev; amount == stack exactly for all-ins, which then must be legal (stack <= the maximum); a non-all-in amount
// is a min-raise or more. `strict` = false only checks amount <= the maximum (the PV1 premise on a no-limit tree).
bool pot_limit_legal(const ActionTree& t, bool strict, std::string* why) {
  const std::vector<int32_t> ss = street_starts(t);
  const int32_t eff = t.config().effective_stack;
  for (uint32_t i = 0; i < t.size(); ++i) {
    const TreeNode& n = t.node(i);
    if (n.kind != NodeKind::kDecision) continue;
    const int me = n.player, opp = 1 - me;
    const int64_t pot_start = int64_t(t.config().starting_pot) + 2 * int64_t(ss[i]);
    const int32_t stack = eff - ss[i];
    const int32_t prev = n.commit[opp] - ss[i];
    const int32_t mine = n.commit[me] - ss[i];
    const int64_t max_to = pot_start + 3 * int64_t(prev);
    for (uint32_t c : t.children(i)) {
      const Action& a = t.node(c).action;
      if (a.kind != ActionKind::kBet && a.kind != ActionKind::kRaise && a.kind != ActionKind::kAllIn) continue;
      std::string bad;
      if (a.amount > max_to) bad = "above the maximum " + std::to_string(max_to);
      if (strict) {
        if ((a.kind == ActionKind::kAllIn) != (a.amount == stack)) bad = "all-in label vs amount";
        if (a.kind != ActionKind::kAllIn && prev > 0 && a.amount - prev < prev - mine) bad = "below a min-raise";
        if (a.amount <= prev) bad = "not above the bet faced";
      }
      if (!bad.empty()) {
        *why = "\"" + t.line(c) + "\": " + bad + " (pot " + std::to_string(pot_start) + ", prev " +
               std::to_string(prev) + ", stack " + std::to_string(stack) + ")";
        return false;
      }
    }
  }
  return true;
}

// Node-for-node equality (structure, actions, commitments, child order).
bool same_tree(const ActionTree& a, const ActionTree& b, std::string* why) {
  if (a.size() != b.size()) {
    *why = "sizes " + std::to_string(a.size()) + " vs " + std::to_string(b.size());
    return false;
  }
  for (uint32_t i = 0; i < a.size(); ++i) {
    const TreeNode &x = a.node(i), &y = b.node(i);
    const bool ok = x.kind == y.kind && x.street == y.street && x.player == y.player &&
                    x.num_children == y.num_children && x.depth == y.depth && x.runout == y.runout &&
                    x.parent == y.parent && x.first_child == y.first_child && x.action == y.action &&
                    x.commit == y.commit;
    if (!ok) {
      *why = "node " + std::to_string(i) + " (" + a.line(i) + " vs " + b.line(i) + ")";
      return false;
    }
  }
  if (a.child_ids() != b.child_ids()) {
    *why = "child ids";
    return false;
  }
  return true;
}

const std::vector<std::string> kBets = {"",   "33%",       "50%, 100%", "e, a", "25%, 75%, 150%", "2e",  "120c",
                                        "pot", "50%, max", "e80%",      "200%", "75%, 3e",       "33%, a"};
const std::vector<std::string> kRaises = {"",  "3x",  "2.5x, a", "60%",      "50c2r",  "e",
                                          "pot", "max", "100%, max", "4x, 150%", "2x, 300%"};

// A random configuration of the full option set (sizes, donk, thresholds, caps and the NL / max cap mode, the
// Pio list options and one size after a raise).
TreeConfig random_config(std::mt19937_64& rng, BetLimit limit) {
  TreeConfig tc;
  tc.limit = limit;
  tc.initial_street = Street(rng() % 3);
  tc.starting_pot = int32_t(20 + rng() % 300);
  tc.effective_stack = int32_t(30 + rng() % 3000);
  for (int s = 0; s < 3; ++s)
    for (int p = 0; p < 2; ++p) {
      tc.sizes[s][p].bet = parse_bet_sizes(kBets[rng() % kBets.size()], false);
      tc.sizes[s][p].raise = parse_bet_sizes(kRaises[rng() % kRaises.size()], true);
    }
  if (rng() % 3 == 0) tc.donk_sizes[1] = parse_bet_sizes("25%", false);
  if (rng() % 3 == 0) tc.donk_sizes[2] = std::vector<BetSize>{};
  tc.add_allin_threshold = (rng() % 2) ? 1.5 : 0;
  tc.force_allin_threshold = (rng() % 2) ? 0.15 : 0;
  tc.merging_threshold = (rng() % 2) ? 0.1 : 0;
  const int cap = int(rng() % 4) - 1;
  tc.max_raises = {cap, cap, cap};
  tc.pio.cap_allin = cap >= 0 && rng() % 2;
  if (rng() % 3 == 0) tc.pio.allin_threshold = 0.67;
  for (int s = 0; s < 3; ++s)
    for (int p = 0; p < 2; ++p) tc.pio.add_allin[s][p] = rng() % 3 == 0;
  if (rng() % 4 == 0) tc.pio.min_bet = int32_t(1 + rng() % 10);
  if (rng() % 5 == 0) tc.pio.after_raise = BetSizeOptions::parse("50%", "pot");
  return tc;
}

constexpr int64_t kBudget = 200'000;  // template nodes per random tree

std::unique_ptr<ActionTree> try_build(const TreeConfig& tc) {
  try {
    return std::make_unique<ActionTree>(tc);
  } catch (const std::invalid_argument&) {
    return nullptr;
  }
}

}  // namespace

TEST(pl3_max_bet_to) {
  static_assert(max_bet_to(BetLimit::kNoLimit, 100, 1000, 50) == 1000);
  static_assert(max_bet_to(BetLimit::kPotLimit, 100, 1000, 0) == 100);     // a pot bet
  static_assert(max_bet_to(BetLimit::kPotLimit, 100, 1000, 50) == 250);    // 50 + (100 + 50 + 50)
  static_assert(max_bet_to(BetLimit::kPotLimit, 75, 965, 243) == 804);     // plo_scope.md §2.3
  static_assert(max_bet_to(BetLimit::kPotLimit, 75, 965, 400) == 965);     // the stack is below the maximum
  static_assert(max_bet_to(BetLimit::kPotLimit, int64_t(1) << 30, 2000000000, 1 << 30) == 2000000000);  // int64
  // The aliases parse in both limits: pot = 100%, max = a.
  const auto sz = parse_bet_sizes("pot, MAX, a", true);
  CHECK(sz.size() == 3);
  CHECK(sz[0] == BetSize::pot(1.0) && sz[0].text == "pot");
  CHECK(sz[1] == BetSize::all_in() && sz[1].text == "MAX");
  CHECK(sz[2] == BetSize::all_in());
  bool threw = false;
  try {
    parse_bet_sizes("pots", false);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(pl3_bet_amounts_clamp) {
  const TreeConfig pl = river(100, 1000, BetLimit::kPotLimit, "", "");
  const TreeConfig nl = river(100, 1000, BetLimit::kNoLimit, "", "");
  const auto bets = parse_bet_sizes("50%, 150%, e, 200c, a", false);
  // Opening: 50, 150% -> 100, e on the river (one street: the all-in, fraction 10) -> 100, 200c -> 100, a -> 100.
  CHECK((bet_amounts(pl, Street::kRiver, 100, 1000, 0, 0, 0, bets) == std::vector<int32_t>{50, 100}));
  CHECK((bet_amounts(nl, Street::kRiver, 100, 1000, 0, 0, 0, bets) == std::vector<int32_t>{50, 150, 200, 1000}));
  // Facing 50 (pot after the call 200, maximum 250): 3x 150; 120% -> 50 + 240 -> 250; a -> 250.
  const auto raises = parse_bet_sizes("3x, 120%, a", true);
  CHECK((bet_amounts(pl, Street::kRiver, 100, 1000, 50, 50, 0, raises) == std::vector<int32_t>{150, 250}));
  CHECK((bet_amounts(nl, Street::kRiver, 100, 1000, 50, 50, 0, raises) == std::vector<int32_t>{150, 290, 1000}));
  // A short stack: the maximum is the all-in, so `a` and every larger size are the all-in (A).
  CHECK((bet_amounts(pl, Street::kRiver, 100, 80, 0, 0, 0, bets) == std::vector<int32_t>{50, 80}));
  // All-in rules (conservative): add_allin_threshold adds the all-in only where it is legal: facing 50 with 1000
  // behind it is not (1000 > 250), with 240 behind it is (240 <= 250).
  TreeConfig add = pl;
  add.add_allin_threshold = 10;
  CHECK((bet_amounts(add, Street::kRiver, 100, 1000, 50, 50, 0, parse_bet_sizes("3x", true)) ==
         std::vector<int32_t>{150}));  // 1000 > 250: no all-in under pot-limit
  CHECK((bet_amounts(add, Street::kRiver, 100, 240, 50, 50, 0, parse_bet_sizes("3x", true)) ==
         std::vector<int32_t>{150, 240}));
  TreeConfig add_nl = nl;
  add_nl.add_allin_threshold = 10;
  CHECK((bet_amounts(add_nl, Street::kRiver, 100, 1000, 50, 50, 0, parse_bet_sizes("3x", true)) ==
         std::vector<int32_t>{150, 1000}));
  // force_allin_threshold: with 300 behind, a pot raise to 250 leaves 50 against a called pot of 600 (SPR 0.083 <
  // 0.15), a jam under no-limit; under pot-limit the all-in (300 > 250) is not legal, so it stays a raise to 250.
  TreeConfig force = pl, force_nl = nl;
  force.force_allin_threshold = force_nl.force_allin_threshold = 0.15;
  CHECK((bet_amounts(force, Street::kRiver, 100, 300, 50, 50, 0, parse_bet_sizes("pot", true)) ==
         std::vector<int32_t>{250}));
  CHECK((bet_amounts(force_nl, Street::kRiver, 100, 300, 50, 50, 0, parse_bet_sizes("pot", true)) ==
         std::vector<int32_t>{300}));
  // Pio all-in threshold, the same way: stack 260 facing 50, a pot raise to 250 passes 67% of 260.
  TreeConfig thr = pl, thr_nl = nl;
  thr.effective_stack = thr_nl.effective_stack = 260;
  thr.pio.allin_threshold = thr_nl.pio.allin_threshold = 0.67;
  CHECK((bet_amounts(thr, Street::kRiver, 100, 260, 50, 50, 0, parse_bet_sizes("pot", true)) ==
         std::vector<int32_t>{250}));
  CHECK((bet_amounts(thr_nl, Street::kRiver, 100, 260, 50, 50, 0, parse_bet_sizes("pot", true)) ==
         std::vector<int32_t>{260}));
  // A minimum bet above the pot (min_bet 150, pot 100): the pot-limit maximum wins (pl3.md §6, deviation 4).
  TreeConfig mb = pl, mb_nl = nl;
  mb.pio.min_bet = mb_nl.pio.min_bet = 150;
  CHECK((bet_amounts(mb, Street::kRiver, 100, 1000, 0, 0, 0, parse_bet_sizes("33%, 75%", false)) ==
         std::vector<int32_t>{100}));
  CHECK((bet_amounts(mb_nl, Street::kRiver, 100, 1000, 0, 0, 0, parse_bet_sizes("33%, 75%", false)) ==
         std::vector<int32_t>{150}));
}

// River, pot 100, stacks 1000: every line of a 50% / pot / 150% / a menu with 3x / a raises, by hand.
TEST(pl3_golden_river_ladder) {
  const ActionTree t(river(100, 1000, BetLimit::kPotLimit, "50%, 100%, 150%, a", "3x, a"));
  CHECK_STR_EQ(actions(t, ""), "X B50 B100");                   // 150% and a clamp to the pot
  CHECK_STR_EQ(actions(t, "X"), "X B50 B100");
  CHECK_STR_EQ(actions(t, "B50"), "F C R150 R250");             // max 50 + (100 + 50 + 50)
  CHECK_STR_EQ(actions(t, "B100"), "F C R300 R400");            // max 100 + 300
  CHECK_STR_EQ(actions(t, "B50 R150"), "F C R450 R550");        // 3x = 450, max 100 + 3 x 150
  CHECK_STR_EQ(actions(t, "B50 R250"), "F C R750 R850");
  CHECK_STR_EQ(actions(t, "B50 R150 R450"), "F C A1000");       // max 1450 > 1000: 3x and a are the all-in
  CHECK_STR_EQ(actions(t, "B100 R400"), "F C A1000");           // max 1300
  CHECK_STR_EQ(actions(t, "B50 R250 R850"), "F C A1000");       // max 2650
  std::string why;
  CHECK(pot_limit_legal(t, true, &why));
  const ActionTree nl(river(100, 1000, BetLimit::kNoLimit, "50%, 100%, 150%, a", "3x, a"));
  CHECK_STR_EQ(actions(nl, ""), "X B50 B100 B150 A1000");
  CHECK_STR_EQ(actions(nl, "B50"), "F C R150 A1000");
}

// The engines scout's dump (plo_scope.md §2.3): pot 75, stacks 965, bet 75%, raise pot, the S3 defaults. No-limit
// turns the pot re-raise to 804 into a jam (SPR 161 / 1683 = 0.096 < 0.15); pot-limit keeps R804, because the
// all-in (965 > 804) is not legal there, and the next pot raise (max 75 + 3 x 804 = 2487) is the all-in.
TEST(pl3_golden_scout_b56_r243) {
  const ActionTree nl(river(75, 965, BetLimit::kNoLimit, "75%", "pot", 1.5, 0.15, 0.1));
  const ActionTree pl(river(75, 965, BetLimit::kPotLimit, "75%", "pot", 1.5, 0.15, 0.1));
  CHECK_STR_EQ(actions(nl, "B56"), "F C R243");
  CHECK_STR_EQ(actions(pl, "B56"), "F C R243");
  CHECK_STR_EQ(actions(nl, "B56 R243"), "F C A965");
  CHECK_STR_EQ(actions(pl, "B56 R243"), "F C R804");
  CHECK_STR_EQ(actions(pl, "B56 R243 R804"), "F C A965");
  std::string why;
  CHECK(pot_limit_legal(pl, true, &why));
  CHECK(!pot_limit_legal(nl, false, &why));  // the no-limit tree breaks the pot limit at A965
}

// Called pot bets triple the pot: the stacks go in with 1 / 2 / 3 pot bets at SPR 1 / 4 / 13 (plo_scope.md §2.1).
TEST(pl3_golden_spr_ladder) {
  const std::array<const char*, 6> pot_only = {"pot", "", "pot", "", "pot", ""};
  {
    const ActionTree t(make(Street::kFlop, 100, 1300, BetLimit::kPotLimit, pot_only));
    CHECK_STR_EQ(actions(t, ""), "X B100");
    CHECK_STR_EQ(actions(t, "B100 C /"), "X B300");
    CHECK_STR_EQ(actions(t, "B100 C / B300 C /"), "X A900");  // 900 = the pot = the stack left
    CHECK(has_line(t, "B100 C / B300 C / A900 C"));
  }
  {
    const ActionTree t(make(Street::kFlop, 100, 400, BetLimit::kPotLimit, pot_only));
    CHECK_STR_EQ(actions(t, "B100 C /"), "X A300");
  }
  {
    const ActionTree t(make(Street::kFlop, 100, 100, BetLimit::kPotLimit, pot_only));
    CHECK_STR_EQ(actions(t, ""), "X A100");
  }
  {  // one chip more than SPR 13: the river pot bet is not all-in
    const ActionTree t(make(Street::kFlop, 100, 1301, BetLimit::kPotLimit, pot_only));
    CHECK_STR_EQ(actions(t, "B100 C / B300 C /"), "X B900");
  }
}

// cap_mode "max": the last allowed raise is the pot-limit maximum, not the all-in.
TEST(pl3_golden_cap_mode_max) {
  for (BetLimit lim : {BetLimit::kPotLimit, BetLimit::kNoLimit}) {
    TreeConfig c = river(100, 1000, lim, "50%", "3x");
    c.max_raises = {1, 1, 1};
    c.pio.cap_allin = true;
    const ActionTree t(c);
    CHECK_STR_EQ(actions(t, "B50"), lim == BetLimit::kPotLimit ? "F C R250" : "F C A1000");
    c.max_raises = {0, 0, 0};
    const ActionTree t0(c);
    CHECK_STR_EQ(actions(t0, ""), lim == BetLimit::kPotLimit ? "X B100" : "X A1000");
    // Provenance names the cap rule with the amount it produced.
    bool found = false;
    for (uint32_t ch : t0.children(0)) {
      const ActionProvenance* pv = t0.action_provenance(ch);
      if (!pv) continue;
      for (const SizeSource& s : pv->sources)
        if (s.kind == SizeSourceKind::kRaiseCapAllIn) {
          found = true;
          CHECK_EQ(s.original_amount, lim == BetLimit::kPotLimit ? 100 : 1000);
        }
    }
    CHECK(found);
  }
}

// add_size edits take the same clamp; an edit-built pot-limit tree equals the builder's.
TEST(pl3_golden_edits) {
  TreeConfig c = river(100, 1000, BetLimit::kPotLimit, "50%", "3x");
  c.edits.push_back(TreeEdit::add_size("-", BetSize::all_in()));
  c.edits.push_back(TreeEdit::add_size("X", BetSize::all_in()));
  c.edits.push_back(TreeEdit::add_size("B50", parse_bet_sizes("200%", true)[0]));
  const ActionTree t(c);
  CHECK_STR_EQ(actions(t, ""), "X B50 B100");
  CHECK_STR_EQ(actions(t, "B50"), "F C R150 R250");
  CHECK_STR_EQ(actions(t, "B100"), "F C R300");
  std::string why;
  CHECK(pot_limit_legal(t, true, &why));
  // The same tree from the sizes ("a" at both opening nodes) and one edit.
  TreeConfig v = river(100, 1000, BetLimit::kPotLimit, "50%, a", "3x");
  v.edits.push_back(TreeEdit::add_size("B50", parse_bet_sizes("max", true)[0]));
  const bool same = same_tree(ActionTree(v), t, &why);
  if (!same) std::printf("  %s\n", why.c_str());
  CHECK(same);
  CHECK_EQ(count_tree_nodes(c, 1 << 20).nodes, int64_t(t.size()));
}

// from_stored (gs.sol/2 trees) refuses amounts above the pot limit.
TEST(pl3_from_stored_checks_the_limit) {
  auto records = [](const ActionTree& t) {
    std::vector<StoredTreeNode> r(t.size());
    for (uint32_t i = 0; i < t.size(); ++i) {
      const TreeNode& n = t.node(i);
      StoredTreeNode& s = r[i];
      s.parent = n.parent;
      s.kind = n.kind;
      s.street = n.street;
      s.player = n.player;
      s.action = n.action;
      s.num_children = n.num_children;
      s.runout = n.runout;
      s.commit = n.commit;
      s.pot = t.pot(i);
      if (n.parent >= 0) {
        const auto ch = t.children(uint32_t(n.parent));
        s.child_index = uint8_t(std::find(ch.begin(), ch.end(), i) - ch.begin());
      }
    }
    return r;
  };
  const TreeConfig nl = river(100, 1000, BetLimit::kNoLimit, "150%", "3x");
  const TreeConfig pl = river(100, 1000, BetLimit::kPotLimit, "150%", "3x");
  const ActionTree tn(nl), tp(pl);
  const auto rn = records(tn), rp = records(tp);
  std::string why;
  CHECK(same_tree(ActionTree::from_stored(pl, rp), tp, &why));
  CHECK(same_tree(ActionTree::from_stored(nl, rn), tn, &why));
  bool threw = false;
  try {
    ActionTree::from_stored(pl, rn);  // B150 > the pot
  } catch (const std::invalid_argument& e) {
    threw = std::string(e.what()).find("pot-limit") != std::string::npos;
  }
  CHECK(threw);
}

// The property test over random configurations (plo_scope.md §2.3 "Tests"; PV1).
TEST(pl3_property_random_configs) {
  std::mt19937_64 rng(2026'12'09);
  int built = 0, equal_nl = 0, differ_nl = 0, both_refused = 0;
  std::string why;
  for (int k = 0; k < 600; ++k) {
    const TreeConfig pl = random_config(rng, BetLimit::kPotLimit);
    TreeConfig nl = pl;
    nl.limit = BetLimit::kNoLimit;
    // The counting pass refuses exactly what the builder refuses and counts the same nodes. Trees past the
    // budget are skipped (both limits), to keep the test fast.
    TreeCount cnt, cnt_nl;
    bool cnt_threw = false, cnt_nl_threw = false;
    try {
      cnt = count_tree_nodes(pl, kBudget);
    } catch (const std::invalid_argument&) {
      cnt_threw = true;
    }
    try {
      cnt_nl = count_tree_nodes(nl, kBudget);
    } catch (const std::invalid_argument&) {
      cnt_nl_threw = true;
    }
    if (cnt.exceeded || cnt_nl.exceeded) continue;
    const auto tp = try_build(pl);
    const auto tn = try_build(nl);
    CHECK(cnt_threw == !tp);
    CHECK(cnt_nl_threw == !tn);
    if (!tp) {
      both_refused += !tn;
      continue;
    }
    ++built;
    CHECK_EQ(cnt.nodes, int64_t(tp->size()));
    for (int s = 0; s < 3; ++s) CHECK_EQ(cnt.decisions[s], int64_t(tp->count(Street(s), NodeKind::kDecision)));
    const bool legal = pot_limit_legal(*tp, true, &why);
    if (!legal) std::printf("  config %d: %s\n", k, why.c_str());
    CHECK(legal);
    // PV1: where the no-limit tree never exceeds the pot limit, the pot-limit tree is the same tree.
    if (tn && pot_limit_legal(*tn, false, &why)) {
      const bool same = same_tree(*tp, *tn, &why);
      if (!same) std::printf("  config %d (PV1): %s\n", k, why.c_str());
      CHECK(same);
      ++equal_nl;
    } else if (tn) {
      ++differ_nl;
    }
  }
  std::printf("  pl3 property: %d built, %d equal to no-limit, %d differ, %d refused by both\n", built, equal_nl,
              differ_nl, both_refused);
  CHECK(built > 300);
  CHECK(equal_nl > 20);  // both branches of PV1 are exercised (about 5% of these configurations stay in the limit)
  CHECK(differ_nl > 50);
}

// PV1 as plo_scope.md §6 states it: explicit sizes of at most the pot and the all-in rules off give the no-limit
// tree, whatever the stacks.
TEST(pl3_pv1_explicit_sizes_equal_no_limit) {
  std::mt19937_64 rng(17);
  const std::vector<std::string> lists = {"", "33%", "50%, 100%", "pot", "25%, 75%", "66%, pot", "10%, 40%, 90%"};
  std::string why;
  int compared = 0;
  for (int k = 0; k < 300; ++k) {
    TreeConfig nl;
    nl.initial_street = Street(rng() % 3);
    nl.starting_pot = int32_t(20 + rng() % 300);
    nl.effective_stack = int32_t(30 + rng() % 4000);
    for (int s = 0; s < 3; ++s)
      for (int p = 0; p < 2; ++p) {
        nl.sizes[s][p].bet = parse_bet_sizes(lists[rng() % lists.size()], false);
        nl.sizes[s][p].raise = parse_bet_sizes(lists[rng() % lists.size()], true);
      }
    nl.add_allin_threshold = 0;
    nl.force_allin_threshold = 0;
    nl.merging_threshold = (rng() % 2) ? 0.1 : 0;
    const int cap = int(rng() % 4) - 1;
    nl.max_raises = {cap, cap, cap};
    TreeConfig pl = nl;
    pl.limit = BetLimit::kPotLimit;
    try {
      if (count_tree_nodes(nl, kBudget).exceeded) continue;
    } catch (const std::invalid_argument&) {
    }
    const auto tn = try_build(nl);
    const auto tp = try_build(pl);
    CHECK(!tn == !tp);
    if (!tn || !tp) continue;
    const bool same = same_tree(*tp, *tn, &why);
    if (!same) std::printf("  config %d: %s\n", k, why.c_str());
    CHECK(same);
    ++compared;
  }
  CHECK(compared > 200);
}

// The edit builder (SparseEditBuilder, FastSubtreeWalker) builds the same pot-limit trees as the plain builder: a
// replace_sizes edit at the root that restates the configuration's own lists regenerates the whole tree.
TEST(pl3_edit_builder_equals_builder) {
  std::mt19937_64 rng(5);
  std::string why;
  int compared = 0;
  for (int k = 0; k < 200; ++k) {
    TreeConfig tc = random_config(rng, BetLimit::kPotLimit);
    tc.donk_sizes = {};
    tc.pio.after_raise.reset();
    const auto bet = tc.sizes[0][0].bet;
    const auto raise = tc.sizes[0][0].raise;
    for (int s = 0; s < 3; ++s) tc.sizes[s][0] = tc.sizes[s][1] = {bet, raise};
    try {
      if (count_tree_nodes(tc, kBudget).exceeded) continue;
    } catch (const std::invalid_argument&) {
    }
    const auto plain = try_build(tc);
    TreeConfig ed = tc;
    ed.edits.push_back(TreeEdit::replace_sizes("-", bet, raise));
    const auto edited = try_build(ed);
    CHECK(!plain == !edited);
    if (!plain || !edited) continue;
    const bool same = same_tree(*plain, *edited, &why);
    if (!same) std::printf("  config %d: %s\n", k, why.c_str());
    CHECK(same);
    CHECK_EQ(count_tree_nodes(ed, 1 << 22).nodes, int64_t(edited->size()));
    ++compared;
  }
  CHECK(compared > 100);
}
