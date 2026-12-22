// cpu (M4): the multithreaded CPU backend against RefSolver (same iterates, same evaluation), the brute-force
// evaluator, postflop-solver references, isomorphism on / off, thread-count and SIMD-width independence and no
// allocation.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "alloc_counter.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_ref.hpp"
#include "lock_test_util.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using gs::test::g_allocs;
using gs::test::g_count_allocs;

using namespace gs;
using namespace gs::test;

namespace {

CpuSolverOptions cpu_opts(bool iso, int threads = 4, int batch_rows = 0, int segments = 0, int simd = 0) {
  CpuSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  o.batch_rows = batch_rows;
  o.river_segments = segments;
  o.simd_width = simd;
  return o;
}

// Turn spot with a raise on the river too (deeper river subtrees than brute_turn_config).
TreeConfig turn_config() {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  return c;
}
constexpr const char* kTurnOop = "AA,KK,AK,KQs,T9s,A5s,87s,65s:0.5";
constexpr const char* kTurnIp = "QQ-99,AQ,KJs,76s,A5s,JTs";

// Largest |a - b| / max(|b|) over the regrets (kind = kRegret) or cumulative strategies of every decision
// instance of two solvers on the same spot and layout options (both without isomorphism or both with).
double max_rel_arena_diff(const TreeLayout& la, const Arena& aa, const TreeLayout& lb, const Arena& ab,
                          const Solver& s, ArrayKind kind) {
  double diff = 0, scale = 0;
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    const int nh = s.num_hands(n.player);
    const float* x = aa.at<float>(la.offset(kind, r.node, r.board));
    const float* y = ab.at<float>(lb.offset(kind, r.node, r.board));
    const size_t sx = size_t(la.strategy_stride(n.player)), sy = size_t(lb.strategy_stride(n.player));
    for (int a = 0; a < n.num_children; ++a)
      for (int i = 0; i < nh; ++i) {
        diff = std::max(diff, std::fabs(double(x[a * sx + i]) - double(y[a * sy + i])));
        scale = std::max(scale, std::fabs(double(y[a * sy + i])));
      }
  }
  return scale > 0 ? diff / scale : diff;
}

double max_ev_diff(const RootValues& a, const RootValues& b) {
  double m = 0;
  for (int p = 0; p < 2; ++p) m = std::max(m, max_abs_diff(a.ev[p], b.ev[p]));
  return m;
}

}  // namespace

// ---------------------------------------------------------------------------
// Same iterates and evaluation as RefSolver
// ---------------------------------------------------------------------------

TEST(solver_cpu_first_iterations_match_ref) {
  // The node arithmetic is RefSolver's operation for operation; the river terminal kernels are the same scans
  // grouped into different lanes, so values agree to f32 rounding (not bitwise). After iteration 1 regrets
  // and cumulative strategies agree to 1e-4 relative everywhere. Later iterations agree as long as no regret
  // that is 0 in exact arithmetic (ties: hands that win / lose the same with every action) changes sign by
  // rounding: regret matching jumps there (DCFR's alpha = beta = 0 in iteration 2 makes such regrets exact
  // differences of equal values). The river spot has none within 3 iterations; turn and flop spots have
  // them (RefSolver with f32 vs f64 terminals differs the same way).
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    int exact_iters;
  };
  const Spot spots[] = {
      {river_config(100, 300, "50%,a", "60%"), "QsJh2h8d3c", kTurnOop, kTurnIp, 3},
      {turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, 1},
      {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp, 1},
  };
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const double pot = sp.cfg.starting_pot;
    for (const bool iso : {false, true}) {
      RefSolverOptions ro;
      ro.use_isomorphism = iso;
      RefSolver ref(tree, board, hands_for(sp.oop, sp.ip, board), ro);
      CpuSolver cpu(tree, board, hands_for(sp.oop, sp.ip, board), cpu_opts(iso, 4, 24, 2));
      for (int it = 1; it <= sp.exact_iters; ++it) {
        ref.iterate(1);
        cpu.iterate(1);
        const double dr = max_rel_arena_diff(cpu.layout(), cpu.arena(), ref.layout(), ref.arena(), ref,
                                             ArrayKind::kRegret);
        const double dc = max_rel_arena_diff(cpu.layout(), cpu.arena(), ref.layout(), ref.arena(), ref,
                                             ArrayKind::kCumStrategy);
        if (it == sp.exact_iters)
          std::printf("    %s iso=%d: after %d iteration(s) max rel diff regrets %.2e, cum strategy %.2e (%d river "
                      "batches, %d segments)\n",
                      sp.board, int(iso), it, dr, dc, cpu.num_river_batches(), cpu.river_segments());
        CHECK(dr < 1e-4);
        CHECK(dc < 1e-4);
      }
      double ec = cpu.exploitability(), er = ref.exploitability();
      CHECK_NEAR(ec, er, 1e-4 * std::max(er, 1e-3 * pot));
      CHECK(max_ev_diff(cpu.root_values(), ref.root_values()) < 1e-4 * pot);
      // One more iteration: the exploitability (a sum over all hands) still agrees closely; from about the
      // third iteration on, turn / flop runs (and RefSolver f32 vs f64) can differ by tens of percent for a
      // while before converging alike (solver_cpu_converged_values_match_ref).
      const int more = sp.exact_iters == 1 ? 1 : 10 - sp.exact_iters;
      ref.iterate(more);
      cpu.iterate(more);
      ec = cpu.exploitability();
      er = ref.exploitability();
      std::printf("      %d iterations: exploitability %.6f vs ref %.6f\n", sp.exact_iters + more, ec, er);
      CHECK_NEAR(ec, er, 1e-3 * er);
    }
  }
}

