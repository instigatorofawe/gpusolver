// The device-independent hybrid test bodies (M6, docs/design/m6.md; mp_p4b.md §4), templated on the solver
// class H = hybrid::HybridSolver<Device>: H against CpuSolver (same iterates to f32 rounding, same evaluation),
// postflop-solver references, isomorphism, determinism, fallbacks, and rake (E15). Registered for Metal by
// tests/test_solver_hybrid.mm and tests/test_rake_hybrid.mm (names solver_hybrid_*, rake_hybrid_*) and for CUDA
// by tests/cuda/test_cuda_hybrid.cpp (cuda_hybrid_*). The tolerances are the Metal-vs-CPU ones for every
// device: a device's node arithmetic is the CPU's operation for operation, its terminal sums round differently.
//
// Every body takes `Make make` creating an H from (tree, board, hands, options), so a device's registration can
// add options (none needed so far) and check per-solver limits (the CUDA tests cap device memory per solver).
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "gpusolver/hand_eval.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"
#include "gpusolver/solver_tied.hpp"
#include "lock_test_util.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

namespace gs::test::hybrid_suite {

inline HybridSolverOptions hyb_opts(bool iso, double fraction = 0.5, int threads = 4, int lanes = 0,
                                    int gpu_threads = 0, int tg = 0, int parts = 0) {
  HybridSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  o.gpu_fraction = fraction;
  o.gpu_lanes = lanes;
  o.gpu_threads = gpu_threads;
  o.gpu_threadgroups = tg;
  o.gpu_parts = parts;
  return o;
}
inline CpuSolverOptions cpu_opts(bool iso, int threads = 4) {
  CpuSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  return o;
}

inline TreeConfig turn_config() {  // as test_solver_cpu.cpp: river raises too
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  return c;
}
// Flop spot with bets and raises on every street (deeper river subtrees, more terminals per subtree).
inline TreeConfig flop_config() {
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 60;
  c.effective_stack = 300;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse("50%", ""));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  return c;
}
// S2-like deep turn spot.
inline TreeConfig deep_turn_config() {
  TreeConfig cfg;
  cfg.initial_street = Street::kTurn;
  cfg.starting_pot = 120;
  cfg.effective_stack = 940;
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  return cfg;
}
inline TreeConfig raked(TreeConfig c, double rate, double cap) {
  c.rake_rate = rate;
  c.rake_cap = cap;
  return c;
}
inline constexpr const char* kTurnOop = "AA,KK,AK,KQs,T9s,A5s,87s,65s:0.5";
inline constexpr const char* kTurnIp = "QQ-99,AQ,KJs,76s,A5s,JTs";
inline constexpr const char* kWideOop =
    "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+";
inline constexpr const char* kWideIp = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

// Largest |a - b| / max |b| over the regrets or cumulative strategies of two solvers with the same layout
// (nodes of `player` only if it is 0 or 1).
inline double max_rel_diff(const Arena& a, const Arena& b, const Solver& s, ArrayKind kind, int player = -1) {
  const TreeLayout& L = s.layout();
  double diff = 0, scale = 0;
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    if (player >= 0 && n.player != player) continue;
    const int nh = s.num_hands(n.player);
    const float* x = a.at<float>(L.offset(kind, r.node, r.board));
    const float* y = b.at<float>(L.offset(kind, r.node, r.board));
    const size_t st = size_t(L.strategy_stride(n.player));
    for (int k = 0; k < n.num_children; ++k)
      for (int i = 0; i < nh; ++i) {
        diff = std::max(diff, std::fabs(double(x[size_t(k) * st + size_t(i)]) - double(y[size_t(k) * st + size_t(i)])));
        scale = std::max(scale, std::fabs(double(y[size_t(k) * st + size_t(i)])));
      }
  }
  return scale > 0 ? diff / scale : diff;
}

inline double max_ev_diff(const RootValues& a, const RootValues& b) {
  double m = 0;
  for (int p = 0; p < 2; ++p) m = std::max(m, max_abs_diff(a.ev[p], b.ev[p]));
  return m;
}

// Regrets and cumulative strategies only (the scratch rows of the upper streets are rewritten every traversal).
inline bool same_strategy_arrays(const Solver& s, const Arena& a, const Arena& b) {
  const TreeLayout& L = s.layout();
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    if (std::memcmp(a.at<std::byte>(L.region_offset(k)), b.at<std::byte>(L.region_offset(k)), L.region_bytes(k)))
      return false;
  return true;
}

// The default factory: H's constructor.
template <class H>
struct Construct {
  std::unique_ptr<H> operator()(const ActionTree& tree, const std::vector<Card>& board,
                                const std::array<PrivateHands, 2>& hands, const HybridSolverOptions& o) const {
    return std::make_unique<H>(tree, board, hands, o);
  }
};

// ---------------------------------------------------------------------------
// Same iterates and evaluation as CpuSolver
// ---------------------------------------------------------------------------

template <class H, class Make = Construct<H>>
void first_iterations_match_cpu(Make make = {}) {
  // The device runs CpuSolver's node arithmetic operation for operation (IEEE, no contraction); its terminal
  // scans sum in a different order, so values agree to f32 rounding. As for cpu vs ref (test_solver_cpu.cpp),
  // regrets that are 0 in exact arithmetic (ties: hands that win / lose the same with every action) can get
  // either sign by rounding, and regret matching jumps there. OOP's first traversal starts from all-zero
  // regrets, so OOP's arrays after iteration 1 agree to 1e-4 relative on every spot; IP's traversal sees
  // OOP's rounded regrets, so IP's arrays agree to 1e-4 only on spots without such ties within iteration 1
  // (`all_exact`). The deep flop spot (all-ins on every river line) has them: there cpu vs ref differs by
  // ~2e-3 just the same, and later iterations are compared through the exploitability.
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    bool all_exact;
    double it2_tol;  // relative, exploitability after iteration 2
  };
  const Spot spots[] = {
      {turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, true, 1e-4},
      {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp, true, 1e-4},
      {flop_config(), "QsJh2d", kTurnOop, kTurnIp, false, 1e-2},
      {turn_config(), "QsJh2h8d", kWideOop, kWideIp, true, 1e-4},
  };
  struct Gpu {
    double fraction;
    int lanes, threads;
  };
  const Gpu gpus[] = {{0.5, 2, 512}, {1.0, 4, 128}, {0.3, 1, 64}};
  int case_no = 0;
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const double pot = sp.cfg.starting_pot;
    for (const bool iso : {false, true}) {
      const Gpu& g = gpus[size_t(case_no++) % 3];
      CpuSolver cpu(tree, board, hands_for(sp.oop, sp.ip, board), cpu_opts(iso));
      auto hp = make(tree, board, hands_for(sp.oop, sp.ip, board), hyb_opts(iso, g.fraction, 4, g.lanes, g.threads));
      H& hyb = *hp;
      CHECK(hyb.gpu_enabled());
      cpu.iterate(1);
      hyb.iterate(1);
      const int pl = sp.all_exact ? -1 : 0;
      const double dr = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kRegret, pl);
      const double dc = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kCumStrategy, pl);
      const double ec = cpu.exploitability(), eh = hyb.exploitability();
      std::printf("    %s iso=%d gpu %.0f%% (L%d, %d thr): it 1 max rel diff (%s) regrets %.2e, cum %.2e | expl %.6f vs "
                  "%.6f",
                  sp.board, int(iso), 100 * hyb.gpu_fraction(), g.lanes, g.threads, sp.all_exact ? "all" : "OOP", dr,
                  dc, eh, ec);
      CHECK(dr < 1e-4);
      CHECK(dc < 1e-4);
      CHECK_NEAR(eh, ec, 1e-4 * std::max(ec, 1e-3 * pot));
      CHECK(max_ev_diff(hyb.root_values(), cpu.root_values()) < 1e-4 * pot);
      cpu.iterate(1);
      hyb.iterate(1);
      const double ec2 = cpu.exploitability(), eh2 = hyb.exploitability();
      std::printf(" | it 2 expl %.6f vs %.6f\n", eh2, ec2);
      CHECK_NEAR(eh2, ec2, sp.it2_tol * ec2);
    }
  }
}

// ---------------------------------------------------------------------------
// Evaluations on the device (gpu_evaluation; docs/design/eng_gpu_br.md)
// ---------------------------------------------------------------------------

// A solver's evaluations on its two paths (set_gpu_evaluation true / false), for its current profile:
// largest absolute differences in units of the starting pot, and whether everything is bitwise equal.
struct EvalDiff {
  double br = 0;    // best_response_values()
  double expl = 0;  // exploitability (raked: the mean best-response gain over current_values())
  double cur = 0;   // current_values()
  double ev = 0;    // root_values(): per-hand EVs and game values
  double cfv = 0;   // average_cfv() rows of both players
  bool bitwise = true;
  double max() const { return std::max({br, expl, cur, ev, cfv}); }
  // The comparison rule (docs/design/eng_gpu_br.md §3): totals (best responses, exploitability, values) within
  // `tol` x pot, per-hand rows (root EVs, average_cfv) within 5 x tol x pot; tol 0: bitwise.
  bool within(double tol) const {
    if (tol == 0) return bitwise;
    return br <= tol && expl <= tol && cur <= tol && ev <= 5 * tol && cfv <= 5 * tol;
  }
};

template <class H>
EvalDiff compare_eval_paths(H& h) {
  const double pot = h.tree().config().starting_pot;
  struct Values {
    std::array<double, 2> br{}, cur{};
    double expl = 0;
    RootValues rv;
    std::vector<float> cfv;
  };
  auto eval = [&](bool on_device) {
    h.set_gpu_evaluation(on_device);
    Values v;
    v.br = h.best_response_values();
    v.cur = h.current_values();
    v.expl = h.tree().config().raked() ? 0.5 * ((v.br[0] - v.cur[0]) + (v.br[1] - v.cur[1])) : 0.5 * (v.br[0] + v.br[1]);
    v.rv = h.root_values();
    for (int p = 0; p < 2; ++p)
      h.average_cfv(p, [&](NodeRef at, const float* row) {
        const int n = h.num_hands(p);
        (void)at;
        v.cfv.insert(v.cfv.end(), row, row + n);
      });
    return v;
  };
  const bool was = h.gpu_evaluation();
  const Values d = eval(true), c = eval(false);
  h.set_gpu_evaluation(was);
  EvalDiff r;
  auto upd = [&](double& m, double a, double b) {
    m = std::max(m, std::fabs(a - b) / pot);
    r.bitwise = r.bitwise && std::memcmp(&a, &b, sizeof a) == 0;
  };
  for (int p = 0; p < 2; ++p) {
    upd(r.br, d.br[size_t(p)], c.br[size_t(p)]);
    upd(r.cur, d.cur[size_t(p)], c.cur[size_t(p)]);
    upd(r.ev, d.rv.game_value[size_t(p)], c.rv.game_value[size_t(p)]);
    for (size_t i = 0; i < d.rv.ev[size_t(p)].size(); ++i) upd(r.ev, d.rv.ev[size_t(p)][i], c.rv.ev[size_t(p)][i]);
  }
  upd(r.expl, d.expl, c.expl);
  if (d.cfv.size() != c.cfv.size()) {
    r.cfv = 1e30;
    r.bitwise = false;
  }
  for (size_t i = 0; i < std::min(d.cfv.size(), c.cfv.size()); ++i) upd(r.cfv, d.cfv[i], c.cfv[i]);
  return r;
}

