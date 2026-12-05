// cpu_ref (M3): DCFR + best response, checked against closed forms, isomorphism on/off, and
// postflop-solver references (.pfsref files; skipped with a note when absent).
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <sstream>
#include <unordered_map>

#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/solver_ref.hpp"
#include "test_data.hpp"
#include "alloc_counter.hpp"
#include "test_framework.hpp"
#include "solver_test_util.hpp"

// Allocation counting (tests/alloc_counter.cpp): checks that iterate() / exploitability() do not allocate.
using gs::test::g_allocs;
using gs::test::g_count_allocs;

using namespace gs;
using namespace gs::test;

// ---------------------------------------------------------------------------
// DCFR parameters (postflop-solver's DiscountParams)
// ---------------------------------------------------------------------------

TEST(solver_ref_discount_factors_match_pfs) {
  const DcfrParams p;
  // t = 0: alpha 0 (t_a = 0), gamma 0 (fresh average), beta always 1/2.
  auto d0 = discount_factors(p, 0);
  CHECK_EQ(d0.alpha, 0.f);
  CHECK_EQ(d0.beta, 0.5f);
  CHECK_EQ(d0.gamma, 0.f);
  // Resets at 1, 4, 16, 64: gamma 0 there.
  for (uint32_t t : {1u, 4u, 16u, 64u, 256u}) CHECK_EQ(discount_factors(p, t).gamma, 0.f);
  // t = 2: t_a = 1 -> 1/2; t_g = 1 -> (1/2)^3.
  auto d2 = discount_factors(p, 2);
  CHECK_EQ(d2.alpha, 0.5f);
  CHECK_EQ(d2.gamma, 0.125f);
  // t = 10: t_a = 9 -> 27/28; t_g = 6 -> (6/7)^3.
  auto d10 = discount_factors(p, 10);
  CHECK_NEAR(d10.alpha, 27.0 / 28.0, 1e-7);
  CHECK_NEAR(d10.gamma, std::pow(6.0 / 7.0, 3), 1e-7);
  // Without the reset gamma follows t.
  DcfrParams q;
  q.reset_at_powers_of_4 = false;
  CHECK_NEAR(discount_factors(q, 10).gamma, std::pow(10.0 / 11.0, 3), 1e-7);
}

// ---------------------------------------------------------------------------
// Closed form: polarized OOP (nuts + air) vs IP bluff-catchers, one pot-size bet, no raises.
// ---------------------------------------------------------------------------

TEST(solver_ref_closed_form_polarized_river) {
  // Board Kh8d5c3s2h: AA (6 combos) beats JJ (6) beats 76 (16 combos, no straight / flush). The hand
  // classes share no ranks, so there is no card removal between the players: N = 22 * 6.
  const auto board = cards("Kh8d5c3s2h");
  TreeConfig c = river_config(100, 1000, "100%", "");
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  c.sizes[2][1] = BetSizeOptions::parse("", "");  // IP can only check back or call / fold
  const ActionTree tree(c);
  RefSolver s(tree, board, hands_for("AA,76", "JJ", board));
  CHECK_EQ(s.num_hands(0), 22);
  CHECK_EQ(s.num_hands(1), 6);
  CHECK_NEAR(s.num_combinations(), 132.0, 1e-9);

  s.iterate(2000);
  // Theory (P = B = 100): IP calls P / (P + B) = 1/2; OOP bets every AA and bluffs so that bluffs make up
  // B / (P + 2B) = 1/3 of the betting range: 3 of the 16 76 combos. Values (pfs convention: chips won from
  // the pot, the pot counted from half the starting pot): AA bets: 1/2 (P + B) + 1/2 P = 150; 76: 0;
  // JJ: P - OOP's game value.
  const double gv_oop = 6.0 * 150.0 / 22.0;
  CHECK(s.exploitability_pct() < 0.1);
  const RootValues rv = s.root_values();
  CHECK_NEAR(rv.game_value[0], gv_oop, 0.15);
  CHECK_NEAR(rv.game_value[1], 100.0 - gv_oop, 0.15);
  CHECK_NEAR(rv.game_value[0] + rv.game_value[1], 100.0, 1e-3);

  const std::vector<float> root = s.average_strategy({0, 0});  // [check, bet] x 22 hands
  double bluff = 0, value = 0;
  for (int i = 0; i < 22; ++i) {
    const Hole h = s.hands(0)[i];
    const bool aces = rank_of(h.c1) == 12;
    (aces ? value : bluff) += root[22 + i];
    if (aces) CHECK_NEAR(rv.ev[0][i], 150.0, 0.5);
    else CHECK_NEAR(rv.ev[0][i], 0.0, 0.5);
  }
  CHECK_NEAR(value / 6.0, 1.0, 0.01);
  CHECK_NEAR(bluff / 16.0, 3.0 / 16.0, 0.01);
  // IP facing the bet: [fold, call].
  const auto bet = s.find("B100");
  CHECK(bet.has_value());
  const std::vector<float> ip = s.average_strategy(*bet);
  for (int i = 0; i < 6; ++i) CHECK_NEAR(ip[6 + i], 0.5, 0.02);
  for (int i = 0; i < 6; ++i) CHECK_NEAR(rv.ev[1][i], 100.0 - gv_oop, 0.5);
  // Equities: AA 1, 76 0, JJ 16/22.
  for (int i = 0; i < 22; ++i) CHECK_NEAR(rv.equity[0][i], rank_of(s.hands(0)[i].c1) == 12 ? 1.0 : 0.0, 1e-6);
  for (int i = 0; i < 6; ++i) CHECK_NEAR(rv.equity[1][i], 16.0 / 22.0, 1e-6);
}

