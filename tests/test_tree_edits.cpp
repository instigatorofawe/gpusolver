// E8 core tests: TreeEdit ops in TreeConfig / ActionTree, empty edit list bit-identical on S1-S4 (node
// counts, tree hashes, layout hashes, arenas), hand-checked op results, sequential chaining, Pio option
// interactions, suit isomorphism interactions, ActionTree::from_stored, and describe_tree().
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_ref.hpp"
#include "gpusolver/tree_layout.hpp"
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

uint64_t layout_hash(const TreeLayout& L) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t v) {
    for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xff)) * 1099511628211ull;
  };
  mix(L.arena_bytes());
  for (int s = 0; s < kNumStreets; ++s) {
    const Street st = Street(s);
    mix(uint64_t(L.num_boards(st)));
    for (int b = 0; b < L.num_boards(st); ++b) {
      const BoardInstance& bi = L.board(st, b);
      mix(uint64_t(bi.num_cards) | (uint64_t(uint32_t(bi.parent)) << 8));
      for (int i = 0; i < bi.num_cards; ++i) mix(bi.cards[size_t(i)]);
    }
  }
  for (ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy}) {
    mix(L.region_offset(k));
    mix(L.region_bytes(k));
  }
  return h;
}

TreeConfig cfg3(Street st, int pot, int stack, std::array<const char*, 6> s, double add = 0, double force = 0,
                double merge = 0) {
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

TreeConfig river(int pot, int stack, const char* bet, const char* raise) {
  return cfg3(Street::kRiver, pot, stack, {"", "", "", "", bet, raise}, 0, 0, 0);
}

std::map<std::string, uint32_t> template_paths(const ActionTree& t) {
  const TreeSummary s = describe_tree(t);
  std::map<std::string, uint32_t> m;
  for (const TreeNodeSummary& n : s.nodes) m[n.path] = n.id;
  return m;
}

std::string actions_at(const ActionTree& t, const std::string& path) {
  const auto m = template_paths(t);
  auto it = m.find(path);
  if (it == m.end()) return "<missing>";
  std::string s;
  for (uint32_t c : t.children(it->second)) s += (s.empty() ? "" : " ") + to_string(t.node(c).action);
  return s;
}

std::vector<StoredTreeNode> export_stored(const ActionTree& t) {
  std::vector<uint8_t> child_idx(t.size(), 0xFF);
  for (uint32_t i = 0; i < t.size(); ++i) {
    const auto ch = t.children(i);
    for (size_t a = 0; a < ch.size(); ++a) child_idx[ch[a]] = uint8_t(a);
  }
  std::vector<StoredTreeNode> out;
  out.reserve(t.size());
  for (uint32_t i = 0; i < t.size(); ++i) {
    const TreeNode& n = t.node(i);
    StoredTreeNode s;
    s.parent = n.parent;
    s.kind = n.kind;
    s.street = n.street;
    s.player = (n.kind == NodeKind::kDecision || n.kind == NodeKind::kFold) ? n.player : 0;
    s.action = n.action;
    s.num_children = n.num_children;
    s.runout = n.runout;
    s.child_index = child_idx[i];
    s.commit = n.commit;
    s.pot = t.pot(i);
    out.push_back(s);
  }
  return out;
}

}  // namespace

// Empty edit list reproduces S1-S4 trees, layouts, and arenas bit for bit.
TEST(tree_edits_empty_s1_s4_bit_identical) {
  // S1 (river), S2 (turn), S3 (flop), S4 (flop) with engine defaults (1.5 / 0.15 / 0.1).
  struct BenchSpot {
    const char* name;
    TreeConfig cfg;
    const char* board;
    uint64_t expected_tree_hash;  // 0 = check self-consistency only
  };
  const std::vector<BenchSpot> spots = {
      {"S1_river", cfg3(Street::kRiver, 200, 900, {"", "", "", "", "33%, 75%", "3x"}, 1.5, 0.15, 0.1), "QsJh2h8d3c",
       0},
      {"S2_turn", cfg3(Street::kTurn, 120, 940, {"", "", "75%", "3x", "75%", ""}, 1.5, 0.15, 0.1), "QsJh2h8d", 0},
      {"S3_flop_2tone", cfg3(Street::kFlop, 55, 975, {"33%", "", "75%", "3x", "75%", "3x"}, 1.5, 0.15, 0.1),
       "QsJh2h", 0x585dfcafaad21f84ull},
      {"S3_flop_rainbow", cfg3(Street::kFlop, 55, 975, {"33%", "", "75%", "3x", "75%", "3x"}, 1.5, 0.15, 0.1),
       "QsJh2d", 0x585dfcafaad21f84ull},
      {"S4_flop", cfg3(Street::kFlop, 55, 975, {"33%, 75%", "3x", "50%, 100%", "3x", "50%, 100%", "3x"}, 1.5, 0.15,
                       0.1),
       "QsJh2h", 0x0805976997e9849full},
  };
  const Range r0 = Range::parse("QQ,JJ,TT,AQs,KQs,T9s,98s");
  const Range r1 = Range::parse("AA,KK,AQ,AJs,KJs,JTs,76s");

  for (const BenchSpot& sp : spots) {
    CHECK(sp.cfg.edits.empty());
    const ActionTree t(sp.cfg);
    if (sp.expected_tree_hash != 0) CHECK_EQ(tree_hash(t), sp.expected_tree_hash);

    const TreeCount cnt = count_tree_nodes(sp.cfg, 1'000'000);
    CHECK(!cnt.exceeded);
    CHECK_EQ(cnt.nodes, int64_t(t.size()));
    for (int s = 0; s < kNumStreets; ++s) CHECK_EQ(cnt.decisions[s], int64_t(t.count(Street(s), NodeKind::kDecision)));

    // An add + remove of the same action at root reproduces the exact tree, layout, and arena bit for bit!
    TreeConfig roundtrip = sp.cfg;
    roundtrip.edits.push_back(TreeEdit::add_size("-", BetSize::constant(17)));
    roundtrip.edits.push_back(TreeEdit::remove_action("-", "B17"));
    const ActionTree t2(roundtrip);
    CHECK_EQ(tree_hash(t2), tree_hash(t));
    CHECK_EQ(t2.size(), t.size());

    // TreeLayout hashes & arena bytes match bit for bit for both iso=true and iso=false.
    const auto board = *parse_cards(sp.board);
    const CardMask bm = mask_of(board);
    const std::array<PrivateHands, 2> ph = {private_hands(r0, bm), private_hands(r1, bm)};
    for (bool iso : {true, false}) {
      LayoutOptions lo;
      lo.use_isomorphism = iso;
      lo.terminal_lanes = 1;
      lo.river_scratch = false;
      const TreeLayout L1(t, board, {ph[0].hands, ph[1].hands}, lo, isomorphic_outcomes, {ph[0].weights, ph[1].weights});
      const TreeLayout L2(t2, board, {ph[0].hands, ph[1].hands}, lo, isomorphic_outcomes,
                          {ph[0].weights, ph[1].weights});
      CHECK_EQ(L1.arena_bytes(), L2.arena_bytes());
      CHECK_EQ(layout_hash(L1), layout_hash(L2));
    }

    // Also verify S1 & S2 CpuSolver arena bit-equality after 5 iterations.
    if (sp.cfg.initial_street != Street::kFlop) {
      CpuSolverOptions co;
      co.use_isomorphism = true;
      co.num_threads = 2;
      CpuSolver s1(t, board, ph, co), s2(t2, board, ph, co);
      s1.iterate(5);
      s2.iterate(5);
      CHECK_EQ(s1.arena_bytes(), s2.arena_bytes());
      CHECK(std::memcmp(s1.arena().data(), s2.arena().data(), s1.arena_bytes()) == 0);
    }
  }
}