// Device evaluations equal the CPU path per EvalDiff::within(tol) (0: bitwise): early, mid and late in a solve, with
// a partial and a full offload, unraked and raked (raked: the exploitability also needs current_values), and
// after the host wrote a profile (set_average_strategy: the device's copy must be updated first). A device
// without evaluation kernels (Metal) stays on the CPU path: gpu_evaluation() is false, values bitwise.
template <class H, class Make = Construct<H>>
void device_evaluation_matches_cpu_path(double tol, Make make = {}) {
  struct Spot {
    const char* name;
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    bool iso;
  };
  const Spot spots[] = {
      {"turn", turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, true},
      {"turn raked wide", raked(deep_turn_config(), 0.05, 30), "QsJh2h8d", kWideOop, kWideIp, false},
      {"flop", flop_config(), "QsJh2d", kTurnOop, kTurnIp, true},
  };
  double worst = 0;
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    for (const double f : {0.5, 1.0}) {
      auto hp = make(tree, board, hands, hyb_opts(sp.iso, f));
      H& h = *hp;
      CHECK(h.gpu_enabled());
      if (!h.gpu_evaluation()) {  // no evaluation kernels: the CPU path, whatever the setter says
        h.set_gpu_evaluation(true);
        CHECK(!h.gpu_evaluation());
        h.iterate(2);
        const EvalDiff d = compare_eval_paths(h);
        CHECK(d.bitwise);
        std::printf("    %s f=%.1f: evaluations on the CPU (device has no evaluation kernels)\n", sp.name, f);
        continue;
      }
      int done = 0;
      for (const int it : {1, 8, 40}) {
        h.iterate(it - done);
        done = it;
        const EvalDiff d = compare_eval_paths(h);
        worst = std::max(worst, d.max());
        std::printf("    %s f=%.2f it %2d: device vs cpu path, max |diff| / pot: br %.2e expl %.2e cur %.2e ev %.2e "
                    "cfv %.2e%s\n",
                    sp.name, h.gpu_fraction(), it, d.br, d.expl, d.cur, d.ev, d.cfv, d.bitwise ? " (bitwise)" : "");
        CHECK(d.within(tol));
      }
      if (!sp.iso) {  // a profile written by the host, then evaluated on the device
        load_pseudo_random_profile(h, 7);
        const EvalDiff d = compare_eval_paths(h);
        worst = std::max(worst, d.max());
        std::printf("    %s f=%.2f written profile: max |diff| / pot %.2e%s\n", sp.name, h.gpu_fraction(), d.max(),
                    d.bitwise ? " (bitwise)" : "");
        CHECK(d.within(tol));
      }
    }
  }
  std::printf("    worst |diff| / pot %.2e (tolerance %.0e)\n", worst, tol);
}

template <class H, class Make = Construct<H>>
void fixed_profile_equals_cpu(Make make = {}) {
  // Evaluation on the CPU path runs CpuSolver's code: for the same profile, best response and root values are
  // identical. On the device (gpu_evaluation) they agree to the terminal sums' rounding.
  const auto board = cards("QsJh2d");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const double pot = tree.config().starting_pot;
  CpuSolver c(tree, board, hands, cpu_opts(false));
  auto hp = make(tree, board, hands, hyb_opts(false));
  H& h = *hp;
  load_pseudo_random_profile(c, 5);
  load_pseudo_random_profile(h, 5);
  const bool on_device = h.gpu_evaluation();
  h.set_gpu_evaluation(false);
  const auto bc = c.best_response_values(), bh = h.best_response_values();
  CHECK(bc[0] == bh[0] && bc[1] == bh[1]);
  const RootValues rc = c.root_values(), rh = h.root_values();
  for (int p = 0; p < 2; ++p) {
    CHECK(rc.ev[p] == rh.ev[p]);
    CHECK(rc.game_value[p] == rh.game_value[p]);
  }
  h.set_gpu_evaluation(on_device);
  if (on_device) {
    const auto bd = h.best_response_values();
    const RootValues rd = h.root_values();
    std::printf("    device evaluation: best response %.9f / %.9f vs cpu %.9f / %.9f, max ev diff %.2e\n", bd[0], bd[1],
                bc[0], bc[1], max_ev_diff(rd, rc));
    for (int p = 0; p < 2; ++p) CHECK_NEAR(bd[size_t(p)], bc[size_t(p)], 1e-5 * pot);  // EvalDiff::within(1e-5)
    CHECK(max_ev_diff(rd, rc) < 5e-5 * pot);
  }
  // And the brute-force evaluator agrees (small spot).
  const auto fb = cards("QsJh2h");
  const ActionTree ft(brute_flop_config());
  const auto fh = hands_for(kBruteFlopOop, kBruteFlopIp, fb);
  auto sp = make(ft, fb, fh, hyb_opts(false));
  H& s = *sp;
  load_pseudo_random_profile(s, 11);
  BruteForce bf(ft, fb, fh);
  bf.use_profile_of(s);
  check_against_brute_force(s, bf, "hybrid flop random profile");
}

template <class H, class Make = Construct<H>>
void converged_values_match_cpu(Make make = {}) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const double pot = tree.config().starting_pot;
  CpuSolver c(tree, board, hands, cpu_opts(true));
  auto hp = make(tree, board, hands, hyb_opts(true, 0.5));
  H& h = *hp;
  c.iterate(400);
  h.iterate(400);
  const double ec = c.exploitability_pct(), eh = h.exploitability_pct();
  const RootValues rc = c.root_values(), rh = h.root_values();
  std::printf("    400 it: exploitability hybrid %.4f%% vs cpu %.4f%% pot, game value oop %.4f vs %.4f\n", eh, ec,
              rh.game_value[0], rc.game_value[0]);
  CHECK(eh < 0.5 && ec < 0.5);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(rh.game_value[p], rc.game_value[p], 0.005 * pot);
}

// ---------------------------------------------------------------------------
// Determinism, isomorphism, fallbacks
// ---------------------------------------------------------------------------

template <class H, class Make = Construct<H>>
void deterministic(Make make = {}) {
  // Which boards run on the device depends only on gpu_fraction; each item is computed by one threadgroup with
  // a fixed order; the CPU sums in a fixed order. So neither the CPU thread count nor the threadgroup count or
  // the split into parts (command buffers / streams) changes a bit.
  const auto board = cards("QsJh2h");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  auto a = make(tree, board, hands, hyb_opts(true, 0.5, 1, 2, 256, 64, 4));
  auto b = make(tree, board, hands, hyb_opts(true, 0.5, 12, 2, 256, 7, 1));
  auto c = make(tree, board, hands, hyb_opts(true, 0.5, 5, 2, 256, 200, 9));
  // The default kernel shape (automatic lanes, threads per threadgroup, threadgroups, parts; all cores).
  auto d = make(tree, board, hands, hyb_opts(true, 0.5, 0));
  auto e = make(tree, board, hands, hyb_opts(true, 0.5, 3));
  for (H* s : {a.get(), b.get(), c.get(), d.get(), e.get()}) s->iterate(10);
  CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  CHECK(same_strategy_arrays(*a, a->arena(), c->arena()));
  CHECK(same_strategy_arrays(*d, d->arena(), e->arena()));
  CHECK(a->exploitability() == b->exploitability());
  CHECK(d->exploitability() == e->exploitability());
}

template <class H, class Make = Construct<H>>
void average_start_is_bitwise(Make make = {}) {
  // HybridSolverOptions::average_start: the device and the CPU boards skip the average before iteration 4 /
  // 16; from the restart on, regrets, cumulative strategies and the exploitability are bitwise those of a
  // solve without it. Before it the regrets are, the cumulative strategies stay zero, and evaluations throw.
  const auto board = cards("QsJh2h");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  for (const uint32_t start : {4u, 16u}) {
    auto o = hyb_opts(true, 0.5);
    auto a = make(tree, board, hands, o);
    o.average_start = start;
    auto b = make(tree, board, hands, o);
    CHECK(b->gpu_enabled());
    a->iterate(int(start));
    b->iterate(int(start));
    CHECK(max_rel_diff(b->arena(), a->arena(), *a, ArrayKind::kRegret) == 0);
    bool zero = true;
    const TreeLayout& L = b->layout();
    const float* c = b->arena().template at<float>(L.region_offset(ArrayKind::kCumStrategy));
    for (size_t i = 0; i < L.region_bytes(ArrayKind::kCumStrategy) / sizeof(float); ++i)
      zero = zero && c[i] == 0.f;
    CHECK(zero);
    bool threw = false;
    try {
      b->exploitability();
    } catch (const std::logic_error&) {
      threw = true;
    }
    CHECK(threw);
    for (const int n : {1, 5}) {
      a->iterate(n);
      b->iterate(n);
      CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
      CHECK(a->exploitability() == b->exploitability());
    }
  }
}