TEST(solver_cpu_fixed_profile_matches_ref_and_brute_force) {
  // Pseudo-random profile at every decision instance: best response and root EVs equal RefSolver's and the
  // brute-force evaluator's.
  {
    const auto board = cards("Ks7s2s5h");
    const ActionTree tree(brute_turn_config());
    const auto hands = hands_for(kBruteOop, kBruteIp, board);
    BruteForce bf(tree, board, hands);
    for (const bool iso : {false, true}) {
      CpuSolver s(tree, board, hands, cpu_opts(iso, 3, 16, 3));
      check_against_brute_force(s, bf, iso ? "cpu turn uniform, iso" : "cpu turn uniform");
    }
    CpuSolver s(tree, board, hands, cpu_opts(false, 3, 16, 3));
    RefSolver r(tree, board, hands);
    load_pseudo_random_profile(s, 7);
    load_pseudo_random_profile(r, 7);
    bf.use_profile_of(s);
    check_against_brute_force(s, bf, "cpu turn random profile");
    const auto bs = s.best_response_values(), br = r.best_response_values();
    const double pot = tree.config().starting_pot;
    CHECK_NEAR(bs[0], br[0], 1e-6 * pot);
    CHECK_NEAR(bs[1], br[1], 1e-6 * pot);
    CHECK(max_ev_diff(s.root_values(), r.root_values()) < 1e-5 * pot);
  }
  {
    const auto board = cards("QsJh2h");
    const ActionTree tree(brute_flop_config());
    const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
    BruteForce bf(tree, board, hands);
    for (const bool iso : {false, true}) {
      CpuSolver s(tree, board, hands, cpu_opts(iso, 4, 8, 4));
      check_against_brute_force(s, bf, iso ? "cpu flop uniform, iso" : "cpu flop uniform");
    }
    CpuSolver s(tree, board, hands, cpu_opts(false, 4));
    RefSolver r(tree, board, hands);
    load_pseudo_random_profile(s, 11);
    load_pseudo_random_profile(r, 11);
    bf.use_profile_of(s);
    check_against_brute_force(s, bf, "cpu flop random profile");
    const auto bs = s.best_response_values(), br = r.best_response_values();
    const double pot = tree.config().starting_pot;
    CHECK_NEAR(bs[0], br[0], 1e-6 * pot);
    CHECK_NEAR(bs[1], br[1], 1e-6 * pot);
    CHECK(max_ev_diff(s.root_values(), r.root_values()) < 1e-5 * pot);
  }
}

TEST(solver_cpu_checkdown_ev_equals_pot_times_equity) {
  for (const char* b : {"QsJh2d", "QsJh2h", "Ks7s2s5h", "QsJh2h8d3c"}) {
    const auto board = cards(b);
    const Street st = Street(board.size() - 3);
    const TreeConfig c = no_bet_config(st, 100, 400);
    const ActionTree tree(c);
    for (const bool iso : {false, true}) {
      CpuSolver s(tree, board, hands_for("AA,KK:0.5,QQ,AK,KQs,T9s,65s,A2s", "JJ,TT,AQ:0.7,AK,KJs,QJs,87s", board),
                  cpu_opts(iso));
      s.iterate(1);
      const RootValues rv = s.root_values();
      double worst = 0;
      for (int p = 0; p < 2; ++p)
        for (int i = 0; i < s.num_hands(p); ++i)
          worst = std::max(worst, std::fabs(double(rv.ev[p][i]) - 100.0 * rv.equity[p][i]));
      CHECK(worst < 1e-3);
      CHECK_NEAR(rv.game_value[0] + rv.game_value[1], 100.0, 1e-3);
      CHECK_NEAR(s.exploitability(), 0.0, 1e-3);
    }
  }
}