// ---------------------------------------------------------------------------
// Convergence on a river spot with real ranges
// ---------------------------------------------------------------------------

TEST(solver_ref_river_exploitability_decreases) {
  const auto board = cards("QsJh2h8d3c");
  const ActionTree tree(river_config(200, 900, "33%, 75%", "3x"));
  RefSolver s(tree, board, hands_for(test::kSrpOopRange, test::kSrpIpRange, board));
  const double e0 = s.exploitability_pct();
  s.iterate(20);
  const double e20 = s.exploitability_pct();
  s.iterate(80);
  const double e100 = s.exploitability_pct();
  s.iterate(200);
  const double e300 = s.exploitability_pct();
  std::printf("    river SRP exploitability %% pot: 0:%.3f 20:%.3f 100:%.3f 300:%.4f\n", e0, e20, e100, e300);
  CHECK(e0 > e20 && e20 > e100 && e100 > e300);
  CHECK(e100 < 0.5);
  CHECK(e300 < 0.1);
  // Zero-sum: game values add up to the pot.
  const RootValues rv = s.root_values();
  CHECK_NEAR(rv.game_value[0] + rv.game_value[1], 200.0, 1e-3);
  // Best response is at least as good as the average strategy for each player.
  const auto br = s.best_response_values();
  CHECK(br[0] + 100.0 >= rv.game_value[0] - 1e-3);
  CHECK(br[1] + 100.0 >= rv.game_value[1] - 1e-3);
}

TEST(solver_ref_iterate_does_not_allocate) {
  // Turn root with isomorphism: decision, chance (with isomorphic children), turn folds, river terminals.
  const auto board = cards("Ks7s2s5h");
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  const ActionTree tree(c);
  for (const bool f64 : {false, true}) {
    RefSolverOptions o;
    o.use_isomorphism = true;
    o.f64_terminals = f64;
    RefSolver s(tree, board, hands_for("AA,KK,AK,KQs,T9s,A5s", "QQ-99,AQ,KJs,76s", board), o);
    s.iterate(1);  // warm-up: first use of the kernels' thread_local buffers
    s.exploitability();
    g_allocs = 0;
    g_count_allocs = true;
    s.iterate(3);
    const double e = s.exploitability();
    g_count_allocs = false;
    CHECK(e > 0);
    CHECK_EQ(g_allocs.load(), 0L);
  }
}

// ---------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------