template <class H, class Make = Construct<H>>
void pair_average_is_bitwise(Make make = {}) {
  // HybridSolverOptions::pair_average, alone and after average_start = 4: bitwise the plain solve after every
  // even number of iterations (also across the restarts at 4 and 16 and with evaluations in between), and the
  // plain regrets after odd ones.
  const auto board = cards("QsJh2h");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  for (const uint32_t start : {0u, 4u}) {
    auto o = hyb_opts(true, 0.5);
    auto a = make(tree, board, hands, o);
    o.pair_average = true;
    o.average_start = start;
    auto b = make(tree, board, hands, o);
    CHECK(b->gpu_enabled());
    for (int it = 1; it <= 20; ++it) {
      a->iterate(1);
      b->iterate(1);
      if (uint32_t(it) <= start || it % 3 == 1) continue;
      CHECK(b->average_ahead() == (it % 2 == 1));
      if (it % 2 == 0) {
        CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
        CHECK(a->exploitability() == b->exploitability());
      } else {
        CHECK(max_rel_diff(b->arena(), a->arena(), *a, ArrayKind::kRegret) == 0);
        CHECK(b->exploitability() > 0);
      }
    }
  }
}

template <class H, class Make = Construct<H>>
void compact_average_matches_f32(Make make = {}) {
  // HybridSolverOptions::compact_average: bitwise the f32 solve's regrets; average strategies and
  // exploitability up to the u16 rounding (also before the first iteration: uniform), with and without pairs
  // and average_start, evaluated on the device and on the CPU. A strategy set on the host reaches the device.
  // Locked device rows are refused.
  const auto board = cards("QsJh2h");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const double pot = tree.config().starting_pot;
  auto diff = [](auto& x, auto& y) {
    double d = 0;
    for (const NodeRef at : x.decision_instances()) {
      const auto u = x.average_strategy(at), v = y.average_strategy(at);
      for (size_t i = 0; i < u.size(); ++i) d = std::max(d, std::fabs(double(u[i]) - double(v[i])));
    }
    return d;
  };
  for (const bool pair : {false, true})
    for (const uint32_t start : {0u, 4u}) {
      auto o = hyb_opts(true, 0.5);
      o.pair_average = pair;
      o.average_start = start;
      auto a = make(tree, board, hands, o);
      o.compact_average = true;
      auto b = make(tree, board, hands, o);
      CHECK(b->gpu_enabled());
      CHECK(b->arena_bytes() < a->arena_bytes());
      CHECK(std::fabs(a->exploitability() - b->exploitability()) < 1e-3 * pot);
      for (const int n : {5, 12, 7}) {
        a->iterate(n);
        b->iterate(n);
        const double ea = a->exploitability();
        b->set_gpu_evaluation(true);
        CHECK(std::fabs(ea - b->exploitability()) < 1e-3 * pot);
        CHECK(max_rel_diff(b->arena(), a->arena(), *a, ArrayKind::kRegret) == 0);
        CHECK(diff(*a, *b) < 2e-3);
        b->set_gpu_evaluation(false);
        CHECK(std::fabs(ea - b->exploitability()) < 1e-3 * pot);
      }
    }
  auto o = hyb_opts(true, 0.5);
  auto a = make(tree, board, hands, o);
  a->iterate(9);
  o.compact_average = true;
  auto b = make(tree, board, hands, o);
  for (const NodeRef at : a->decision_instances())
    b->set_average_strategy(at, a->average_strategy(at).data());
  CHECK(std::fabs(a->exploitability() - b->exploitability()) < 1e-3 * pot);
  std::vector<Solver::NodeLock> locks;
  for (const NodeRef at : a->decision_instances())
    if (tree.node(at.node).street == Street::kRiver) {
      Solver::NodeLock l;
      l.at = at;
      l.strategy = a->average_strategy(at);
      locks.push_back(std::move(l));
    }
  bool threw = false;
  try {
    b->set_locks(locks);
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
  b->iterate(2);  // still usable
}

template <class H, class Make = Construct<H>>
void reproducible_wide_ranges(Make make = {}) {
  // The same configuration solved three times gives bitwise identical regrets and cumulative strategies: wide
  // ranges (many hands per GPU thread, so threads of a threadgroup drift apart) on an S2-like turn spot, with
  // the default GPU options and all cores. Catches cross-thread races in the GPU kernel (e.g. the fold step
  // reading another hand's reach row while bottom-up already overwrites it with a cfv).
  const auto board = cards("QsJh2h8d");
  const ActionTree tree(deep_turn_config());
  const auto hands = hands_for(kWideOop, kWideIp, board);
  auto a = make(tree, board, hands, hyb_opts(false, 0.5, 0));
  CHECK(a->gpu_enabled());
  a->iterate(10);
  for (int rep = 0; rep < 2; ++rep) {
    auto b = make(tree, board, hands, hyb_opts(false, 0.5, 0));
    b->iterate(10);
    CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  }
}

template <class H, class Make = Construct<H>>
void isomorphism_equivalence(Make make = {}) {
  // An iso hybrid solve's profile copied into a solver without isomorphism evaluates identically, and iso and
  // full hybrid solves converge alike.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const double pot = tree.config().starting_pot;
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  auto ap = make(tree, board, hands, hyb_opts(true));
  auto fp = make(tree, board, hands, hyb_opts(false));
  H& a = *ap;
  H& f = *fp;
  CHECK(a.layout().num_boards(Street::kRiver) < f.layout().num_boards(Street::kRiver));
  a.iterate(30);
  CpuSolver g(tree, board, hands, cpu_opts(false));
  copy_strategy_from_iso(a, g);
  const double ea = a.exploitability(), eg = g.exploitability();
  std::printf("    iso solve: exploitability %.7f vs copied into full %.7f\n", ea, eg);
  CHECK(ea > 0);
  CHECK_NEAR(ea, eg, 1e-6 * pot);
  f.iterate(300);
  a.iterate(270);
  const RootValues ra = a.root_values(), rf = f.root_values();
  std::printf("    300 it: exploitability iso %.4f%% vs full %.4f%%, game value %.4f vs %.4f\n", a.exploitability_pct(),
              f.exploitability_pct(), ra.game_value[0], rf.game_value[0]);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(ra.game_value[p], rf.game_value[p], 0.005 * pot);
}

template <class H, class Make = Construct<H>>
void falls_back_to_cpu(Make make = {}) {
  // River root (no turn boards to split) and a fraction that rounds to no board: CPU-only, CpuSolver's results.
  {
    const auto board = cards("QsJh2h8d3c");
    const ActionTree tree(river_config(100, 300, "50%,a", "60%"));
    auto h = make(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(false, 0.5));
    CpuSolver c(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(false));
    CHECK(!h->gpu_enabled());
    h->iterate(20);
    c.iterate(20);
    CHECK(same_strategy_arrays(c, c.arena(), h->arena()));
  }
  {
    const auto board = cards("Ks7s2s5h");
    const ActionTree tree(turn_config());
    auto h = make(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(false, 0.0));
    CpuSolver c(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(false));
    CHECK(!h->gpu_enabled());
    h->iterate(5);
    c.iterate(5);
    CHECK(same_strategy_arrays(c, c.arena(), h->arena()));
  }
}

// ---------------------------------------------------------------------------
// Continuing a solve from a saved state (E7c: state_arena() / set_iterations(), the gs.sol Full-save path)
// ---------------------------------------------------------------------------

// Copies the training state (regret and cumulative-strategy regions, then the iteration counter) of `src` (its
// current arena: a hybrid's arena() syncs its shards) into `dst` through dst.state_arena(), as
// solfile::load_state does. Both solvers have the same tree, board, hands and isomorphism, so the same layout.
template <class Src, class Dst>
void copy_state(const Src& src, const Arena& src_arena, Dst& dst) {
  const TreeLayout& Ls = src.layout();
  const TreeLayout& Ld = dst.layout();
  Arena& a = dst.state_arena();
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy}) {
    CHECK(Ls.region_bytes(k) == Ld.region_bytes(k));
    std::memcpy(a.at<std::byte>(Ld.region_offset(k)), src_arena.at<std::byte>(Ls.region_offset(k)),
                std::min(Ls.region_bytes(k), Ld.region_bytes(k)));
  }
  dst.set_iterations(src.iterations());
}

template <class H, class Make = Construct<H>>
void continuation_is_bitwise(Make make = {}) {
  // The state of a hybrid solve stopped at iteration 6, imported into a new hybrid solver (another thread count:
  // the split into boards depends only on gpu_fraction), continues to 13 exactly like the solve that never
  // stopped: regrets, cumulative strategies and the exploitability bit for bit. Also imported into a solver that
  // has already trained on its own (the device's shards are stale and must be replaced), and continued in two
  // steps with an evaluation in between (raked spot: the evaluation uses current_values too).
  struct Spot {
    const char* name;
    TreeConfig cfg;
    const char* board;
    bool iso;
  };
  const Spot spots[] = {{"flop", flop_config(), "QsJh2h", true},
                        {"turn raked", raked(turn_config(), 0.05, 3), "QsJh2h8d", false}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(kTurnOop, kTurnIp, board);
    auto never = make(tree, board, hands, hyb_opts(sp.iso, 0.5, 4));
    CHECK(never->gpu_enabled());
    never->iterate(13);
    auto saved = make(tree, board, hands, hyb_opts(sp.iso, 0.5, 3));
    saved->iterate(6);
    const double e6 = saved->exploitability();

    auto fresh = make(tree, board, hands, hyb_opts(sp.iso, 0.5, 2));
    copy_state(*saved, saved->arena(), *fresh);
    CHECK(fresh->iterations() == 6u);
    CHECK(same_strategy_arrays(*fresh, fresh->arena(), saved->arena()));
    const double f6 = fresh->exploitability();  // evaluates the imported profile (on the device where it can)
    CHECK(std::memcmp(&f6, &e6, sizeof f6) == 0);
    fresh->iterate(4);
    (void)fresh->exploitability();
    fresh->iterate(3);

    auto trained = make(tree, board, hands, hyb_opts(sp.iso, 0.5, 0));
    trained->iterate(2);
    copy_state(*saved, saved->arena(), *trained);
    trained->iterate(7);

    const double en = never->exploitability(), ef = fresh->exploitability(), et = trained->exploitability();
    std::printf("    %s: exploitability at 6 %.9g; at 13: never stopped %.9g, continued %.9g, imported into a trained "
                "solver %.9g\n",
                sp.name, e6, en, ef, et);
    CHECK(fresh->iterations() == 13u && trained->iterations() == 13u);
    CHECK(same_strategy_arrays(*never, never->arena(), fresh->arena()));
    CHECK(same_strategy_arrays(*never, never->arena(), trained->arena()));
    CHECK(std::memcmp(&en, &ef, sizeof en) == 0);
    CHECK(std::memcmp(&en, &et, sizeof en) == 0);
  }
}