TEST(tree_edits_add_size) {
  // River: pot 100, stack 300, bet 50%, raise 3x.
  // Base root: X, B50. After B50: F, C, R150. After R150: F, C, A300 (3x=450 >= 300 -> A300).
  TreeConfig base = river(100, 300, "50%", "3x");
  const ActionTree tb(base);
  CHECK_STR_EQ(actions_at(tb, "-"), "X B50");
  CHECK_STR_EQ(actions_at(tb, "B50"), "F C R150");
  CHECK_STR_EQ(actions_at(tb, "B50/R150"), "F C A300");

  // Add 100% pot (B100) and 25c (B25) at root -> sorted ascending: X B25 B50 B100.
  // Add all-in at B50 -> F C R150 A300.
  TreeConfig c = base;
  c.edits.push_back(TreeEdit::add_size("-", BetSize::pot(1.0)));
  c.edits.push_back(TreeEdit::add_size("-", BetSize::constant(25)));
  c.edits.push_back(TreeEdit::add_size("B50", BetSize::all_in()));
  // Duplicate add at "-" (50% = B50) is an idempotent no-op.
  c.edits.push_back(TreeEdit::add_size("-", BetSize::pot(0.5)));
  const ActionTree te(c);
  CHECK_STR_EQ(actions_at(te, "-"), "X B25 B50 B100");
  CHECK_STR_EQ(actions_at(te, "B50"), "F C R150 A300");
  CHECK_STR_EQ(actions_at(te, "B25"), "F C R75");        // new B25 branch built normally
  CHECK_STR_EQ(actions_at(te, "B100"), "F C A300");      // 3x = 300 = stack -> A300
  CHECK_STR_EQ(actions_at(te, "X"), "X B50");            // IP after X untouched

  // count_tree_nodes matches ActionTree with edits.
  const TreeCount cnt = count_tree_nodes(c, 1'000'000);
  CHECK(!cnt.exceeded);
  CHECK_EQ(cnt.nodes, int64_t(te.size()));
  CHECK_EQ(cnt.decisions[2], int64_t(te.count(Street::kRiver, NodeKind::kDecision)));

  // Min-raise clamping: facing B50 (last_raise=50 -> min_to=100), adding 10c (50+10=60) clamps to R100.
  TreeConfig mr = base;
  mr.edits.push_back(TreeEdit::add_size("B50", BetSize::constant(10)));
  CHECK_STR_EQ(actions_at(ActionTree(mr), "B50"), "F C R100 R150");

  // Explicit add_size is NOT dropped by merging_threshold.
  TreeConfig mg = river(100, 300, "50%", "");
  mg.merging_threshold = 0.5;
  mg.edits.push_back(TreeEdit::add_size("-", BetSize::pot(0.55)));  // B55 close to B50, still added
  CHECK_STR_EQ(actions_at(ActionTree(mg), "-"), "X B50 B55");
}

TEST(tree_edits_remove_action) {
  // River: pot 100, stack 200, bet 50%, 100%, no raise.
  // Root: X, B50, B100.
  // Hand count of base:
  //   root (D), X (D), B50 (D), B100 (D)
  //   X -> X(SD), B50(D -> F, C(SD)), B100(D -> F, C(SD))  => 2D, 2F, 3SD below X
  //   B50 -> F, C(SD)                                      => 1F, 1SD
  //   B100 -> F, C(SD)                                     => 1F, 1SD
  // Total base: 6 decisions, 4 folds, 5 showdowns = 15 nodes.
  TreeConfig base = river(100, 200, "50%, 100%", "");
  const ActionTree tb(base);
  CHECK_EQ(tb.count(NodeKind::kDecision), 6);
  CHECK_EQ(tb.count(NodeKind::kFold), 4);
  CHECK_EQ(tb.count(NodeKind::kShowdown), 5);
  CHECK_EQ(tb.size(), size_t(15));

  // Remove B100 at root (drops B100 + F + C = 3 nodes) and B50 at X (drops B50 + F + C = 3 nodes).
  // Expected: 4 decisions, 2 folds, 3 showdowns = 9 nodes.
  TreeConfig c = base;
  c.edits.push_back(TreeEdit::remove_action("-", "B100"));
  c.edits.push_back(TreeEdit::remove_action("X", "B50"));
  const ActionTree te(c);
  CHECK_STR_EQ(actions_at(te, "-"), "X B50");
  CHECK_STR_EQ(actions_at(te, "X"), "X B100");
  CHECK_STR_EQ(actions_at(te, "B100"), "<missing>");
  CHECK_STR_EQ(actions_at(te, "X/B50"), "<missing>");
  CHECK_EQ(te.count(NodeKind::kDecision), 4);
  CHECK_EQ(te.count(NodeKind::kFold), 2);
  CHECK_EQ(te.count(NodeKind::kShowdown), 3);
  CHECK_EQ(te.size(), size_t(9));
}

TEST(tree_edits_replace_sizes_node_and_subtree) {
  // Flop: pot 100, stack 1000; flop bet 50% raise 3x; turn bet 50% raise ""; river bet 50% raise "".
  TreeConfig base = cfg3(Street::kFlop, 100, 1000, {"50%", "3x", "50%", "", "50%", ""});
  base.max_raises = {1, 1, 1};

  // 1) scope == kNode: replaces ONLY root's bet list -> root has B33, B75, while X still has B50!
  {
    TreeConfig c = base;
    c.edits.push_back(TreeEdit::replace_sizes("-", parse_bet_sizes("33%, 75%", false), std::nullopt, -1,
                                              {true, true, true}, TreeEdit::Scope::kNode));
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "-"), "X B33 B75");
    CHECK_STR_EQ(actions_at(t, "X"), "X B50");            // child untouched
    CHECK_STR_EQ(actions_at(t, "X/X/D*"), "X B50");       // turn untouched
  }

  // 2) scope == kSubtree with player + street filter: at turn chance node X/X (or X/X/D*), replace OOP's turn bet
  //    with 100% (B100) while IP's turn bet stays 50% (B50) and river stays 50%.
  {
    TreeConfig c = base;
    c.donk_sizes[1] = parse_bet_sizes("25%", false);  // donk size on turn: replace_sizes must override it!
    c.edits.push_back(TreeEdit::replace_sizes("B50/C/D*", parse_bet_sizes("100%", false), std::nullopt,
                                              /*player=*/0, /*streets=*/{false, true, false},
                                              TreeEdit::Scope::kSubtree));
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "B50/C/D*"), "X B200");          // pot 200 -> 100% = B200 (overrides 25% donk!)
    CHECK_STR_EQ(actions_at(t, "B50/C/D*/X"), "X B100");        // IP stays 50% = B100
    CHECK_STR_EQ(actions_at(t, "B50/C/D*/X/X/D*"), "X B100");   // river stays 50% = B100
    CHECK_STR_EQ(actions_at(t, "X/B50/C/D*"), "X B50");         // other branch still uses 25% donk = B50
  }

  // 3) scope == kSubtree on a non-runout chance node directly ("X/X").
  {
    TreeConfig c = base;
    c.edits.push_back(TreeEdit::replace_sizes("X/X", parse_bet_sizes("75%", false), std::nullopt, -1,
                                              {false, true, false}, TreeEdit::Scope::kSubtree));
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "X/X/D*"), "X B75");
    CHECK_STR_EQ(actions_at(t, "X/X/D*/X"), "X B75");
    CHECK_STR_EQ(actions_at(t, "B50/C/D*"), "X B100");  // unaffected branch
  }

  // 4) Empty replacement list disables betting / raising on that subtree.
  {
    TreeConfig c = base;
    c.edits.push_back(TreeEdit::replace_sizes("X/X/D*", std::vector<BetSize>{}, std::nullopt, -1,
                                              {false, true, false}, TreeEdit::Scope::kSubtree));
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "X/X/D*"), "X");
    CHECK_STR_EQ(actions_at(t, "X/X/D*/X"), "X");
  }
}