TEST(solver_ref_paths_round_trip) {
  const auto board = cards("QsJh2h8d");
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 120;
  c.effective_stack = 940;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  const ActionTree tree(c);
  RefSolver s(tree, board, hands_for("AA,KK,QQ,AKs", "JJ,TT,AQs", board));
  int n = 0;
  for (const NodeRef r : s.decision_instances()) {
    const std::string p = s.path(r);
    const auto back = s.find(p);
    CHECK(back.has_value() && *back == r);
    ++n;
  }
  CHECK(n > 48);
  CHECK(!s.find("X/X/DQs").has_value());  // board card
  CHECK(!s.find("B999").has_value());
  CHECK(s.find("X/X/D3c/X").has_value());
  CHECK(s.path(*s.find("X/X/D3c/X")) == std::string("X/X/D3c/X"));
}

// ---------------------------------------------------------------------------
// Suit isomorphism on vs off
// ---------------------------------------------------------------------------

namespace {

// (1) Evaluation: the same profile gives the same best response, EVs and equities with and without
//     isomorphism (tight). (2) Training: separate solves agree to `train_tol_pct` % of the pot. They are not
//     equal iterate by iterate: regret matching is discontinuous at zero regret (ties in the game give
//     regrets that are 0 in exact arithmetic), so rounding differences between the merged and the explicit
//     subtrees (different hand orders) flip individual strategies, and DCFR amplifies that.
void check_iso_equivalence(const TreeConfig& cfg, const char* board_text, const char* oop, const char* ip,
                           int iters, double train_tol_pct) {
  const auto board = cards(board_text);
  const ActionTree tree(cfg);
  const double pot = cfg.starting_pot;
  RefSolverOptions on, off;
  on.use_isomorphism = true;
  RefSolver a(tree, board, hands_for(oop, ip, board), on);
  RefSolver b(tree, board, hands_for(oop, ip, board), off);
  CHECK(a.layout().num_boards(Street::kRiver) < b.layout().num_boards(Street::kRiver));
  a.iterate(iters);
  copy_strategy_from_iso(a, b);
  const double ea = a.exploitability(), eb = b.exploitability();
  const RootValues ra = a.root_values(), rb = b.root_values();
  double ev_diff = 0;
  for (int p = 0; p < 2; ++p) ev_diff = std::max(ev_diff, max_abs_diff(ra.ev[p], rb.ev[p]));
  std::printf("    %s same profile: exploitability %.7f (iso, %d river boards) vs %.7f (%d boards), max hand ev "
              "diff %.2e\n",
              board_text, ea, a.layout().num_boards(Street::kRiver), eb, b.layout().num_boards(Street::kRiver),
              ev_diff);
  CHECK(ea > 0);
  CHECK_NEAR(ea, eb, 1e-6 * pot);
  for (int p = 0; p < 2; ++p) {
    CHECK_NEAR(ra.game_value[p], rb.game_value[p], 1e-6 * pot);
    CHECK(max_abs_diff(ra.ev[p], rb.ev[p]) < 1e-4 * pot);
    CHECK(max_abs_diff(ra.equity[p], rb.equity[p]) < 1e-6);
  }

  RefSolver c(tree, board, hands_for(oop, ip, board), off);
  c.iterate(iters);
  const double ec = c.exploitability();
  const RootValues rc = c.root_values();
  std::printf("    %s separate solves (%d it): exploitability %.4f%% vs %.4f%% pot, game value oop %.4f vs %.4f\n",
              board_text, iters, 100 * ea / pot, 100 * ec / pot, ra.game_value[0], rc.game_value[0]);
  CHECK(100 * ea / pot < train_tol_pct && 100 * ec / pot < train_tol_pct);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(ra.game_value[p], rc.game_value[p], train_tol_pct * pot / 100.0);
}

}  // namespace

TEST(solver_ref_isomorphism_turn_equivalence) {
  // Ks7s2s5h: clubs and diamonds are interchangeable (both off the board; ranges are suit-symmetric).
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "3x"));
  check_iso_equivalence(c, "Ks7s2s5h", "AA,KK,QQ,JJ,TT,AK,AQs,KQs,QJs,JTs,T9s,98s,87s,76s,A5s,A4s",
                        "99-22,AQo,AJ,KJ,QT,JT,T8s,97s,86s,75s,65s,64s,54s", 200, 0.3);
}