template <class H, class Make = Construct<H>>
void continuation_across_backends(Make make = {}) {
  // The state is backend-neutral: a cpu solve continues on hybrid and a hybrid solve on cpu. What holds:
  // * the import is exact: right after it, the importing solver holds the same arrays (bit for bit) and, on the
  //   CPU evaluation path, the same exploitability bit for bit (fixed_profile_equals_cpu); with evaluations on
  //   the device, within the device-evaluation tolerance (1e-5 x pot);
  // * from there each backend iterates with its own rounding (hybrid and cpu round the river terminal sums
  //   differently, first_iterations_match_cpu), so a mixed continuation is not bitwise equal to either pure run.
  //   It stays close to the pure run of the backend that made the state: at iteration 40 its exploitability is
  //   within kRel of that run's. (The two pure runs can be much further apart: the first iterations' rounding
  //   flips regret-matching ties and the trajectories separate; Metal, this spot: 0.667% vs 1.169% pot at 40.)
  constexpr double kRel = 1e-2;  // measured 1.0e-4 (cpu -> hybrid) and 4.5e-5 (hybrid -> cpu) on Metal, v02_e7c.md
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const double pot = tree.config().starting_pot;
  constexpr int k = 10, n = 40;
  CpuSolver cpu_pure(tree, board, hands, cpu_opts(true));
  auto hyb_pure = make(tree, board, hands, hyb_opts(true, 0.5));
  CHECK(hyb_pure->gpu_enabled());
  cpu_pure.iterate(k);
  hyb_pure->iterate(k);
  const double cpu_k = cpu_pure.exploitability(), hyb_k = hyb_pure->exploitability();

  // cpu -> hybrid
  auto h = make(tree, board, hands, hyb_opts(true, 0.5));
  copy_state(cpu_pure, cpu_pure.arena(), *h);
  CHECK(same_strategy_arrays(*h, h->arena(), cpu_pure.arena()));
  const bool dev = h->gpu_evaluation();
  h->set_gpu_evaluation(false);
  const double h_cpu_path = h->exploitability();
  CHECK(std::memcmp(&h_cpu_path, &cpu_k, sizeof h_cpu_path) == 0);
  h->set_gpu_evaluation(dev);
  if (dev) CHECK_NEAR(h->exploitability(), cpu_k, 1e-5 * pot);
  // hybrid -> cpu
  CpuSolver c(tree, board, hands, cpu_opts(true, 3));
  copy_state(*hyb_pure, hyb_pure->arena(), c);
  CHECK(same_strategy_arrays(c, c.arena(), hyb_pure->arena()));
  hyb_pure->set_gpu_evaluation(false);
  const double c_k = c.exploitability(), hyb_k_cpu_path = hyb_pure->exploitability();
  hyb_pure->set_gpu_evaluation(dev);
  CHECK(std::memcmp(&c_k, &hyb_k_cpu_path, sizeof c_k) == 0);
  if (dev) CHECK_NEAR(c_k, hyb_k, 1e-5 * pot);

  for (Solver* s : std::initializer_list<Solver*>{&cpu_pure, hyb_pure.get(), h.get(), &c}) s->iterate(n - k);
  const double ec = cpu_pure.exploitability_pct(), eh = hyb_pure->exploitability_pct(),
               ech = h->exploitability_pct(), ehc = c.exploitability_pct();
  std::printf("    it %d -> %d: exploitability %% pot: cpu %.6f, hybrid %.6f, cpu then hybrid %.6f, hybrid then cpu "
              "%.6f (at %d: cpu %.6f, hybrid %.6f)\n",
              k, n, ec, eh, ech, ehc, k, 100 * cpu_k / pot, 100 * hyb_k / pot);
  CHECK(c.iterations() == uint32_t(n) && h->iterations() == uint32_t(n));
  CHECK(ech < 100 * cpu_k / pot && ehc < 100 * hyb_k / pot);  // the continuations went on solving
  CHECK(std::fabs(ech - ec) <= kRel * ec);
  CHECK(std::fabs(ehc - eh) <= kRel * eh);
}

// ---------------------------------------------------------------------------
// postflop-solver references
// ---------------------------------------------------------------------------

template <class H, class Make = Construct<H>>
void matches_pfs(const std::string& spot, int max_iters, bool expect_gpu, Make make = {}) {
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
  auto sp = make(tree, ref.board, hands, hyb_opts(false, 0.5, 0));
  H& s = *sp;
  CHECK_EQ(s.gpu_enabled(), expect_gpu);
  const TraceResult t = follow_trace(ref, s, pot, max_iters);
  const RootValues rv = s.root_values();
  std::printf("    %s hybrid (gpu %d) solve (%d of %d it): exploitability %.5f vs %.5f, first trace point diff %.2e, "
              "game value %.4f vs pfs %.4f\n",
              spot.c_str(), int(s.gpu_enabled()), t.iterations, ref.iterations, t.expl, t.ref_expl, t.first_rel,
              rv.game_value[0], ref.ev[0]);
  if (!ref.trace.empty() && ref.trace.front().first <= 10) CHECK(t.first_rel < 2e-2);
  CHECK(t.expl < 2.0 * t.ref_expl && t.ref_expl < 2.0 * t.expl);
  if (t.complete)
    for (int p = 0; p < 2; ++p) CHECK_NEAR(rv.game_value[p], ref.ev[p], 0.005 * pot);
}

// ---------------------------------------------------------------------------
// Rake (E15, docs/design/rake.md): the river kernel's raked showdowns
// ---------------------------------------------------------------------------

template <class H, class Make = Construct<H>>
void rake_first_iteration_matches_cpu(Make make = {}) {
  // OOP's first traversal starts from zero regrets, so after iteration 1 OOP's regrets and cumulative
  // strategy agree with CpuSolver's to f32 rounding on every spot (as in first_iterations_match_cpu); the
  // exploitability (raked definition) agrees closely after iterations 1 and 2.
  struct Spot {
    TreeConfig cfg;
    const char* board;
  };
  const Spot spots[] = {
      {raked(turn_config(), 0.05, 15), "Ks7s2s5h"},
      {raked(flop_config(), 0.05, std::numeric_limits<double>::infinity()), "QsJh2d"},
  };
  struct Gpu {
    double fraction;
    int lanes, threads;
  };
  const Gpu gpus[] = {{0.5, 2, 512}, {1.0, 4, 128}, {0.3, 1, 64}, {0.6, 4, 256}};
  int case_no = 0;
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const double pot = sp.cfg.starting_pot;
    for (const bool iso : {false, true}) {
      const Gpu& g = gpus[size_t(case_no++) % 4];
      CpuSolver cpu(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(iso));
      auto hp = make(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(iso, g.fraction, 4, g.lanes, g.threads));
      H& hyb = *hp;
      CHECK(hyb.gpu_enabled());
      cpu.iterate(1);
      hyb.iterate(1);
      // OOP's arrays only (see above).
      const double dr = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kRegret, 0);
      const double dc = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kCumStrategy, 0);
      const double ec = cpu.exploitability(), eh = hyb.exploitability();
      cpu.iterate(1);
      hyb.iterate(1);
      const double ec2 = cpu.exploitability(), eh2 = hyb.exploitability();
      std::printf("    %s iso=%d raked, gpu %.0f%% (L%d, %d thr): it 1 OOP rel diff regrets %.2e, cum %.2e | "
                  "expl %.6f vs %.6f | it 2 %.6f vs %.6f\n",
                  sp.board, int(iso), 100 * hyb.gpu_fraction(), g.lanes, g.threads, dr, dc, eh, ec, eh2, ec2);
      CHECK(dr < 1e-4);
      CHECK(dc < 1e-4);
      CHECK_NEAR(eh, ec, 1e-4 * std::max(ec, 1e-3 * pot));
      CHECK_NEAR(eh2, ec2, 1e-2 * ec2);
    }
  }
}

template <class H, class Make = Construct<H>>
void rake_reproducible_and_converges_like_cpu(Make make = {}) {
  // Wide ranges on an S2-like turn spot with rake: three solves bitwise identical (the raked showdown reads
  // the same combo's reach from another thread's entry; any in-place race shows up here), independent of the
  // CPU thread count; and the converged values match CpuSolver's.
  const auto board = cards("QsJh2h8d");
  const ActionTree tree(raked(deep_turn_config(), 0.05, 30));
  const auto hands = hands_for(kWideOop, kWideIp, board);
  auto a = make(tree, board, hands, hyb_opts(false, 0.5, 0));
  CHECK(a->gpu_enabled());
  a->iterate(10);
  for (const int threads : {0, 3}) {
    auto b = make(tree, board, hands, hyb_opts(false, 0.5, threads));
    b->iterate(10);
    CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  }
  const auto tb = cards("Ks7s2s5h");
  const ActionTree small(raked(turn_config(), 0.05, 15));
  const auto sh = hands_for(kTurnOop, kTurnIp, tb);
  // 1600 iterations: around 400 the expected rake still wanders by ~2.5e-4 relative between checks (CpuSolver's
  // own: 5.84763 at 200, 5.84617 at 400, 5.84669 at 800), so two trajectories that differ in the last bits can
  // be 2e-4 apart there (CUDA: +1.2e-3 chips at 400, -7e-6 at 800, +4e-5 at 1600; mp_p4b.md §4).
  constexpr int kIters = 1600;
  CpuSolver c(small, tb, sh, cpu_opts(true));
  auto hp = make(small, tb, sh, hyb_opts(true, 0.5));
  H& h = *hp;
  c.iterate(kIters);
  h.iterate(kIters);
  const RootValues rc = c.root_values(), rh = h.root_values();
  const double pot = small.config().starting_pot;
  std::printf(
      "    raked %d it: exploitability hybrid %.4f%% vs cpu %.4f%% pot, game values %.4f / %.4f vs %.4f / "
      "%.4f\n",
      kIters,
      h.exploitability_pct(), c.exploitability_pct(), rh.game_value[0], rh.game_value[1], rc.game_value[0],
      rc.game_value[1]);
  CHECK(h.exploitability_pct() < 0.5);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(rh.game_value[p], rc.game_value[p], 0.005 * pot);
  // The expected rake (-(cur0 + cur1)) and the per-hand root EVs are far more sensitive to a GPU kernel that
  // mishandles the rake term than the game values above: compare them tightly.
  const auto cc = c.current_values(), ch = h.current_values();
  const double rake_c = -(cc[0] + cc[1]), rake_h = -(ch[0] + ch[1]);
  double ev_diff = 0;
  for (int p = 0; p < 2; ++p)
    for (size_t i = 0; i < rc.ev[p].size(); ++i) ev_diff = std::max(ev_diff, std::abs(double(rh.ev[p][i]) - rc.ev[p][i]));
  std::printf("    raked %d it: expected rake hybrid %.6f vs cpu %.6f; max per-hand root EV diff %.3e chips\n", kIters,
              rake_h, rake_c, ev_diff);
  CHECK(rake_c > 0);
  CHECK_NEAR(rake_h, rake_c, 1e-4 * rake_c);
  CHECK(ev_diff < 3e-3 * pot);  // low-reach hands
}