TEST(tree_edits_raise_cap) {
  // River: pot 100, stack 10000, bet 50%, raise 3x, unlimited raises globally.
  TreeConfig base = river(100, 10000, "50%", "3x");
  base.max_raises[2] = 3;  // B50 -> R150 -> R450 -> R1350 -> F/C

  // 1) Limit mode (cap_allin = false): raise_cap = 0 at B50 -> F/C only; X/B50 still has R150.
  {
    TreeConfig c = base;
    c.edits.push_back(TreeEdit::raise_cap("B50", 0));
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "B50"), "F C");
    CHECK_STR_EQ(actions_at(t, "X/B50"), "F C R150");
  }

  // 2) Limit mode: raise_cap = 1 at B50 -> B50 has R150, B50/R150 has F/C only.
  {
    TreeConfig c = base;
    c.edits.push_back(TreeEdit::raise_cap("B50", 1));
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "B50"), "F C R150");
    CHECK_STR_EQ(actions_at(t, "B50/R150"), "F C");
  }

  // 3) NL mode (cap_allin = true): raise_cap = 1 at B50 -> B50's last raise becomes A10000!
  //    raise_cap = 2 at B50 -> B50 has R150, B50/R150 becomes A10000!
  {
    TreeConfig c = base;
    c.pio.cap_allin = true;
    c.edits.push_back(TreeEdit::raise_cap("B50", 1));
    const ActionTree t1(c);
    CHECK_STR_EQ(actions_at(t1, "B50"), "F C A10000");

    c.edits[0] = TreeEdit::raise_cap("B50", 2);
    const ActionTree t2(c);
    CHECK_STR_EQ(actions_at(t2, "B50"), "F C R150");
    CHECK_STR_EQ(actions_at(t2, "B50/R150"), "F C A10000");
  }

  // 4) Street scoping: raise_cap on flop does NOT cap raises on turn!
  {
    TreeConfig f = cfg3(Street::kFlop, 100, 10000, {"50%", "3x", "50%", "3x", "", ""});
    f.max_raises = {3, 2, 1};
    f.edits.push_back(TreeEdit::raise_cap("-", 0));
    const ActionTree t(f);
    CHECK_STR_EQ(actions_at(t, "-"), "X B50");
    CHECK_STR_EQ(actions_at(t, "B50"), "F C");                  // flop capped at 0 raises
    CHECK_STR_EQ(actions_at(t, "B50/C/D*/B100"), "F C R300");   // turn still allows raises!
  }
}

TEST(tree_edits_sequential_chaining_and_errors) {
  TreeConfig c = river(100, 1000, "50%", "3x");
  c.max_raises[2] = 2;
  // Edit 0 adds B100 at "-"; Edit 1 adds R250 at "B100"; Edit 2 removes R300 at "B100".
  c.edits.push_back(TreeEdit::add_size("-", BetSize::pot(1.0)));
  c.edits.push_back(TreeEdit::add_size("B100", BetSize::prev(2.5)));
  c.edits.push_back(TreeEdit::remove_action("B100", "R300"));
  const ActionTree t(c);
  CHECK_STR_EQ(actions_at(t, "-"), "X B50 B100");
  CHECK_STR_EQ(actions_at(t, "B100"), "F C R250");

  // Edit 0 removes B50 at "-"; Edit 1 targets B50 -> TreeEditError at index 1, field kAt.
  TreeConfig bad = river(100, 1000, "50%", "3x");
  bad.edits.push_back(TreeEdit::remove_action("-", "B50"));
  bad.edits.push_back(TreeEdit::add_size("B50", BetSize::all_in()));
  bool caught = false;
  try {
    ActionTree x(bad);
  } catch (const TreeEditError& e) {
    caught = (e.index == 1 && e.field == TreeEditError::Field::kAt);
  }
  CHECK(caught);

  // Raise-only size at opening node -> TreeEditError(0, kSize).
  TreeConfig bad_sz = river(100, 1000, "50%", "3x");
  bad_sz.edits.push_back(TreeEdit::add_size("-", BetSize::prev(3.0)));
  caught = false;
  try {
    ActionTree x(bad_sz);
  } catch (const TreeEditError& e) {
    caught = (e.index == 0 && e.field == TreeEditError::Field::kSize);
  }
  CHECK(caught);

  // Removing the only action (force_flop oop_bet with single bet) -> TreeEditError(0, kAction).
  TreeConfig bad_rm = cfg3(Street::kFlop, 100, 1000, {"50%", "", "", "", "", ""});
  bad_rm.pio.force_flop = PioTreeOptions::ForceFlop::kOopBet;
  bad_rm.edits.push_back(TreeEdit::remove_action("-", "B50"));
  caught = false;
  try {
    ActionTree x(bad_rm);
  } catch (const TreeEditError& e) {
    caught = (e.index == 0 && e.field == TreeEditError::Field::kAction);
  }
  CHECK(caught);
}

TEST(tree_edits_pio_interactions) {
  // Interaction with force_flop, dont_3bet, min_bet, allin_threshold, after_raise.
  TreeConfig c = cfg3(Street::kFlop, 100, 1000, {"50%", "3x", "50%", "3x", "", ""});
  c.max_raises = {3, 2, 1};
  c.pio.dont_3bet[0] = true;
  c.pio.min_bet = 20;
  c.pio.after_raise = BetSizeOptions::parse("40%", "2.5x");
  // Without edits: after flop B50 R150 C /, OOP's turn bet uses after_raise 40% of 400 = B160.
  CHECK_STR_EQ(actions_at(ActionTree(c), "B50/R150/C/D*"), "X B160");
  // Edit replaces turn bet sizes on that subtree to 75% (overrides after_raise!) -> B300.
  c.edits.push_back(TreeEdit::replace_sizes("B50/R150/C/D*", parse_bet_sizes("75%", false), std::nullopt, -1,
                                            {false, true, false}, TreeEdit::Scope::kSubtree));
  // Explicit add_size of 10c at "-" respects min_bet = 20 -> B20.
  c.edits.push_back(TreeEdit::add_size("-", BetSize::constant(10)));
  const ActionTree t(c);
  CHECK_STR_EQ(actions_at(t, "-"), "X B20 B50");
  CHECK_STR_EQ(actions_at(t, "B50/R150/C/D*"), "X B300");
  CHECK_STR_EQ(actions_at(t, "X/B50/R150"), "F C");  // dont_3bet blocks IP's 3-bet

  // m1: add_size at X/B50/R150 obeys dont_3bet and is rejected with TreeEditError at kAt.
  TreeConfig d3 = c;
  d3.edits.push_back(TreeEdit::add_size("X/B50/R150", BetSize::all_in()));
  bool caught_d3 = false;
  try {
    (void)ActionTree(d3);
  } catch (const TreeEditError& e) {
    caught_d3 = (e.index == 2 && e.field == TreeEditError::Field::kAt);
  }
  CHECK(caught_d3);
}