TEST(solver_cpu_converged_values_match_ref) {
  // Separate solves (rounding differences grow through regret matching's discontinuity at 0, so not iterate
  // by iterate): both converge to the same exploitability level and game values.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const double pot = tree.config().starting_pot;
  RefSolver r(tree, board, hands);
  CpuSolver s(tree, board, hands, cpu_opts(true));
  r.iterate(400);
  s.iterate(400);
  const double er = r.exploitability_pct(), es = s.exploitability_pct();
  const RootValues rr = r.root_values(), rs = s.root_values();
  std::printf("    400 it: exploitability cpu %.4f%% vs ref %.4f%% pot, game value oop %.4f vs %.4f\n", es, er,
              rs.game_value[0], rr.game_value[0]);
  CHECK(es < 0.5 && er < 0.5);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(rs.game_value[p], rr.game_value[p], 0.005 * pot);
}

// ---------------------------------------------------------------------------
// Determinism, isomorphism, allocation
// ---------------------------------------------------------------------------

TEST(solver_cpu_bitwise_independent_of_thread_count) {
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    int batch_rows, segments;
  };
  const Spot spots[] = {
      {turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, 24, 3},
      {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp, 0, 0},
      {brute_flop_config(), "QsJh2d", kBruteFlopOop, kBruteFlopIp, 8, 2},
  };
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    std::vector<std::byte> first;
    std::array<double, 2> br0{};
    RootValues rv0;
    // The work decomposition must not depend on the thread count: f64 partial sums of f32 values are usually
    // exact, so a thread-dependent grouping would often still give the same bits below. With the options left
    // at 0 (automatic, all cores) the decomposition must match too.
    int seg0 = -1, tasks0 = -1, batches0 = -1;
    {
      CpuSolver a(tree, board, hands_for(sp.oop, sp.ip, board), cpu_opts(true, 0, sp.batch_rows, sp.segments));
      seg0 = a.river_segments();
      tasks0 = a.num_river_tasks();
      batches0 = a.num_river_batches();
    }
    for (const int threads : {1, 3, 12}) {
      CpuSolver s(tree, board, hands_for(sp.oop, sp.ip, board), cpu_opts(true, threads, sp.batch_rows, sp.segments));
      CHECK_EQ(s.river_segments(), seg0);
      CHECK_EQ(s.num_river_tasks(), tasks0);
      CHECK_EQ(s.num_river_batches(), batches0);
      CHECK_EQ(s.num_threads(), threads);  // these spots are wide enough for 12 participants
      s.iterate(12);
      const auto br = s.best_response_values();
      const RootValues rv = s.root_values();
      const std::byte* a = s.arena().at<std::byte>(0);
      if (threads == 1) {
        first.assign(a, a + s.arena_bytes());
        br0 = br;
        rv0 = rv;
        continue;
      }
      CHECK_EQ(s.arena_bytes(), first.size());
      CHECK(std::memcmp(a, first.data(), first.size()) == 0);  // includes the scratch rows
      CHECK(br[0] == br0[0] && br[1] == br0[1]);
      for (int p = 0; p < 2; ++p) CHECK(rv.ev[p] == rv0.ev[p]);
    }
  }
}