template <class H, class Make = Construct<H>>
void rake_matches_pfs_R2(Make make = {}) {
  const std::string path = find_ref("R2");
  if (path.empty()) {
    std::printf("    NOTE: R2.pfsref not found; skipped\n");
    return;
  }
  const PfsRef ref = read_pfsref(path, false);
  const TreeConfig cfg = ref.tree_config();
  CHECK(cfg.raked());
  const double pot = cfg.starting_pot;
  const ActionTree tree(cfg);
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(ref.range[p]), mask_of(ref.board));
  auto sp = make(tree, ref.board, hands, hyb_opts(false, 0.5, 0));
  H& s = *sp;
  CHECK(s.gpu_enabled());
  const TraceResult t = follow_trace(ref, s, pot, ref.iterations);
  const RootValues rv = s.root_values();
  std::printf(
      "    R2 hybrid raked solve (%d it): exploitability %.5f vs pfs %.5f, first trace point diff %.2e, game "
      "values %.4f / %.4f vs pfs %.4f / %.4f\n",
      t.iterations, t.expl, t.ref_expl, t.first_rel, rv.game_value[0], rv.game_value[1], ref.ev[0], ref.ev[1]);
  if (!ref.trace.empty() && ref.trace.front().first <= 10) CHECK(t.first_rel < 2e-2);
  CHECK(t.expl < 3.0 * t.ref_expl + 1e-4 * pot);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(rv.game_value[p], ref.ev[p], std::max(4 * ref.exploitability, 1e-4 * pot));
}

// ---------------------------------------------------------------------------
// Node locking (E10, docs/design/v02_e10.md)
// ---------------------------------------------------------------------------

// A lock set that puts many rows on the device's boards: every instance of every OOP river decision (alternate
// hands, half of them pure), every instance of IP's first river decision (every hand), and the root.
inline std::vector<Solver::NodeLock> device_locks(const Solver& s, uint64_t seed) {
  const ActionTree& t = s.tree();
  uint32_t ip_river = UINT32_MAX;
  for (uint32_t n = 0; n < t.size() && ip_river == UINT32_MAX; ++n)
    if (t.node(n).kind == NodeKind::kDecision && t.node(n).street == Street::kRiver && t.node(n).player == 1)
      ip_river = n;
  std::vector<Solver::NodeLock> all = make_locks(s, [](uint32_t n) { return n == 0; }, nullptr, seed);
  for (auto& l : make_locks(
           s, [&](uint32_t n) { return t.node(n).street == Street::kRiver && t.node(n).player == 0; },
           alternate_hands, seed + 1, 2))
    all.push_back(l);
  for (auto& l : make_locks(s, [&](uint32_t n) { return n == ip_river; }, nullptr, seed + 2)) all.push_back(l);
  return all;
}

// Locked solves on the device equal CpuSolver's: the locked rows stay bitwise as locked (read back through the
// device's sync for resident devices), the unlocked rows train as on the CPU (iteration 1 arrays to 1e-4
// relative, as first_iterations_match_cpu; later the exploitability), which they would not if a device
// traversal read a locked row's trained values instead of the lock (Metal: the CPU's fix-up after traversal p
// must reach the next command buffer; CUDA: the copy kernel must rewrite the resident rows). Best responses
// respect the locks (CPU path when locked rows are on the device): the same with and without device evaluation.
template <class H, class Make = Construct<H>>
void locked_solve_matches_cpu(Make make = {}) {
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    bool all_exact;
  };
  const Spot spots[] = {
      {turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, true},
      {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp, false},
  };
  int case_no = 0;
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const double pot = sp.cfg.starting_pot;
    for (const bool iso : {false, true}) {
      const double frac = case_no++ % 2 ? 1.0 : 0.5;
      CpuSolver cpu(tree, board, hands_for(sp.oop, sp.ip, board), cpu_opts(iso));
      auto hp = make(tree, board, hands_for(sp.oop, sp.ip, board), hyb_opts(iso, frac, 4));
      H& hyb = *hp;
      CHECK(hyb.gpu_enabled());
      const auto locks = device_locks(cpu, 41);
      cpu.set_locks(locks);
      hyb.set_locks(locks);
      CHECK_EQ(hyb.locked_rows(), cpu.locked_rows());
      const LockedView v0 = locked_view(hyb, locks);
      CHECK(same_floats(v0.avg, locked_view(cpu, locks).avg));
      cpu.iterate(1);
      hyb.iterate(1);
      const int pl = sp.all_exact ? -1 : 0;
      const double dr = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kRegret, pl);
      const double dc = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kCumStrategy, pl);
      cpu.iterate(5);
      hyb.iterate(5);
      const LockedView v1 = locked_view(hyb, locks);
      const double ec = cpu.exploitability(), eh = hyb.exploitability();
      const EvalDiff ed = compare_eval_paths(hyb);
      std::printf("    %s iso=%d gpu %.0f%%: %zu locked rows; it 1 max rel diff regrets %.2e, cum %.2e | it 6 locked "
                  "rows bitwise %d / %d, expl %.6f vs cpu %.6f, br device vs cpu path bitwise %d\n",
                  sp.board, int(iso), 100 * hyb.gpu_fraction(), hyb.locked_rows(), dr, dc,
                  int(same_floats(v0.avg, v1.avg)), int(same_floats(v0.cur, v1.cur)), eh, ec, int(ed.br == 0));
      CHECK(dr < 1e-4);
      CHECK(dc < 1e-4);
      CHECK(same_floats(v0.avg, v1.avg));
      CHECK(same_floats(v0.cur, v1.cur));
      CHECK_NEAR(eh, ec, 1e-2 * std::max(ec, 1e-3 * pot));
      CHECK(ed.br == 0);  // locked rows on the device: the best response runs on the CPU either way
      CHECK(ed.within(1e-4));
    }
  }
}

// A lock set the device cannot hold is refused as a whole (Solver::set_locks: a refused set changes nothing), for
// devices with their own memory: `fail_next()` makes the device's next allocation fail (DeviceMemoryLedger::
// fail_after), `in_use()` reads the process's device bytes (DeviceMemoryLedger::in_use). The device's copies of
// the locked rows count in gpu_buffer_bytes() and the ledger. After the refusal the previous locks hold on the
// host and on the device (training goes on as CpuSolver's with only them); clearing returns the bytes.
template <class H, class Make, class FailNext, class InUse>
void refused_locks_change_nothing(Make make, FailNext fail_next, InUse in_use) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const double pot = tree.config().starting_pot;
  CpuSolver cpu(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(true));
  auto hp = make(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(true, 1.0, 4));
  H& hyb = *hp;
  CHECK(hyb.gpu_enabled());
  const size_t dev0 = hyb.gpu_buffer_bytes(), led0 = in_use();
  const auto a = device_locks(cpu, 5), b = device_locks(cpu, 6);
  cpu.set_locks(a);
  hyb.set_locks(a);
  const size_t dev_a = hyb.gpu_buffer_bytes();
  CHECK(dev_a > dev0);
  CHECK_EQ(in_use() - led0, dev_a - dev0);
  cpu.iterate(2);
  hyb.iterate(2);
  fail_next();
  std::string err;
  try {
    hyb.set_locks(b);
  } catch (const std::bad_alloc& e) {
    err = e.what();
  }
  std::printf("    refused: %s\n", err.c_str());
  CHECK(!err.empty());
  CHECK_EQ(hyb.locked_rows(), cpu.locked_rows());
  CHECK_EQ(hyb.gpu_buffer_bytes(), dev_a);
  CHECK_EQ(in_use() - led0, dev_a - dev0);
  CHECK(same_floats(locked_view(hyb, a).avg, locked_view(cpu, a).avg));  // b's values reached nothing
  cpu.iterate(3);
  hyb.iterate(3);
  const LockedView vh = locked_view(hyb, a), vc = locked_view(cpu, a);
  const double ec = cpu.exploitability(), eh = hyb.exploitability();
  std::printf("    after the refusal: locked rows bitwise %d / %d; expl %.6f vs cpu %.6f\n",
              int(same_floats(vh.avg, vc.avg)), int(same_floats(vh.cur, vc.cur)), eh, ec);
  CHECK(same_floats(vh.avg, vc.avg));
  CHECK(same_floats(vh.cur, vc.cur));
  CHECK_NEAR(eh, ec, 1e-2 * std::max(ec, 1e-3 * pot));
  hyb.clear_locks();
  CHECK_EQ(hyb.gpu_buffer_bytes(), dev0);
  CHECK_EQ(in_use(), led0);
}