TEST(tree_edits_isomorphism) {
  // Two-tone turn QsJh2h: clubs and diamonds are isomorphic on turn/river.
  // Edit at template path X/B20/C/D* applies to EVERY turn card (both dealt and isomorphic branches).
  TreeConfig c = cfg3(Street::kFlop, 40, 80, {"50%", "", "50%", "", "a", ""});
  c.edits.push_back(TreeEdit::add_size("X/B20/C/D*", BetSize::pot(1.0)));  // pot 80 -> add B80 (all-in A60)
  c.edits.push_back(TreeEdit::remove_action("-", "B20"));                  // OOP only checks flop
  const ActionTree tree(c);
  CHECK_STR_EQ(actions_at(tree, "-"), "X");
  CHECK_STR_EQ(actions_at(tree, "X/B20/C/D*"), "X B40 A60");

  const auto board = *parse_cards("QsJh2h");
  const CardMask bm = mask_of(board);
  const std::array<PrivateHands, 2> ph = {private_hands(Range::parse("AA,KK,KQs,JTs,T9s"), bm),
                                          private_hands(Range::parse("QQ,JJ,AKs,98s,KJs"), bm)};
  // (1) Evaluation under the same (uniform) profile: iso vs non-iso agree tightly on the edited tree!
  RefSolverOptions ro_iso, ro_raw;
  ro_iso.use_isomorphism = true;
  ro_raw.use_isomorphism = false;
  ro_iso.f64_terminals = ro_raw.f64_terminals = true;
  RefSolver r_iso(tree, board, ph, ro_iso), r_raw(tree, board, ph, ro_raw);
  CHECK(r_iso.layout().num_boards(Street::kTurn) < r_raw.layout().num_boards(Street::kTurn));
  const RootValues eval_iso = r_iso.root_values(), eval_raw = r_raw.root_values();
  CHECK_NEAR(eval_iso.game_value[0], eval_raw.game_value[0], 1e-6);
  CHECK_NEAR(eval_iso.game_value[1], eval_raw.game_value[1], 1e-6);
  CHECK_NEAR(r_iso.exploitability_pct(), r_raw.exploitability_pct(), 1e-6);

  // (2) Separate training solves (see test_solver_ref.cpp: zero-regret rounding causes small per-iter drift).
  const double exp_before = r_iso.exploitability_pct();
  r_iso.iterate(30);
  r_raw.iterate(30);
  const RootValues rv_iso = r_iso.root_values(), rv_raw = r_raw.root_values();
  CHECK_NEAR(rv_iso.game_value[0], rv_raw.game_value[0], 0.1);
  CHECK_NEAR(rv_iso.game_value[1], rv_raw.game_value[1], 0.1);
  CHECK(r_iso.exploitability_pct() < exp_before);
  CHECK_NEAR(r_iso.exploitability_pct(), r_raw.exploitability_pct(), 0.5);

  CpuSolverOptions o_iso, o_raw;
  o_iso.use_isomorphism = true;
  o_raw.use_isomorphism = false;
  o_iso.num_threads = o_raw.num_threads = 2;
  CpuSolver s_iso(tree, board, ph, o_iso), s_raw(tree, board, ph, o_raw);
  s_iso.iterate(30);
  s_raw.iterate(30);
  const RootValues v_iso = s_iso.root_values(), v_raw = s_raw.root_values();
  CHECK_NEAR(v_iso.game_value[0], rv_iso.game_value[0], 0.1);
  CHECK_NEAR(v_raw.game_value[0], rv_raw.game_value[0], 0.1);
  CHECK_NEAR(v_iso.game_value[0], v_raw.game_value[0], 0.1);
}

TEST(tree_edits_from_stored_roundtrip_and_validation) {
  // Round-trip edited flop tree (with all-in runout, chance nodes, bets, raises) through ActionTree::from_stored.
  TreeConfig c = cfg3(Street::kFlop, 55, 200, {"33%", "3x", "75%", "", "75%", ""}, 1.5, 0.15, 0.1);
  c.edits.push_back(TreeEdit::add_size("-", BetSize::all_in()));
  c.edits.push_back(TreeEdit::remove_action("X", "B18"));
  const ActionTree orig(c);
  const auto recs = export_stored(orig);
  // Pass a config with DIFFERENT sizes/no edits to prove from_stored uses stored records, not config.sizes!
  TreeConfig minimal;
  minimal.initial_street = c.initial_street;
  minimal.starting_pot = c.starting_pot;
  minimal.effective_stack = c.effective_stack;
  const ActionTree rebuilt = ActionTree::from_stored(minimal, recs);
  CHECK_EQ(tree_hash(rebuilt), tree_hash(orig));
  CHECK_EQ(rebuilt.size(), orig.size());
  CHECK_EQ(rebuilt.max_depth(), orig.max_depth());
  for (int s = 0; s < kNumStreets; ++s)
    for (int k = 0; k < 4; ++k) CHECK_EQ(rebuilt.count(Street(s), NodeKind(k)), orig.count(Street(s), NodeKind(k)));

  // Corruptions must throw std::invalid_argument.
  auto expect_throw = [&](std::vector<StoredTreeNode> bad) {
    bool threw = false;
    try {
      (void)ActionTree::from_stored(minimal, bad);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  };
  expect_throw({});  // empty
  {
    auto b = recs;
    b[0].pot += 1;  // bad pot
    expect_throw(b);
  }
  {
    auto b = recs;
    b[1].child_index = 99;  // out of range child_index
    expect_throw(b);
  }
  {
    auto b = recs;
    b[1].parent = 5;  // parent >= self
    expect_throw(b);
  }
  {
    auto b = recs;
    b[0].num_children += 1;  // missing child
    expect_throw(b);
  }
  // Illegal poker state transition checks (adversarial review):
  // Find a flop kBet child and corrupt its kind to kShowdown, or corrupt a kCheck to lead to OOP.
  {
    auto b = recs;
    for (size_t i = 1; i < b.size(); ++i) {
      if (b[i].action.kind == ActionKind::kBet) {
        b[i].commit[0] = b[size_t(b[i].parent)].commit[0];  // bet didn't increase commit
        b[i].pot = minimal.starting_pot + b[i].commit[0] + b[i].commit[1];
        expect_throw(b);
        break;
      }
    }
  }
  {
    auto b = recs;
    for (size_t i = 1; i < b.size(); ++i) {
      if (b[i].action.kind == ActionKind::kCheck && b[size_t(b[i].parent)].player == 0) {
        b[i].player = 0;  // OOP check must lead to IP decision, not OOP
        expect_throw(b);
        break;
      }
    }
  }
}

TEST(tree_edits_describe_tree_core) {
  TreeConfig c = river(100, 300, "50%", "3x");
  c.edits.push_back(TreeEdit::add_size("-", BetSize::pot(1.0)));
  const ActionTree t(c);
  const TreeSummary s1 = describe_tree(t);
  const TreeSummary s2 = describe_tree(c);
  CHECK_EQ(s1.total_nodes, int64_t(t.size()));
  CHECK_EQ(s2.total_nodes, s1.total_nodes);
  CHECK_EQ(s1.nodes.size(), t.size());
  CHECK_EQ(s1.decisions[2], int64_t(t.count(Street::kRiver, NodeKind::kDecision)));
  CHECK_EQ(s1.max_depth, t.max_depth());
  CHECK_STR_EQ(s1.nodes[0].path, "-");
  CHECK_EQ(s1.nodes[0].parent, -1);
  CHECK_EQ(s1.nodes[0].pot, 100);
  CHECK_EQ(s1.nodes[0].actions.size(), size_t(3));  // X, B50, B100
  for (size_t i = 1; i < s1.nodes.size(); ++i) {
    CHECK(s1.nodes[i].parent >= 0 && s1.nodes[i].parent < int32_t(i));
    CHECK_EQ(s1.nodes[i].depth, uint16_t(s1.nodes[size_t(s1.nodes[i].parent)].depth + 1));
  }
}

// M1: subtree edits (replace_sizes subtree, raise_cap) replay earlier edits under the regenerated node in order.
TEST(tree_edits_subtree_replay_m1) {
  // Repro 1: remove X/B50, then replace_sizes at "-" with raise sizes only -> X stays X B100, B50 gets R100.
  {
    TreeConfig c = river(100, 300, "50%, 100%", "3x");
    c.edits = {TreeEdit::remove_action("X", "B50"),
               TreeEdit::replace_sizes("-", std::nullopt, parse_bet_sizes("2x", true))};
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "X"), "X B100");
    CHECK_STR_EQ(actions_at(t, "B50"), "F C R100");
  }
  // Repro 2: raise_cap B50=0, then replace_sizes at "-" with same bet sizes -> B50 keeps cap 0 (F C).
  {
    TreeConfig c = river(100, 10000, "50%", "3x");
    c.edits = {TreeEdit::raise_cap("B50", 0), TreeEdit::replace_sizes("-", parse_bet_sizes("50%", false), std::nullopt)};
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "B50"), "F C");
    CHECK_STR_EQ(actions_at(t, "X/B50"), "F C R150");
  }
  // Repro 3: add X/B200, then raise_cap at "-" -> X keeps B200.
  {
    TreeConfig c = river(100, 10000, "50%", "3x");
    c.edits = {TreeEdit::add_size("X", BetSize::pot(2.0)), TreeEdit::raise_cap("-", 3)};
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "X"), "X B50 B200");
  }
  // Child raise_cap survives ancestor raise_cap; later same-node raise_cap supersedes earlier same-node raise_cap.
  {
    TreeConfig c = river(100, 10000, "50%", "3x");
    c.edits = {TreeEdit::raise_cap("B50", 0), TreeEdit::raise_cap("-", 5)};
    CHECK_STR_EQ(actions_at(ActionTree(c), "B50"), "F C");
    CHECK_STR_EQ(actions_at(ActionTree(c), "X/B50"), "F C R150");

    TreeConfig same = river(100, 10000, "50%", "3x");
    same.edits = {TreeEdit::raise_cap("B50", 0), TreeEdit::raise_cap("B50", 1)};
    CHECK_STR_EQ(actions_at(ActionTree(same), "B50"), "F C R150");
    CHECK_STR_EQ(actions_at(ActionTree(same), "B50/R150"), "F C");
  }
  // Earlier edit on a path legitimately replaced by a later ancestor replace_sizes is skipped cleanly during replay.
  {
    TreeConfig c = river(100, 10000, "50%", "3x");
    c.edits = {TreeEdit::remove_action("B50", "R150"),
               TreeEdit::replace_sizes("-", parse_bet_sizes("100%", false), std::nullopt)};
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "-"), "X B100");
    CHECK_STR_EQ(actions_at(t, "B50"), "<missing>");
    CHECK_STR_EQ(actions_at(t, "B100"), "F C R300");
  }
  // Mixed sequence: add_size + remove_action + raise_cap + node-scope replace_sizes, followed by subtree edits.
  {
    TreeConfig c = river(100, 10000, "50%, 100%", "3x");
    c.edits = {
        TreeEdit::remove_action("-", "B100"),               // root: X B50
        TreeEdit::add_size("X", BetSize::pot(2.0)),         // X: X B50 B100 B200
        TreeEdit::remove_action("X", "B50"),                // X: X B100 B200
        TreeEdit::raise_cap("B50", 0),                      // B50: F C
        TreeEdit::replace_sizes("X/B100", std::nullopt, parse_bet_sizes("2.5x", true), -1, {true, true, true},
                                TreeEdit::Scope::kNode),    // X/B100: F C R250
        TreeEdit::replace_sizes("-", std::nullopt, parse_bet_sizes("2x", true)),  // subtree raises = 2x
        TreeEdit::raise_cap("-", 4),                        // root street cap = 4
    };
    const ActionTree t(c);
    CHECK_STR_EQ(actions_at(t, "-"), "X B50");           // same-node remove_action survived raise-only replace + cap
    CHECK_STR_EQ(actions_at(t, "X"), "X B100 B200");     // add + remove under "-" both survived
    CHECK_STR_EQ(actions_at(t, "B50"), "F C");           // B50 cap=0 survived
    CHECK_STR_EQ(actions_at(t, "X/B100"), "F C R250");   // node-scope raise replace survived
    CHECK_STR_EQ(actions_at(t, "X/B200"), "F C R400");   // new subtree raise=2x applied to B200
  }
}