TEST(solver_cpu_average_start_is_bitwise) {
  // CpuSolverOptions::average_start: DCFR restarts the average at iterations 1, 4, 16, 64, ..., so skipping
  // the cumulative strategies before one of them leaves every later state bitwise unchanged; at every SIMD
  // width, with and without locked rows. Before it there is no average strategy and reading it throws.
  const auto throws_logic = [](auto&& fn) {
    try {
      fn();
    } catch (const std::logic_error&) {
      return true;
    }
    return false;
  };
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  for (const int simd : {4, 8, 16})
    for (const bool locked : {false, true})
      for (const uint32_t start : {1u, 16u, 64u}) {
        CpuSolverOptions o = cpu_opts(true, 3, 0, 0, simd);
        CpuSolver a(tree, board, hands, o);
        o.average_start = start;
        CpuSolver b(tree, board, hands, o);
        if (locked) {
          const auto locks = make_locks(a, [](uint32_t n) { return n % 5 == 0; }, alternate_hands, 7);
          CHECK(!locks.empty());
          a.set_locks(locks);
          b.set_locks(locks);
        }
        a.iterate(int(start));
        b.iterate(int(start));
        CHECK(throws_logic([&] { b.exploitability(); }));
        CHECK(throws_logic([&] { b.root_values(); }));
        CHECK(throws_logic([&] { b.average_strategy(NodeRef{0, 0}); }));
        a.iterate(1);
        b.iterate(1);
        for (int k = 0; k < 2; ++k) {
          CHECK(std::memcmp(a.arena().at<std::byte>(0), b.arena().at<std::byte>(0), a.arena_bytes()) == 0);
          CHECK(a.exploitability() == b.exploitability());
          a.iterate(7);
          b.iterate(7);
        }
      }
  // Only restarts of the average are allowed, and no public chance sampling.
  const auto refused = [&](CpuSolverOptions o) {
    try {
      CpuSolver s(tree, board, hands, o);
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  CpuSolverOptions o = cpu_opts(false);
  o.average_start = 63;
  CHECK(refused(o));
  o.average_start = 64;
  CHECK(!refused(o));
  o.dcfr.reset_at_powers_of_4 = false;
  CHECK(refused(o));
}

TEST(solver_cpu_pair_average_is_bitwise) {
  // CpuSolverOptions::pair_average: iterations t (even) and t + 1 update the average in one pass. Bitwise the
  // plain solve after every even count (every SIMD width, with and without locks and average_start); after an
  // odd count the regrets are, and a solve resumed from that state with set_average_ahead continues bitwise.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const auto same = [](const CpuSolver& x, const CpuSolver& y) {
    return std::memcmp(x.arena().at<std::byte>(0), y.arena().at<std::byte>(0), x.arena_bytes()) == 0;
  };
  for (const int simd : {4, 8, 16})
    for (const bool locked : {false, true})
      for (const uint32_t start : {0u, 1u, 16u}) {
        CpuSolverOptions o = cpu_opts(true, 3, 0, 0, simd);
        CpuSolver a(tree, board, hands, o);
        o.pair_average = true;
        o.average_start = start;
        CpuSolver b(tree, board, hands, o), c(tree, board, hands, o);
        if (locked) {
          const auto locks = make_locks(a, [](uint32_t n) { return n % 5 == 0; }, alternate_hands, 7);
          for (CpuSolver* s : {&a, &b, &c}) s->set_locks(locks);
        }
        for (int it = 1; it <= 70; ++it) {
          a.iterate(1);
          b.iterate(1);
          if (uint32_t(it) <= start) continue;
          if (it % 2 == 0) {
            CHECK(same(a, b));
            CHECK(!b.average_ahead());
          } else if (start != 1 || it > 2) {
            CHECK(b.average_ahead());
            CHECK(max_rel_arena_diff(b.layout(), b.arena(), a.layout(), a.arena(), a, ArrayKind::kRegret) ==
                  0);
          }
        }
        b.iterate(1);  // 71: resume c from b's odd state
        std::memcpy(c.state_arena().at<std::byte>(0), b.arena().at<std::byte>(0), b.arena_bytes());
        c.set_iterations(b.iterations());
        c.set_average_ahead(b.average_ahead());
        a.iterate(3);
        b.iterate(2);
        c.iterate(2);
        CHECK(same(b, c));
        a.iterate(1);
        b.iterate(1);
        CHECK(same(a, b));
      }
}

TEST(solver_cpu_compact_average) {
  // CpuSolverOptions::compact_average: bitwise the plain solve's regrets, and its average strategy up to the
  // u16 rounding, with and without locks, pairs and average_start; the same bits at every SIMD width; a solve
  // resumed from its state continues bitwise.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const auto max_diff = [&](const CpuSolver& x, const CpuSolver& y) {
    double d = 0;
    for (const NodeRef at : x.decision_instances()) {
      const auto u = x.average_strategy(at), v = y.average_strategy(at);
      for (size_t i = 0; i < u.size(); ++i) d = std::max(d, std::fabs(double(u[i]) - double(v[i])));
    }
    return d;
  };
  for (const bool locked : {false, true})
    for (const bool pair : {false, true})
      for (const uint32_t start : {0u, 16u}) {
        std::vector<std::byte> first;
        for (const int simd : {4, 8, 16}) {
          CpuSolverOptions o = cpu_opts(true, 3, 0, 0, simd);
          o.pair_average = pair;
          o.average_start = start;
          CpuSolver a(tree, board, hands, o);
          o.compact_average = true;
          CpuSolver b(tree, board, hands, o), c(tree, board, hands, o);
          CHECK(b.arena_bytes() < a.arena_bytes());
          CHECK(max_diff(a, b) < 1e-4);  // both uniform before the first iteration
          if (locked) {
            const auto locks = make_locks(a, [](uint32_t n) { return n % 5 == 0; }, alternate_hands, 7);
            for (CpuSolver* s : {&a, &b, &c}) s->set_locks(locks);
          }
          for (const int n : {21, 49, 30}) {  // 21, 70 (a restart at 64 in between), 100
            a.iterate(n);
            b.iterate(n);
            CHECK(max_rel_arena_diff(b.layout(), b.arena(), a.layout(), a.arena(), a, ArrayKind::kRegret) ==
                  0);
            CHECK(max_diff(a, b) < 2e-3);
            CHECK(std::fabs(a.exploitability() - b.exploitability()) < 1e-3 * tree.config().starting_pot);
          }
          b.iterate(1);
          std::memcpy(c.state_arena().at<std::byte>(0), b.arena().at<std::byte>(0), b.arena_bytes());
          c.set_iterations(b.iterations());
          c.set_average_ahead(b.average_ahead());
          b.iterate(4);
          c.iterate(4);
          const TreeLayout& L = b.layout();
          const auto* p = b.arena().at<std::byte>(L.region_offset(ArrayKind::kCumStrategy));
          const size_t bytes = L.region_bytes(ArrayKind::kCumStrategy);
          CHECK(std::memcmp(p, c.arena().at<std::byte>(L.region_offset(ArrayKind::kCumStrategy)), bytes) ==
                0);
          if (first.empty()) first.assign(p, p + bytes);
          CHECK(std::memcmp(p, first.data(), bytes) == 0);
        }
      }
}