// E10b: locked = false rows on device boards are written once (resident devices: synced to and from the device's
// shards) and then train freely like CpuSolver's, without device-side locked-row copies. Written after one
// iteration (the device's rows are trained; a resident device's host copy is stale): right after the write the
// rows are bitwise the CPU's and the arrays agree to 1e-4 (first_iterations_match_cpu); one iteration later the
// exploitability agrees as first_iterations_match_cpu's iteration 2 (they would not if the device trained from its
// own rows instead of the written ones). Later iterations drift apart chaotically on this spot even without any
// lock (float rounding in regret matching), so they are not compared; the rows must have moved.
template <class H, class Make = Construct<H>>
void unlocked_rows_apply_and_evolve(Make make = {}) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const double pot = tree.config().starting_pot;
  for (const bool iso : {false, true}) {
    CpuSolver cpu(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(iso));
    auto hp = make(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(iso, iso ? 1.0 : 0.5, 4));
    H& hyb = *hp;
    CHECK(hyb.gpu_enabled());
    const size_t base_bytes = hyb.gpu_buffer_bytes();
    cpu.iterate(1);
    hyb.iterate(1);
    auto edits = device_locks(cpu, 53);
    for (auto& e : edits) e.locked = false;
    cpu.set_locks(edits);
    hyb.set_locks(edits);
    CHECK_EQ(cpu.locked_rows(), size_t(0));
    CHECK_EQ(hyb.locked_rows(), size_t(0));
    CHECK_EQ(hyb.gpu_buffer_bytes(), base_bytes);
    const LockedView v0 = locked_view(hyb, edits), c0 = locked_view(cpu, edits);
    CHECK(same_floats(v0.avg, v0.cur));
    CHECK(same_floats(v0.avg, c0.avg));
    CHECK(same_floats(v0.cur, c0.cur));
    CHECK(lock_input_diff(hyb, edits) < 1e-6);
    const double dr = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kRegret);
    const double dc = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kCumStrategy);
    const auto cur_c = cpu.current_values(), cur_h = hyb.current_values();
    CHECK_NEAR(cur_h[0], cur_c[0], 1e-4 * pot);
    CHECK_NEAR(cur_h[1], cur_c[1], 1e-4 * pot);
    CHECK(compare_eval_paths(hyb).within(1e-4));
    const double ec1 = cpu.exploitability(), eh1 = hyb.exploitability();
    cpu.iterate(1);
    hyb.iterate(1);
    const double ec2 = cpu.exploitability(), eh2 = hyb.exploitability();
    cpu.iterate(5);
    hyb.iterate(5);
    const LockedView v1 = locked_view(hyb, edits), c1 = locked_view(cpu, edits);
    std::printf("    Ks7s2s5h iso=%d gpu %.0f%% unlocked: after the write max rel diff regrets %.2e, cum %.2e, expl "
                "%.6f vs cpu %.6f | 1 it later expl %.6f vs %.6f | 6 it later moved %d / cpu %d\n",
                int(iso), 100 * hyb.gpu_fraction(), dr, dc, eh1, ec1, eh2, ec2, int(!same_floats(v0.avg, v1.avg)),
                int(!same_floats(c0.avg, c1.avg)));
    CHECK(dr < 1e-4);
    CHECK(dc < 1e-4);
    CHECK_NEAR(eh1, ec1, 1e-4 * ec1);
    CHECK_NEAR(eh2, ec2, 1e-4 * ec2);
    CHECK(!same_floats(v0.avg, v1.avg));
    CHECK(!same_floats(v0.cur, v1.cur));
    CHECK(!same_floats(c0.avg, c1.avg));
  }
}


// ---------------------------------------------------------------------------
// Live strategy reads (docs/design/eng_hybrid_query_copy.md)
// ---------------------------------------------------------------------------

// True if decision instance r lies on the device's boards of a hybrid solver built with gpu_fraction f
// (CpuEngine::enable_offload: per turn board, the first lround(f * len) of its river boards).
inline bool on_gpu_board(const Solver& s, double f, NodeRef r) {
  if (s.tree().node(r.node).street != Street::kRiver) return false;
  const TreeLayout& L = s.layout();
  const auto [c0, c1] = L.child_boards(Street::kTurn, L.parent_board(Street::kRiver, r.board));
  return r.board < c0 + std::clamp(int(std::lround(f * double(c1 - c0))), 0, c1 - c0);
}

// What a live query reads of an instance: its average and current strategies.
struct StrategyRead {
  std::vector<float> avg, cur;
  bool operator==(const StrategyRead& o) const {  // bitwise
    return avg.size() == o.avg.size() && cur.size() == o.cur.size() &&
           !std::memcmp(avg.data(), o.avg.data(), avg.size() * sizeof(float)) &&
           !std::memcmp(cur.data(), o.cur.data(), cur.size() * sizeof(float));
  }
};
inline StrategyRead read_strategies(const Solver& s, NodeRef r) {
  const TreeNode& n = s.tree().node(r.node);
  StrategyRead x;
  x.avg.resize(size_t(n.num_children) * size_t(s.num_hands(n.player)));
  x.cur.resize(x.avg.size());
  s.average_strategy(r, x.avg.data());
  s.current_strategy(r, x.cur.data());
  return x;
}

// A flop spot with a partial offload: instances on every street, river boards on both sides of the split.
struct ReadSpot {
  std::vector<Card> board = cards("QsJh2h");
  ActionTree tree{flop_config()};
  std::array<PrivateHands, 2> hands = hands_for(kTurnOop, kTurnIp, board);
  static constexpr double kFraction = 0.5;
};

// On a device with its own memory and row syncs (gpu_device.hpp, sync_rows_to_host). `counters()` returns the
// device's {whole-half syncs to the host, rows synced to the host, their bytes}.
//   (a) reads of instances the host owns (flop, turn, river boards on the CPU) copy nothing;
//   (b) a read of an instance on the device's boards copies its row of the half it reads, once per iteration;
//   (c) every answer equals the one after a forced whole sync (arena()), bitwise; after kRowSyncLimit row
//       copies of a half, the next miss copies the whole half;
//   (d) training after the reads equals training without them, bitwise, and the next iteration's read copies
//       the row again.
template <class H, class Counters, class Make = Construct<H>>
void strategy_reads_copy_only_their_rows(Counters counters, Make make = {}) {
  const ReadSpot sp;
  const double f = ReadSpot::kFraction;
  auto a = make(sp.tree, sp.board, sp.hands, hyb_opts(true, f, 4, 0, 0, 0, 3));
  auto b = make(sp.tree, sp.board, sp.hands, hyb_opts(true, f, 4, 0, 0, 0, 3));
  CHECK(a->gpu_enabled() && b->gpu_enabled());
  const TreeLayout& L = a->layout();
  std::vector<NodeRef> host, dev;
  size_t cpu_river = 0;
  for (const NodeRef r : a->decision_instances()) {
    if (on_gpu_board(*a, f, r)) {
      dev.push_back(r);
    } else {
      host.push_back(r);
      cpu_river += a->tree().node(r.node).street == Street::kRiver;
    }
  }
  CHECK(!dev.empty() && cpu_river > 0 && host.size() > cpu_river);
  a->iterate(3);
  b->iterate(3);
  using Clock = std::chrono::steady_clock;
  const auto w0 = Clock::now();
  (void)b->arena();  // b: the whole state back (the forced sync)
  const double whole_ms = std::chrono::duration<double, std::milli>(Clock::now() - w0).count();
  const auto c0 = counters();

  // (a)
  bool same = true;
  for (const NodeRef r : host) same = same && read_strategies(*a, r) == read_strategies(*b, r);
  CHECK(same);
  CHECK(counters() == c0);

  // (b)
  const NodeRef d = dev[dev.size() / 2];
  const int64_t cum_row = int64_t(L.node_bytes(ArrayKind::kCumStrategy, d.node));
  const int64_t reg_row = int64_t(L.node_bytes(ArrayKind::kRegret, d.node));
  const TreeNode& dn = a->tree().node(d.node);
  std::vector<float> row_read(size_t(dn.num_children) * size_t(a->num_hands(dn.player)));
  const auto r0 = Clock::now();
  a->average_strategy(d, row_read.data());
  const double row_ms = std::chrono::duration<double, std::milli>(Clock::now() - r0).count();
  CHECK(row_read == b->average_strategy(d));
  const auto c1 = counters();
  CHECK_EQ(c1[0], c0[0]);
  CHECK_EQ(c1[1], c0[1] + 1);
  CHECK_EQ(c1[2], c0[2] + cum_row);
  CHECK(a->average_strategy(d) == b->average_strategy(d));
  CHECK(counters() == c1);  // held
  CHECK(read_strategies(*a, d) == read_strategies(*b, d));
  const auto c2 = counters();
  CHECK_EQ(c2[0], c0[0]);
  CHECK_EQ(c2[1], c0[1] + 2);  // the regrets row
  CHECK_EQ(c2[2], c0[2] + cum_row + reg_row);

  // (c)
  for (const NodeRef r : dev) same = same && read_strategies(*a, r) == read_strategies(*b, r);
  CHECK(same);
  const int64_t n = int64_t(dev.size()), rows = std::min<int64_t>(n, H::kRowSyncLimit);
  const auto c3 = counters();
  CHECK_EQ(c3[0] - c0[0], n > H::kRowSyncLimit ? 2 : 0);
  CHECK_EQ(c3[1] - c0[1], 2 * rows);
  std::printf("    %zu instances on the host, %lld on the device: %lld rows copied, %lld whole-half syncs; one row "
              "read %.3f ms (%lld B), a forced whole sync %.3f ms\n",
              host.size(), (long long)n, (long long)(c3[1] - c0[1]), (long long)(c3[0] - c0[0]), row_ms,
              (long long)cum_row, whole_ms);

  // (d)
  a->iterate(2);
  b->iterate(2);
  const auto c4 = counters();
  CHECK(read_strategies(*a, d) == read_strategies(*b, d));
  const auto c5 = counters();
  CHECK_EQ(c5[0], c4[0]);
  CHECK_EQ(c5[1], c4[1] + 4);  // both halves' rows of d, on a and on b (both trained since)
  CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  CHECK(a->exploitability() == b->exploitability());
}

// Strategy reads between iterations change nothing, on any device: a solver read after every iteration (a
// rotating sample of every street's instances, both halves, each read twice) equals one never read, bitwise,
// and each answer equals the answer after a forced whole sync (arena()).
template <class H, class Make = Construct<H>>
void reads_between_iterations_change_nothing(Make make = {}) {
  const ReadSpot sp;
  auto a = make(sp.tree, sp.board, sp.hands, hyb_opts(true, ReadSpot::kFraction, 4));
  auto b = make(sp.tree, sp.board, sp.hands, hyb_opts(true, ReadSpot::kFraction, 4));
  CHECK(a->gpu_enabled());
  const std::vector<NodeRef> inst = a->decision_instances();
  bool same = true;
  size_t reads = 0;
  for (int it = 0; it < 6; ++it) {
    a->iterate(1);
    b->iterate(1);
    std::vector<std::pair<NodeRef, StrategyRead>> got;
    for (size_t i = size_t(it); i < inst.size(); i += 13) {
      got.push_back({inst[i], read_strategies(*a, inst[i])});
      same = same && read_strategies(*a, inst[i]) == got.back().second;
    }
    (void)a->arena();  // forced whole sync
    for (const auto& [r, x] : got) same = same && read_strategies(*a, r) == x;
    reads += got.size();
  }
  CHECK(same);
  CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  CHECK(a->exploitability() == b->exploitability());
  std::printf("    %zu instance reads between 6 iterations: solve and answers bitwise\n", reads);
}