TEST(solver_ref_isomorphism_flop_equivalence) {
  // Two-tone flop with all-in runouts (geometric shove sizes) to exercise turn and river chance chains with
  // nested isomorphic children.
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 100;
  c.effective_stack = 150;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse("50%", ""));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("a", ""));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("", ""));
  check_iso_equivalence(c, "QsJh2h", "AA,QQ,AK,KQs,T9s,65s", "KK,JJ,AQ,KJs,QJs,87s", 80, 0.3);
}

// ---------------------------------------------------------------------------
// pfs-independent oracles for chance weighting and flop / turn card removal
// ---------------------------------------------------------------------------


TEST(solver_ref_checkdown_ev_equals_pot_times_equity) {
  // No bets: every hand's EV is pot x equity. The equity is computed from the boards directly, so this pins
  // the chance weights (1/45, 1/44) and the turn / river chance chains, with and without isomorphism.
  for (const char* b : {"QsJh2d", "QsJh2h", "QsJh2h8d", "Ks7s2s5h"}) {
    const auto board = cards(b);
    const TreeConfig c = no_bet_config(board.size() == 3 ? Street::kFlop : Street::kTurn, 100, 400);
    const ActionTree tree(c);
    for (const bool iso : {false, true}) {
      RefSolverOptions o;
      o.use_isomorphism = iso;
      RefSolver s(tree, board,
                  hands_for("AA,KK:0.5,QQ,AK,KQs,T9s,65s,A2s", "JJ,TT,AQ:0.7,AK,KJs,QJs,87s", board), o);
      s.iterate(1);
      const RootValues rv = s.root_values();
      double worst = 0;
      for (int p = 0; p < 2; ++p)
        for (int i = 0; i < s.num_hands(p); ++i)
          worst = std::max(worst, std::fabs(double(rv.ev[p][i]) - 100.0 * rv.equity[p][i]));
      CHECK(worst < 1e-3);
      CHECK_NEAR(rv.game_value[0] + rv.game_value[1], 100.0, 1e-3);
      CHECK_NEAR(s.exploitability(), 0.0, 1e-3);  // no decisions to deviate in
    }
  }
}

TEST(solver_ref_turn_matches_brute_force) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(brute_turn_config());
  const auto hands = hands_for(kBruteOop, kBruteIp, board);
  BruteForce bf(tree, board, hands);
  // Uniform profile (no iterations yet), both terminal modes, with and without isomorphism.
  for (const bool iso : {false, true}) {
    for (const bool f64 : {false, true}) {
      RefSolverOptions o;
      o.use_isomorphism = iso;
      o.f64_terminals = f64;
      RefSolver s(tree, board, hands, o);
      check_against_brute_force(s, bf,
                                iso ? (f64 ? "turn uniform, iso, f64" : "turn uniform, iso, f32")
                                    : (f64 ? "turn uniform, f64" : "turn uniform, f32"));
    }
  }
  // A hand- and board-dependent profile at every decision instance.
  for (const bool f64 : {false, true}) {
    RefSolverOptions o;
    o.f64_terminals = f64;
    RefSolver s(tree, board, hands, o);
    load_pseudo_random_profile(s, 7);
    bf.use_profile_of(s);
    check_against_brute_force(s, bf, f64 ? "turn random profile, f64" : "turn random profile, f32");
  }
}

TEST(solver_ref_flop_matches_brute_force) {
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  BruteForce bf(tree, board, hands);
  for (const bool iso : {false, true}) {
    RefSolverOptions o;
    o.use_isomorphism = iso;
    RefSolver s(tree, board, hands, o);
    check_against_brute_force(s, bf, iso ? "flop uniform, iso" : "flop uniform");
  }
  RefSolver s(tree, board, hands);
  load_pseudo_random_profile(s, 11);
  bf.use_profile_of(s);
  check_against_brute_force(s, bf, "flop random profile");
}