// M2: count_tree_nodes materializes only sparse edit-path nodes (O(edits)) and accepts trees pruned below the limit.
TEST(tree_edits_sparse_counting_and_pruning_m2) {
  // (1) ~200k-node flop tree with 1 edit: materialized_nodes stays tiny (<< total nodes) and count is exact.
  {
    TreeConfig c = cfg3(Street::kFlop, 55, 975,
                        {"25%, 33%, 50%, 75%, 100%, 150%", "2.5x, 4x", "25%, 33%, 50%, 75%, 100%, 150%", "2.5x, 4x",
                         "25%, 33%, 50%, 75%, 100%, 150%", "2.5x, 4x"});
    c.max_raises = {3, 3, 3};
    c.pio.cap_allin = true;
    const TreeCount base = count_tree_nodes(c, 1'000'000);
    CHECK(!base.exceeded && base.nodes > 100'000);
    CHECK_EQ(base.materialized_nodes, 0);

    TreeConfig e1 = c;
    e1.edits = {TreeEdit::raise_cap("-", 3)};
    const TreeCount ce1 = count_tree_nodes(e1, 1'000'000);
    CHECK(!ce1.exceeded);
    CHECK_EQ(ce1.nodes, base.nodes);
    CHECK(ce1.materialized_nodes <= 4);

    TreeConfig e2 = c;
    e2.edits = {TreeEdit::remove_action("X", "B14")};
    const TreeCount ce2 = count_tree_nodes(e2, 1'000'000);
    CHECK(!ce2.exceeded && ce2.nodes < base.nodes);
    CHECK(ce2.materialized_nodes <= 32);
  }
  // (2) >1M-node tree with a no-op raise_cap: rejected early with <= 4 materialized nodes.
  {
    TreeConfig big = cfg3(Street::kFlop, 55, 975,
                          {"20%, 25%, 33%, 50%, 75%, 100%, 125%, 150%", "2.5x, 3x, 4x",
                           "20%, 25%, 33%, 50%, 75%, 100%, 125%, 150%", "2.5x, 3x, 4x",
                           "20%, 25%, 33%, 50%, 75%, 100%, 125%, 150%", "2.5x, 3x, 4x"});
    big.max_raises = {3, 3, 3};
    big.pio.cap_allin = true;
    CHECK(count_tree_nodes(big, 1'000'000).exceeded);

    TreeConfig big_noop = big;
    big_noop.edits = {TreeEdit::raise_cap("-", 3)};
    const TreeCount cb = count_tree_nodes(big_noop, 1'000'000);
    CHECK(cb.exceeded);
    CHECK(cb.materialized_nodes <= 4);

    // (3) Same >1M-node base tree, pruned below 1M by edits -> ACCEPTED (not rejected on unedited tree!).
    TreeConfig big_pruned = big;
    big_pruned.edits = {TreeEdit::replace_sizes("-", parse_bet_sizes("50%", false), parse_bet_sizes("3x", true))};
    const TreeCount cp = count_tree_nodes(big_pruned, 1'000'000);
    CHECK(!cp.exceeded && cp.nodes > 0 && cp.nodes < 1'000'000);
    CHECK(cp.materialized_nodes <= 4);
  }
}

// m1: add_size obeys force_allin_threshold, pio.allin_threshold, raise cap, don't-3bet, cap_allin, force_flop.
TEST(tree_edits_add_size_rules_m1) {
  // force_allin_threshold 0.5 + 200% on river pot 100 stack 300 -> A300 (same as putting 200% in sizes list).
  {
    TreeConfig c = cfg3(Street::kRiver, 100, 300, {"", "", "", "", "50%", "3x"}, 0, 0.5, 0);
    c.edits = {TreeEdit::add_size("-", BetSize::pot(2.0))};
    CHECK_STR_EQ(actions_at(ActionTree(c), "-"), "X B50 A300");

    TreeConfig ref = cfg3(Street::kRiver, 100, 300, {"", "", "", "", "50%", "3x"}, 0, 0.5, 0);
    ref.sizes[2][0].bet = parse_bet_sizes("50%, 200%", false);
    CHECK_EQ(tree_hash(ActionTree(c)), tree_hash(ActionTree(ref)));
  }
  // pio.allin_threshold 0.5 + 200% -> A300.
  {
    TreeConfig c = river(100, 300, "50%", "3x");
    c.pio.allin_threshold = 0.5;
    c.edits = {TreeEdit::add_size("-", BetSize::pot(2.0))};
    CHECK_STR_EQ(actions_at(ActionTree(c), "-"), "X B50 A300");
  }
  // Raise cap 1: add_size at B50/R150 (num_raises == 1 == cap) rejected.
  {
    TreeConfig c = river(100, 10000, "50%", "3x");
    c.max_raises[2] = 1;
    c.edits = {TreeEdit::add_size("B50/R150", BetSize::prev(3.0))};
    bool caught = false;
    try {
      (void)ActionTree(c);
    } catch (const TreeEditError& e) {
      caught = (e.index == 0 && e.field == TreeEditError::Field::kAt);
    }
    CHECK(caught);
  }
  // NL cap mode (cap_allin): add_size on the last allowed raise turns into all-in.
  {
    TreeConfig c = river(100, 300, "50%", "");
    c.max_raises[2] = 1;
    c.pio.cap_allin = true;
    c.edits = {TreeEdit::add_size("B50", BetSize::prev(2.0))};
    CHECK_STR_EQ(actions_at(ActionTree(c), "B50"), "F C A300");
  }
  // force_flop kOopCheckIpBet forbids adding a bet at OOP flop root.
  {
    TreeConfig c = cfg3(Street::kFlop, 100, 1000, {"50%", "", "50%", "", "50%", ""});
    c.pio.force_flop = PioTreeOptions::ForceFlop::kOopCheckIpBet;
    c.edits = {TreeEdit::add_size("-", BetSize::pot(0.5))};
    bool caught = false;
    try {
      (void)ActionTree(c);
    } catch (const TreeEditError& e) {
      caught = (e.index == 0 && e.field == TreeEditError::Field::kAt);
    }
    CHECK(caught);
  }
}

// m2: node-scope replace_sizes matching nothing throws TreeEditError(idx, kEdit).
TEST(tree_edits_node_replace_noop_errors_m2) {
  auto expect_kedit = [](const TreeConfig& c) {
    bool caught = false;
    try {
      (void)ActionTree(c);
    } catch (const TreeEditError& e) {
      caught = (e.index == 0 && e.field == TreeEditError::Field::kEdit);
    }
    CHECK(caught);
  };
  // Wrong seat (IP at OOP node "-").
  {
    TreeConfig c = river(100, 300, "50%", "3x");
    c.edits = {TreeEdit::replace_sizes("-", parse_bet_sizes("75%", false), std::nullopt, /*player=*/1,
                                       {true, true, true}, TreeEdit::Scope::kNode)};
    expect_kedit(c);
  }
  // Street not in `streets` (flop-only at river node "-").
  {
    TreeConfig c = river(100, 300, "50%", "3x");
    c.edits = {TreeEdit::replace_sizes("-", parse_bet_sizes("75%", false), std::nullopt, -1,
                                       /*streets=*/{true, false, false}, TreeEdit::Scope::kNode)};
    expect_kedit(c);
  }
  // Bet-only at facing node "B50".
  {
    TreeConfig c = river(100, 300, "50%", "3x");
    c.edits = {TreeEdit::replace_sizes("B50", parse_bet_sizes("75%", false), std::nullopt, -1, {true, true, true},
                                       TreeEdit::Scope::kNode)};
    expect_kedit(c);
  }
  // Raise-only at opening node "-".
  {
    TreeConfig c = river(100, 300, "50%", "3x");
    c.edits = {TreeEdit::replace_sizes("-", std::nullopt, parse_bet_sizes("2x", true), -1, {true, true, true},
                                       TreeEdit::Scope::kNode)};
    expect_kedit(c);
  }
}

// Nit: add_size whose newly added child subtree fails expansion (kMaxActions overflow) reports TreeEditError at kSize.
TEST(tree_edits_add_size_subtree_expand_error) {
  TreeConfig c = cfg3(Street::kRiver, 100, 10000,
                      {"", "", "", "", "10%", "50%,60%,70%,80%,90%,100%,110%,120%,130%,140%,150%,160%,170%,180%"},
                      3.0, 0, 0);
  c.max_raises[2] = 1;
  // Base tree is valid: at B10, pot_after_call=120, 10+3*120=370 < 10000 so add_allin doesn't fire (16 actions).
  CHECK(ActionTree(c).size() > 0);
  // Adding B2000 makes pot_after_call=4100 -> 14 distinct raises in [4050, 9380] plus add_allin A10000 -> 17 actions!
  c.edits = {TreeEdit::add_size("-", BetSize::constant(2000))};
  bool caught = false;
  try {
    (void)ActionTree(c);
  } catch (const TreeEditError& e) {
    caught = (e.index == 0 && e.field == TreeEditError::Field::kSize);
  }
  CHECK(caught);
}

// m3: ActionTree::from_stored rejects mislabeled amounts, kinds, non-canonical child order, and fuzzed mutations.
TEST(tree_edits_from_stored_fuzz_and_mislabeled_m3) {
  TreeConfig c = cfg3(Street::kTurn, 100, 200, {"", "", "50%", "3x", "50%, a", "2x"});
  const ActionTree orig(c);
  const auto recs = export_stored(orig);
  TreeConfig minimal;
  minimal.initial_street = c.initial_street;
  minimal.starting_pot = c.starting_pot;
  minimal.effective_stack = c.effective_stack;

  auto expect_reject = [&](const std::vector<StoredTreeNode>& b) {
    bool threw = false;
    try {
      (void)ActionTree::from_stored(minimal, b);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  };

  // Explicit mislabel checks: wrong amount, bet->allin, bet->raise, swapped root children, swapped F/C.
  size_t bet_idx = 0;
  for (size_t i = 1; i < recs.size(); ++i)
    if (recs[i].action.kind == ActionKind::kBet) {
      bet_idx = i;
      break;
    }
  CHECK(bet_idx > 0);
  {
    auto b = recs;
    b[bet_idx].action.amount += 1;  // amount != street commit
    expect_reject(b);
  }
  {
    auto b = recs;
    b[bet_idx].action.kind = ActionKind::kAllIn;  // commit < effective_stack
    expect_reject(b);
  }
  {
    auto b = recs;
    b[bet_idx].action.kind = ActionKind::kRaise;  // not facing a bet
    expect_reject(b);
  }
  {
    auto b = recs;
    std::vector<size_t> root_kids;
    for (size_t i = 1; i < b.size(); ++i)
      if (b[i].parent == 0) root_kids.push_back(i);
    CHECK(root_kids.size() >= 2);
    std::swap(b[root_kids[0]].child_index, b[root_kids[1]].child_index);
    expect_reject(b);
  }

  // Deterministic fuzz loop modeled on fuzz_stored.cpp: every differing mutation must be rejected.
  std::mt19937 rng(12345);
  int accepted_different = 0;
  for (int it = 0; it < 2000; ++it) {
    auto b = recs;
    const size_t i = rng() % b.size();
    StoredTreeNode& r = b[i];
    const int field = int(rng() % 10);
    const int delta = int(rng() % 7) - 3;
    switch (field) {
      case 0: r.parent += delta; break;
      case 1: r.kind = NodeKind(rng() % 4); break;
      case 2: r.street = Street(rng() % 3); break;
      case 3: r.player = uint8_t(rng() % 2); break;
      case 4: r.action.kind = ActionKind(rng() % 8); break;
      case 5: r.action.amount += delta * 10; break;
      case 6: r.child_index = uint8_t(rng() % 4); break;
      case 7:
        r.commit[rng() % 2] += delta * 10;
        r.pot = minimal.starting_pot + r.commit[0] + r.commit[1];
        break;
      case 8: r.runout = !r.runout; break;
      case 9: {
        const size_t j = rng() % b.size();
        if (b[j].parent == r.parent) std::swap(b[j].child_index, r.child_index);
        break;
      }
    }
    try {
      const ActionTree t = ActionTree::from_stored(minimal, b);
      if (tree_hash(t) != tree_hash(orig)) ++accepted_different;
    } catch (const std::invalid_argument&) {
    }
  }
  CHECK_EQ(accepted_different, 0);
}

// E8b: bet-size provenance for multi-expression sizes, merging, donk, after_raise, and min-bet clamping.
TEST(tree_provenance_config_merge_and_multi_source) {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  // On turn pot 100, stack 400:
  //   50% -> 50, 50c -> 50 (two direct sources!), 45% -> 45 (merged into 50 since (1+0.5)/(1+0.45)=1.034 <= 1.15).
  c.sizes[1][0] = BetSizeOptions::parse("50%, 50c, 45%", "3x");
  c.sizes[1][1] = BetSizeOptions::parse("50%", "2.8x, 45%, e");
  c.sizes[2][0] = BetSizeOptions::parse("50%", "");
  c.sizes[2][1] = BetSizeOptions::parse("50%", "");
  c.donk_sizes[2] = parse_bet_sizes("33%", false);
  c.pio.after_raise = BetSizeOptions::parse("75%", "2.5x");
  c.pio.min_bet = 10;
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0.15;
  c.max_raises = {-1, 2, 1};

  const ActionTree tree(c);
  CHECK(tree.has_provenance());
  const TreeSummary sum = describe_tree(tree);
  auto find_node = [&](const std::string& path) -> const TreeNodeSummary* {
    for (const TreeNodeSummary& n : sum.nodes)
      if (n.path == path) return &n;
    return nullptr;
  };

  // Root "-": X, B50 (from 50%, 50c direct + 45% merged).
  const TreeNodeSummary* root = find_node("-");
  CHECK(root != nullptr);
  CHECK_EQ(root->actions.size(), size_t(2));
  CHECK_EQ(root->action_provenance.size(), size_t(2));
  CHECK(root->action_provenance[0].sources.empty());  // Check has no bet-size provenance
  const ActionProvenance& b50 = root->action_provenance[1];
  CHECK_NEAR(b50.merging_threshold, 0.15, 1e-12);
  CHECK_EQ(b50.sources.size(), size_t(3));
  CHECK(b50.sources[0].kind == SizeSourceKind::kConfigBet && b50.sources[0].street == Street::kTurn &&
        b50.sources[0].seat == 0 && b50.sources[0].expr == "50%" && !b50.sources[0].merged &&
        b50.sources[0].original_amount == 50 && b50.sources[0].edit_index == -1);
  CHECK(b50.sources[1].kind == SizeSourceKind::kConfigBet && b50.sources[1].expr == "50c" && !b50.sources[1].merged &&
        b50.sources[1].original_amount == 50);
  CHECK(b50.sources[2].kind == SizeSourceKind::kConfigBet && b50.sources[2].expr == "45%" && b50.sources[2].merged &&
        b50.sources[2].original_amount == 45);

  // Facing B50: IP raise list "2.8x, 45%, e" at pot_after_call=200, stack_after_call=350, prev=50:
  //   2.8x -> 140, 45% -> 50 + 90 = 140, e (2 streets: ratio=(200+700)/200=4.5, f=(sqrt(4.5)-1)/2=0.5607) -> 50+112=162.
  //   (1 + 112/200) / (1 + 90/200) = 1.56 / 1.45 = 1.0758 <= 1.15 -> BOTH 2.8x and 45% (140) merge into e (162)!
  const TreeNodeSummary* b50_node = find_node("B50");
  CHECK(b50_node != nullptr);
  CHECK_EQ(b50_node->actions.size(), size_t(3));  // F, C, R162
  CHECK_STR_EQ(to_string(b50_node->actions[2]), "R162");
  const ActionProvenance& r162 = b50_node->action_provenance[2];
  CHECK_NEAR(r162.merging_threshold, 0.15, 1e-12);
  CHECK_EQ(r162.sources.size(), size_t(3));
  CHECK(r162.sources[0].kind == SizeSourceKind::kConfigRaise && r162.sources[0].seat == 1 &&
        r162.sources[0].expr == "e" && !r162.sources[0].merged && r162.sources[0].original_amount == 162);
  CHECK(r162.sources[1].expr == "2.8x" && r162.sources[1].merged && r162.sources[1].original_amount == 140);
  CHECK(r162.sources[2].expr == "45%" && r162.sources[2].merged && r162.sources[2].original_amount == 140);

  // Donk bet on river after X/B50/C/D* (OOP called IP's turn bet -> donk_sizes[river] "33%"):
  const TreeNodeSummary* donk_node = find_node("X/B50/C/D*");
  CHECK(donk_node != nullptr && donk_node->actions.size() == 2);
  CHECK(donk_node->action_provenance[1].sources.size() == 1);
  CHECK(donk_node->action_provenance[1].sources[0].kind == SizeSourceKind::kConfigDonk &&
        donk_node->action_provenance[1].sources[0].street == Street::kRiver &&
        donk_node->action_provenance[1].sources[0].seat == 0 &&
        donk_node->action_provenance[1].sources[0].expr == "33%");

  // After a turn raise (B50/R162/C/D*), pio.after_raise replaces the river bet list ("75%"):
  const TreeNodeSummary* after_raise_node = find_node("B50/R162/C/D*");
  CHECK(after_raise_node != nullptr && after_raise_node->actions.size() == 2);
  CHECK(after_raise_node->action_provenance[1].sources.size() == 1);
  CHECK(after_raise_node->action_provenance[1].sources[0].kind == SizeSourceKind::kAfterRaiseBet &&
        after_raise_node->action_provenance[1].sources[0].expr == "75%");
}

// E8b: bet-size provenance for all-in rules (add_allin, add_allin_spr, allin_threshold, force_allin_spr, cap_allin).
TEST(tree_provenance_min_clamp) {
  // A size below the minimum bet / raise is raised to it (clamped_min); when that minimum is the stack or more the
  // action is the all-in, still clamped_min, with original_amount at most the stack.
  auto action_prov = [](const TreeSummary& sum, const std::string& path, const std::string& act) -> const ActionProvenance* {
    for (const TreeNodeSummary& n : sum.nodes)
      if (n.path == path)
        for (size_t a = 0; a < n.actions.size(); ++a)
          if (to_string(n.actions[a]) == act) return &n.action_provenance[a];
    return nullptr;
  };
  {
    TreeConfig c = river(100, 300, "5%", "");
    c.pio.min_bet = 10;
    const TreeSummary sum = describe_tree(ActionTree(c));
    const ActionProvenance* p = action_prov(sum, "-", "B10");
    CHECK(p != nullptr);
    if (p) {
      CHECK_EQ(p->sources.size(), size_t(1));
      CHECK(p->sources[0].expr == "5%" && p->sources[0].clamped_min && p->sources[0].original_amount == 10);
    }
  }
  {
    const TreeSummary sum = describe_tree(ActionTree(river(100, 90, "55%", "1.5x")));  // min-raise to 110 > 90
    const ActionProvenance* p = action_prov(sum, "B55", "A90");
    CHECK(p != nullptr);
    if (p) {
      CHECK_EQ(p->sources.size(), size_t(1));
      CHECK(p->sources[0].kind == SizeSourceKind::kConfigRaise && p->sources[0].expr == "1.5x");
      CHECK(p->sources[0].clamped_min && p->sources[0].original_amount == 90);
    }
  }
}

TEST(tree_provenance_allin_rules) {
  auto has_kind = [](const ActionProvenance& p, SizeSourceKind k, int32_t edit_idx = -1) {
    for (const SizeSource& s : p.sources)
      if (s.kind == k && s.edit_index == edit_idx) return true;
    return false;
  };

  // 1) allin_threshold promotes "75%" (75 > 67% of stack 100) to A100.
  {
    TreeConfig c = river(100, 100, "75%", "");
    c.pio.allin_threshold = 0.67;
    const TreeSummary sum = describe_tree(ActionTree(c));
    CHECK_EQ(sum.nodes[0].actions.size(), size_t(2));
    CHECK_STR_EQ(to_string(sum.nodes[0].actions[1]), "A100");
    const ActionProvenance& p = sum.nodes[0].action_provenance[1];
    CHECK(has_kind(p, SizeSourceKind::kConfigBet));
    CHECK(has_kind(p, SizeSourceKind::kAllInThreshold));
    CHECK_EQ(p.sources[0].original_amount, 75);
  }

  // 2) force_allin_threshold promotes "80%" (stack left 20 <= 0.15 * 260 = 39) to A100.
  {
    TreeConfig c = river(100, 100, "80%", "");
    c.force_allin_threshold = 0.15;
    const TreeSummary sum = describe_tree(ActionTree(c));
    CHECK_STR_EQ(to_string(sum.nodes[0].actions[1]), "A100");
    const ActionProvenance& p = sum.nodes[0].action_provenance[1];
    CHECK(has_kind(p, SizeSourceKind::kConfigBet));
    CHECK(has_kind(p, SizeSourceKind::kForceAllInSpr));
    CHECK_EQ(p.sources[0].original_amount, 80);
  }

  // 3) Pio add_allin + add_allin_threshold both add A100 alongside B50.
  {
    TreeConfig c = river(100, 100, "50%", "");
    c.pio.add_allin[2][0] = true;
    c.add_allin_threshold = 1.5;
    const TreeSummary sum = describe_tree(ActionTree(c));
    CHECK_EQ(sum.nodes[0].actions.size(), size_t(3));  // X, B50, A100
    const ActionProvenance& p = sum.nodes[0].action_provenance[2];
    CHECK(has_kind(p, SizeSourceKind::kAddAllIn));
    CHECK(has_kind(p, SizeSourceKind::kAddAllInSpr));
  }

  // 4) NL cap_allin converts last raise to all-in (both top-level max_raises and raise_cap edit).
  {
    TreeConfig c = river(100, 300, "50%", "2.5x");
    c.max_raises[2] = 1;
    c.pio.cap_allin = true;
    const TreeSummary sum = describe_tree(ActionTree(c));
    const TreeNodeSummary* b50 = nullptr;
    for (const auto& n : sum.nodes)
      if (n.path == "B50") b50 = &n;
    CHECK(b50 != nullptr && b50->actions.size() == 3);
    CHECK_STR_EQ(to_string(b50->actions[2]), "A300");
    CHECK(has_kind(b50->action_provenance[2], SizeSourceKind::kConfigRaise));
    CHECK(has_kind(b50->action_provenance[2], SizeSourceKind::kRaiseCapAllIn, -1));
  }
  {
    TreeConfig c = river(100, 300, "50%", "2.5x");
    c.pio.cap_allin = true;
    c.edits.push_back(TreeEdit::raise_cap("B50", 1));
    const TreeSummary sum = describe_tree(ActionTree(c));
    const TreeNodeSummary* b50 = nullptr;
    for (const auto& n : sum.nodes)
      if (n.path == "B50") b50 = &n;
    CHECK(b50 != nullptr && b50->actions.size() == 3);
    CHECK_STR_EQ(to_string(b50->actions[2]), "A300");
    CHECK(has_kind(b50->action_provenance[2], SizeSourceKind::kRaiseCapAllIn, 0));
  }
}

// E8b: tree-edit provenance (add_size new & duplicate, replace_sizes node & subtree) and from_stored unknown/restore.
TEST(tree_provenance_edits_and_from_stored) {
  TreeConfig c = river(100, 300, "50%", "2.5x");
  BetSize s100 = BetSize::pot(1.0);
  s100.text = "100";
  BetSize s50 = BetSize::pot(0.5);
  s50.text = "50";
  BetSize s75 = BetSize::pot(0.75);
  s75.text = "75";
  c.edits.push_back(TreeEdit::add_size("-", s100));                                            // edit 0: new B100
  c.edits.push_back(TreeEdit::add_size("-", s50));                                             // edit 1: dup B50
  c.edits.push_back(TreeEdit::replace_sizes("X", std::vector<BetSize>{s75}, std::nullopt, -1,  // edit 2: node replace
                                            {true, true, true}, TreeEdit::Scope::kNode));

  const ActionTree tree(c);
  const TreeSummary sum = describe_tree(tree);
  // Root "-": X, B50 (config "50%" + edit 1 "50"), B100 (edit 0 "100").
  CHECK_EQ(sum.nodes[0].actions.size(), size_t(3));
  CHECK_EQ(sum.nodes[0].action_provenance[1].sources.size(), size_t(2));
  CHECK(sum.nodes[0].action_provenance[1].sources[0].kind == SizeSourceKind::kConfigBet);
  CHECK(sum.nodes[0].action_provenance[1].sources[1].kind == SizeSourceKind::kEditAddSize &&
        sum.nodes[0].action_provenance[1].sources[1].edit_index == 1 &&
        sum.nodes[0].action_provenance[1].sources[1].expr == "50");
  CHECK_EQ(sum.nodes[0].action_provenance[2].sources.size(), size_t(1));
  CHECK(sum.nodes[0].action_provenance[2].sources[0].kind == SizeSourceKind::kEditAddSize &&
        sum.nodes[0].action_provenance[2].sources[0].edit_index == 0 &&
        sum.nodes[0].action_provenance[2].sources[0].expr == "100");

  // Node "X": X, B75 (edit 2 "75").
  const TreeNodeSummary* xnode = nullptr;
  for (const auto& n : sum.nodes)
    if (n.path == "X") xnode = &n;
  CHECK(xnode != nullptr && xnode->actions.size() == 2 && to_string(xnode->actions[1]) == "B75");
  CHECK_EQ(xnode->action_provenance[1].sources.size(), size_t(1));
  CHECK(xnode->action_provenance[1].sources[0].kind == SizeSourceKind::kEditReplaceSizes &&
        xnode->action_provenance[1].sources[0].edit_index == 2 &&
        xnode->action_provenance[1].sources[0].expr == "75");

  // from_stored without provenance -> has_provenance() == false, describe_tree leaves action_provenance empty.
  ActionTree stored = ActionTree::from_stored(c, export_stored(tree));
  CHECK(!stored.has_provenance());
  const TreeSummary stored_sum = describe_tree(stored);
  CHECK(stored_sum.nodes[0].action_provenance.empty());

  // set_provenance restores it identically; bad sizes / indices throw.
  bool bad_size = false;
  try {
    stored.set_provenance(tree.provenance_pool(), {});
  } catch (const std::invalid_argument&) {
    bad_size = true;
  }
  CHECK(bad_size);
  stored.set_provenance(tree.provenance_pool(), tree.node_provenance_ids());
  CHECK(stored.has_provenance());
  const TreeSummary restored_sum = describe_tree(stored);
  CHECK(restored_sum.nodes[0].action_provenance == sum.nodes[0].action_provenance);
}