TEST(solver_cpu_compact_average_set_strategy_and_refusals) {
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  CpuSolverOptions o = cpu_opts(true, 3, 0, 0, 0);
  CpuSolver a(tree, board, hands, o);
  a.iterate(20);
  o.compact_average = true;
  CpuSolver b(tree, board, hands, o);
  for (const NodeRef at : a.decision_instances()) b.set_average_strategy(at, a.average_strategy(at).data());
  double d = 0;
  for (const NodeRef at : a.decision_instances()) {
    const auto u = a.average_strategy(at), v = b.average_strategy(at);
    for (size_t i = 0; i < u.size(); ++i) d = std::max(d, std::fabs(double(u[i]) - double(v[i])));
  }
  CHECK(d < 1e-4);
  CHECK(std::fabs(a.exploitability() - b.exploitability()) < 1e-3 * tree.config().starting_pot);
  o.browse_only = true;
  bool threw = false;
  try {
    CpuSolver c(tree, board, hands, o);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// Largest difference of average and current strategies, over the hands that fit each instance's board.
static double max_live_strategy_diff(const CpuSolver& x, const CpuSolver& y) {
  double d = 0;
  for (const NodeRef at : x.decision_instances()) {
    const TreeNode& n = x.tree().node(at.node);
    const auto& hands = x.hands(n.player);
    const BoardInstance& bi = x.layout().board(n.street, at.board);
    CardMask bm = 0;
    for (int c = 0; c < bi.num_cards; ++c) bm |= card_bit(bi.cards[size_t(c)]);
    const auto u = x.average_strategy(at), v = y.average_strategy(at);
    std::vector<float> r(u.size()), s(u.size());
    x.current_strategy(at, r.data());
    y.current_strategy(at, s.data());
    for (size_t i = 0; i < u.size(); ++i) {
      if (hands[i % hands.size()].mask() & bm) continue;
      d = std::max({d, std::fabs(double(u[i]) - double(v[i])), std::fabs(double(r[i]) - double(s[i]))});
    }
  }
  return d;
}

TEST(solver_cpu_compact_river_is_bitwise_without_merging) {
  // CpuSolverOptions::compact_river with use_isomorphism off only drops blocked hands: every other hand's
  // strategy, the exploitability and the root values are bitwise the plain solve's.
  TreeConfig river = turn_config();
  river.initial_street = Street::kRiver;
  TreeConfig raked = turn_config();
  raked.rake_rate = 0.05;
  raked.rake_cap = 3;
  struct Spot {
    TreeConfig cfg;
    const char *board, *oop, *ip;
  };
  const Spot spots[] = {{turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp},
                        {raked, "Ks7s2s5h", kTurnOop, kTurnIp},
                        {river, "Ks7s2s5h9d", kTurnOop, kTurnIp},
                        {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    for (const bool compact_average : {false, true})
      for (const int simd : {4, 8, 16}) {
        CpuSolverOptions o = cpu_opts(false, 3, 0, 0, simd);
        o.compact_average = compact_average;
        o.pair_average = compact_average;
        CpuSolver a(tree, board, hands, o);
        o.compact_river = true;
        CpuSolver b(tree, board, hands, o);
        CHECK(b.river_row_length() <= a.river_row_length());
        for (const int n : {5, 20}) {
          a.iterate(n);
          b.iterate(n);
          CHECK(max_live_strategy_diff(a, b) == 0);
          CHECK(a.exploitability() == b.exploitability());
          const RootValues u = a.root_values(), v = b.root_values();
          CHECK(u.ev[0] == v.ev[0] && u.ev[1] == v.ev[1]);
        }
      }
  }
}

TEST(solver_cpu_compact_river_merges_suit_twins) {
  // With use_isomorphism, hands that a suit swap of the river board exchanges share a row entry: the same
  // game. Three free suits (a monotone board) merge classes of up to six hands.
  struct Spot {
    TreeConfig cfg;
    const char *board, *oop, *ip;
  };
  const Spot spots[] = {{turn_config(), "Ks7s2s5s", kTurnOop, kTurnIp},
                        {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp},
                        {brute_flop_config(), "QhJh2h", kBruteFlopOop, kBruteFlopIp}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    CpuSolverOptions o = cpu_opts(true, 3, 0, 0, 0);
    CpuSolver a(tree, board, hands, o);
    o.compact_river = true;
    CpuSolver b(tree, board, hands, o);
    CHECK(b.river_row_length() < a.river_row_length());
    a.iterate(1);
    b.iterate(1);
    CHECK(max_live_strategy_diff(a, b) < 1e-4);
    // Later iterates drift apart like any two solves with different rounding (regret matching is
    // discontinuous), so compare the evaluation instead: the plain solver, given b's average strategy, finds
    // the same exploitability.
    for (const int n : {10, 60}) {
      b.iterate(n);
      for (const NodeRef at : a.decision_instances())
        a.set_average_strategy(at, b.average_strategy(at).data());
      CHECK(std::fabs(a.exploitability() - b.exploitability()) < 1e-5 * sp.cfg.starting_pot);
      const RootValues u = a.root_values(), v = b.root_values();
      CHECK(max_ev_diff(u, v) < 1e-4 * sp.cfg.starting_pot);
    }
  }
}

TEST(solver_cpu_half_regrets) {
  // CpuSolverOptions::half_regrets: half the regret bytes; the first iterate agrees with f32 up to the
  // rounding, the solve converges far below any practical target, the reported exploitability is right for
  // its average strategy (checked by the plain solver), and every SIMD width gives the same bits, alone and
  // with the other storage options.
  struct Spot {
    TreeConfig cfg;
    const char *board, *oop, *ip;
  };
  const Spot spots[] = {{turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp},
                        {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    CpuSolver judge(tree, board, hands, cpu_opts(true, 3, 0, 0, 0));
    CpuSolver one(tree, board, hands, cpu_opts(true, 3, 0, 0, 0));
    one.iterate(1);
    for (const bool other : {false, true}) {
      std::vector<std::byte> first;
      for (const int simd : {4, 8, 16}) {
        CpuSolverOptions o = cpu_opts(true, 3, 0, 0, simd);
        o.half_regrets = true;
        o.compact_average = o.pair_average = o.compact_river = other;
        CpuSolver b(tree, board, hands, o);
        CHECK(b.layout().region_bytes(ArrayKind::kRegret) < judge.layout().region_bytes(ArrayKind::kRegret));
        b.iterate(1);
        if (!other) CHECK(max_live_strategy_diff(one, b) < 5e-3);  // a pair's average is one iterate ahead
        b.iterate(799);
        CHECK(b.exploitability() < 2e-4 * sp.cfg.starting_pot);  // f32: 0.5e-4 and 0.1e-4
        const auto* p = b.arena().at<std::byte>(0);
        if (first.empty()) first.assign(p, p + b.arena_bytes());
        // The scratch region also holds padding; compare the training state.
        const size_t n = b.layout().region_offset(ArrayKind::kScratch);
        CHECK(std::memcmp(p, first.data(), n) == 0);
        for (const NodeRef at : judge.decision_instances())
          judge.set_average_strategy(at, b.average_strategy(at).data());
        CHECK(std::fabs(judge.exploitability() - b.exploitability()) < 1e-5 * sp.cfg.starting_pot);
      }
    }
  }
}

TEST(solver_cpu_compact_river_refusals) {
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  CpuSolverOptions o = cpu_opts(true, 3, 0, 0, 0);
  CpuSolver a(tree, board, hands, o);
  o.compact_river = true;
  CpuSolver b(tree, board, hands, o);
  bool threw = false;
  try {
    b.set_locks(make_locks(a, [](uint32_t n) { return n % 5 == 0; }, alternate_hands, 7));
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
  o.browse_only = true;
  for (const bool half : {false, true}) {
    o.compact_river = !half;
    o.half_regrets = half;
    threw = false;
    try {
      CpuSolver c(tree, board, hands, o);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
}

TEST(solver_cpu_bitwise_independent_of_simd_width) {
  // docs/design/multiplatform.md §11.2: the node and terminal kernels do the same per-lane operations at every
  // vector width (and the showdown lane grouping, which follows the width, does not change a terminal's
  // values), so 4, 8 and 16 floats give the same bits. Every width runs on every target.
  TreeConfig river = turn_config();
  river.initial_street = Street::kRiver;
  TreeConfig raked = turn_config();
  raked.rake_rate = 0.05;
  raked.rake_cap = 3;
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    bool iso;
    int batch_rows, segments;
  };
  const Spot spots[] = {
      {turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, true, 24, 3},
      {raked, "Ks7s2s5h", kTurnOop, kTurnIp, false, 0, 0},
      {river, "Ks7s2s5h9d", kTurnOop, kTurnIp, false, 0, 0},
      {brute_flop_config(), "QsJh2d", kBruteFlopOop, kBruteFlopIp, true, 8, 2},
  };
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    std::vector<std::byte> first;
    std::array<double, 2> br0{}, cur0{};
    RootValues rv0;
    for (const int w : {4, 8, 16, 0}) {
      CpuSolver s(tree, board, hands_for(sp.oop, sp.ip, board), cpu_opts(sp.iso, 4, sp.batch_rows, sp.segments, w));
      CHECK_EQ(s.simd_width(), w ? w : default_simd_width());
      s.iterate(12);
      const auto br = s.best_response_values();
      const auto cur = s.current_values();
      const RootValues rv = s.root_values();
      const std::byte* a = s.arena().at<std::byte>(0);
      if (w == 4) {
        first.assign(a, a + s.arena_bytes());
        br0 = br;
        cur0 = cur;
        rv0 = rv;
        continue;
      }
      CHECK_EQ(s.arena_bytes(), first.size());
      CHECK(std::memcmp(a, first.data(), first.size()) == 0);
      CHECK(br[0] == br0[0] && br[1] == br0[1]);
      CHECK(cur[0] == cur0[0] && cur[1] == cur0[1]);
      for (int p = 0; p < 2; ++p) CHECK(rv.ev[p] == rv0.ev[p]);
    }
  }
  const auto board = cards("Ks7s2s5h9d");
  const ActionTree tree(river);
  for (const int bad : {-4, 2, 5, 12, 32}) {
    bool threw = false;
    try {
      CpuSolver s(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(false, 1, 0, 0, bad));
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
}

TEST(solver_cpu_pool_capped_by_parallel_width) {
  // A river root with one river batch has one task per level: the pool shrinks to the caller alone, and the
  // results equal those of a solver forced to the same decomposition at any requested thread count.
  TreeConfig c;
  c.initial_street = Street::kRiver;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  const ActionTree tree(c);
  const auto board = cards("Ks7s2s5h9d");
  CpuSolver a(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(false, 12));
  CpuSolver b(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(false, 1));
  CHECK_EQ(a.num_river_tasks(), 1);
  CHECK_EQ(a.num_threads(), 1);
  a.iterate(20);
  b.iterate(20);
  CHECK(std::memcmp(a.arena().at<std::byte>(0), b.arena().at<std::byte>(0), a.arena_bytes()) == 0);
  CHECK(a.exploitability() == b.exploitability());
}

TEST(solver_cpu_isomorphism_equivalence) {
  // The iso solve's profile copied into a solver without isomorphism evaluates identically.
  const TreeConfig cfg = brute_flop_config();
  for (const char* b : {"QsJh2h", "Ks7s2s5h"}) {
    const auto board = cards(b);
    const TreeConfig c = board.size() == 3 ? cfg : turn_config();
    const ActionTree tree(c);
    const double pot = c.starting_pot;
    CpuSolver a(tree, board, hands_for(kBruteFlopOop, kBruteFlopIp, board), cpu_opts(true));
    CpuSolver f(tree, board, hands_for(kBruteFlopOop, kBruteFlopIp, board), cpu_opts(false));
    CHECK(a.layout().num_boards(Street::kRiver) < f.layout().num_boards(Street::kRiver));
    a.iterate(30);
    copy_strategy_from_iso(a, f);
    const double ea = a.exploitability(), ef = f.exploitability();
    const double ev = max_ev_diff(a.root_values(), f.root_values());
    std::printf("    %s: exploitability iso %.7f vs full %.7f, max hand ev diff %.2e\n", b, ea, ef, ev);
    CHECK(ea > 0);
    CHECK_NEAR(ea, ef, 1e-6 * pot);
    CHECK(ev < 1e-4 * pot);
  }
}

TEST(solver_cpu_iterate_does_not_allocate) {
  const ActionTree turn(turn_config()), flop(brute_flop_config());
  const auto tb = cards("Ks7s2s5h"), fb = cards("QsJh2h");
  for (const bool iso : {false, true}) {
    for (const int seg : {1, 3}) {
      CpuSolver s(turn, tb, hands_for(kTurnOop, kTurnIp, tb), cpu_opts(iso, 4, 24, seg));
      CpuSolver f(flop, fb, hands_for(kBruteFlopOop, kBruteFlopIp, fb), cpu_opts(iso, 4, 8, seg));
      for (CpuSolver* x : {&s, &f}) {
        x->iterate(1);  // warm-up: thread_local kernel buffers
        x->exploitability();
        g_allocs = 0;
        g_count_allocs = true;
        x->iterate(3);
        const double e = x->exploitability();
        g_count_allocs = false;
        CHECK(e > 0);
        CHECK_EQ(g_allocs.load(), 0L);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// postflop-solver references
// ---------------------------------------------------------------------------

namespace {

// pfs's profile loaded into CpuSolver reproduces pfs's exploitability and root values; our own solve
// follows pfs's trace (first point: rounding-level agreement; later: same convergence).
void check_cpu_against_pfs(const std::string& spot, int max_iters, int simd) {
  const std::string path = find_ref(spot);
  if (path.empty()) {
    std::printf("    NOTE: %s.pfsref not found; skipped\n", spot.c_str());
    return;
  }
  const PfsRef ref = read_pfsref(path);
  const TreeConfig cfg = ref.tree_config();
  const double pot = cfg.starting_pot;
  const ActionTree tree(cfg);
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(ref.range[p]), mask_of(ref.board));
  if (!ref.nodes.empty()) {
    CpuSolver s(tree, ref.board, hands, cpu_opts(false, 4, 0, 0, simd));
    if (!load_pfs_profile(ref, s)) return;
    const double e = s.exploitability();
    const RootValues rv = s.root_values();
    double ev_diff = 0;
    for (int p = 0; p < 2; ++p) ev_diff = std::max(ev_diff, max_abs_diff(rv.ev[p], ref.hand_ev[p]));
    std::printf("    %s pfs profile: exploitability %.7f vs pfs %.7f | max hand ev diff %.2e\n", spot.c_str(), e,
                ref.exploitability, ev_diff);
    CHECK_NEAR(e, ref.exploitability, 1e-4 * std::max(ref.exploitability, 1e-3 * pot));
    for (int p = 0; p < 2; ++p) CHECK_NEAR(rv.game_value[p], ref.ev[p], 1e-5 * pot);
    CHECK(ev_diff < 1e-5 * pot);
  }
  CpuSolver s(tree, ref.board, hands, cpu_opts(false, 4, 0, 0, simd));
  const TraceResult t = follow_trace(ref, s, pot, max_iters);
  std::printf("    %s simd %d own solve (%d of %d it): exploitability %.5f vs %.5f, first trace point diff %.2e\n",
              spot.c_str(), s.simd_width(), t.iterations, ref.iterations, t.expl, t.ref_expl, t.first_rel);
  if (!ref.trace.empty() && ref.trace.front().first <= 10) CHECK(t.first_rel < 2e-2);
  CHECK(t.expl < 2.0 * t.ref_expl && t.ref_expl < 2.0 * t.expl);
}

}  // namespace

// Every SIMD width (multiplatform.md §11.2), with the same tolerances.
TEST(solver_cpu_matches_pfs_S1_river) {
  for (const int w : {4, 8, 16}) check_cpu_against_pfs("S1", 4000, w);
}

TEST(solver_cpu_matches_pfs_S2_turn) {
  for (const int w : {4, 8, 16}) check_cpu_against_pfs("S2", 1000, w);
}