// ---------------------------------------------------------------------------
// .pfsref parsing
// ---------------------------------------------------------------------------

TEST(solver_ref_pfsref_parser) {
  std::istringstream in(
      "pfsref 1\nspot T\nboard Kh8d5c3s2h\ninitial river\npot 100\nstack 1000\n"
      "sizes river 100%;-;-;-\nthresholds 0 0 0\nrange oop AA\nrange ip JJ\n"
      "hands oop 2 AdAc AhAc\nhands ip 1 JdJc\niterations 10\ntrace 10 1.5\nexploitability 1.25e0\n"
      "ev oop 60\nev ip 40\nhand_ev oop 150 0\nhand_ev ip 40\nhand_eq oop 2 1 1\nhand_eq ip 0\n"
      "node - 0 2 X B100\nstrat 0.5 0.25 0.5 0.75\nfuture_key 1 2 3\nend\n");
  const PfsRef r = parse_pfsref(in);
  CHECK(r.spot == std::string("T"));
  CHECK(r.initial == Street::kRiver);
  CHECK_EQ(r.board.size(), size_t(5));
  CHECK(r.sizes[2][0] == std::string("100%"));
  CHECK(r.sizes[2][1] == std::string(""));
  CHECK_EQ(r.hands[0].size(), size_t(2));
  CHECK_EQ(r.trace.size(), size_t(1));
  CHECK_NEAR(r.exploitability, 1.25, 1e-12);
  CHECK_NEAR(r.hand_ev[0][0], 150, 0);
  CHECK_EQ(r.hand_eq[0].size(), size_t(2));  // explicit count tolerated
  CHECK_EQ(r.nodes.size(), size_t(1));
  CHECK(r.nodes[0].actions[1] == std::string("B100"));
  CHECK_NEAR(r.nodes[0].strategy[3], 0.75, 0);
  const TreeConfig c = r.tree_config();
  CHECK_EQ(c.starting_pot, 100);
  CHECK_EQ(c.sizes[2][0].bet.size(), size_t(1));
  CHECK(c.sizes[2][1].bet.empty());
  bool threw = false;
  try {
    std::istringstream bad("pfsref 1\nboard Kh8d5c3s2h\nnode - 0 1 X\nend\n");
    parse_pfsref(bad);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
}

// ---------------------------------------------------------------------------
// Cross-check against postflop-solver references
// ---------------------------------------------------------------------------

namespace {

// Cross-check against a postflop-solver reference (see docs/design/m3.md for the tolerances):
//  1. hand lists and, at every dumped node, the action list equal ours;
//  2. pfs's strategy profile loaded into our solver: our best response reproduces pfs's exploitability and
//     our EVs / equities reproduce pfs's root values (both terminal modes);
//  3. our own solve with the pfs-rounding terminals (f64_terminals) is the same computation as pfs: same
//     trace, same strategies at every node;
//  4. our own solve with the f32 scan kernels: same trace while the iterates agree (first trace point), then
//     the same convergence (rounding noise amplified by regret matching's discontinuity at zero regret).
// Own solves stop at `max_iters` (pfs-ref's references run 4000 iterations; S2 would take a minute).
void check_against_pfs(const std::string& spot, int max_iters) {
  const std::string path = find_ref(spot);
  if (path.empty()) {
    std::printf("    NOTE: %s.pfsref not found (tests/data/pfs_ref, bench/data/pfs_ref, $GPUSOLVER_PFS_REF_DIR); "
                "skipped\n",
                spot.c_str());
    return;
  }
  const PfsRef ref = read_pfsref(path);
  const TreeConfig cfg = ref.tree_config();
  const double pot = cfg.starting_pot;
  const ActionTree tree(cfg);
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(ref.range[p]), mask_of(ref.board));
  for (int p = 0; p < 2; ++p) {
    CHECK_EQ(hands[p].hands.size(), ref.hands[p].size());
    bool same = hands[p].hands.size() == ref.hands[p].size();
    for (size_t i = 0; same && i < ref.hands[p].size(); ++i) same = hands[p].hands[i].mask() == ref.hands[p][i].mask();
    CHECK(same);
    if (!same) return;
  }
  RefSolverOptions exact;
  exact.f64_terminals = true;

  if (ref.nodes.empty()) {
    std::printf("    NOTE: %s.pfsref has no strategy dump; profile checks skipped\n", spot.c_str());
  } else {
    for (const bool f64 : {false, true}) {
      RefSolverOptions o;
      o.f64_terminals = f64;
      RefSolver s(tree, ref.board, hands, o);
      CHECK_EQ(ref.nodes.size(), s.decision_instances().size());
      if (!load_pfs_profile(ref, s)) return;
      const double e = s.exploitability();
      const RootValues rv = s.root_values();
      double ev_diff = 0, eq_diff = 0;
      for (int p = 0; p < 2; ++p) {
        ev_diff = std::max(ev_diff, max_abs_diff(rv.ev[p], ref.hand_ev[p]));
        eq_diff = std::max(eq_diff, max_abs_diff(rv.equity[p], ref.hand_eq[p]));
      }
      std::printf("    %s pfs profile, %s terminals: exploitability %.7f vs pfs %.7f | game value oop %.6f vs %.6f, "
                  "ip %.6f vs %.6f | max hand ev diff %.2e, equity diff %.2e\n",
                  spot.c_str(), f64 ? "f64" : "f32", e, ref.exploitability, rv.game_value[0], ref.ev[0],
                  rv.game_value[1], ref.ev[1], ev_diff, eq_diff);
      CHECK_NEAR(e, ref.exploitability, (f64 ? 1e-5 : 1e-4) * std::max(ref.exploitability, 1e-3 * pot));
      for (int p = 0; p < 2; ++p) CHECK_NEAR(rv.game_value[p], ref.ev[p], 1e-5 * pot);
      CHECK(ev_diff < 1e-5 * pot);
      CHECK(eq_diff < 1e-6);
    }
  }

  {
    RefSolver s(tree, ref.board, hands, exact);
    const TraceResult t = follow_trace(ref, s, pot, max_iters);
    const double sd = ref.nodes.empty() || !t.complete ? 0.0 : max_strategy_diff(ref, s);
    std::printf("    %s own solve, f64 terminals (%d of %d it): exploitability %.7f vs %.7f, worst trace diff %.2e, "
                "max strategy diff %.2e%s\n",
                spot.c_str(), t.iterations, ref.iterations, t.expl, t.ref_expl, t.worst_rel, sd,
                t.complete && !ref.nodes.empty() ? "" : " (not compared)");
    CHECK(t.iterations > 0);
    CHECK(t.worst_rel < 1e-4);
    CHECK_NEAR(t.expl, t.ref_expl, 1e-4 * std::max(t.ref_expl, 1e-4 * pot));
    CHECK(sd < 1e-5);
  }
  {
    RefSolver s(tree, ref.board, hands);
    const TraceResult t = follow_trace(ref, s, pot, max_iters);
    std::printf("    %s own solve, f32 scan (%d of %d it): exploitability %.5f vs %.5f, first trace point diff %.2e\n",
                spot.c_str(), t.iterations, ref.iterations, t.expl, t.ref_expl, t.first_rel);
    if (!ref.trace.empty() && ref.trace.front().first <= 10) CHECK(t.first_rel < 2e-2);
    CHECK(t.expl < 2.0 * t.ref_expl && t.ref_expl < 2.0 * t.expl);
    if (t.complete) {
      const RootValues rv = s.root_values();
      std::printf("    %s own solve, f32 scan: game value oop %.4f vs %.4f\n", spot.c_str(), rv.game_value[0], ref.ev[0]);
      for (int p = 0; p < 2; ++p)
        CHECK_NEAR(rv.game_value[p], ref.ev[p], std::max(2 * ref.exploitability, 1e-4 * pot));
    }
  }
}

}  // namespace

TEST(solver_ref_matches_pfs_S1_river) { check_against_pfs("S1", 4000); }

TEST(solver_ref_matches_pfs_S2_turn) { check_against_pfs("S2", 300); }