// Strategy reads from several threads at once, between iterations (Solver's contract: no training meanwhile).
// Each thread reads every instance in its own order, so row copies, the kRowSyncLimit fallback (both halves)
// and, in the second round, a forced whole sync (arena()) overlap other threads' reads of rows already copied:
// read_instance's shared lock (hybrid_solver_impl.hpp) makes a whole-half copy wait for them. Every answer
// equals the one after a forced whole sync, bitwise, and the solve continues bitwise as an unread one. Under
// ThreadSanitizer the overlap is reported as a data race without the lock.
template <class H, class Make = Construct<H>>
void concurrent_strategy_reads(Make make = {}) {
  const ReadSpot sp;
  auto a = make(sp.tree, sp.board, sp.hands, hyb_opts(true, ReadSpot::kFraction, 4));
  auto b = make(sp.tree, sp.board, sp.hands, hyb_opts(true, ReadSpot::kFraction, 4));
  CHECK(a->gpu_enabled());
  const std::vector<NodeRef> inst = a->decision_instances();
  const size_t n = inst.size();
  constexpr int kThreads = 4;
  std::array<size_t, kThreads> bad{};
  for (int round = 0; round < 2; ++round) {
    a->iterate(2);
    b->iterate(2);
    (void)b->arena();
    std::vector<StrategyRead> want(n);
    for (size_t i = 0; i < n; ++i) want[i] = read_strategies(*b, inst[i]);
    std::vector<std::thread> th;
    for (int t = 0; t < kThreads; ++t) {
      th.emplace_back([&, t] {
        // Thread t starts at its own quarter; odd threads walk backwards.
        const size_t start = n * size_t(t) / kThreads;
        for (size_t k = 0; k < n; ++k) {
          if (round == 1 && t == 0 && k == 256) (void)a->arena();
          const size_t i = t % 2 ? (start + n - k) % n : (start + k) % n;
          if (!(read_strategies(*a, inst[i]) == want[i])) ++bad[size_t(t)];
        }
      });
    }
    for (std::thread& x : th) x.join();
  }
  size_t wrong = 0;
  for (const size_t x : bad) wrong += x;
  CHECK_EQ(wrong, size_t(0));
  CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  CHECK(a->exploitability() == b->exploitability());
  std::printf("    %d threads x %zu instances, 2 rounds: answers bitwise\n", kThreads, n);
}

// ---------------------------------------------------------------------------
// Public chance sampling on the device (MC15b, docs/design/mc15b.md)
// ---------------------------------------------------------------------------

inline HybridSolverOptions pcs_hyb_opts(double fraction, int threads, int turn_cards, int river_cards,
                                        uint64_t seed = 7, int parts = 0, int segments = 0) {
  HybridSolverOptions o = hyb_opts(false, fraction, threads, 0, 0, 0, parts);
  o.river_segments = segments;
  o.sampling.turn_cards = turn_cards;
  o.sampling.river_cards = river_cards;
  o.sampling.seed = seed;
  return o;
}
inline CpuSolverOptions pcs_cpu_opts(int threads, int turn_cards, int river_cards, uint64_t seed = 7,
                                     int segments = 0) {
  CpuSolverOptions o = cpu_opts(false, threads);
  o.river_segments = segments;
  o.sampling.turn_cards = turn_cards;
  o.sampling.river_cards = river_cards;
  o.sampling.seed = seed;
  return o;
}

template <class H, class Make = Construct<H>>
void pcs_every_outcome_equals_full_width(Make make = {}) {
  // On one device, PCS with every outcome drawn (k >= n) is the full-width hybrid bit for bit: the same CPU
  // tasks, partial slots and device items (the active list is every item, in item order, in the static parts'
  // ranges or a split of them), the catch-up factors equal to the iteration's, n / k = 1. Partial and full
  // offload, a turn and a flop spot.
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
  };
  const Spot spots[] = {{turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp},
                        {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    for (const double f : {0.5, 1.0}) {
      auto fw = make(tree, board, hands_for(sp.oop, sp.ip, board), pcs_hyb_opts(f, 4, 0, 0));
      HybridSolverOptions po = pcs_hyb_opts(f, 3, 60, 60);
      po.sampling.exhaustive_path = true;  // else k >= n everywhere is the full-width engine itself
      auto pcs = make(tree, board, hands_for(sp.oop, sp.ip, board), po);
      CHECK(fw->gpu_enabled() && pcs->gpu_enabled());
      bool same = true;
      for (int round = 0; round < 3; ++round) {
        fw->iterate(5);
        pcs->iterate(5);
        same = same && same_strategy_arrays(*fw, fw->arena(), pcs->arena());
      }
      const double a = fw->exploitability(), b = pcs->exploitability();
      same = same && std::memcmp(&a, &b, sizeof a) == 0;
      std::printf(
          "    %s gpu %.0f%%: 15 iterations, PCS with every outcome == full width bitwise: %d (expl %.6f)\n",
          sp.board, 100 * fw->gpu_fraction(), int(same), a);
      CHECK(same);
    }
  }
}

template <class H, class Make = Construct<H>>
void pcs_matches_cpu_pcs(Make make = {}) {
  // The same draws (seed) on CpuSolver with sampling and on the device: the device's node arithmetic is the
  // CPU's, its terminal sums round differently in the last bits, and the drawn boards' sums associate
  // differently (device boards and CPU segments in separate f64 partial sums). So the first iteration's
  // arrays agree to f32 rounding (first_iterations_match_cpu's tolerance), as do the arrays after iteration 3
  // (the boards that missed iteration 1, whose zero alpha clears positive regrets, were settled: the device's
  // on the host, CpuEngine::pcs_settle_zero_factors), and the exploitability stays close over a sampled run
  // (boards missing iterations, their catch-up factors on the device): within 2% of the pot over iterations
  // 11-41. Regret-matching ties amplify last-bit differences early on (full width on Ks7s2s5h, Metal against
  // the CPU: 1.6% of the pot apart at iteration 11, 0.01% at 41; sampled, Metal: at most 0.94%, Ks7s2s5h 0 x
  // 5 at iteration 41, where the sampled solve is still at 26% of the pot).
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    int tc, rc;
  };
  const Spot spots[] = {{turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, 0, 5},
                        {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp, 6, 4},
                        {turn_config(), "QsJh2h8d", kWideOop, kWideIp, 0, 3}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const double pot = sp.cfg.starting_pot;
    for (const double f : {0.5, 1.0}) {
      CpuSolver cpu(tree, board, hands_for(sp.oop, sp.ip, board), pcs_cpu_opts(4, sp.tc, sp.rc, 11));
      auto hp = make(tree, board, hands_for(sp.oop, sp.ip, board), pcs_hyb_opts(f, 4, sp.tc, sp.rc, 11));
      H& hyb = *hp;
      CHECK(hyb.gpu_enabled());
      cpu.iterate(1);
      hyb.iterate(1);
      const double dr = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kRegret);
      const double dc = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kCumStrategy);
      CHECK(dr < 1e-4);
      CHECK(dc < 1e-4);
      cpu.iterate(2);
      hyb.iterate(2);
      const double dr3 = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kRegret);
      const double dc3 = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kCumStrategy);
      CHECK(dr3 < 1e-3);  // after the settling of iteration 1 (device boards: on the host, synced back)
      CHECK(dc3 < 1e-3);
      double worst = 0;
      for (int round = 0; round < 4; ++round) {
        cpu.iterate(round == 0 ? 8 : 10);
        hyb.iterate(round == 0 ? 8 : 10);
        const double ec = cpu.exploitability(), eh = hyb.exploitability();
        worst = std::max(worst, std::fabs(eh - ec) / pot);
      }
      std::printf(
          "    %s %dx%d gpu %.0f%%: it 1 max rel diff regrets %.2e, cum %.2e; it 11-41 expl %.6f vs %.6f "
          "(worst diff %.2e pot)\n",
          sp.board, sp.tc, sp.rc, 100 * hyb.gpu_fraction(), dr, dc, hyb.exploitability(),
          cpu.exploitability(), worst);
      CHECK(worst < 2e-2);
    }
  }
}

template <class H, class Make = Construct<H>>
void pcs_deterministic(Make make = {}) {
  // A sampled solve depends on (seed, iteration) only: not on the CPU thread count, the parts, or the
  // device's launch shape; another seed draws other boards.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  auto hands = [&] { return hands_for(kBruteFlopOop, kBruteFlopIp, board); };
  auto a = make(tree, board, hands(), pcs_hyb_opts(0.6, 1, 5, 3, 5, 1));
  auto b = make(tree, board, hands(), pcs_hyb_opts(0.6, 6, 5, 3, 5, 5));
  HybridSolverOptions o = pcs_hyb_opts(0.6, 3, 5, 3, 5, 3);
  o.gpu_threads = 128;
  o.gpu_threadgroups = 7;
  auto c = make(tree, board, hands(), o);
  auto d = make(tree, board, hands(), pcs_hyb_opts(0.6, 3, 5, 3, 6, 3));
  for (auto* h : {a.get(), b.get(), c.get(), d.get()}) h->iterate(12);
  CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  CHECK(same_strategy_arrays(*a, a->arena(), c->arena()));
  CHECK(!same_strategy_arrays(*a, a->arena(), d->arena()));
  const double ea = a->exploitability(), eb = b->exploitability(), ec = c->exploitability();
  CHECK(ea == eb && ea == ec);
  std::printf(
      "    12 iterations 5x3: threads / parts / launch shape change no bit (expl %.6f; seed 6: %.6f)\n", ea,
      d->exploitability());
}

template <class H, class Make = Construct<H>>
void pcs_converges(Make make = {}) {
  // A sampled solve on the device converges as CpuSolver's with the same draws does (400 iterations of 8 x 8
  // boards on a flop spot: exploitability down by more than 5x, and within 5% of the CPU's).
  const auto board = cards("QsJh2d");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  auto h = make(tree, board, hands, pcs_hyb_opts(0.5, 4, 8, 8, 3));
  CpuSolver cpu(tree, board, hands, pcs_cpu_opts(4, 8, 8, 3));
  const double pot = brute_flop_config().starting_pot;
  h->iterate(1);
  const double e1 = h->exploitability();
  h->iterate(399);
  cpu.iterate(400);
  const double e400 = h->exploitability(), ec = cpu.exploitability();
  std::printf("    8x8, 400 iterations: expl %.4f%% -> %.4f%% pot (cpu %.4f%%)\n", 100 * e1 / pot,
              100 * e400 / pot, 100 * ec / pot);
  CHECK(e400 < 0.2 * e1);
  CHECK_NEAR(e400, ec, 0.05 * ec);
}

template <class H, class Make = Construct<H>>
void pcs_set_iterations_one(Make make = {}) {
  // set_iterations(1) after one iteration only marks every instance as trained in iteration 0 (the rows it
  // did not draw are still zero), so iterating on from there is the solve that never stopped, bit for bit,
  // through iteration 1's settling (alpha(1) = 0). The rewind keeps each instance on exactly one stamp: a
  // device board's on its board stamp, a CPU board's on its instance stamps (MC15b review: the CPU boards
  // were discounted by the device boards' pass, the device boards twice on a zero-copy device). Partial and
  // full offload.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  auto hands = [&] { return hands_for(kBruteFlopOop, kBruteFlopIp, board); };
  for (const double f : {0.5, 1.0}) {
    auto a = make(tree, board, hands(), pcs_hyb_opts(f, 3, 4, 3, 5, 2, 1));
    auto b = make(tree, board, hands(), pcs_hyb_opts(f, 3, 4, 3, 5, 2, 1));
    a->iterate(1);
    a->set_iterations(1);
    a->iterate(40);
    b->iterate(41);
    const double ea = a->exploitability(), eb = b->exploitability();
    const bool same =
        std::memcmp(&ea, &eb, sizeof ea) == 0 && same_strategy_arrays(*a, a->arena(), b->arena());
    std::printf("    4x3 gpu %.0f%%: iterate 1, set_iterations(1), iterate 40 == iterate 41 bitwise: %d\n",
                100 * a->gpu_fraction(), int(same));
    CHECK(same);
  }
}

template <class H, class Make = Construct<H>>
void pcs_catch_up_matches_cpu(Make make = {}) {
  // The device's per-board catch-up factors (folded on the CPU from the board stamp, applied per item by the
  // kernel) against CpuSolver's per-instance ones on the same draws: device boards that were trained, missed
  // at least two iterations after iteration 1's settling (nonzero factors, products of 2 or more) and are
  // drawn again. Before every iteration the hybrid gets the CPU's regrets and cumulative strategies
  // (state_arena; the stamps are the same, the draws being the same), so each iteration starts from equal
  // arrays and regret-matching ties cannot amplify last-bit differences (over 7 unsynced iterations they flip
  // whole strategies of single hands on Metal); right after the redraw, the redrawn boards' rows (regrets and
  // cumulative strategies of every river decision node) must agree to 1e-4 relative to the row's largest
  // value, where a missing or wrong catch-up is off by 10-60%. A turn spot with 24 of 48 rivers per draw, so
  // such boards exist; which boards trained in which iteration is read off the CPU's rows (a row changes
  // exactly in the iterations whose stamp it takes: drawn, or settled after iteration 1).
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = [&] { return hands_for(kTurnOop, kTurnIp, board); };
  const int kIters = 8;
  for (const double f : {0.5, 1.0}) {
    CpuSolver cpu(tree, board, hands(), pcs_cpu_opts(4, 0, 24, 13));
    auto hp = make(tree, board, hands(), pcs_hyb_opts(f, 4, 0, 24, 13));
    H& hyb = *hp;
    CHECK(hyb.gpu_enabled());
    const TreeLayout& L = cpu.layout();
    const int nr = L.num_boards(Street::kRiver);
    const int on_device = int(std::lround(hyb.gpu_fraction() * nr));  // a turn root: rivers 0 .. nr - 1
    std::vector<uint32_t> river_nodes;
    for (uint32_t n = 0; n < uint32_t(tree.size()); ++n)
      if (tree.node(n).kind == NodeKind::kDecision && tree.node(n).street == Street::kRiver)
        river_nodes.push_back(n);
    const uint32_t watch = river_nodes.at(0);
    const size_t row = L.node_bytes(ArrayKind::kRegret, watch);
    std::vector<int> last(size_t(nr), -1);  // per board: the last iteration that changed its row
    std::vector<std::byte> before(row * size_t(nr));
    const std::vector<NodeRef> inst = cpu.decision_instances();
    int caught = 0;
    double worst = 0;
    for (int it = 0; it < kIters; ++it) {
      Arena& dst = hyb.state_arena();
      for (const NodeRef r : inst)
        for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
          std::memcpy(dst.at<std::byte>(L.offset(k, r.node, r.board)),
                      cpu.arena().at<std::byte>(L.offset(k, r.node, r.board)), L.node_bytes(k, r.node));
      for (int b = 0; b < nr; ++b)
        std::memcpy(&before[row * size_t(b)],
                    cpu.arena().at<std::byte>(L.offset(ArrayKind::kRegret, watch, b)), row);
      cpu.iterate(1);
      hyb.iterate(1);
      for (int b = 0; b < nr; ++b) {
        if (std::memcmp(&before[row * size_t(b)],
                        cpu.arena().at<std::byte>(L.offset(ArrayKind::kRegret, watch, b)), row) == 0)
          continue;
        const bool catch_up = b < on_device && last[size_t(b)] >= 1 && it - last[size_t(b)] >= 3;
        last[size_t(b)] = it;
        if (!catch_up) continue;
        ++caught;
        for (const uint32_t n : river_nodes)
          for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy}) {
            const TreeNode& N = tree.node(n);
            const float* x = hyb.arena().template at<float>(L.offset(k, n, b));
            const float* y = cpu.arena().template at<float>(L.offset(k, n, b));
            const size_t st = size_t(L.strategy_stride(N.player));
            double diff = 0, scale = 0;
            for (int a = 0; a < N.num_children; ++a)
              for (int i = 0; i < cpu.num_hands(N.player); ++i) {
                const double u = x[size_t(a) * st + size_t(i)], v = y[size_t(a) * st + size_t(i)];
                diff = std::max(diff, std::fabs(u - v));
                scale = std::max(scale, std::fabs(v));
              }
            worst = std::max(worst, scale > 0 ? diff / scale : diff);
          }
      }
    }
    std::printf(
        "    Ks7s2s5h 0x24 gpu %.0f%%: %d redraws of device boards after >= 2 missed iterations "
        "(iterations 0-%d); their rows' max rel diff to the CPU %.2e\n",
        100 * hyb.gpu_fraction(), caught, kIters - 1, worst);
    CHECK(caught > 0);
    CHECK(worst < 1e-4);
  }
}

// ---------------------------------------------------------------------------
// Bucket-tied training (MC11b; gpusolver/solver_tied.hpp)
// ---------------------------------------------------------------------------

// Lossy buckets tied across boards: the made-hand rank class (rank / 64) of hole + board (as
// test_solver_tied.cpp).
inline void tied_rank_buckets(Street, std::span<const Card> board, std::span<const Hole> hands, uint32_t* out) {
  for (size_t i = 0; i < hands.size(); ++i) {
    std::array<Card, 7> c{};
    c[0] = hands[i].c1;
    c[1] = hands[i].c2;
    bool blocked = false;
    for (size_t j = 0; j < board.size(); ++j) {
      c[2 + j] = board[j];
      blocked |= board[j] == hands[i].c1 || board[j] == hands[i].c2;
    }
    out[i] = blocked ? kNoTiedBucket : uint32_t(evaluate_hand(std::span<const Card>(c.data(), 2 + board.size())) >> 6);
  }
}

// T0 over H trains what T0 over CpuSolver trains, at half and full offload, with an evaluation of the written
// average (on the device or the CPU) after every checkpoint:
//   bitwise (the host devices, which round as the CPU): equal tables and exploitability at 1, 2, 12 and 40
//     iterations;
//   else (a device whose terminal sums round differently): the tables within tol (max |x - y| over max |y|)
//     after iteration 1 and the exploitability within rounding after 1 and 2 iterations. From iteration 2 DCFR
//     amplifies last-bit differences (test_solver_tied.cpp, tied_identity_matches_the_engine: a bucket sum
//     that is +-1e-7 in one and -+1e-7 in the other plays pure in one and uniform in the other), so at 40
//     iterations only the convergence is compared.
template <class H, class Make = Construct<H>>
void tied_matches_cpu(bool bitwise, double tol, Make make = {}) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const std::array<uint32_t, kNumStreets> nb{1024, 1024, 1024};
  auto norm_diff = [](const std::vector<double>& x, const std::vector<double>& y) {
    double d = 0, m = 0;
    for (size_t i = 0; i < x.size(); ++i) {
      d = std::max(d, std::fabs(x[i] - y[i]));
      m = std::max(m, std::fabs(y[i]));
    }
    return m > 0 ? d / m : d;
  };
  for (const double fraction : {0.5, 1.0}) {
    TiedTrainer c(
        tree, {1.0}, [&](int) { return std::make_unique<CpuSolver>(tree, board, hands, cpu_opts(false)); }, nb,
        tied_rank_buckets);
    TiedTrainer g(
        tree, {1.0}, [&](int) { return make(tree, board, hands, hyb_opts(false, fraction)); }, nb,
        tied_rank_buckets);
    double eg12 = 0;
    for (const int n : {1, 2, 12, 40}) {
      c.iterate(n - int(c.iterations()));
      g.iterate(n - int(g.iterations()));
      const double ec = c.exploitability_pct(), eg = g.exploitability_pct();
      if (n == 12) eg12 = eg;
      const double dr = norm_diff(g.regrets(), c.regrets()), dc = norm_diff(g.cumulative(), c.cumulative());
      std::printf("    gpu_fraction %.1f, %d iterations: T0 exploitability CPU %.6f%%, hybrid %.6f%% pot; table "
                  "differences regrets %.3g, cumulative %.3g\n",
                  fraction, n, ec, eg, dr, dc);
      if (bitwise) {
        CHECK(g.regrets() == c.regrets());
        CHECK(g.cumulative() == c.cumulative());
        CHECK_EQ(eg, ec);
      } else if (n <= 2) {
        if (n == 1) CHECK(dr < tol);
        CHECK(dc < tol);
        CHECK_NEAR(eg, ec, 1e-5 * ec);
      } else if (n == 40) {
        CHECK(eg < 1.5 * ec);
        CHECK(eg < 0.75 * eg12);
      }
    }
  }
}
}  // namespace gs::test::hybrid_suite
